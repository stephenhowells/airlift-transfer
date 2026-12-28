#include "sftpfilesystem.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QThread>

#include <libssh/callbacks.h>
#include <libssh/libssh.h>
#include <libssh/sftp.h>

#include <array>
#include <deque>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>

#include "prompter.h"
#include "secretstore.h"

// What the jump callbacks need, outliving the attempt that made it: libssh's
// jump thread is detached, and may call in after a cancelled connect gave up.
struct SftpFileSystem::JumpContext {
    SshSettings settings;
    Prompter *prompter = nullptr;
    CancelToken token;
    std::atomic<bool> prompting{false};
    std::atomic<bool> succeeded{false};
    QMutex lock;
    FsError error;
    std::array<ssh_jump_callbacks_struct, 4> callbacks{};
};

namespace {

// Contexts of attempts that failed while a jump thread may still be at work.
// Kept, never freed: a few hundred bytes per failed connect through a jump.
QMutex retiredLock;
std::vector<std::unique_ptr<SftpFileSystem::JumpContext>> retired;

QString text(const char *value) {
    return value ? QString::fromUtf8(value) : QString();
}

// libssh hands back strings it allocated; this frees them as they go.
QString take(char *value) {
    QString result = text(value);
    ssh_string_free_char(value);
    return result;
}

QString expandHome(const QString &path) {
    return path.startsWith(QLatin1String("~/")) ? QDir::homePath() + path.mid(1) : path;
}

// How a person shows a path: ~ for the home folder.
QString shownPath(const QString &path) {
    const QString home = QDir::homePath();
    return path.startsWith(home + '/') ? QStringLiteral("~") + path.mid(home.size()) : path;
}

// "ssh-ed25519" to "ED25519", "ecdsa-sha2-nistp256" to "ECDSA".
QString keyTypeName(ssh_key key) {
    const QString type = text(ssh_key_type_to_char(ssh_key_type(key)));
    if (type.startsWith(QLatin1String("ecdsa")))
        return QStringLiteral("ECDSA");
    QString name = type;
    name.remove(QStringLiteral("ssh-"));
    return name.section('-', 0, 0).toUpper();
}

// Where to look for keys, known hosts and config, for a session or a jump.
void applySettings(ssh_session session, const SshSettings &settings) {
    const long timeout = settings.timeoutSeconds;
    ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout);
    // Without it, Nagle holds back libssh's small window adjustments and
    // downloads crawl at a tenth of OpenSSH's speed.
    const int noDelay = 1;
    ssh_options_set(session, SSH_OPTIONS_NODELAY, &noDelay);
    const char *ciphers = "aes128-gcm@openssh.com,aes256-gcm@openssh.com,chacha20-poly1305@openssh.com,aes256-ctr,aes192-ctr,aes128-ctr";
    ssh_options_set(session, SSH_OPTIONS_CIPHERS_C_S, ciphers);
    ssh_options_set(session, SSH_OPTIONS_CIPHERS_S_C, ciphers);
    if (!settings.sshDir.isEmpty()) {
        const QByteArray dir = QFile::encodeName(settings.sshDir);
        const bool processConfig = false;
        ssh_options_set(session, SSH_OPTIONS_SSH_DIR, dir.constData());
        ssh_options_set(session, SSH_OPTIONS_PROCESS_CONFIG, &processConfig);
        ssh_options_set(session, SSH_OPTIONS_KNOWNHOSTS, (dir + "/known_hosts").constData());
        ssh_options_set(session, SSH_OPTIONS_GLOBAL_KNOWNHOSTS, (dir + "/ssh_known_hosts").constData());
        // libssh 0.11 looked for the default keys in the SSH folder given;
        // 0.12 looks in the home folder's .ssh whatever it is told, so the
        // folder's own keys go first by name. Identities are format strings,
        // hence the doubled %.
        for (const char *name : {"id_rsa", "id_ecdsa", "id_ed25519"})
            ssh_options_set(session, SSH_OPTIONS_ADD_IDENTITY, (QByteArray(dir).replace("%", "%%") + "/" + name).constData());
        if (QFileInfo::exists(settings.sshDir + "/config"))
            ssh_options_parse_config(session, (dir + "/config").constData());
    } else {
        ssh_options_parse_config(session, nullptr);
    }
    if (!settings.identityAgent.isEmpty())
        ssh_options_set(session, SSH_OPTIONS_IDENTITY_AGENT, QFile::encodeName(settings.identityAgent).constData());
}

QString option(ssh_session session, ssh_options_e which) {
    char *value = nullptr;
    return ssh_options_get(session, which, &value) == SSH_OK ? take(value) : QString();
}

int passphraseCallback(const char *, char *buffer, size_t length, int, int, void *userdata) {
    return static_cast<SftpFileSystem *>(userdata)->askPassphrase(buffer, length);
}

} // namespace

SftpFileSystem::SftpFileSystem(Server server, SshSettings settings, Prompter *prompter, SecretStore *secrets)
    : m_server(std::move(server)), m_settings(std::move(settings)), m_prompter(prompter), m_secrets(secrets) {
    // What SFTP can do before it has connected; refined after.
    m_capabilities.flags = Capabilities::Permissions | Capabilities::Symlinks | Capabilities::SetModifiedTime
                         | Capabilities::RealFolders | Capabilities::CheapFolderRename
                         | Capabilities::SizeOnlyReads | Capabilities::SizeOnlyWrites;
}

SftpFileSystem::~SftpFileSystem() {
    close();
}

sftp_session SftpFileSystem::sideChannel() {
    if (!m_sideSftp && !m_sideRefused) {
        m_sideSftp = sftp_new(m_session);
        if (m_sideSftp && sftp_init(m_sideSftp) != SSH_OK) {
            sftp_free(m_sideSftp);
            m_sideSftp = nullptr;
        }
        m_sideRefused = !m_sideSftp;
    }
    return m_sideSftp;
}

bool SftpFileSystem::connected() const {
    return m_sftp && m_session && ssh_is_connected(m_session);
}

// From another thread. Never while close() frees the socket, whose number
// could by then belong to another; and never waiting for it either, since
// a socket being closed needs no interrupting.
void SftpFileSystem::interrupt() {
    if (!m_socketLock.tryLock())
        return;
    const int socket = m_socket.load();
    if (socket >= 0)
        ::shutdown(socket, SHUT_RDWR);
    m_socketLock.unlock();
}

void SftpFileSystem::close() {
    QMutexLocker locker(&m_socketLock);
    if (m_jump) {
        m_jump->token.cancel();
        if (m_jump->succeeded) {
            delete m_jump;
        } else {
            QMutexLocker retiring(&retiredLock);
            retired.emplace_back(m_jump);
        }
        m_jump = nullptr;
    }
    m_socket = -1;
    ++m_generation;
    if (m_sideSftp)
        sftp_free(m_sideSftp);
    m_sideSftp = nullptr;
    m_sideRefused = false;
    if (m_sftp)
        sftp_free(m_sftp);
    m_sftp = nullptr;
    if (m_session) {
        if (ssh_is_connected(m_session))
            ssh_disconnect(m_session);
        ssh_free(m_session);
    }
    m_session = nullptr;
}

QString SftpFileSystem::sessionUser() const {
    char *user = nullptr;
    if (m_session && ssh_options_get(m_session, SSH_OPTIONS_USER, &user) == SSH_OK)
        return take(user);
    return m_server.user;
}

QString SftpFileSystem::sessionHost() const {
    return m_server.host.trimmed();
}

// libssh gives a jump host the port and user its ProxyJump entry names, or
// 22 and this computer's user: never those in the config for that host, as
// ssh would. They are read here, with the same settings as the target.
int SftpFileSystem::jumpBeforeConnection(ssh_session jump, void *data) {
    const auto *context = static_cast<JumpContext *>(data);
    const QString alias = option(jump, SSH_OPTIONS_HOST);
    unsigned int named = 0;
    ssh_options_get_port(jump, &named);
    const QString namedUser = option(jump, SSH_OPTIONS_USER);

    ssh_session probe = ssh_new();
    ssh_options_set(probe, SSH_OPTIONS_HOST, alias.toUtf8().constData());
    const QString defaultUser = option(probe, SSH_OPTIONS_USER);
    applySettings(probe, context->settings);
    unsigned int configured = 0;
    ssh_options_get_port(probe, &configured);
    const QString configuredUser = option(probe, SSH_OPTIONS_USER);
    ssh_free(probe);

    applySettings(jump, context->settings);
    if (named == 22 && configured != 0 && configured != 22)
        ssh_options_set(jump, SSH_OPTIONS_PORT, &configured);
    if (namedUser == defaultUser && !configuredUser.isEmpty() && configuredUser != defaultUser)
        ssh_options_set(jump, SSH_OPTIONS_USER, configuredUser.toUtf8().constData());
    return SSH_OK;
}

// The jump host's key is checked as the target's is: asked about if new,
// refused if changed. The reason reaches connect() through the context.
int SftpFileSystem::jumpVerifyKnownHost(ssh_session jump, void *data) {
    auto *context = static_cast<JumpContext *>(data);
    const QString host = option(jump, SSH_OPTIONS_HOST);
    const FsError error = verifyHost(jump, host, host, context->prompter, context->token, context->prompting);
    if (!error.failed())
        return SSH_OK;
    QMutexLocker locker(&context->lock);
    context->error = error;
    return SSH_ERROR;
}

FsError SftpFileSystem::connect(const CancelToken &token) {
    if (connected())
        return {};
    FsError error = open(token);
    if (!error.failed())
        error = checkHostKey(token);
    if (!error.failed())
        error = signIn(token);
    if (!error.failed()) {
        m_sftp = sftp_new(m_session);
        if (!m_sftp || sftp_init(m_sftp) != SSH_OK)
            error = FsError(FsError::Protocol,
                            tr("%1 doesn't offer SFTP. Ask its administrator to turn it on.").arg(m_server.label()),
                            text(ssh_get_error(m_session)));
    }
    if (error.failed()) {
        close();
        return error;
    }
    m_home = sftp_extension_supported(m_sftp, "home-directory", "1") ? take(sftp_home_directory(m_sftp, nullptr))
                                                                     : QString();
    if (m_home.isEmpty())
        m_home = take(sftp_canonicalize_path(m_sftp, "."));
    if (m_home.isEmpty())
        m_home = QStringLiteral("/");
    if (sftp_extension_supported(m_sftp, "posix-rename@openssh.com", "1"))
        m_capabilities.flags |= Capabilities::AtomicRename;
    return {};
}

FsError SftpFileSystem::open(const CancelToken &token) {
    close();
    m_session = ssh_new();
    if (!m_session)
        return FsError(FsError::Other, tr("Airlift ran out of memory while connecting."));
    const QByteArray host = sessionHost().toUtf8();
    ssh_options_set(m_session, SSH_OPTIONS_HOST, host.constData());
    // Set before the config is read, so what the form says wins over it.
    if (!m_server.user.isEmpty())
        ssh_options_set(m_session, SSH_OPTIONS_USER, m_server.user.toUtf8().constData());
    if (m_server.port > 0) {
        const unsigned int port = unsigned(m_server.port);
        ssh_options_set(m_session, SSH_OPTIONS_PORT, &port);
    }
    applySettings(m_session, m_settings);

    // Jump hosts (ProxyJump) connect on a thread of libssh's own, each with
    // one of these; spares go unused. Freed in close() once no jump can
    // still call it.
    m_jump = new JumpContext;
    m_jump->settings = m_settings;
    m_jump->prompter = m_prompter;
    // Its own token: close() cancels it, never the request's.
    m_jump->token = token.child();
    for (ssh_jump_callbacks_struct &callbacks : m_jump->callbacks) {
        callbacks = {m_jump, jumpBeforeConnection, jumpVerifyKnownHost, nullptr};
        ssh_options_set(m_session, SSH_OPTIONS_PROXYJUMP_CB_LIST_APPEND, &callbacks);
    }

    static ssh_callbacks_struct callbacks = [] {
        ssh_callbacks_struct value{};
        value.auth_function = passphraseCallback;
        ssh_callbacks_init(&value);
        return value;
    }();
    // Each session gets its own copy, pointing at this file system.
    m_callbacks = std::make_unique<ssh_callbacks_struct>(callbacks);
    m_callbacks->userdata = this;
    ssh_set_callbacks(m_session, m_callbacks.get());

    // Without blocking, so leaving the folder stops a slow connect.
    ssh_set_blocking(m_session, 0);
    QElapsedTimer waited;
    waited.start();
    int rc;
    while ((rc = ssh_connect(m_session)) == SSH_AGAIN) {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        // Not while someone reads a jump host's fingerprint.
        if (m_jump->prompting)
            waited.restart();
        if (waited.elapsed() > m_settings.timeoutSeconds * 1000)
            return FsError(FsError::Timeout, tr("%1 didn't answer. Check the address and your connection.").arg(m_server.label()));
        // Waiting for the server's next words. The socket is writable all
        // along, so waiting for that would spin.
        const int socket = ssh_get_fd(m_session);
        if (socket >= 0) {
            pollfd watch{socket, POLLIN, 0};
            ::poll(&watch, 1, 50);
        } else {
            QThread::msleep(20);
        }
    }
    ssh_set_blocking(m_session, 1);
    if (rc != SSH_OK) {
        {
            QMutexLocker locker(&m_jump->lock);
            if (m_jump->error.failed())
                return m_jump->error;
        }
        const QString raw = text(ssh_get_error(m_session));
        const QString lower = raw.toLower();
        if (lower.contains(QLatin1String("refused")))
            return FsError(FsError::Network,
                           tr("%1 refused the connection. Check the port, and that its SSH server is running.").arg(sessionHost()), raw);
        if (lower.contains(QLatin1String("resolve")) || lower.contains(QLatin1String("not known")))
            return FsError(FsError::Network, tr("Airlift can't find %1. Check the address.").arg(sessionHost()), raw);
        if (lower.contains(QLatin1String("timeout")) || lower.contains(QLatin1String("timed out")))
            return FsError(FsError::Timeout, tr("%1 didn't answer. Check the address and your connection.").arg(m_server.label()), raw);
        return FsError(FsError::Network, tr("Can't reach %1. Check the address and your connection.").arg(m_server.label()), raw);
    }
    m_socket = ssh_get_fd(m_session);
    // Every jump has signed in by now, so nothing will call its context.
    m_jump->succeeded = true;
    return {};
}

FsError SftpFileSystem::verifyHost(ssh_session session, const QString &label, const QString &address, Prompter *prompter,
                                   const CancelToken &token, std::atomic<bool> &prompting) {
    ssh_key key = nullptr;
    if (ssh_get_server_publickey(session, &key) != SSH_OK)
        return FsError(FsError::Protocol, tr("%1 didn't send its host key.").arg(label), text(ssh_get_error(session)));
    unsigned char *hash = nullptr;
    size_t length = 0;
    QString fingerprint;
    if (ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &length) == SSH_OK) {
        fingerprint = take(ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, length));
        ssh_clean_pubkey_hash(&hash);
    }
    const QString type = keyTypeName(key);
    ssh_key_free(key);

    char *file = nullptr;
    ssh_options_get(session, SSH_OPTIONS_KNOWNHOSTS, &file);
    const QString knownHosts = shownPath(take(file));
    const QString detail = tr("The server sent the %1 key %2. Known hosts: %3.").arg(type, fingerprint, knownHosts);

    switch (ssh_session_is_known_server(session)) {
    case SSH_KNOWN_HOSTS_OK:
        return {};
    // A changed key, or a key of another type than the one known, may be
    // someone in the middle. There is no way past this but the file itself.
    case SSH_KNOWN_HOSTS_CHANGED:
    case SSH_KNOWN_HOSTS_OTHER:
        return FsError(FsError::HostKeyChanged,
                       tr("%1's host key has changed since you last connected. Someone may be intercepting the connection, "
                          "or the server was set up again. Ask its administrator; if it was set up again, remove its old "
                          "key from %2.")
                           .arg(label, knownHosts),
                       detail);
    case SSH_KNOWN_HOSTS_NOT_FOUND:
    case SSH_KNOWN_HOSTS_UNKNOWN: {
        Prompter::Question question;
        question.kind = Prompter::Question::HostKey;
        question.title = tr("Trust %1?").arg(label);
        question.message = tr("Airlift hasn't connected to %1 before. If its fingerprint matches the one its administrator "
                              "gave you, trust it.")
                               .arg(address);
        question.fingerprint = type + QLatin1Char(' ') + fingerprint;
        prompting = true;
        const Prompter::Answer answer = prompter ? prompter->ask(question, token) : Prompter::Answer();
        prompting = false;
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        if (!answer.accepted)
            return FsError(FsError::HostKeyUnknown,
                           tr("You didn't trust %1, so Airlift didn't connect. Press R to see its fingerprint again.")
                               .arg(label),
                           detail);
        ssh_session_update_known_hosts(session);
        return {};
    }
    case SSH_KNOWN_HOSTS_ERROR:
        break;
    }
    return FsError(FsError::Protocol, tr("Airlift couldn't check %1's host key.").arg(label),
                   text(ssh_get_error(session)));
}

FsError SftpFileSystem::checkHostKey(const CancelToken &token) {
    std::atomic<bool> prompting{false};
    return verifyHost(m_session, m_server.label(), sessionHost(), m_prompter, token, prompting);
}

FsError SftpFileSystem::signIn(const CancelToken &token) {
    m_signingIn = &token;
    m_newSecrets.clear();
    m_triedPassphrases.clear();
    struct Done {
        SftpFileSystem *self;
        ~Done() { self->m_signingIn = nullptr; }
    } done{this};

    const auto failed = [this](int rc) {
        return rc == SSH_AUTH_ERROR
                 ? FsError(FsError::Network, tr("The connection to %1 dropped while signing in. Try again.").arg(m_server.label()),
                           text(ssh_get_error(m_session)))
                 : FsError();
    };
    int rc = ssh_userauth_none(m_session, nullptr);
    FsError refusal;
    bool triedKeys = false, triedPassword = false, triedCodes = false, partial = false;
    for (int round = 0; rc != SSH_AUTH_SUCCESS && round < 8; ++round) {
        if (rc == SSH_AUTH_ERROR)
            return failed(rc);
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        const int methods = ssh_userauth_list(m_session, nullptr);
        FsError error;
        if ((methods & SSH_AUTH_METHOD_PUBLICKEY) && !triedKeys && m_server.signIn != Server::Password) {
            triedKeys = true;
            rc = m_server.signIn == Server::KeyFile ? signInWithKeyFile(token, error)
                                                    : ssh_userauth_publickey_auto(m_session, nullptr, nullptr);
            if (rc == SSH_AUTH_DENIED && !error.failed())
                error = FsError(FsError::AuthFailed,
                                m_server.signIn == Server::KeyFile
                                    ? tr("%1 refused the key %2. Check the user name, or choose another key.")
                                          .arg(m_server.label(), shownPath(expandHome(m_server.keyFile)))
                                    : tr("%1 refused your keys. Check the user name, or choose a key file.").arg(m_server.label()));
        } else if ((methods & SSH_AUTH_METHOD_PASSWORD) && !triedPassword
                   && (m_server.signIn != Server::KeyFile || partial)) {
            triedPassword = true;
            rc = signInWithPassword(token, error);
        } else if ((methods & SSH_AUTH_METHOD_INTERACTIVE) && !triedCodes) {
            triedCodes = true;
            rc = signInInteractively(token, error);
        } else {
            break;
        }
        if (rc == SSH_AUTH_PARTIAL)
            partial = true;
        if (error.kind == FsError::Cancelled || error.kind == FsError::NotFound)
            return error;
        if (error.failed())
            refusal = error;
    }
    if (rc != SSH_AUTH_SUCCESS) {
        if (rc == SSH_AUTH_ERROR)
            return failed(rc);
        return refusal.failed() ? refusal
                                : FsError(FsError::AuthFailed,
                                          tr("%1 didn't let %2 sign in. Check the user name and the way to sign in.")
                                              .arg(m_server.label(), sessionUser()),
                                          text(ssh_get_error(m_session)));
    }
    // Kept only once they have worked.
    if (m_secrets)
        for (const auto &secret : std::as_const(m_newSecrets))
            m_secrets->store(secret.account, secret.label, secret.value);
    m_newSecrets.clear();
    return {};
}

int SftpFileSystem::askPassphrase(char *buffer, size_t length) {
    if (!m_signingIn || !m_session)
        return -1;
    char *identity = nullptr;
    ssh_userauth_publickey_auto_get_current_identity(m_session, &identity);
    const QString file = take(identity);
    const QString account = passphraseAccount(file);
    QString passphrase;
    // The keyring's first; if that one fails, libssh moves on to the next key.
    if (!m_triedPassphrases.contains(account)) {
        m_triedPassphrases << account;
        if (const auto saved = m_secrets ? m_secrets->lookup(account) : std::nullopt)
            passphrase = *saved;
    }
    if (passphrase.isEmpty()) {
        Prompter::Question question;
        question.title = tr("Passphrase for %1").arg(shownPath(file));
        question.message = tr("%1 accepts this key. Type its passphrase to unlock it.").arg(m_server.label());
        question.fields = {{tr("Passphrase"), true}};
        question.offerRemember = true;
        const Prompter::Answer answer = m_prompter ? m_prompter->ask(question, *m_signingIn) : Prompter::Answer();
        if (!answer.accepted)
            return -1;
        passphrase = answer.values.value(0);
        if (answer.remember)
            m_newSecrets << NewSecret{account, tr("Airlift: %1").arg(shownPath(file)), passphrase};
    }
    const QByteArray bytes = passphrase.toUtf8();
    if (size_t(bytes.size()) >= length)
        return -1;
    std::memcpy(buffer, bytes.constData(), size_t(bytes.size()) + 1);
    return 0;
}

int SftpFileSystem::signInWithKeyFile(const CancelToken &token, FsError &error) {
    const QString path = expandHome(m_server.keyFile.trimmed());
    const QByteArray file = QFile::encodeName(path);
    ssh_key key = nullptr;
    int rc = ssh_pki_import_privkey_file(file.constData(), nullptr, nullptr, nullptr, &key);
    if (rc == SSH_EOF) {
        error = FsError(FsError::NotFound,
                        tr("Airlift can't read the key file %1. Check that it's there, or choose another.").arg(shownPath(path)));
        return SSH_AUTH_DENIED;
    }
    if (rc != SSH_OK) {
        // Locked with a passphrase: the keyring's, then the person's.
        const QString account = passphraseAccount(path);
        std::optional<QString> saved = m_secrets ? m_secrets->lookup(account) : std::nullopt;
        QString message;
        for (int attempt = 0; rc != SSH_OK && attempt < 4; ++attempt) {
            QString passphrase;
            bool remember = false;
            const bool fromKeyring = saved && attempt == 0;
            if (fromKeyring) {
                passphrase = *saved;
            } else {
                Prompter::Question question;
                question.title = tr("Passphrase for %1").arg(shownPath(path));
                question.message = message;
                question.fields = {{tr("Passphrase"), true}};
                question.offerRemember = true;
                const Prompter::Answer answer = m_prompter ? m_prompter->ask(question, token) : Prompter::Answer();
                if (!answer.accepted) {
                    error = FsError(FsError::Cancelled, {});
                    return SSH_AUTH_DENIED;
                }
                passphrase = answer.values.value(0);
                remember = answer.remember;
            }
            rc = ssh_pki_import_privkey_file(file.constData(), passphrase.toUtf8().constData(), nullptr, nullptr, &key);
            if (rc == SSH_OK) {
                if (remember)
                    m_newSecrets << NewSecret{account, tr("Airlift: %1").arg(shownPath(path)), passphrase};
            } else if (fromKeyring) {
                m_secrets->remove(account);
                message = tr("The saved passphrase didn't unlock the key. Type it again.");
            } else {
                message = tr("That passphrase didn't unlock the key. Try again.");
            }
        }
        if (rc != SSH_OK) {
            error = FsError(FsError::AuthFailed, tr("The passphrase didn't unlock %1.").arg(shownPath(path)));
            return SSH_AUTH_DENIED;
        }
    }
    rc = ssh_userauth_publickey(m_session, nullptr, key);
    ssh_key_free(key);
    return rc;
}

Prompter::Answer SftpFileSystem::askPassword(const QString &message, const CancelToken &token) {
    Prompter::Question question;
    question.title = tr("Sign in to %1").arg(m_server.label());
    question.message = message;
    question.fields = {{tr("Password for %1").arg(sessionUser()), true}};
    question.offerRemember = true;
    return m_prompter ? m_prompter->ask(question, token) : Prompter::Answer();
}

QString SftpFileSystem::passwordLabel() const {
    return tr("Airlift: %1").arg(sessionUser() + QLatin1Char('@') + m_server.label());
}

int SftpFileSystem::signInWithPassword(const CancelToken &token, FsError &error) {
    const QString account = m_server.passwordAccount();
    std::optional<QString> saved = m_secrets ? m_secrets->lookup(account) : std::nullopt;
    QString message;
    for (int attempt = 0; attempt < 3; ++attempt) {
        QString password;
        bool remember = false;
        const bool fromKeyring = saved && attempt == 0;
        if (fromKeyring) {
            password = *saved;
        } else {
            const Prompter::Answer answer = askPassword(message, token);
            if (!answer.accepted) {
                error = FsError(FsError::Cancelled, {});
                return SSH_AUTH_DENIED;
            }
            password = answer.values.value(0);
            remember = answer.remember;
        }
        const int rc = ssh_userauth_password(m_session, nullptr, password.toUtf8().constData());
        if (rc == SSH_AUTH_SUCCESS || rc == SSH_AUTH_PARTIAL) {
            if (remember)
                m_newSecrets << NewSecret{account, passwordLabel(), password};
            else if (fromKeyring && m_secrets)
                m_secrets->accepted(account);
            return rc;
        }
        if (rc != SSH_AUTH_DENIED)
            return rc;
        if (fromKeyring) {
            m_secrets->remove(account);
            message = tr("%1 didn't accept the saved password. Type it again.").arg(m_server.label());
        } else {
            message = tr("%1 didn't accept that password. Try again.").arg(m_server.label());
        }
    }
    error = FsError(FsError::AuthFailed,
                    tr("%1 didn't accept the password for %2. Check the user name and password.").arg(m_server.label(), sessionUser()));
    return SSH_AUTH_DENIED;
}

// Keyboard-interactive: the server's own questions, often a code from an
// authenticator after a key or password. One hidden "Password:" is the
// password, and is answered as one.
int SftpFileSystem::signInInteractively(const CancelToken &token, FsError &error) {
    const QString account = m_server.passwordAccount();
    bool usedPassword = false;
    // The last answer was the saved password: what comes next says whether
    // the server took it.
    bool savedAnswered = false;
    const auto settleSaved = [&](bool taken) {
        if (savedAnswered && m_secrets)
            taken ? m_secrets->accepted(account) : m_secrets->remove(account);
        savedAnswered = false;
    };
    int rc = ssh_userauth_kbdint(m_session, nullptr, nullptr);
    while (rc == SSH_AUTH_INFO) {
        const int count = ssh_userauth_kbdint_getnprompts(m_session);
        QList<Prompter::Field> fields;
        for (int i = 0; i < count; ++i) {
            char echo = 0;
            const QString prompt = text(ssh_userauth_kbdint_getprompt(m_session, unsigned(i), &echo)).trimmed();
            fields << Prompter::Field{prompt.endsWith(':') ? prompt.chopped(1).trimmed() : prompt, !echo};
        }
        const bool asksPassword = count == 1 && fields[0].hidden
                               && fields[0].label.contains(QLatin1String("password"), Qt::CaseInsensitive)
                               && m_server.signIn != Server::KeyFile;
        // Asked for the password again, it was refused; asked anything
        // else (a code), it was taken.
        settleSaved(!asksPassword);
        if (asksPassword && !usedPassword) {
            usedPassword = true;
            std::optional<QString> password = m_secrets ? m_secrets->lookup(account) : std::nullopt;
            savedAnswered = password.has_value();
            if (!password) {
                const Prompter::Answer answer = askPassword({}, token);
                if (!answer.accepted) {
                    error = FsError(FsError::Cancelled, {});
                    return SSH_AUTH_DENIED;
                }
                password = answer.values.value(0);
                if (answer.remember)
                    m_newSecrets << NewSecret{account, passwordLabel(), *password};
            }
            ssh_userauth_kbdint_setanswer(m_session, 0, password->toUtf8().constData());
            rc = ssh_userauth_kbdint(m_session, nullptr, nullptr);
            continue;
        }
        if (count > 0) {
            Prompter::Question question;
            const QString name = text(ssh_userauth_kbdint_getname(m_session)).trimmed();
            question.title = name.isEmpty() ? tr("Sign in to %1").arg(m_server.label()) : name;
            question.message = text(ssh_userauth_kbdint_getinstruction(m_session)).trimmed();
            question.fields = fields;
            const Prompter::Answer answer = m_prompter ? m_prompter->ask(question, token) : Prompter::Answer();
            if (!answer.accepted) {
                error = FsError(FsError::Cancelled, {});
                return SSH_AUTH_DENIED;
            }
            for (int i = 0; i < count; ++i)
                ssh_userauth_kbdint_setanswer(m_session, unsigned(i), answer.values.value(i).toUtf8().constData());
        }
        rc = ssh_userauth_kbdint(m_session, nullptr, nullptr);
    }
    if (rc == SSH_AUTH_SUCCESS || rc == SSH_AUTH_PARTIAL || rc == SSH_AUTH_DENIED)
        settleSaved(rc != SSH_AUTH_DENIED);
    if (rc == SSH_AUTH_DENIED)
        error = FsError(FsError::AuthFailed, tr("%1 didn't accept what you typed. Try again.").arg(m_server.label()));
    return rc;
}

FsError SftpFileSystem::lost() const {
    return FsError(FsError::Network, tr("The connection to %1 dropped. Check your connection, then try again.").arg(m_server.label()),
                   m_session ? text(ssh_get_error(m_session)) : QString());
}

template <typename Step>
FsError SftpFileSystem::withConnection(const CancelToken &token, bool retry, Step step) {
    FsError error = connect(token);
    if (error.failed())
        return error;
    error = step();
    if (!error.failed() || error.kind == FsError::Cancelled || connected())
        return error;
    if (retry && !token.stopped()) {
        close();
        if (const FsError again = connect(token); again.failed())
            return again;
        error = step();
        if (!error.failed() || connected())
            return error;
    }
    return lost();
}

FsError SftpFileSystem::sftpError(Op op, const QString &path) const {
    if (!connected())
        return lost();
    const int code = sftp_get_error(m_sftp);
    const QString name = FileEntry::visibleName(Paths::name(path));
    const QString detail = QStringLiteral("%1 (SFTP status %2, %3)").arg(text(ssh_get_error(m_session))).arg(code).arg(path);
    switch (code) {
    case SSH_FX_NO_SUCH_FILE:
    case SSH_FX_NO_SUCH_PATH:
        if (op == Op::List)
            return FsError(FsError::NotFound, tr("There's nothing at %1 on %2. Check the path.").arg(path, m_server.label()), detail);
        return FsError(FsError::NotFound, tr("%1 isn't there any more.").arg(name), detail);
    case SSH_FX_FILE_ALREADY_EXISTS:
        return FsError(FsError::Exists, tr("There's already an item named %1 here. Choose another name.").arg(name), detail);
    case SSH_FX_OP_UNSUPPORTED:
        return FsError(FsError::NotSupported, tr("%1 can't do that.").arg(m_server.label()), detail);
    case SSH_FX_PERMISSION_DENIED:
    case SSH_FX_WRITE_PROTECT: {
        QString message;
        switch (op) {
        case Op::List: message = tr("You can't open %1. Check its permissions, or choose another folder.").arg(name); break;
        case Op::Stat: message = tr("You can't see the details of %1. Check its permissions.").arg(name); break;
        case Op::MakeFolder: message = tr("You can't make a folder here. Check this folder's permissions."); break;
        case Op::Rename: message = tr("You can't rename %1. Check this folder's permissions.").arg(name); break;
        case Op::Remove: message = tr("You can't delete %1. Check its folder's permissions.").arg(name); break;
        case Op::Permissions: message = tr("You can't change the permissions of %1, because it isn't yours.").arg(name); break;
        case Op::Read: message = tr("You can't read %1. Check its permissions.").arg(name); break;
        case Op::Write: message = tr("You can't put files in this folder. Check its permissions."); break;
        }
        return FsError(FsError::PermissionDenied, message, detail);
    }
    default: {
        QString message;
        switch (op) {
        case Op::List: message = tr("%1 couldn't be read. Try again, or choose another folder.").arg(name); break;
        case Op::Stat: message = tr("The details of %1 couldn't be read.").arg(name); break;
        case Op::MakeFolder: message = tr("The folder couldn't be made. Try again."); break;
        case Op::Rename: message = tr("%1 couldn't be renamed. Try again.").arg(name); break;
        case Op::Remove: message = tr("%1 couldn't be deleted. Try again.").arg(name); break;
        case Op::Permissions: message = tr("The permissions of %1 couldn't be changed.").arg(name); break;
        case Op::Read: message = tr("%1 couldn't be read. Try again.").arg(name); break;
        case Op::Write: message = tr("%1 couldn't be written. Try again.").arg(name); break;
        }
        return FsError(FsError::Other, message, detail);
    }
    }
}

void SftpFileSystem::fill(FileEntry &entry, const sftp_attributes_struct *attributes) const {
    if (attributes->flags & SSH_FILEXFER_ATTR_SIZE)
        entry.size = qint64(attributes->size);
    if (attributes->flags & SSH_FILEXFER_ATTR_ACMODTIME)
        entry.modified = qint64(attributes->mtime64 ? attributes->mtime64 : attributes->mtime) * 1000;
    if (attributes->flags & SSH_FILEXFER_ATTR_PERMISSIONS)
        entry.mode = attributes->permissions & 07777;
    switch (attributes->type) {
    case SSH_FILEXFER_TYPE_DIRECTORY: entry.type = FileEntry::Folder; break;
    case SSH_FILEXFER_TYPE_SYMLINK: entry.type = FileEntry::Link; break;
    case SSH_FILEXFER_TYPE_REGULAR: entry.type = FileEntry::File; break;
    default: entry.type = FileEntry::Special; break;
    }
}

FsError SftpFileSystem::list(const QString &path, ListSink &sink, const CancelToken &token) {
    bool delivered = false;
    const auto step = [&]() -> FsError {
        const QByteArray folder = path.toUtf8();
        sftp_dir dir = sftp_opendir(m_sftp, folder.constData());
        if (!dir)
            return sftpError(Op::List, path);
        FileEntries chunk;
        QElapsedTimer timer;
        timer.start();
        while (sftp_attributes attributes = sftp_readdir(m_sftp, dir)) {
            const QString name = text(attributes->name);
            if (name == QLatin1String(".") || name == QLatin1String("..") || name.isEmpty()) {
                sftp_attributes_free(attributes);
                continue;
            }
            FileEntry entry;
            entry.name = name;
            fill(entry, attributes);
            sftp_attributes_free(attributes);
            if (entry.type == FileEntry::Link) {
                const QByteArray full = Paths::join(path, name).toUtf8();
                entry.linkTarget = take(sftp_readlink(m_sftp, full.constData()));
                entry.size = 0;
                if (sftp_attributes target = sftp_stat(m_sftp, full.constData())) {
                    entry.linkToFolder = target->type == SSH_FILEXFER_TYPE_DIRECTORY;
                    if (!entry.linkToFolder)
                        entry.size = qint64(target->size);
                    sftp_attributes_free(target);
                }
            }
            chunk << entry;
            if (chunk.size() >= 1000 || timer.elapsed() >= 50) {
                sink.add(chunk);
                delivered = true;
                chunk.clear();
                timer.restart();
            }
            if (token.stopped()) {
                sftp_closedir(dir);
                return FsError(FsError::Cancelled, {});
            }
        }
        const FsError error = sftp_dir_eof(dir) ? FsError() : sftpError(Op::List, path);
        sftp_closedir(dir);
        if (!error.failed() && !chunk.isEmpty())
            sink.add(chunk);
        return error;
    };
    FsError error = connect(token);
    if (error.failed())
        return error;
    error = step();
    if (!error.failed() || error.kind == FsError::Cancelled || connected())
        return error;
    // Dropped: listed again on a new connection, unless half of it already
    // showed, which a second listing would add to.
    if (delivered || token.stopped())
        return lost();
    return withConnection(token, false, step);
}

FsError SftpFileSystem::stat(const QString &path, FileEntry &entry, const CancelToken &token) {
    return withConnection(token, true, [&]() -> FsError {
        const QByteArray file = path.toUtf8();
        sftp_attributes attributes = sftp_lstat(m_sftp, file.constData());
        if (!attributes)
            return sftpError(Op::Stat, path);
        entry = FileEntry();
        entry.name = Paths::name(path);
        fill(entry, attributes);
        // SFTP v3 sends numbers, not names, so say which number is which.
        entry.owner = tr("User %1").arg(attributes->uid);
        entry.group = tr("group %1").arg(attributes->gid);
        sftp_attributes_free(attributes);
        if (entry.type == FileEntry::Link) {
            entry.linkTarget = take(sftp_readlink(m_sftp, file.constData()));
            if (sftp_attributes target = sftp_stat(m_sftp, file.constData())) {
                entry.linkToFolder = target->type == SSH_FILEXFER_TYPE_DIRECTORY;
                sftp_attributes_free(target);
            }
        }
        entry.kind = entry.isFolder() ? tr("Folder") : QMimeDatabase().mimeTypeForFile(entry.name, QMimeDatabase::MatchExtension).comment();
        return {};
    });
}

FsError SftpFileSystem::makeFolder(const QString &path, const CancelToken &token) {
    return withConnection(token, false, [&]() -> FsError {
        const QByteArray folder = path.toUtf8();
        if (sftp_attributes existing = sftp_lstat(m_sftp, folder.constData())) {
            sftp_attributes_free(existing);
            return FsError(FsError::Exists,
                           tr("There's already an item named %1 here. Choose another name.").arg(FileEntry::visibleName(Paths::name(path))));
        }
        // 0777 less the server's umask, as mkdir makes them.
        if (sftp_mkdir(m_sftp, folder.constData(), 0777) != SSH_OK)
            return sftpError(Op::MakeFolder, path);
        return {};
    });
}

FsError SftpFileSystem::rename(const QString &from, const QString &to, const CancelToken &token) {
    return withConnection(token, false, [&]() -> FsError {
        // libssh renames with posix-rename where the server has it, which
        // replaces what is there; looked for first, so nothing is.
        const QByteArray target = to.toUtf8();
        if (sftp_attributes existing = sftp_lstat(m_sftp, target.constData())) {
            sftp_attributes_free(existing);
            return FsError(FsError::Exists,
                           tr("There's already an item named %1 here. Choose another name.").arg(FileEntry::visibleName(Paths::name(to))));
        }
        if (sftp_rename(m_sftp, from.toUtf8().constData(), target.constData()) != SSH_OK)
            return sftpError(Op::Rename, from);
        return {};
    });
}

FsError SftpFileSystem::trash(const QStringList &, QStringList &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("Servers have no trash. Items deleted there are gone for good."));
}

FsError SftpFileSystem::restore(const QString &, const QString &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("Servers have no trash. Items deleted there are gone for good."));
}

FsError SftpFileSystem::removeOne(const QString &path, const CancelToken &token, int depth) {
    if (token.stopped())
        return FsError(FsError::Cancelled, {});
    const QByteArray file = path.toUtf8();
    sftp_attributes attributes = sftp_lstat(m_sftp, file.constData());
    if (!attributes) {
        // Gone already is what was wanted.
        return connected() && sftp_get_error(m_sftp) == SSH_FX_NO_SUCH_FILE ? FsError() : sftpError(Op::Remove, path);
    }
    // lstat, so a link is deleted, never what it leads to.
    const bool folder = attributes->type == SSH_FILEXFER_TYPE_DIRECTORY;
    sftp_attributes_free(attributes);
    if (!folder)
        return sftp_unlink(m_sftp, file.constData()) == SSH_OK ? FsError() : sftpError(Op::Remove, path);
    if (depth > 256)
        return sftpError(Op::Remove, path);
    QStringList names;
    sftp_dir dir = sftp_opendir(m_sftp, file.constData());
    if (!dir)
        return sftpError(Op::Remove, path);
    while (sftp_attributes child = sftp_readdir(m_sftp, dir)) {
        const QString name = text(child->name);
        if (name != QLatin1String(".") && name != QLatin1String("..") && !name.isEmpty())
            names << name;
        sftp_attributes_free(child);
    }
    const bool complete = sftp_dir_eof(dir);
    sftp_closedir(dir);
    if (!complete)
        return sftpError(Op::Remove, path);
    for (const QString &name : std::as_const(names))
        if (const FsError error = removeOne(Paths::join(path, name), token, depth + 1); error.failed())
            return error;
    return sftp_rmdir(m_sftp, file.constData()) == SSH_OK ? FsError() : sftpError(Op::Remove, path);
}

FsError SftpFileSystem::remove(const QStringList &paths, const CancelToken &token) {
    return withConnection(token, false, [&]() -> FsError {
        for (const QString &path : paths)
            if (const FsError error = removeOne(path, token, 0); error.failed())
                return error;
        return {};
    });
}

FsError SftpFileSystem::setPermissions(const QString &path, quint32 mode, const CancelToken &token) {
    return withConnection(token, false, [&]() -> FsError {
        if (sftp_chmod(m_sftp, path.toUtf8().constData(), mode_t(mode & 07777)) != SSH_OK)
            return sftpError(Op::Permissions, path);
        return {};
    });
}

// Reads keep several requests in flight, as OpenSSH's sftp does, so a link
// with any latency stays full. Each is waited on before the file closes.
class SftpReadStream : public ReadStream {
public:
    // `side`, when there is one, is the same file on the other channel:
    // requests alternate between them, and answers are taken in order.
    SftpReadStream(SftpFileSystem *fs, sftp_file file, sftp_file side, QString path, qint64 offset)
        : m_fs(fs), m_files{file, side}, m_count(side ? 2 : 1), m_path(std::move(path)), m_generation(fs->m_generation),
          m_offset(offset), m_requested(offset) {
        sftp_limits_t limits = sftp_limits(fs->m_sftp);
        m_chunk = limits ? std::clamp<qint64>(qint64(limits->max_read_length), 16384, 64 * 1024) : 32768;
        sftp_limits_free(limits);
        m_buffer.resize(m_chunk);
    }
    ~SftpReadStream() override {
        // Freed even when the connection is gone; only waited for when not.
        drain();
        // Closing on a dropped session fails at once but frees the handle;
        // after a reconnect the session it belonged to is gone.
        if (m_generation != m_fs->m_generation)
            return;
        for (int i = 0; i < m_count; ++i)
            sftp_close(m_files[i]);
    }

    qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
        if (token.stopped()) {
            error = FsError(FsError::Cancelled, {});
            return -1;
        }
        if (m_readyAt < m_ready) {
            const qint64 n = std::min(size, m_ready - m_readyAt);
            std::memcpy(buffer, m_buffer.constData() + m_readyAt, size_t(n));
            m_readyAt += n;
            return n;
        }
        if (m_end)
            return 0;
        if (!alive()) {
            error = m_fs->lost();
            return -1;
        }
        while (!m_end && int(m_inflight.size()) < Window * m_count) {
            sftp_aio aio = nullptr;
            sftp_file file = m_files[(m_requested / m_chunk) % m_count];
            sftp_seek64(file, quint64(m_requested));
            if (sftp_aio_begin_read(file, size_t(m_chunk), &aio) == SSH_ERROR) {
                error = m_fs->sftpError(SftpFileSystem::Op::Read, m_path);
                return -1;
            }
            m_inflight.push_back(aio);
            m_requested += m_chunk;
        }
        sftp_aio aio = m_inflight.front();
        m_inflight.pop_front();
        // Straight into the caller's buffer when it has room for a whole
        // answer, saving a copy of every byte.
        const bool direct = size >= m_chunk;
        const ssize_t got = sftp_aio_wait_read(&aio, direct ? buffer : m_buffer.data(), size_t(m_chunk));
        if (got < 0) {
            error = m_fs->sftpError(SftpFileSystem::Op::Read, m_path);
            return -1;
        }
        if (got == 0) {
            m_end = true;
            drain();
            return 0;
        }
        m_offset += got;
        if (got < m_chunk) {
            // A short read: the requests behind it are for later bytes, so
            // they are thrown away and asked for again from here.
            drain();
            m_requested = m_offset;
        }
        if (direct)
            return got;
        m_ready = got;
        m_readyAt = 0;
        return read(buffer, size, error, token);
    }

private:
    // 32 × 64 KiB fills a channel's 2 MiB window.
    static constexpr int Window = 32;
    bool alive() const { return m_generation == m_fs->m_generation && m_fs->connected(); }
    void drain() {
        std::vector<char> scratch(static_cast<size_t>(m_chunk));
        while (!m_inflight.empty()) {
            sftp_aio aio = m_inflight.front();
            m_inflight.pop_front();
            if (alive())
                sftp_aio_wait_read(&aio, scratch.data(), scratch.size());
            else
                sftp_aio_free(aio);
        }
    }

    SftpFileSystem *m_fs;
    sftp_file m_files[2];
    int m_count;
    QString m_path;
    int m_generation;
    qint64 m_offset, m_requested;
    qint64 m_chunk = 32768;
    QByteArray m_buffer;
    qint64 m_ready = 0, m_readyAt = 0;
    bool m_end = false;
    std::deque<sftp_aio> m_inflight;
};

class SftpWriteStream : public WriteStream {
    Q_DECLARE_TR_FUNCTIONS(SftpFileSystem)

public:
    SftpWriteStream(SftpFileSystem *fs, sftp_file file, QString folder, QString written, bool direct, qint64 modified,
                    qint64 offset, QString note)
        : m_fs(fs), m_file(file), m_folder(std::move(folder)), m_written(std::move(written)), m_direct(direct),
          m_modified(modified), m_generation(fs->m_generation), m_sent(offset), m_landed(offset), m_note(std::move(note)) {
        sftp_limits_t limits = sftp_limits(fs->m_sftp);
        // Never more than the server takes: libssh would cut each request
        // short to its limit.
        m_chunk = limits && limits->max_write_length > 0 ? std::min<qint64>(qint64(limits->max_write_length), 256 * 1024) : 32768;
        sftp_limits_free(limits);
    }
    ~SftpWriteStream() override { abort(false); }

    FsError write(const char *data, qint64 size, const CancelToken &token) override {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        // Whole requests go straight from the caller's bytes; only a tail
        // shorter than one waits for more.
        if (!m_pending.isEmpty()) {
            const qint64 topUp = std::min(size, m_chunk - qint64(m_pending.size()));
            m_pending.append(data, topUp);
            data += topUp;
            size -= topUp;
            if (m_pending.size() < m_chunk)
                return {};
            if (const FsError error = send(m_pending.constData(), m_chunk); error.failed())
                return error;
            m_pending.clear();
        }
        while (size >= m_chunk) {
            if (const FsError error = send(data, m_chunk); error.failed())
                return error;
            data += m_chunk;
            size -= m_chunk;
        }
        m_pending.append(data, size);
        return {};
    }

    FsError flush(qint64 &landed, const CancelToken &) override {
        if (!m_pending.isEmpty()) {
            if (const FsError error = send(m_pending.constData(), m_pending.size()); error.failed())
                return error;
            m_pending.clear();
        }
        while (!m_inflight.empty())
            if (const FsError error = waitOne(); error.failed())
                return error;
        landed = m_landed;
        return {};
    }

    FsError commit(const QString &path, bool replace, quint32 mode, const CancelToken &token) override {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        if (m_file) {
            qint64 landed = 0;
            if (const FsError error = flush(landed, token); error.failed())
                return error;
            if (!alive())
                return m_fs->lost();
            const int closed = sftp_close(m_file);
            m_file = nullptr;
            if (closed != SSH_NO_ERROR)
                return m_fs->sftpError(SftpFileSystem::Op::Write, writtenPath());
            const QByteArray written = writtenPath().toUtf8();
            // What the server holds, checked before it replaces anything.
            if (!m_direct) {
                if (sftp_attributes held = sftp_stat(m_fs->m_sftp, written.constData())) {
                    const qint64 size = qint64(held->size);
                    sftp_attributes_free(held);
                    if (size != m_sent)
                        return arrivedShort(path, size, m_sent);
                }
            }
            sftp_attributes_struct attributes{};
            attributes.flags = SSH_FILEXFER_ATTR_PERMISSIONS;
            attributes.permissions = mode ? mode & 07777 : 0644;
            if (m_modified > 0) {
                attributes.flags |= SSH_FILEXFER_ATTR_ACMODTIME;
                attributes.atime = attributes.mtime = uint32_t(m_modified / 1000);
            }
            // Not every server lets the time or mode be set; the file is
            // still whole without them.
            sftp_setstat(m_fs->m_sftp, written.constData(), &attributes);
        }
        if (m_direct) {
            m_committed = true;
            return {};
        }
        if (!alive())
            return m_fs->lost();
        sftp_session sftp = m_fs->m_sftp;
        const QByteArray from = writtenPath().toUtf8(), to = path.toUtf8();
        const QString name = FileEntry::visibleName(Paths::name(path));
        const auto taken = [&] {
            sftp_attributes existing = sftp_lstat(sftp, to.constData());
            sftp_attributes_free(existing);
            return existing != nullptr;
        };
        const FsError exists(FsError::Exists, tr("There's already an item named %1 here. Choose another name.").arg(name));
        if (replace) {
            // posix-rename swaps the file in at once; plain SFTP rename
            // won't replace, so the old file goes first.
            if (!sftp_extension_supported(sftp, "posix-rename@openssh.com", "1") && taken()) {
                if (sftp_unlink(sftp, to.constData()) != SSH_OK)
                    return m_fs->sftpError(SftpFileSystem::Op::Write, path);
                addNote(tr("Replaced in two steps: %1 can't swap a file in at once.").arg(m_fs->m_server.label()));
            }
            if (sftp_rename(sftp, from.constData(), to.constData()) != SSH_OK)
                return m_fs->sftpError(SftpFileSystem::Op::Write, path);
        } else if (sftp_extension_supported(sftp, "hardlink@openssh.com", "1")) {
            // A link fails if the name is taken, with nothing in between.
            if (sftp_hardlink(sftp, from.constData(), to.constData()) != SSH_OK)
                return taken() ? exists : m_fs->sftpError(SftpFileSystem::Op::Write, path);
            sftp_unlink(sftp, from.constData());
        } else {
            if (taken())
                return exists;
            if (sftp_rename(sftp, from.constData(), to.constData()) != SSH_OK)
                return taken() ? exists : m_fs->sftpError(SftpFileSystem::Op::Write, path);
        }
        m_committed = true;
        return {};
    }

    void abort(bool keep) override {
        if (m_committed || m_aborted)
            return;
        m_aborted = true;
        drain();
        if (m_file && m_generation == m_fs->m_generation)
            sftp_close(m_file);
        m_file = nullptr;
        if (!alive())
            return;
        if (!keep && !m_direct)
            sftp_unlink(m_fs->m_sftp, writtenPath().toUtf8().constData());
    }

    QString partial() const override { return m_direct ? QString() : m_written; }
    QString note() const override { return m_note; }

private:
    static constexpr int Window = 16;
    bool alive() const { return m_generation == m_fs->m_generation && m_fs->connected(); }
    QString writtenPath() const { return Paths::join(m_folder, m_written); }
    void addNote(const QString &note) { m_note = m_note.isEmpty() ? note : m_note + QLatin1Char(' ') + note; }

    // libssh has copied `data` into its packet by the time this returns. It
    // may take less than asked (its cap is the server's limit): what it
    // took is what counts, and the rest goes in the next request.
    FsError send(const char *data, qint64 size) {
        while (size > 0) {
            if (!alive())
                return m_fs->lost();
            if (int(m_inflight.size()) >= Window)
                if (const FsError error = waitOne(); error.failed())
                    return error;
            sftp_aio aio = nullptr;
            const ssize_t took = sftp_aio_begin_write(m_file, data, size_t(size), &aio);
            if (took == SSH_ERROR || took <= 0)
                return m_fs->sftpError(SftpFileSystem::Op::Write, writtenPath());
            m_sent += took;
            m_inflight.push_back({aio, m_sent});
            data += took;
            size -= took;
        }
        return {};
    }
    // Requests are answered in order, so what has landed is everything up
    // to the end of the last one answered.
    FsError waitOne() {
        auto [aio, end] = m_inflight.front();
        m_inflight.pop_front();
        if (sftp_aio_wait_write(&aio) == SSH_ERROR) {
            drain();
            return m_fs->sftpError(SftpFileSystem::Op::Write, writtenPath());
        }
        m_landed = end;
        return {};
    }
    void drain() {
        while (!m_inflight.empty()) {
            sftp_aio aio = m_inflight.front().first;
            m_inflight.pop_front();
            if (alive())
                sftp_aio_wait_write(&aio);
            else
                sftp_aio_free(aio);
        }
    }

    SftpFileSystem *m_fs;
    sftp_file m_file;
    QString m_folder, m_written;
    bool m_direct;
    qint64 m_modified;
    int m_generation;
    qint64 m_sent, m_landed;
    QString m_note;
    qint64 m_chunk = 32768;
    QByteArray m_pending;
    std::deque<std::pair<sftp_aio, qint64>> m_inflight;
    bool m_committed = false, m_aborted = false;
};

FsError SftpFileSystem::openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                                 const CancelToken &token) {
    return withConnection(token, true, [&]() -> FsError {
        const QByteArray file = path.toUtf8();
        sftp_attributes attributes = sftp_stat(m_sftp, file.constData());
        if (!attributes)
            return sftpError(Op::Read, path);
        const bool regular = attributes->type == SSH_FILEXFER_TYPE_REGULAR;
        const quint64 size = attributes->size;
        sftp_attributes_free(attributes);
        if (!regular)
            return FsError(FsError::NotSupported, tr("%1 isn't a file, so it can't be sent.").arg(FileEntry::visibleName(Paths::name(path))));
        sftp_file handle = sftp_open(m_sftp, file.constData(), O_RDONLY, 0);
        if (!handle)
            return sftpError(Op::Read, path);
        // Past a few windows' worth, the file is read over both channels.
        sftp_file side = nullptr;
        if (size > quint64(offset) + (16 << 20))
            if (sftp_session channel = sideChannel())
                side = sftp_open(channel, file.constData(), O_RDONLY, 0);
        stream = std::make_unique<SftpReadStream>(this, handle, side, path, offset);
        return {};
    });
}

FsError SftpFileSystem::openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) {
    // Not sent again after a drop: the server may have made the file
    // before the answer was lost. The queue tries again instead.
    return withConnection(token, false, [&]() -> FsError {
        const QString folder = Paths::parent(options.path);
        const bool resuming = !options.direct && !options.partial.isEmpty();
        QString written = options.direct ? Paths::name(options.path)
                        : resuming      ? options.partial
                                        : partialName(Paths::name(options.path), options.id);
        QString note;
        sftp_file handle = nullptr;
        if (resuming) {
            // Only into a file of its own, cut back to the point known to
            // have landed; anything after it may have holes.
            const QByteArray path = Paths::join(folder, written).toUtf8();
            sftp_attributes existing = sftp_lstat(m_sftp, path.constData());
            const bool usable = existing && existing->type == SSH_FILEXFER_TYPE_REGULAR && qint64(existing->size) >= options.offset;
            sftp_attributes_free(existing);
            if (!usable)
                return FsError(FsError::SourceChanged, tr("The partial file is gone, so this starts again."));
            sftp_attributes_struct size{};
            size.flags = SSH_FILEXFER_ATTR_SIZE;
            size.size = quint64(options.offset);
            if (sftp_setstat(m_sftp, path.constData(), &size) != SSH_OK
                || !(handle = sftp_open(m_sftp, path.constData(), O_WRONLY, 0))
                || sftp_seek64(handle, quint64(options.offset)) != 0) {
                if (handle)
                    sftp_close(handle);
                return FsError(FsError::SourceChanged, tr("The partial file couldn't be carried on, so this starts again."));
            }
        } else {
            // A partial's name holds the job's own ID, so a file there is
            // what an earlier try of this job left: it is started over.
            const int flags = O_WRONLY | O_CREAT | (!options.direct || options.replace ? O_TRUNC : O_EXCL);
            handle = sftp_open(m_sftp, Paths::join(folder, written).toUtf8().constData(), flags, 0600);
            // Upload-only folders take a file but no temporary one beside it.
            if (!handle && !options.direct && sftp_get_error(m_sftp) == SSH_FX_PERMISSION_DENIED) {
                written = Paths::name(options.path);
                handle = sftp_open(m_sftp, options.path.toUtf8().constData(),
                                   O_WRONLY | O_CREAT | (options.replace ? O_TRUNC : O_EXCL), 0644);
                note = tr("Written directly: %1 doesn't allow a temporary file in this folder.").arg(m_server.label());
                if (handle) {
                    stream = std::make_unique<SftpWriteStream>(this, handle, folder, written, true, options.modified, 0, note);
                    return {};
                }
            }
            if (!handle)
                return sftpError(Op::Write, Paths::join(folder, written));
            if (options.direct)
                note = tr("Written directly: %1 doesn't allow a temporary file in this folder.").arg(m_server.label());
        }
        stream = std::make_unique<SftpWriteStream>(this, handle, folder, written, options.direct, options.modified,
                                                   resuming ? options.offset : 0, note);
        return {};
    });
}
