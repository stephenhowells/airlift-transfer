#pragma once

#include <QDir>
#include <QFile>
#include <QHash>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>

#include <csignal>
#include <pwd.h>
#include <sys/prctl.h>
#include <unistd.h>

// A real OpenSSH server on a loopback port, run as the test's own user with
// throwaway keys, for the SFTP tests. It never reads or writes ~/.ssh: the
// client side gets a folder of its own too (clientDir), standing in for it.
class Sshd {
public:
    Sshd() {
        m_dir.setAutoRemove(true);
        QDir().mkpath(clientDir());
        QFile::setPermissions(clientDir(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    ~Sshd() { stop(); }

    static QString user() { return QString::fromLocal8Bit(getpwuid(getuid())->pw_name); }
    QString path(const QString &name) const { return m_dir.filePath(name); }
    QString clientDir() const { return m_dir.filePath("client"); }
    int port() const { return m_port; }

    // A key pair made with ssh-keygen; `passphrase` may be empty.
    QString makeKey(const QString &name, const QString &passphrase = {}, const QString &type = "ed25519") {
        const QString file = path(name);
        QFile::remove(file);
        QFile::remove(file + ".pub");
        QProcess::execute("ssh-keygen", {"-q", "-t", type, "-N", passphrase, "-C", name, "-f", file});
        return file;
    }
    void authorize(const QString &key) {
        QFile file(path("authorized_keys"));
        QFile pub(key + ".pub");
        // A key that isn't authorized fails the sign-in that needs it.
        if (file.open(QIODevice::Append) && pub.open(QIODevice::ReadOnly))
            file.write(pub.readAll());
    }
    // "SHA256:…", as `ssh-keygen -l` prints a host key's.
    QString fingerprint(const QString &key) const {
        QProcess keygen;
        keygen.start("ssh-keygen", {"-l", "-E", "sha256", "-f", key + ".pub"});
        keygen.waitForFinished();
        return QString::fromUtf8(keygen.readAllStandardOutput()).section(' ', 1, 1);
    }

    // Listens with the host key named; on the same port as before when
    // started again, as a server set up again would be.
    bool start(const QString &hostKey = "host_ed25519", const QString &extra = {}) {
        if (!QFile::exists(path(hostKey)))
            makeKey(hostKey, {}, hostKey.endsWith("rsa") ? "rsa" : "ed25519");
        if (m_port == 0) {
            QTcpServer probe;
            probe.listen(QHostAddress::LocalHost, 0);
            m_port = probe.serverPort();
        }
        QFile config(path("sshd_config"));
        if (!config.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        config.write(QStringLiteral("Port %1\nListenAddress 127.0.0.1\nHostKey %2\nPidFile %3\nAuthorizedKeysFile %4\n"
                                    "StrictModes no\nUsePAM no\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n"
                                    "PubkeyAuthentication yes\nSubsystem sftp internal-sftp\nLogLevel ERROR\n%5")
                         .arg(m_port)
                         .arg(path(hostKey), path("sshd.pid"), path("authorized_keys"), extra)
                         .toUtf8());
        config.close();
        m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        // A test that crashes takes its sshd with it, so nothing is left
        // listening, holding the test's output open.
        m_process.setChildProcessModifier([] { ::prctl(PR_SET_PDEATHSIG, SIGTERM); });
        m_process.start("/usr/sbin/sshd", {"-D", "-e", "-f", path("sshd_config")});
        if (!m_process.waitForStarted())
            return false;
        for (int i = 0; i < 100; ++i) {
            QTcpSocket socket;
            socket.connectToHost(QHostAddress::LocalHost, quint16(m_port));
            if (socket.waitForConnected(50))
                return true;
            QThread::msleep(20);
        }
        return false;
    }
    void stop() {
        if (m_process.state() == QProcess::NotRunning)
            return;
        // Held still first, so no connection being accepted meanwhile can
        // fork a session after the sessions are found and outlive the
        // listener.
        ::kill(pid_t(m_process.processId()), SIGSTOP);
        killSessions();
        m_process.kill();
        m_process.waitForFinished(3000);
    }
    // The connection drops, as if the network had: each session's process
    // (a child of the listener) is killed, and the listener stays.
    void killSessions(int signal = SIGKILL) {
        for (const qint64 child : sessions())
            ::kill(pid_t(child), signal);
    }
    // Every process under the listener: a session is a privileged process
    // and its child, which holds the connection by itself.
    QList<qint64> sessions() const {
        QHash<qint64, qint64> parents;
        for (const QString &entry : QDir("/proc").entryList(QDir::Dirs)) {
            bool number = false;
            const qint64 pid = entry.toLongLong(&number);
            if (!number)
                continue;
            QFile stat("/proc/" + entry + "/stat");
            if (!stat.open(QIODevice::ReadOnly))
                continue;
            // "pid (name) state ppid …"; the name may hold spaces.
            const QByteArray line = stat.readAll();
            const QList<QByteArray> fields = line.mid(line.lastIndexOf(')') + 2).split(' ');
            if (fields.size() > 1)
                parents.insert(pid, fields[1].toLongLong());
        }
        QList<qint64> descendants;
        QList<qint64> frontier{m_process.processId()};
        while (!frontier.isEmpty()) {
            const qint64 parent = frontier.takeFirst();
            for (auto it = parents.cbegin(); it != parents.cend(); ++it)
                if (it.value() == parent) {
                    descendants << it.key();
                    frontier << it.key();
                }
        }
        return descendants;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    int m_port = 0;
};
