#pragma once

#include <QCoreApplication>
#include <QMutex>
#include <atomic>
#include <memory>

#include "filesystem.h"
#include "prompter.h"
#include "server.h"

class SecretStore;
struct ssh_session_struct;
struct sftp_session_struct;
struct sftp_attributes_struct;
struct ssh_callbacks_struct;

// Where libssh looks for keys, known hosts and config. The app uses the
// user's own (~/.ssh, and /etc/ssh); the tests give a folder of their own,
// so nothing reads or writes the real ~/.ssh.
struct SshSettings {
    // Empty for ~/.ssh. Otherwise its known_hosts and config are used, and
    // the system's (/etc/ssh) are not.
    QString sshDir;
    // An agent's socket; empty for SSH_AUTH_SOCK or the config's IdentityAgent.
    QString identityAgent;
    // For connecting, and for each blocking call after.
    int timeoutSeconds = 15;
};

// A server over SFTP, through libssh. It connects on first use: checks the
// host key against known_hosts (asking about a new one, refusing a changed
// one), signs in by the server's method, and starts SFTP. After a dropped
// connection, a listing or Info connects again once by itself; any other
// change says the connection was lost, so nothing is done twice.
class SftpFileSystem : public FileSystem {
    Q_DECLARE_TR_FUNCTIONS(SftpFileSystem)

public:
    SftpFileSystem(Server server, SshSettings settings, Prompter *prompter, SecretStore *secrets);
    ~SftpFileSystem() override;

    Capabilities capabilities() const override { return m_capabilities; }
    FsError list(const QString &path, ListSink &sink, const CancelToken &token) override;
    FsError stat(const QString &path, FileEntry &entry, const CancelToken &token) override;
    FsError makeFolder(const QString &path, const CancelToken &token) override;
    FsError rename(const QString &from, const QString &to, const CancelToken &token) override;
    FsError trash(const QStringList &paths, QStringList &trashed, const CancelToken &token) override;
    FsError restore(const QString &trashed, const QString &original, const CancelToken &token) override;
    FsError remove(const QStringList &paths, const CancelToken &token) override;
    FsError setPermissions(const QString &path, quint32 mode, const CancelToken &token) override;
    FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream, const CancelToken &token) override;
    FsError openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) override;
    FsError connect(const CancelToken &token) override;
    QString home() const override { return m_home; }
    bool connected() const override;
    void interrupt() override;

    // libssh's passphrase callback, for the agent-and-keys sign-in.
    int askPassphrase(char *buffer, size_t length);

    struct JumpContext;

private:
    friend class SftpReadStream;
    friend class SftpWriteStream;
    enum class Op { List, Stat, MakeFolder, Rename, Remove, Permissions, Read, Write };

    FsError open(const CancelToken &token);
    FsError checkHostKey(const CancelToken &token);
    static FsError verifyHost(ssh_session_struct *session, const QString &label, const QString &address, Prompter *prompter,
                              const CancelToken &token, std::atomic<bool> &prompting);
    static int jumpBeforeConnection(ssh_session_struct *jump, void *context);
    static int jumpVerifyKnownHost(ssh_session_struct *jump, void *context);
    FsError signIn(const CancelToken &token);
    int signInWithKeyFile(const CancelToken &token, FsError &error);
    int signInWithPassword(const CancelToken &token, FsError &error);
    Prompter::Answer askPassword(const QString &message, const CancelToken &token);
    QString passwordLabel() const;
    int signInInteractively(const CancelToken &token, FsError &error);
    void close();
    // Runs `step` on a live connection, and once more on a fresh one if it
    // failed because the connection had dropped (only for reads).
    template <typename Step>
    FsError withConnection(const CancelToken &token, bool retry, Step step);
    FsError sftpError(Op op, const QString &path) const;
    FsError lost() const;
    FsError removeOne(const QString &path, const CancelToken &token, int depth);
    void fill(FileEntry &entry, const sftp_attributes_struct *attributes) const;
    QString sessionUser() const;
    QString sessionHost() const;

    Server m_server;
    SshSettings m_settings;
    Prompter *m_prompter;
    SecretStore *m_secrets;
    ssh_session_struct *m_session = nullptr;
    sftp_session_struct *m_sftp = nullptr;
    // A second SFTP channel on the same connection, opened for the first
    // large download: libssh gives each channel a fixed 2 MiB window, which
    // alone holds a download to about half of OpenSSH's speed on a distant
    // server. Refused (a server's MaxSessions) means one channel until the
    // next connection.
    sftp_session_struct *m_sideSftp = nullptr;
    bool m_sideRefused = false;
    sftp_session_struct *sideChannel();
    // Read by interrupt() from any thread, under the lock.
    std::atomic<int> m_socket{-1};
    QMutex m_socketLock;
    QString m_home;
    // Counts sessions, so a stream from one that has closed never touches
    // its freed handles.
    int m_generation = 0;
    Capabilities m_capabilities;
    std::unique_ptr<ssh_callbacks_struct> m_callbacks;
    JumpContext *m_jump = nullptr;
    // While signing in: the request's token, for the passphrase callback,
    // and what was typed with Remember on, kept once the sign-in works.
    struct NewSecret {
        QString account, label, value;
    };
    const CancelToken *m_signingIn = nullptr;
    QList<NewSecret> m_newSecrets;
    QStringList m_triedPassphrases;
};
