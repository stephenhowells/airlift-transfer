#include "ftpfilesystem.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QLocale>
#include <QTimeZone>
#include <QUrl>
#include <curl/curl.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include "ftplisting.h"

namespace {

// A pin no key can match: the probe that reads a certificate ends right
// after the handshake, before curl sends a single command over it.
constexpr char NoKey[] = "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
// A download holds at most this much that hasn't been read yet.
constexpr qsizetype ReadAhead = qsizetype(4) << 20;
// An upload hands curl this much before write() returns.
constexpr qsizetype WriteBehind = qsizetype(256) << 10;
// Links whose kind (file or folder) a listing looks up; more open as files.
constexpr int LinksLookedUp = 200;
// Commands sent in one go when deleting a folder's files.
constexpr int DeletesAtOnce = 100;


bool finalLine(const QByteArray &line) {
    return line.size() >= 4 && line.at(3) == ' ' && std::isdigit(uchar(line.at(0))) && std::isdigit(uchar(line.at(1)))
        && std::isdigit(uchar(line.at(2)));
}

QString shown(const QString &path) {
    return FileEntry::visibleName(Paths::name(path));
}

// "20261225201500" for MFMT, in UTC.
QString stampOf(qint64 msecs) {
    return QDateTime::fromMSecsSinceEpoch(msecs, QTimeZone::UTC).toString(QStringLiteral("yyyyMMddHHmmss"));
}

QByteArray command(const QString &verb, const QString &path) {
    return verb.toUtf8() + ' ' + path.toUtf8();
}

} // namespace

// One curl easy handle: a command or a transfer. The server's replies come
// through curl's debug callback, which shows each command sent and each
// line answered, so a reply is matched to the command it answers.
struct FtpFileSystem::Request {
    struct Exchange {
        QByteArray command;
        QList<QByteArray> reply;
    };

    explicit Request(CURLM *multi) : multi(multi) {}
    ~Request() {
        if (added)
            curl_multi_remove_handle(multi, easy);
        if (easy)
            curl_easy_cleanup(easy);
        curl_slist_free_all(quote);
        curl_slist_free_all(prequote);
    }

    // The last final reply ("550 No such file"), or empty.
    QByteArray lastReply() const {
        for (auto e = exchanges.crbegin(); e != exchanges.crend(); ++e)
            for (auto line = e->reply.crbegin(); line != e->reply.crend(); ++line)
                if (finalLine(*line))
                    return *line;
        return {};
    }
    int status() const { return lastReply().left(3).toInt(); }

    static int onDebug(CURL *, curl_infotype type, char *data, size_t size, void *self) {
        auto *r = static_cast<Request *>(self);
        if (type == CURLINFO_HEADER_OUT) {
            QByteArray sent = QByteArray(data, qsizetype(size)).trimmed();
            // Nothing here is logged, but a password isn't kept either.
            if (sent.startsWith("PASS "))
                sent = "PASS";
            r->exchanges.append({sent, {}});
        } else if (type == CURLINFO_HEADER_IN) {
            r->incoming.append(data, qsizetype(size));
            for (qsizetype end; (end = r->incoming.indexOf('\n')) >= 0;) {
                QByteArray line = r->incoming.left(end);
                r->incoming.remove(0, end + 1);
                if (line.endsWith('\r'))
                    line.chop(1);
                if (r->exchanges.isEmpty())
                    r->exchanges.append(Exchange());
                r->exchanges.last().reply.append(line);
            }
        }
        return 0;
    }
    static size_t onWrite(char *data, size_t size, size_t count, void *self) {
        auto *r = static_cast<Request *>(self);
        return r->onData ? r->onData(data, size * count) : size * count;
    }
    static size_t onRead(char *buffer, size_t size, size_t count, void *self) {
        auto *r = static_cast<Request *>(self);
        return r->onSend ? r->onSend(buffer, size * count) : 0;
    }

    CURLM *multi;
    CURL *easy = nullptr;
    curl_slist *quote = nullptr, *prequote = nullptr;
    char error[CURL_ERROR_SIZE] = {};
    QList<Exchange> exchanges;
    QByteArray incoming;
    std::function<size_t(char *, size_t)> onData, onSend;
    bool added = false, done = false;
    // Stopped by its token, or broken off by interrupt().
    bool cancelled = false, interrupted = false;
    CURLcode result = CURLE_OK;
};

FtpFileSystem::FtpFileSystem(Server server, Prompter *prompter, SecretStore *secrets, Hooks hooks)
    : m_server(std::move(server)), m_prompter(prompter), m_secrets(secrets), m_hooks(std::move(hooks)) {
    m_multi = curl_multi_init();
    // Keep signed-in connections between requests: by default the cache
    // holds four per handle added, and between requests none is.
    curl_multi_setopt(m_multi, CURLMOPT_MAXCONNECTS, 4L);
    m_capabilities.flags = Capabilities::RealFolders | Capabilities::CheapFolderRename | Capabilities::Permissions
                         | Capabilities::SizeOnlyReads | Capabilities::SizeOnlyWrites;
}

FtpFileSystem::~FtpFileSystem() {
    curl_multi_cleanup(m_multi);
}

bool FtpFileSystem::sendable(const QString &path) {
    return !path.contains(QLatin1Char('\r')) && !path.contains(QLatin1Char('\n')) && !path.contains(QChar(0));
}

QString FtpFileSystem::who() const {
    return m_server.user.isEmpty() ? QStringLiteral("anonymous") : m_server.user;
}

void FtpFileSystem::interrupt() {
    ++m_interrupts;
    curl_multi_wakeup(m_multi);
}

std::unique_ptr<FtpFileSystem::Request> FtpFileSystem::request(const QString &path, bool folder, bool signIn) const {
    auto r = std::make_unique<Request>(m_multi);
    CURL *e = r->easy = curl_easy_init();
    QUrl base;
    base.setScheme(m_server.tls == Server::ImplicitTls ? QStringLiteral("ftps") : QStringLiteral("ftp"));
    base.setHost(m_server.host);
    base.setPort(m_server.port > 0 ? m_server.port : m_server.defaultPort());
    // The path from the root, not the login folder: "/%2F" then each name.
    QByteArray url = base.toEncoded() + "/%2F";
    const QStringList names = path.mid(1).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (qsizetype i = 0; i < names.size(); ++i)
        url += (i ? "/" : "") + QUrl::toPercentEncoding(names[i]);
    if (folder && !names.isEmpty())
        url += '/';
    else if (folder)
        url = base.toEncoded() + "/%2F/";
    curl_easy_setopt(e, CURLOPT_URL, url.constData());
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "ftp,ftps");
    curl_easy_setopt(e, CURLOPT_FTP_FILEMETHOD, long(CURLFTPMETHOD_NOCWD));
    // PASV, not EPSV then PASV: when a command fails while the EPSV data
    // connection is still opening, curl tries PASV after the request has
    // ended, and its 227 is read as the next request's reply. curl uses
    // EPSV for IPv6 regardless, and takes the address from the control
    // connection, not the 227, so NAT doesn't matter.
    curl_easy_setopt(e, CURLOPT_FTP_USE_EPSV, 0L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(e, CURLOPT_SERVER_RESPONSE_TIMEOUT, 30L);
    curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 512L * 1024);
    curl_easy_setopt(e, CURLOPT_UPLOAD_BUFFERSIZE, 512L * 1024);
    curl_easy_setopt(e, CURLOPT_PRIVATE, r.get());
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, r->error);
    curl_easy_setopt(e, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(e, CURLOPT_DEBUGFUNCTION, &Request::onDebug);
    curl_easy_setopt(e, CURLOPT_DEBUGDATA, r.get());
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, &Request::onWrite);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, r.get());
    curl_easy_setopt(e, CURLOPT_READFUNCTION, &Request::onRead);
    curl_easy_setopt(e, CURLOPT_READDATA, r.get());
    if (m_server.tls != Server::NoTls) {
        // Required: a server that won't encrypt gets no USER, no PASS.
        curl_easy_setopt(e, CURLOPT_USE_SSL, long(CURLUSESSL_ALL));
        curl_easy_setopt(e, CURLOPT_FTPSSLAUTH, long(CURLFTPAUTH_TLS));
        if (!m_server.pin.isEmpty()) {
            // A trusted self-signed certificate: its key, and nothing else, is
            // checked, right after the handshake.
            curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 0L);
            curl_easy_setopt(e, CURLOPT_PINNEDPUBLICKEY, m_server.pin.toUtf8().constData());
        }
    }
    const bool anonymous = m_server.user.isEmpty() || m_server.user.compare(QLatin1String("anonymous"), Qt::CaseInsensitive) == 0;
    if (signIn && !anonymous) {
        curl_easy_setopt(e, CURLOPT_USERNAME, m_server.user.toUtf8().constData());
        curl_easy_setopt(e, CURLOPT_PASSWORD, m_password.toUtf8().constData());
    }
    return r;
}

CURLcode FtpFileSystem::drive(Request &r, const CancelToken &token, const std::function<bool()> &until) {
    if (r.done)
        return r.result;
    if (!r.added) {
        curl_multi_add_handle(m_multi, r.easy);
        r.added = true;
    }
    const int interrupts = m_interrupts;
    for (;;) {
        int running = 0;
        curl_multi_perform(m_multi, &running);
        int queued = 0;
        while (CURLMsg *message = curl_multi_info_read(m_multi, &queued)) {
            if (message->msg != CURLMSG_DONE)
                continue;
            Request *finished = nullptr;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &finished);
            const CURLcode result = message->data.result;
            curl_multi_remove_handle(m_multi, message->easy_handle);
            if (finished) {
                finished->added = false;
                finished->done = true;
                finished->result = result;
            }
        }
        if (r.done)
            return r.result;
        if (until && until())
            return CURLE_OK;
        if (token.stopped() || m_interrupts != interrupts) {
            // Removing a busy handle closes its connection.
            r.cancelled = token.stopped();
            r.interrupted = !r.cancelled;
            curl_multi_remove_handle(m_multi, r.easy);
            r.added = false;
            r.done = true;
            r.result = CURLE_ABORTED_BY_CALLBACK;
            return r.result;
        }
        curl_multi_poll(m_multi, nullptr, 0, 200, nullptr);
    }
}

FsError FtpFileSystem::quote(const QStringList &commands, Op op, const QString &path, const CancelToken &token,
                             QList<QByteArray> *replies, QList<QByteArray> *lines) {
    // Each goes with curl's '*', which lets it fail: curl closes a
    // connection after a command fails, and a refusal (MLST of a name not
    // yet there) is often the expected answer. The replies are read here.
    auto r = request(QStringLiteral("/"), true);
    for (const QString &line : commands)
        r->quote = curl_slist_append(r->quote, (QLatin1Char('*') + (line.startsWith(QLatin1Char('*')) ? line.mid(1) : line)).toUtf8().constData());
    curl_easy_setopt(r->easy, CURLOPT_QUOTE, r->quote);
    curl_easy_setopt(r->easy, CURLOPT_NOBODY, 1L);
    const CURLcode code = drive(*r, token);
    if (code != CURLE_OK)
        return failure(*r, code, op, path);
    // Each command's exchange, matched in order after the sign-in's.
    FsError error;
    qsizetype at = 0;
    for (const QString &line : commands) {
        const bool optional = line.startsWith(QLatin1Char('*'));
        const QByteArray sent = (optional ? line.mid(1) : line).toUtf8();
        while (at < r->exchanges.size() && r->exchanges[at].command != sent)
            ++at;
        if (at == r->exchanges.size()) {
            if (!optional && !error.failed())
                error = FsError(FsError::Protocol, tr("%1 answered in a way Airlift didn't expect.").arg(m_server.label()));
            break;
        }
        const QList<QByteArray> &reply = r->exchanges[at].reply;
        const QByteArray last = reply.isEmpty() ? QByteArray() : reply.last();
        if (replies)
            replies->append(last);
        if (lines)
            *lines = reply;
        if (!optional && !error.failed() && (last.isEmpty() || last.at(0) == '4' || last.at(0) == '5')) {
            // Named by what the command was about.
            static const QStringList aboutAPath{"DELE", "RMD", "MKD", "RNFR", "RNTO", "MLST", "SIZE", "CWD"};
            const QString verb = QString::fromUtf8(sent).section(QLatin1Char(' '), 0, 0).toUpper();
            const QString about = aboutAPath.contains(verb) ? QString::fromUtf8(sent).section(QLatin1Char(' '), 1) : path;
            error = failure(*r, CURLE_QUOTE_ERROR, op, about, last);
        }
        ++at;
    }
    return error;
}

FsError FtpFileSystem::failure(const Request &r, CURLcode code, Op op, const QString &path, QByteArray reply) const {
    const QString host = m_server.label();
    const QString name = shown(path);
    if (reply.isEmpty())
        reply = r.lastReply();
    const int status = reply.left(3).toInt();
    const QString text = QString::fromUtf8(reply.mid(4)).toLower();
    const QString raw = QString::fromUtf8(reply) + (reply.isEmpty() || !*r.error ? QString() : QStringLiteral(" · "))
                      + QString::fromUtf8(*r.error ? r.error : curl_easy_strerror(code));
    // curl ends a 421 greeting as a timeout; it is a server that is full.
    if (status == 421 && (op == Op::SignIn || code == CURLE_OPERATION_TIMEDOUT))
        return FsError(FsError::TooManyConnections, tr("%1 won't take another connection now.").arg(host), raw);
    switch (code) {
    case CURLE_ABORTED_BY_CALLBACK:
        if (r.cancelled)
            return FsError(FsError::Cancelled, {});
        return FsError(FsError::Network, tr("The connection to %1 stopped answering.").arg(host), raw);
    case CURLE_COULDNT_RESOLVE_HOST:
        return FsError(FsError::Network, tr("Airlift couldn't find %1. Check the address and your connection.").arg(host), raw);
    case CURLE_COULDNT_CONNECT:
        return FsError(FsError::Network, tr("Airlift couldn't reach %1. Check your connection, or try again later.").arg(host), raw);
    case CURLE_OPERATION_TIMEDOUT:
        return FsError(FsError::Timeout, tr("%1 stopped answering. Airlift will try again.").arg(host), raw);
    case CURLE_LOGIN_DENIED:
        return FsError(FsError::AuthFailed, tr("%1 didn't accept the password for %2. Check the user name and password.").arg(host, who()),
                       raw);
    case CURLE_USE_SSL_FAILED:
        return FsError(FsError::Protocol,
                       tr("%1 won't encrypt the connection, so Airlift didn't send your password. Ask its administrator to "
                          "turn on FTPS. If you accept that anyone on the way can read it, set this server's encryption "
                          "to None.")
                           .arg(host),
                       raw);
    case CURLE_PEER_FAILED_VERIFICATION:
        return FsError(FsError::CertificateUntrusted,
                       tr("%1's certificate isn't trusted, so Airlift didn't connect. Check the address.").arg(host), raw);
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
        return FsError(FsError::HostKeyChanged,
                       tr("%1's certificate has changed since you trusted it. Someone may be intercepting the connection, "
                          "or the server has a new certificate. Ask its administrator; if it is new, forget the old one "
                          "in the server's settings.")
                           .arg(host),
                       raw);
    case CURLE_SSL_CONNECT_ERROR:
        return FsError(FsError::Network, tr("A secure connection to %1 couldn't be made.").arg(host), raw);
    case CURLE_REMOTE_FILE_NOT_FOUND:
        return FsError(FsError::NotFound, tr("%1 isn't on %2 any more.").arg(name, host), raw);
    case CURLE_PARTIAL_FILE:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_GOT_NOTHING:
        return FsError(FsError::Network, tr("The connection to %1 dropped.").arg(host), raw);
    default:
        break;
    }
    const auto says = [&text](std::initializer_list<const char *> words) {
        return std::any_of(words.begin(), words.end(), [&text](const char *word) { return text.contains(QLatin1String(word)); });
    };
    const bool writing = op == Op::Write || op == Op::MakeFolder || op == Op::Rename || op == Op::Delete || op == Op::Permissions;
    switch (status) {
    case 421:
        if (op == Op::SignIn || says({"connection", "many", "limit", "users"}))
            return FsError(FsError::TooManyConnections, tr("%1 won't take another connection now.").arg(host), raw);
        return FsError(FsError::ServerError, tr("%1 closed the connection. Airlift will try again.").arg(host), raw);
    case 425:
    case 426:
        return FsError(FsError::Network, tr("The connection to %1 dropped partway through %2.").arg(host, name), raw);
    case 450:
    case 451:
        return FsError(FsError::ServerError, tr("%1 couldn't do that just now. Airlift will try again.").arg(host), raw);
    case 452:
        return FsError(FsError::DiskFull, tr("%1 is out of space.").arg(host), raw);
    case 552:
        return FsError(FsError::Quota, tr("You've used all the space %1 gives you.").arg(host), raw);
    case 530:
        if (op == Op::SignIn)
            return FsError(FsError::AuthFailed, tr("%1 didn't let %2 sign in.").arg(host, who()), raw);
        return FsError(FsError::PermissionDenied, tr("%1 doesn't let %2 do that with %3.").arg(host, who(), name), raw);
    case 500:
    case 501:
    case 502:
    case 504:
        if (op == Op::Permissions)
            return FsError(FsError::NotSupported, tr("%1 doesn't let Airlift change permissions.").arg(host), raw);
        return FsError(FsError::NotSupported, tr("%1 doesn't understand that request.").arg(host), raw);
    case 553:
        if (says({"name"}))
            return FsError(FsError::NameRejected, tr("%1 won't take the name %2.").arg(host, name), raw);
        return FsError(FsError::PermissionDenied, tr("%1 doesn't let %2 write %3.").arg(host, who(), name), raw);
    case 550:
        if (says({"not a directory", "not a folder"}))
            return FsError(FsError::NotAFolder, tr("%1 isn't a folder.").arg(name), raw);
        if (says({"no such", "not found", "not exist", "doesn't exist", "cannot find", "can't find", "can't check"}))
            return FsError(FsError::NotFound, tr("%1 isn't on %2 any more.").arg(name, host), raw);
        if (says({"exist"}))
            return FsError(FsError::Exists, tr("An item named %1 is already there.").arg(name), raw);
        if (says({"not empty"}))
            return FsError(FsError::Other, tr("%1 still has items in it.").arg(name), raw);
        if (writing || says({"denied", "permission", "not allowed", "forbidden", "refused"}))
            return FsError(FsError::PermissionDenied, tr("%1 doesn't let %2 do that with %3.").arg(host, who(), name), raw);
        return FsError(FsError::NotFound, tr("%1 isn't on %2 any more.").arg(name, host), raw);
    default:
        break;
    }
    if (status >= 400 && status < 500)
        return FsError(FsError::ServerError, tr("%1 couldn't do that just now. Airlift will try again.").arg(host), raw);
    return FsError(FsError::Protocol, tr("%1 answered in a way Airlift didn't expect.").arg(host), raw);
}

FsError FtpFileSystem::ensureConnected(const CancelToken &token) {
    return m_connected ? FsError() : connect(token);
}

FsError FtpFileSystem::probe(bool &trusted, const CancelToken &token) {
    auto r = request(QStringLiteral("/"), true, false);
    curl_easy_setopt(r->easy, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(r->easy, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(r->easy, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(r->easy, CURLOPT_PINNEDPUBLICKEY, NoKey);
    const CURLcode code = drive(*r, token);
    // Verified by an authority, then stopped by the pin; or not verified.
    trusted = code == CURLE_SSL_PINNEDPUBKEYNOTMATCH;
    if (trusted || code == CURLE_PEER_FAILED_VERIFICATION)
        return {};
    return failure(*r, code, Op::SignIn, QStringLiteral("/"));
}

FsError FtpFileSystem::trustCertificate(const CancelToken &token) {
    auto r = request(QStringLiteral("/"), true, false);
    curl_easy_setopt(r->easy, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(r->easy, CURLOPT_FRESH_CONNECT, 1L);
    curl_easy_setopt(r->easy, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(r->easy, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(r->easy, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(r->easy, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(r->easy, CURLOPT_PINNEDPUBLICKEY, NoKey);
    const CURLcode code = drive(*r, token);
    if (code != CURLE_SSL_PINNEDPUBKEYNOTMATCH)
        return failure(*r, code, Op::SignIn, QStringLiteral("/"));
    QByteArray pem;
    curl_certinfo *info = nullptr;
    curl_easy_getinfo(r->easy, CURLINFO_CERTINFO, &info);
    if (info && info->num_of_certs > 0)
        for (curl_slist *field = info->certinfo[0]; field; field = field->next)
            if (qstrncmp(field->data, "Cert:", 5) == 0)
                pem = QByteArray(field->data + 5);
    BIO *bio = BIO_new_mem_buf(pem.constData(), int(pem.size()));
    X509 *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(bio);
    if (!cert)
        return FsError(FsError::Protocol, tr("Airlift couldn't read %1's certificate.").arg(m_server.label()));
    // The public key, as curl pins it, and the whole certificate's
    // fingerprint, as `openssl x509 -fingerprint -sha256` shows it.
    QByteArray key(i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), nullptr), Qt::Uninitialized);
    auto *out = reinterpret_cast<unsigned char *>(key.data());
    i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &out);
    QByteArray der(i2d_X509(cert, nullptr), Qt::Uninitialized);
    out = reinterpret_cast<unsigned char *>(der.data());
    i2d_X509(cert, &out);
    // The common name, or the organisation's. Read entry by entry: OpenSSL 4
    // deprecates X509_NAME_get_text_by_NID, and hands out the names const.
    const auto nameOf = [](const X509_NAME *name) {
        for (const int nid : {NID_commonName, NID_organizationName}) {
            const int at = X509_NAME_get_index_by_NID(name, nid, -1);
            if (at < 0)
                continue;
            unsigned char *utf8 = nullptr;
            const int length = ASN1_STRING_to_UTF8(&utf8, X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, at)));
            if (length < 0)
                continue;
            const QString text = QString::fromUtf8(reinterpret_cast<const char *>(utf8), length);
            OPENSSL_free(utf8);
            return text;
        }
        return QString();
    };
    const QString subject = nameOf(X509_get_subject_name(cert));
    const bool selfSigned = X509_NAME_cmp(X509_get_subject_name(cert), X509_get_issuer_name(cert)) == 0;
    const QString issuer = nameOf(X509_get_issuer_name(cert));
    tm until = {};
    ASN1_TIME_to_tm(X509_get0_notAfter(cert), &until);
    X509_free(cert);
    const QDateTime expires(QDate(until.tm_year + 1900, until.tm_mon + 1, until.tm_mday), QTime(until.tm_hour, until.tm_min),
                            QTimeZone::UTC);
    const QString pin = QStringLiteral("sha256//") + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha256).toBase64());
    const QString fingerprint = QString::fromLatin1(QCryptographicHash::hash(der, QCryptographicHash::Sha256).toHex(':').toUpper());

    Prompter::Question question;
    question.kind = Prompter::Question::HostKey;
    question.title = tr("Trust %1's certificate?").arg(m_server.label());
    const QString vouched = selfSigned ? tr("It signed its own certificate, so no authority vouches for it.")
                                       : tr("No authority you trust vouches for its certificate, issued by %1.").arg(issuer);
    question.message = tr("%1 %2 If the fingerprint matches the one its administrator gave you, trust it.").arg(vouched, QString())
                           .simplified()
                     + QLatin1Char('\n') + tr("Issued to %1, valid until %2.").arg(subject, QLocale().toString(expires.date(), QLocale::LongFormat));
    // 32 bytes in two rows of 16, so the dialog never breaks one apart.
    question.fingerprint = QStringLiteral("SHA-256 ") + fingerprint.left(48) + QLatin1Char('\n') + fingerprint.mid(48);
    const Prompter::Answer answer = m_prompter ? m_prompter->ask(question, token) : Prompter::Answer();
    if (token.stopped())
        return FsError(FsError::Cancelled, {});
    if (!answer.accepted)
        return FsError(FsError::CertificateUntrusted,
                       tr("You didn't trust %1's certificate, so Airlift didn't connect. Press R to see it again.").arg(m_server.label()),
                       QStringLiteral("SHA-256 ") + fingerprint);
    m_server.pin = pin;
    m_server.pinFingerprint = fingerprint;
    if (m_hooks.certificateTrusted)
        m_hooks.certificateTrusted(pin, fingerprint);
    return {};
}

FsError FtpFileSystem::connect(const CancelToken &token) {
    if (m_connected)
        return {};
    const bool anonymous = m_server.user.isEmpty() || m_server.user.compare(QLatin1String("anonymous"), Qt::CaseInsensitive) == 0;
    const QString account = m_server.passwordAccount();
    std::optional<QString> saved = anonymous || !m_secrets ? std::nullopt : m_secrets->lookup(account);
    const bool tls = m_server.tls != Server::NoTls;
    // Before asking for a password: whether the server encrypts at all, and
    // whether its certificate is trusted, so one is typed only once it can
    // go privately.
    bool askedCertificate = false;
    if (!anonymous && !saved && tls && m_server.pin.isEmpty()) {
        bool trusted = false;
        if (const FsError error = probe(trusted, token); error.failed())
            return error;
        if (!trusted) {
            askedCertificate = true;
            if (const FsError error = trustCertificate(token); error.failed())
                return error;
        }
    }
    bool fromKeyring = false, remember = false;
    QString message;
    const auto ask = [&]() {
        Prompter::Question question;
        question.title = tr("Sign in to %1").arg(m_server.label());
        question.message = message.isEmpty() && !tls
                             ? tr("The connection isn't encrypted: anyone on the way can read this password.")
                             : message;
        question.fields = {{tr("Password for %1").arg(who()), true}};
        question.offerRemember = true;
        const Prompter::Answer answer = m_prompter ? m_prompter->ask(question, token) : Prompter::Answer();
        m_password = answer.values.value(0);
        remember = answer.remember;
        fromKeyring = false;
        return answer.accepted && !token.stopped();
    };
    if (!anonymous) {
        if (saved) {
            m_password = *saved;
            fromKeyring = true;
        } else if (!ask()) {
            return FsError(FsError::Cancelled, {});
        }
    }
    for (int refused = 0;;) {
        auto r = request(QStringLiteral("/"), true);
        curl_easy_setopt(r->easy, CURLOPT_NOBODY, 1L);
        r->quote = curl_slist_append(r->quote, "*FEAT");
        r->quote = curl_slist_append(r->quote, "*OPTS UTF8 ON");
        r->quote = curl_slist_append(r->quote, "*SYST");
        curl_easy_setopt(r->easy, CURLOPT_QUOTE, r->quote);
        const CURLcode code = drive(*r, token);
        if (code == CURLE_PEER_FAILED_VERIFICATION && m_server.pin.isEmpty() && !askedCertificate) {
            askedCertificate = true;
            if (const FsError error = trustCertificate(token); error.failed())
                return error;
            continue;
        }
        if (code == CURLE_LOGIN_DENIED && !anonymous && ++refused < 3) {
            if (fromKeyring) {
                m_secrets->remove(account);
                message = tr("%1 didn't accept the saved password. Type it again.").arg(m_server.label());
            } else {
                message = tr("%1 didn't accept that password. Try again.").arg(m_server.label());
            }
            if (!ask())
                return FsError(FsError::Cancelled, {});
            continue;
        }
        if (code == CURLE_LOGIN_DENIED && anonymous)
            return FsError(FsError::AuthFailed, tr("%1 doesn't let anyone sign in without a user name. Add yours to the server.")
                                                    .arg(m_server.label()),
                           QString::fromUtf8(r->lastReply()));
        if (code != CURLE_OK)
            return failure(*r, code, Op::SignIn, QStringLiteral("/"));

        QStringList features;
        bool windows = false;
        for (const Request::Exchange &exchange : std::as_const(r->exchanges)) {
            if (exchange.command == "FEAT") {
                for (const QByteArray &line : exchange.reply)
                    if (line.startsWith(' '))
                        features << QString::fromUtf8(line).trimmed().section(QLatin1Char(' '), 0, 0).toUpper();
            } else if (exchange.command == "SYST" && !exchange.reply.isEmpty()) {
                windows = exchange.reply.last().contains("Windows");
            }
        }
        m_mlst = features.contains(QLatin1String("MLST"));
        m_mfmt = features.contains(QLatin1String("MFMT"));
        m_rest = features.contains(QLatin1String("REST"));
        m_windows = windows;
        m_capabilities.flags = Capabilities::RealFolders | Capabilities::CheapFolderRename | Capabilities::SizeOnlyReads
                             | Capabilities::SizeOnlyWrites;
        if (!windows)
            m_capabilities.flags |= Capabilities::Permissions;
        if (m_mfmt)
            m_capabilities.flags |= Capabilities::SetModifiedTime;
        if (m_rest)
            m_capabilities.flags |= Capabilities::ResumeDownload | Capabilities::ResumeUpload;
        char *entry = nullptr;
        curl_easy_getinfo(r->easy, CURLINFO_FTP_ENTRY_PATH, &entry);
        m_home = entry && *entry == '/' ? QString::fromUtf8(entry) : QStringLiteral("/");
        if (m_home.size() > 1 && m_home.endsWith(QLatin1Char('/')))
            m_home.chop(1);
        if (remember && m_secrets)
            m_secrets->store(account, tr("Airlift: %1").arg(who() + QLatin1Char('@') + m_server.label()), m_password);
        else if (fromKeyring && m_secrets)
            m_secrets->accepted(account);
        m_connected = true;
        return {};
    }
}

FsError FtpFileSystem::listEntries(const QString &path, FileEntries &entries, ListSink *sink, const CancelToken &token) {
    if (!sendable(path))
        return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    FileEntries links;
    for (;;) {
        auto r = request(path, true);
        // vsftpd and others leave out dotfiles unless asked; IIS would read
        // "-a" as a name.
        const char *verb = m_mlst ? "MLSD" : m_windows ? "LIST" : "LIST -a";
        curl_easy_setopt(r->easy, CURLOPT_CUSTOMREQUEST, verb);
        FtpListing::Lines lines;
        FileEntries batch;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        const bool mlsd = m_mlst;
        const auto take = [&](const QByteArray &line) {
            FileEntry entry;
            if (!(mlsd ? FtpListing::parseMlsd(line, entry) : FtpListing::parseList(line, entry, now)))
                return;
            // A link's kind is looked up once the listing is in.
            (entry.type == FileEntry::Link ? links : batch).append(entry);
        };
        r->onData = [&](char *data, size_t size) {
            for (const QByteArray &line : lines.add(QByteArrayView(data, qsizetype(size))))
                take(line);
            if (sink && batch.size() >= 500) {
                sink->add(batch);
                batch.clear();
            } else if (!sink) {
                entries += batch;
                batch.clear();
            }
            return size;
        };
        const CURLcode code = drive(*r, token);
        if (code == CURLE_OK) {
            if (const QByteArray rest = lines.rest(); !rest.isEmpty())
                take(rest);
            if (sink && !batch.isEmpty())
                sink->add(batch);
            else
                entries += batch;
            break;
        }
        // MLST in FEAT but no MLSD (it happens): list the old way.
        if (mlsd && (r->status() == 500 || r->status() == 502)) {
            m_mlst = false;
            links.clear();
            continue;
        }
        // Some servers refuse to list an empty folder.
        if (r->lastReply().toLower().contains("no files found"))
            break;
        const FsError error = failure(*r, code, Op::List, path);
        // Servers answer a missing folder, or a file, in many ways (550,
        // 501 "Not a directory"): ask about the item itself.
        FileEntry item;
        if (error.kind == FsError::Cancelled || error.kind == FsError::Network || error.kind == FsError::Timeout
            || path == QLatin1String("/"))
            return error;
        if (const FsError looked = stat(path, item, token); looked.kind == FsError::NotFound)
            return looked;
        else if (!looked.failed() && !item.isFolder())
            return FsError(FsError::NotAFolder, tr("%1 isn't a folder.").arg(shown(path)), error.detail);
        return error;
    }
    if (links.isEmpty())
        return {};
    // CWD follows a link on the server: one that succeeds leads to a folder.
    QStringList commands;
    for (qsizetype i = 0; i < links.size() && i < LinksLookedUp; ++i)
        commands << QStringLiteral("*CWD ") + Paths::join(path, links[i].name);
    QList<QByteArray> replies;
    if (!commands.isEmpty() && quote(commands, Op::List, path, token, &replies).kind == FsError::Cancelled)
        return FsError(FsError::Cancelled, {});
    for (qsizetype i = 0; i < links.size() && i < replies.size(); ++i)
        links[i].linkToFolder = replies[i].startsWith("250");
    if (sink)
        sink->add(links);
    else
        entries += links;
    return {};
}

FsError FtpFileSystem::list(const QString &path, ListSink &sink, const CancelToken &token) {
    FileEntries unused;
    return listEntries(path, unused, &sink, token);
}

FsError FtpFileSystem::stat(const QString &path, FileEntry &entry, const CancelToken &token) {
    if (!sendable(path))
        return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    if (path == QLatin1String("/")) {
        entry = FileEntry();
        entry.name = path;
        entry.type = FileEntry::Folder;
        return {};
    }
    if (m_mlst) {
        QList<QByteArray> lines;
        const FsError error = quote({QString::fromUtf8(command(QStringLiteral("MLST"), path))}, Op::List, path, token, nullptr, &lines);
        if (error.kind == FsError::NotSupported) {
            m_mlst = false;
        } else if (error.failed() && error.kind != FsError::PermissionDenied) {
            return error;
        } else {
            for (QByteArray line : std::as_const(lines)) {
                if (!line.startsWith(' '))
                    continue;
                // The item itself: some servers call a folder "cdir" here.
                line.replace("type=cdir;", "type=dir;").replace("Type=cdir;", "type=dir;");
                if (FtpListing::parseMlsd(line.mid(1), entry)) {
                    entry.name = Paths::name(path);
                    if (entry.type == FileEntry::Link) {
                        QList<QByteArray> replies;
                        quote({QStringLiteral("*CWD ") + path}, Op::List, path, token, &replies);
                        entry.linkToFolder = !replies.isEmpty() && replies.first().startsWith("250");
                    }
                    return {};
                }
            }
        }
    }
    // Without MLST: the item's line in its folder's listing.
    FileEntries entries;
    if (const FsError error = listEntries(Paths::parent(path), entries, nullptr, token); error.failed()) {
        if (error.kind != FsError::PermissionDenied)
            return error;
        // An upload-only folder can't be listed, but may say a file's size.
        QList<QByteArray> replies;
        const FsError sized =
            quote({QStringLiteral("TYPE I"), QString::fromUtf8(command(QStringLiteral("SIZE"), path))}, Op::List, path, token, &replies);
        if (sized.failed() || replies.size() < 2) {
            if (sized.kind == FsError::NotFound)
                m_dropBoxes.insert(Paths::parent(path));
            return sized.kind == FsError::NotFound ? sized : error;
        }
        entry = FileEntry();
        entry.name = Paths::name(path);
        entry.size = replies[1].mid(4).trimmed().toLongLong();
        m_dropBoxes.insert(Paths::parent(path));
        return {};
    }
    const QString name = Paths::name(path);
    for (const FileEntry &found : std::as_const(entries))
        if (found.name == name) {
            entry = found;
            return {};
        }
    return FsError(FsError::NotFound, tr("%1 isn't on %2 any more.").arg(shown(path), m_server.label()));
}

FsError FtpFileSystem::makeFolder(const QString &path, const CancelToken &token) {
    if (!sendable(path))
        return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const FsError error = quote({QString::fromUtf8(command(QStringLiteral("MKD"), path))}, Op::MakeFolder, path, token);
    if (error.failed() && error.kind != FsError::Cancelled) {
        FileEntry there;
        if (!stat(path, there, token).failed())
            return FsError(FsError::Exists, tr("An item named %1 is already there.").arg(shown(path)), error.detail);
    }
    return error;
}

FsError FtpFileSystem::rename(const QString &from, const QString &to, const CancelToken &token) {
    if (!sendable(from) || !sendable(to))
        return FsError(FsError::NameRejected, tr("A name with a line break can't be sent over FTP."));
    // RNTO replaces what is there on most servers, so look first.
    FileEntry there;
    const FsError taken = stat(to, there, token);
    if (!taken.failed())
        return FsError(FsError::Exists, tr("An item named %1 is already there.").arg(shown(to)));
    if (taken.kind != FsError::NotFound)
        return taken;
    return quote({QString::fromUtf8(command(QStringLiteral("RNFR"), from)), QString::fromUtf8(command(QStringLiteral("RNTO"), to))},
                 Op::Rename, from, token);
}

FsError FtpFileSystem::trash(const QStringList &, QStringList &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("FTP servers have no trash."));
}

FsError FtpFileSystem::restore(const QString &, const QString &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("FTP servers have no trash."));
}

FsError FtpFileSystem::removeTree(const QString &folder, const CancelToken &token) {
    FileEntries entries;
    if (const FsError error = listEntries(folder, entries, nullptr, token); error.failed())
        return error;
    QStringList deletes;
    for (const FileEntry &entry : std::as_const(entries)) {
        const QString path = Paths::join(folder, entry.name);
        if (!sendable(path))
            return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
        // A link is deleted, never followed.
        if (entry.type == FileEntry::Folder) {
            if (const FsError error = removeTree(path, token); error.failed())
                return error;
        } else {
            deletes << QString::fromUtf8(command(QStringLiteral("DELE"), path));
        }
    }
    for (qsizetype at = 0; at < deletes.size(); at += DeletesAtOnce) {
        const QStringList some = deletes.mid(at, DeletesAtOnce);
        if (const FsError error = quote(some, Op::Delete, folder, token); error.failed())
            return error;
    }
    return quote({QString::fromUtf8(command(QStringLiteral("RMD"), folder))}, Op::Delete, folder, token);
}

FsError FtpFileSystem::remove(const QStringList &paths, const CancelToken &token) {
    for (const QString &path : paths) {
        if (!sendable(path))
            return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
        // Its kind from its folder's listing, where a link shows as one
        // (MLST may describe what it leads to).
        FileEntries entries;
        if (const FsError error = listEntries(Paths::parent(path), entries, nullptr, token); error.failed())
            return error;
        const auto found = std::find_if(entries.cbegin(), entries.cend(), [&](const FileEntry &e) { return e.name == Paths::name(path); });
        if (found == entries.cend())
            return FsError(FsError::NotFound, tr("%1 isn't on %2 any more.").arg(shown(path), m_server.label()));
        const FsError error = found->type == FileEntry::Folder
                                ? removeTree(path, token)
                                : quote({QString::fromUtf8(command(QStringLiteral("DELE"), path))}, Op::Delete, path, token);
        if (error.failed())
            return error;
    }
    return {};
}

FsError FtpFileSystem::setPermissions(const QString &path, quint32 mode, const CancelToken &token) {
    if (!sendable(path))
        return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(path)));
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const QString octal = QString::number(mode & 07777, 8).rightJustified(4, QLatin1Char('0'));
    return quote({QStringLiteral("SITE CHMOD ") + octal + QLatin1Char(' ') + path}, Op::Permissions, path, token);
}

// A download through one RETR, read as curl delivers it. curl is paused
// when more than ReadAhead waits to be read.
class FtpReadStream : public ReadStream {
public:
    FtpReadStream(FtpFileSystem *fs, std::unique_ptr<FtpFileSystem::Request> request, QString path)
        : m_fs(fs), m_request(std::move(request)), m_path(std::move(path)) {
        m_request->onData = [this](char *data, size_t size) -> size_t {
            if (m_buffer.size() - m_at >= ReadAhead) {
                m_paused = true;
                return CURL_WRITEFUNC_PAUSE;
            }
            m_buffer.append(data, qsizetype(size));
            return size;
        };
    }

    qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
        while (m_at >= m_buffer.size()) {
            m_buffer.clear();
            m_at = 0;
            if (m_request->done) {
                if (m_request->result == CURLE_OK)
                    return 0;
                error = m_fs->failure(*m_request, m_request->result, FtpFileSystem::Op::Read, m_path);
                return -1;
            }
            if (m_paused) {
                m_paused = false;
                curl_easy_pause(m_request->easy, CURLPAUSE_CONT);
            }
            m_fs->drive(*m_request, token, [&] { return m_buffer.size() - m_at >= size; });
        }
        const qint64 n = std::min<qint64>(size, m_buffer.size() - m_at);
        memcpy(buffer, m_buffer.constData() + m_at, size_t(n));
        m_at += n;
        return n;
    }

private:
    FtpFileSystem *m_fs;
    std::unique_ptr<FtpFileSystem::Request> m_request;
    QString m_path;
    QByteArray m_buffer;
    qsizetype m_at = 0;
    bool m_paused = false;
};

FsError FtpFileSystem::openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream, const CancelToken &token) {
    FileEntry entry;
    if (const FsError error = stat(path, entry, token); error.failed())
        return error;
    if (entry.isFolder())
        return FsError(FsError::NotSupported, tr("%1 is a folder.").arg(shown(path)));
    if (entry.type == FileEntry::File && offset > entry.size)
        return FsError(FsError::SourceChanged, tr("%1 is smaller than when it was started.").arg(shown(path)));
    auto r = request(path);
    if (offset > 0)
        curl_easy_setopt(r->easy, CURLOPT_RESUME_FROM_LARGE, curl_off_t(offset));
    stream = std::make_unique<FtpReadStream>(this, std::move(r), path);
    return {};
}

// An upload through one STOR (or APPE), fed as write() is called: curl's
// read callback pauses it while nothing waits to be sent. FTP confirms
// nothing until the transfer ends, so flush() says what was sent by the
// flush before: two seconds or 64 MiB earlier, long since on the server.
class FtpWriteStream : public WriteStream {
public:
    FtpWriteStream(FtpFileSystem *fs, std::unique_ptr<FtpFileSystem::Request> request, QString written, bool direct,
                   qint64 offset, qint64 modified)
        : m_fs(fs), m_request(std::move(request)), m_written(std::move(written)), m_direct(direct), m_sent(offset),
          m_landed(offset), m_modified(modified) {
        m_request->onSend = [this](char *buffer, size_t size) -> size_t {
            m_started = true;
            if (m_at == m_pending.size()) {
                if (m_finished)
                    return 0;
                m_paused = true;
                return CURL_READFUNC_PAUSE;
            }
            const qsizetype n = std::min<qsizetype>(qsizetype(size), m_pending.size() - m_at);
            memcpy(buffer, m_pending.constData() + m_at, size_t(n));
            m_at += n;
            m_sent += n;
            return size_t(n);
        };
    }
    ~FtpWriteStream() override {
        if (!m_closed)
            abort(false);
    }

    // Runs until the server has answered STOR and curl asks for bytes, so a
    // refused upload fails here, before anything is read.
    FsError start(const CancelToken &token) {
        m_fs->drive(*m_request, token, [this] { return m_started; });
        if (m_request->done && m_request->result != CURLE_OK) {
            m_closed = true;
            return m_fs->failure(*m_request, m_request->result, FtpFileSystem::Op::Write, m_written);
        }
        return {};
    }

    FsError write(const char *data, qint64 size, const CancelToken &token) override {
        if (m_at == m_pending.size()) {
            m_pending.clear();
            m_at = 0;
        }
        m_pending.append(data, size);
        return send(token, WriteBehind);
    }

    FsError flush(qint64 &landed, const CancelToken &token) override {
        if (const FsError error = send(token, 0); error.failed())
            return error;
        landed = m_landed;
        m_landed = m_sent;
        return {};
    }

    FsError commit(const QString &path, bool replace, quint32 mode, const CancelToken &token) override {
        m_finished = true;
        resume();
        const CURLcode code = m_fs->drive(*m_request, token);
        if (code != CURLE_OK)
            return m_fs->failure(*m_request, code, FtpFileSystem::Op::Write, m_written);
        m_landed = m_sent;
        // What the server holds, checked before it replaces anything.
        if (FileEntry held; !m_direct && !m_fs->stat(m_written, held, token).failed() && held.size != m_sent)
            return arrivedShort(path, held.size, m_sent);
        if (m_modified > 0 && m_fs->m_mfmt)
            m_fs->quote({QStringLiteral("*MFMT ") + stampOf(m_modified) + QLatin1Char(' ') + m_written}, FtpFileSystem::Op::Write,
                        m_written, token);
        if (!m_direct) {
            if (const FsError error = moveIntoPlace(path, replace, token); error.failed())
                return error;
        }
        m_closed = true;
        if (mode)
            m_fs->quote({QStringLiteral("*SITE CHMOD ") + QString::number(mode & 07777, 8).rightJustified(4, QLatin1Char('0'))
                         + QLatin1Char(' ') + path},
                        FtpFileSystem::Op::Permissions, path, token);
        return {};
    }

    void abort(bool keep) override {
        m_request.reset();
        if (!keep && !m_direct && !m_closed)
            m_fs->quote({QStringLiteral("*DELE ") + m_written}, FtpFileSystem::Op::Delete, m_written, CancelToken());
        m_closed = true;
    }

    QString partial() const override { return m_direct ? QString() : Paths::name(m_written); }
    QString note() const override { return m_note; }
    void addNote(const QString &note) { m_note = m_note.isEmpty() ? note : m_note + QLatin1Char(' ') + note; }

private:
    void resume() {
        if (m_paused && m_request && !m_request->done) {
            m_paused = false;
            curl_easy_pause(m_request->easy, CURLPAUSE_CONT);
        }
    }

    // Hands curl all but `left` of what waits to be sent.
    FsError send(const CancelToken &token, qsizetype left) {
        if (!m_request)
            return FsError(FsError::Cancelled, {});
        resume();
        m_fs->drive(*m_request, token, [&] { return m_pending.size() - m_at <= left; });
        // The server ended the upload before it had everything.
        if (m_request->done)
            return m_fs->failure(*m_request, m_request->result == CURLE_OK ? CURLE_SEND_ERROR : m_request->result,
                                 FtpFileSystem::Op::Write, m_written);
        return {};
    }

    FsError moveIntoPlace(const QString &path, bool replace, const CancelToken &token) {
        if (!replace) {
            FileEntry there;
            const FsError taken = m_fs->stat(path, there, token);
            if (!taken.failed())
                return FsError(FsError::Exists, FtpFileSystem::tr("An item named %1 is already there.").arg(shown(path)));
            if (taken.kind != FsError::NotFound)
                return taken;
        }
        QList<QByteArray> replies;
        FsError error = m_fs->quote(moving(m_written, path), FtpFileSystem::Op::Rename, path, token, &replies);
        if (!error.failed() || !replace || error.kind == FsError::Cancelled)
            return error;
        // Many servers won't rename onto a file. Only that refusal (RNFR
        // taken, RNTO refused) moves the old one aside, and it comes back
        // if the new one can't take its place: never is neither left.
        if (replies.size() != 2 || !replies[0].startsWith("350") || !replies[1].startsWith('5'))
            return error;
        FileEntry there;
        if (m_fs->stat(path, there, token).failed() || there.type != FileEntry::File)
            return error;
        const QString aside = Paths::join(Paths::parent(path), partialName(Paths::name(path), QStringLiteral("previous")));
        if (m_fs->quote(moving(path, aside), FtpFileSystem::Op::Rename, path, token).failed())
            return error;
        error = m_fs->quote(moving(m_written, path), FtpFileSystem::Op::Rename, path, token);
        if (error.failed()) {
            m_fs->quote(moving(aside, path), FtpFileSystem::Op::Rename, path, CancelToken());
            return error;
        }
        m_fs->quote({QStringLiteral("*") + QString::fromUtf8(command(QStringLiteral("DELE"), aside))}, FtpFileSystem::Op::Delete, aside,
                    token);
        addNote(FtpFileSystem::tr("The server wouldn't rename the finished file over the old one, so Airlift moved the old "
                                  "one aside first: for a moment, neither was there."));
        return error;
    }

    static QStringList moving(const QString &from, const QString &to) {
        return {QString::fromUtf8(command(QStringLiteral("RNFR"), from)), QString::fromUtf8(command(QStringLiteral("RNTO"), to))};
    }

    FtpFileSystem *m_fs;
    std::unique_ptr<FtpFileSystem::Request> m_request;
    QString m_written;
    bool m_direct;
    QByteArray m_pending;
    qsizetype m_at = 0;
    qint64 m_sent, m_landed, m_modified;
    bool m_started = false, m_paused = false, m_finished = false, m_closed = false;
    QString m_note;
};

FsError FtpFileSystem::openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) {
    if (!sendable(options.path))
        return FsError(FsError::NameRejected, tr("%1 has a line break in its name, which FTP can't send.").arg(shown(options.path)));
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const QString folder = Paths::parent(options.path);
    QString written = options.path;
    qint64 offset = 0;
    bool append = false, restart = false;
    const bool dropBox = !options.direct && m_dropBoxes.contains(folder);
    if (options.direct || dropBox) {
        if (!options.replace) {
            FileEntry there;
            const FsError taken = stat(options.path, there, token);
            if (!taken.failed())
                return FsError(FsError::Exists, tr("An item named %1 is already there.").arg(shown(options.path)));
            if (taken.kind != FsError::NotFound && taken.kind != FsError::PermissionDenied)
                return taken;
        }
    } else {
        written = Paths::join(folder, options.partial.isEmpty() ? partialName(Paths::name(options.path), options.id) : options.partial);
        if (!options.partial.isEmpty() && options.offset > 0) {
            // Carry on from the checkpoint: REST then STOR writes from there
            // on, over whatever came after it; APPE only adds to the end.
            FileEntry partial;
            const FsError error = stat(written, partial, token);
            if (error.failed() && error.kind != FsError::NotFound)
                return error;
            const bool usable = !error.failed() && partial.size >= options.offset;
            if (usable && m_rest)
                restart = true;
            else if (usable && partial.size == options.offset)
                append = true;
            if (!restart && !append) {
                FsError changed(FsError::SourceChanged, tr("The partial upload of %1 is gone, so it will be sent again.").arg(shown(options.path)));
                changed.retryable = true;
                return changed;
            }
            offset = options.offset;
        }
    }
    auto r = request(written);
    curl_easy_setopt(r->easy, CURLOPT_UPLOAD, 1L);
    if (append)
        curl_easy_setopt(r->easy, CURLOPT_APPEND, 1L);
    if (restart) {
        r->prequote = curl_slist_append(r->prequote, ("REST " + QByteArray::number(offset)).constData());
        curl_easy_setopt(r->easy, CURLOPT_PREQUOTE, r->prequote);
    }
    auto writer = std::make_unique<FtpWriteStream>(this, std::move(r), written, options.direct || dropBox, offset, options.modified);
    if (dropBox)
        writer->addNote(tr("Written directly: the server doesn't let Airlift see into this folder, so a partial file "
                           "couldn't be renamed into place or removed there."));
    if (const FsError error = writer->start(token); error.failed())
        return error;
    stream = std::move(writer);
    return {};
}
