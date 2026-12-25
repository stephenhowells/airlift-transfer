// The fake server needs libssh's server half of sftp.h, and its message
// API, which 0.11 marks deprecated but still needs for keyboard-interactive.
#define WITH_SERVER 1
#define SSH_SUPPRESS_DEPRECATED 1

#include <QGuiApplication>
#include <QSignalSpy>
#include <QtTest>

#include <libssh/libssh.h>

#include <csignal>

#include "connection.h"
#include "prompter.h"
#include "secretstore.h"
#include "sftpfilesystem.h"
#include "fakesshserver.h"
#include "sshd.h"

namespace {

// Takes a listing whole.
struct CollectingSink : ListSink {
    FileEntries entries;
    void add(const FileEntries &chunk) override { entries += chunk; }
};

QStringList names(const FileEntries &entries) {
    QStringList result;
    for (const FileEntry &entry : entries)
        result << entry.name;
    result.sort();
    return result;
}

} // namespace

// SFTP through libssh against a real sshd on a loopback port: host keys,
// every sign-in method an unprivileged sshd can check, ~/.ssh/config,
// browsing and changes, and connections that drop. The server, its keys and
// the client's stand-in for ~/.ssh live in a temporary folder.
class SftpTests : public QObject {
    Q_OBJECT

    // Answers each question the way the test said to, in order, and keeps
    // what was asked.
    struct Asker {
        Prompter prompter;
        QList<QVariantMap> asked;
        QList<std::function<void(Prompter &, const QVariantMap &)>> answers;
        Asker() {
            QObject::connect(&prompter, &Prompter::currentChanged, &prompter, [this] {
                const QVariantMap question = prompter.current();
                if (question.isEmpty())
                    return;
                asked << question;
                if (answers.isEmpty())
                    prompter.answer(question.value("id").toInt(), false);
                else
                    answers.takeFirst()(prompter, question);
            });
        }
        void accept(const QStringList &values = {}, bool remember = false) {
            answers << [values, remember](Prompter &p, const QVariantMap &q) { p.answer(q.value("id").toInt(), true, values, remember); };
        }
        void decline() {
            answers << [](Prompter &p, const QVariantMap &q) { p.answer(q.value("id").toInt(), false); };
        }
    };

    Server server(const Sshd &sshd, Server::SignIn signIn = Server::Automatic) const {
        Server s;
        s.id = "test";
        s.name = "web-01";
        s.host = "127.0.0.1";
        s.port = sshd.port();
        s.user = Sshd::user();
        s.signIn = signIn;
        return s;
    }

    std::unique_ptr<Connection> connect(const Server &s, const Sshd &sshd, Asker &asker, SecretStore &secrets,
                                        const QString &agent = {}) {
        SshSettings settings;
        settings.sshDir = sshd.clientDir();
        settings.identityAgent = agent.isEmpty() ? sshd.clientDir() + "/no-agent" : agent;
        settings.timeoutSeconds = 5;
        Prompter *prompter = &asker.prompter;
        return std::make_unique<Connection>(
            [s, settings, prompter, &secrets] { return std::make_unique<SftpFileSystem>(s, settings, prompter, &secrets); },
            "sftp-test");
    }

    // Runs `work` on the connection's thread and waits for its answer.
    FsError call(Connection &connection, std::function<FsError(FileSystem &, const CancelToken &)> work, int timeoutMs = 15000) {
        std::optional<FsError> result;
        QObject context;
        connection.run<FsError>(
            &context, [work](FileSystem &fs, const CancelToken &token, RequestId) { return work(fs, token); },
            [&](RequestId, const FsError &error) { result = error; });
        QElapsedTimer timer;
        timer.start();
        while (!result && timer.elapsed() < timeoutMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return result.value_or(FsError(FsError::Timeout, "The test gave up waiting."));
    }
    FsError connectTo(Connection &connection) {
        return call(connection, [](FileSystem &fs, const CancelToken &token) { return fs.connect(token); });
    }
    FsError list(Connection &connection, const QString &path, FileEntries &entries) {
        auto sink = std::make_shared<CollectingSink>();
        const FsError error = call(connection, [sink, path](FileSystem &fs, const CancelToken &token) { return fs.list(path, *sink, token); });
        entries = sink->entries;
        return error;
    }
    QString homeOf(Connection &connection) {
        auto home = std::make_shared<QString>();
        call(connection, [home](FileSystem &fs, const CancelToken &) {
            *home = fs.home();
            return FsError();
        });
        return *home;
    }

private slots:
    void initTestCase() {
        // Never the agent of whoever runs the tests.
        qunsetenv("SSH_AUTH_SOCK");
        if (!QFile::exists("/usr/sbin/sshd"))
            QSKIP("OpenSSH's sshd isn't installed.");
    }

    void aNewHostKeyIsTrustedOnlyWhenAccepted() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;

        asker.decline();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        FsError error = connectTo(*connection);
        QCOMPARE(error.kind, FsError::HostKeyUnknown);
        QCOMPARE(error.message, QString("You didn't trust web-01, so Airlift didn't connect. Press R to see its fingerprint again."));
        QCOMPARE(asker.asked.size(), 1);
        QCOMPARE(asker.asked[0].value("kind").toString(), QString("hostKey"));
        // The fingerprint shown is the one the server's key has.
        QCOMPARE(asker.asked[0].value("fingerprint").toString(), "ED25519 " + sshd.fingerprint(sshd.path("host_ed25519")));
        QVERIFY(!QFile::exists(sshd.clientDir() + "/known_hosts"));

        asker.accept();
        error = connectTo(*connection);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.size(), 2);
        QVERIFY(QFile::exists(sshd.clientDir() + "/known_hosts"));
        QCOMPARE(homeOf(*connection), QDir::homePath());

        // Known now: a new connection asks nothing.
        auto again = connect(server(sshd), sshd, asker, secrets);
        error = connectTo(*again);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.size(), 2);
    }

    void aChangedHostKeyStopsWithNoWayPast() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start("host_ed25519"));
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        QVERIFY(!connectTo(*connect(server(sshd), sshd, asker, secrets)).failed());

        // The same address, set up again with a new key of the same type.
        sshd.stop();
        QVERIFY(sshd.start("host_ed25519_new"));
        asker.accept(); // would trust it, if asked; it must not be
        const FsError changed = connectTo(*connect(server(sshd), sshd, asker, secrets));
        QCOMPARE(changed.kind, FsError::HostKeyChanged);
        QCOMPARE(asker.asked.size(), 1);
        QVERIFY(changed.message.startsWith("web-01's host key has changed since you last connected."));
        QVERIFY(changed.message.contains("known_hosts"));
        QVERIFY(changed.detail.contains(sshd.fingerprint(sshd.path("host_ed25519_new"))));
        QVERIFY(!changed.retryable);
    }

    void signsInWithAKeyFile() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("deploy"));
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        Server s = server(sshd, Server::KeyFile);
        s.keyFile = sshd.path("deploy");
        const FsError error = connectTo(*connect(s, sshd, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));

        // A key the server doesn't know is refused, in plain words.
        sshd.makeKey("stranger");
        s.keyFile = sshd.path("stranger");
        const FsError refused = connectTo(*connect(s, sshd, asker, secrets));
        QCOMPARE(refused.kind, FsError::AuthFailed);
        QCOMPARE(refused.message, "web-01 refused the key " + sshd.path("stranger") + ". Check the user name, or choose another key.");

        s.keyFile = sshd.path("missing");
        const FsError missing = connectTo(*connect(s, sshd, asker, secrets));
        QCOMPARE(missing.kind, FsError::NotFound);
        QVERIFY(missing.message.startsWith("Airlift can't read the key file"));
    }

    void aLockedKeyAsksForItsPassphraseAndKeepsItOnlyWhenAsked() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("locked", "correct horse"));
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        Server s = server(sshd, Server::KeyFile);
        s.keyFile = sshd.path("locked");

        asker.accept(); // the host key
        asker.accept({"wrong"});
        asker.accept({"correct horse"}, true);
        FsError error = connectTo(*connect(s, sshd, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.size(), 3);
        QCOMPARE(asker.asked[1].value("title").toString(), "Passphrase for " + sshd.path("locked"));
        QVERIFY(asker.asked[1].value("message").toString().isEmpty());
        QCOMPARE(asker.asked[2].value("message").toString(), QString("That passphrase didn't unlock the key. Try again."));
        QCOMPARE(secrets.lookup(passphraseAccount(sshd.path("locked"))), std::optional<QString>("correct horse"));

        // Kept, so not asked again.
        error = connectTo(*connect(s, sshd, asker, secrets));
        QVERIFY(!error.failed());
        QCOMPARE(asker.asked.size(), 3);

        // Typed without Remember: used, and not kept.
        MemorySecretStore other;
        asker.accept({"correct horse"}, false);
        error = connectTo(*connect(s, sshd, asker, other));
        QVERIFY(!error.failed());
        QCOMPARE(other.lookup(passphraseAccount(sshd.path("locked"))), std::nullopt);
    }

    void signsInThroughTheAgent() {
        Sshd sshd;
        const QString key = sshd.makeKey("agent_key", "only the agent knows");
        sshd.authorize(key);
        QVERIFY(sshd.start());
        const QString socket = sshd.path("agent.sock");
        QProcess agent;
        agent.start("ssh-agent", {"-D", "-a", socket});
        QVERIFY(agent.waitForStarted());
        QTRY_VERIFY(QFile::exists(socket));
        // ssh-add reads the passphrase from SSH_ASKPASS when it has no terminal.
        QFile askpass(sshd.path("askpass"));
        askpass.open(QIODevice::WriteOnly);
        askpass.write("#!/bin/sh\necho 'only the agent knows'\n");
        askpass.close();
        askpass.setPermissions(QFile::ReadOwner | QFile::ExeOwner);
        QProcess add;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("SSH_AUTH_SOCK", socket);
        env.insert("SSH_ASKPASS", askpass.fileName());
        env.insert("SSH_ASKPASS_REQUIRE", "force");
        env.insert("DISPLAY", ":0");
        add.setProcessEnvironment(env);
        add.start("ssh-add", {key});
        QVERIFY(add.waitForFinished());
        QCOMPARE(add.exitCode(), 0);

        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        const FsError error = connectTo(*connect(server(sshd), sshd, asker, secrets, socket));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        // Only the host key was asked about: the agent had the key unlocked.
        QCOMPARE(asker.asked.size(), 1);
        agent.terminate();
        agent.waitForFinished();
    }

    void readsTheSshConfig() {
        Sshd sshd;
        const QString key = sshd.makeKey("config_key");
        sshd.authorize(key);
        QVERIFY(sshd.start());
        QFile config(sshd.clientDir() + "/config");
        config.open(QIODevice::WriteOnly);
        config.write(QStringLiteral("Include config.d/*\n\nHost other\n  HostName 192.0.2.1\n\nHost staging\n  HostName 127.0.0.1\n  Port %1\n"
                                    "  User %2\n  IdentityFile %3\n\nHost *\n  ServerAliveInterval 30\n")
                         .arg(sshd.port())
                         .arg(Sshd::user(), key)
                         .toUtf8());
        config.close();
        // Included files count where the Include is; patterns aren't hosts.
        QDir(sshd.clientDir()).mkpath("config.d");
        QFile work(sshd.clientDir() + "/config.d/work");
        work.open(QIODevice::WriteOnly);
        work.write("Host db web-*\n  User deploy\n");
        work.close();
        QCOMPARE(sshConfigHosts(config.fileName()), QStringList({"db", "other", "staging"}));

        Server s;
        s.id = "alias";
        s.name = "Staging";
        s.host = "staging";
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        const FsError error = connectTo(*connect(s, sshd, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
    }

    void browsesAndChangesFolders() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);

        // The server's files are the test's own temporary folder.
        const QString root = sshd.path("site");
        QDir().mkpath(root + "/assets/img");
        QFile(root + "/assets/img/logo.png").open(QIODevice::WriteOnly);
        QFile index(root + "/index.html");
        index.open(QIODevice::WriteOnly);
        index.write(QByteArray(12000, 'x'));
        index.close();
        QFile(root + "/写真\nnotes.txt").open(QIODevice::WriteOnly);
        QFile::link(root + "/assets", root + "/latest");
        QFile::link(root + "/nowhere", root + "/broken");

        FileEntries entries;
        FsError error = list(*connection, root, entries);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(names(entries), QStringList({"assets", "broken", "index.html", "latest", "写真\nnotes.txt"}));
        for (const FileEntry &entry : entries) {
            if (entry.name == "index.html") {
                QCOMPARE(entry.size, 12000);
                QCOMPARE(entry.type, FileEntry::File);
                QVERIFY(qAbs(entry.modified - QFileInfo(index).lastModified().toMSecsSinceEpoch()) < 1000);
            } else if (entry.name == "latest") {
                QCOMPARE(entry.type, FileEntry::Link);
                QVERIFY(entry.linkToFolder);
                QCOMPARE(entry.linkTarget, root + "/assets");
            } else if (entry.name == "broken") {
                QVERIFY(!entry.linkToFolder);
            } else if (entry.name == "assets") {
                QCOMPARE(entry.type, FileEntry::Folder);
            }
        }

        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.makeFolder(root + "/new", t); });
        QVERIFY(!error.failed());
        QVERIFY(QFileInfo(root + "/new").isDir());
        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.makeFolder(root + "/new", t); });
        QCOMPARE(error.kind, FsError::Exists);

        // A rename never replaces what has the new name.
        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.rename(root + "/new", root + "/index.html", t); });
        QCOMPARE(error.kind, FsError::Exists);
        QCOMPARE(QFileInfo(root + "/index.html").size(), 12000);
        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.rename(root + "/new", root + "/renamed", t); });
        QVERIFY(!error.failed());
        QVERIFY(QFileInfo(root + "/renamed").isDir());

        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.setPermissions(root + "/index.html", 0640, t); });
        QVERIFY(!error.failed());
        QCOMPARE(QFileInfo(root + "/index.html").permissions() & 0x7777,
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser | QFileDevice::ReadGroup);

        auto entry = std::make_shared<FileEntry>();
        error = call(*connection, [root, entry](FileSystem &fs, const CancelToken &t) { return fs.stat(root + "/index.html", *entry, t); });
        QVERIFY(!error.failed());
        QCOMPARE(entry->mode, 0640u);
        QCOMPARE(entry->owner, "User " + QString::number(getuid()));
        QCOMPARE(entry->group, "group " + QString::number(getgid()));

        // Deleting a folder takes everything in it, and a link goes without
        // what it leads to.
        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.remove({root + "/latest", root + "/assets"}, t); });
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QVERIFY(!QFileInfo::exists(root + "/assets"));
        QVERIFY(!QFileInfo(root + "/latest").isSymLink());

        error = list(*connection, root + "/nothing-here", entries);
        QCOMPARE(error.kind, FsError::NotFound);
        QCOMPARE(error.message, "There's nothing at " + root + "/nothing-here on web-01. Check the path.");
    }

    // A server that stops answering mid-listing: leaving the folder must not
    // wait for libssh's timeout. The socket is shut after 2 s, and the next
    // listing connects again.
    void aCancelledListingOnAFrozenServerStopsAtOnce() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        SshSettings settings;
        settings.sshDir = sshd.clientDir();
        settings.identityAgent = sshd.clientDir() + "/no-agent";
        settings.timeoutSeconds = 60;
        const Server s = server(sshd);
        Prompter *prompter = &asker.prompter;
        Connection connection([s, settings, prompter, &secrets] { return std::make_unique<SftpFileSystem>(s, settings, prompter, &secrets); },
                              "frozen");
        const QString root = sshd.path("site");
        QDir().mkpath(root + "/a");
        FileEntries entries;
        QVERIFY(!list(connection, root, entries).failed());

        sshd.killSessions(SIGSTOP);
        std::optional<FsError> result;
        QObject context;
        const auto request = connection.list(&context, root, [](RequestId, const FileEntries &) {},
                                             [&](RequestId, const FsError &error) { result = error; });
        QTest::qWait(300);
        QVERIFY(!result);
        QElapsedTimer timer;
        timer.start();
        request.token.cancel();
        QTRY_VERIFY_WITH_TIMEOUT(result.has_value(), 5000);
        QVERIFY2(timer.elapsed() < 4000, qPrintable(QString::number(timer.elapsed())));
        QVERIFY(result->failed());

        sshd.killSessions(SIGKILL);
        sshd.killSessions(SIGCONT);
        QTRY_VERIFY(sshd.sessions().isEmpty());
        const FsError error = list(connection, root, entries);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(names(entries), QStringList({"a"}));
    }

    // ProxyJump from ~/.ssh/config, through a second sshd: the jump host's
    // key is asked about like any other, and its Port and User come from
    // the config (libssh alone would use 22 and this computer's user).
    void reachesAServerThroughAJumpHost() {
        Sshd target, jump;
        const QString key = target.makeKey("id_ed25519");
        target.authorize(key);
        jump.authorize(key);
        QVERIFY(target.start());
        QVERIFY(jump.start());
        QFile::copy(key, target.clientDir() + "/id_ed25519");
        QFile config(target.clientDir() + "/config");
        config.open(QIODevice::WriteOnly);
        config.write(QStringLiteral("Host bastion\n  HostName 127.0.0.1\n  Port %1\n  User %3\n  IdentityFile %4\n\n"
                                    "Host inside\n  HostName localhost\n  Port %2\n  User %3\n  IdentityFile %4\n  ProxyJump bastion\n")
                         .arg(jump.port())
                         .arg(target.port())
                         .arg(Sshd::user(), key)
                         .toUtf8());
        config.close();

        Server s;
        s.id = "inside";
        s.name = "inside";
        s.host = "inside";
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        asker.accept();
        auto through = connect(s, target, asker, secrets);
        FsError error = connectTo(*through);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.size(), 2);
        QCOMPARE(asker.asked[0].value("fingerprint").toString(), "ED25519 " + jump.fingerprint(jump.path("host_ed25519")));
        QCOMPARE(asker.asked[1].value("fingerprint").toString(), "ED25519 " + target.fingerprint(target.path("host_ed25519")));
        QVERIFY(!jump.sessions().isEmpty());
        through.reset();

        // Both known now. Then the jump host is set up again: refused, and
        // the reason names it.
        error = connectTo(*connect(s, target, asker, secrets));
        QVERIFY(!error.failed());
        QCOMPARE(asker.asked.size(), 2);
        jump.stop();
        QVERIFY(jump.start("host_ed25519_new"));
        error = connectTo(*connect(s, target, asker, secrets));
        QCOMPARE(error.kind, FsError::HostKeyChanged);
        QVERIFY(error.message.startsWith("127.0.0.1's host key has changed"));
        QCOMPARE(asker.asked.size(), 2);
    }

    void signsInWithAPasswordAndKeepsItOnlyWhenAsked() {
        FakeSshServer fake({});
        QVERIFY(fake.listening());
        Sshd client; // for its stand-in ~/.ssh only
        Asker asker;
        MemorySecretStore secrets;
        Server s = server(client, Server::Password);
        s.port = fake.port();

        asker.accept(); // the host key
        asker.accept({"wrong"});
        asker.accept({"hunter2"}, true);
        FsError error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.size(), 3);
        QCOMPARE(asker.asked[1].value("title").toString(), QString("Sign in to web-01"));
        QCOMPARE(asker.asked[1].value("fields").toList()[0].toMap().value("label").toString(), "Password for " + Sshd::user());
        QVERIFY(asker.asked[1].value("remember").toBool());
        QCOMPARE(asker.asked[2].value("message").toString(), QString("web-01 didn't accept that password. Try again."));
        QCOMPARE(secrets.lookup(s.passwordAccount()), std::optional<QString>("hunter2"));

        // From the keyring next time, without asking.
        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY(!error.failed());
        QCOMPARE(asker.asked.size(), 3);

        // A saved password the server no longer takes is asked for again,
        // and forgotten unless the new one is kept.
        secrets.store(s.passwordAccount(), {}, "old");
        asker.accept({"hunter2"}, false);
        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY(!error.failed());
        QCOMPARE(asker.asked.last().value("message").toString(), QString("web-01 didn't accept the saved password. Type it again."));
        QCOMPARE(secrets.lookup(s.passwordAccount()), std::nullopt);

        // Declined: no sign-in, and nothing more is tried.
        const int tried = fake.passwordsTried();
        asker.decline();
        error = connectTo(*connect(s, client, asker, secrets));
        QCOMPARE(error.kind, FsError::Cancelled);
        QCOMPARE(fake.passwordsTried(), tried);
    }

    // What is typed to sign in never shows up again: not in the error, its
    // details, Qt's log, or anything libssh writes to stderr.
    void aTypedPasswordIsNeverRepeated() {
        FakeSshServer fake({});
        QVERIFY(fake.listening());
        Sshd client;
        Asker asker;
        MemorySecretStore secrets;
        Server s = server(client, Server::Password);
        s.port = fake.port();

        static QStringList logged;
        logged.clear();
        const QtMessageHandler previous = qInstallMessageHandler(
            [](QtMsgType, const QMessageLogContext &, const QString &message) { logged << message; });
        QTemporaryFile stderrCopy;
        QVERIFY(stderrCopy.open());
        const int savedStderr = ::dup(2);
        ::dup2(stderrCopy.handle(), 2);
        QVERIFY(::write(2, "captured\n", 9) == 9);

        asker.accept();
        asker.accept({"pw-wrong-9q1z"});
        asker.accept({"pw-wrong-4k8m"});
        asker.decline();
        const FsError error = connectTo(*connect(s, client, asker, secrets));

        ::dup2(savedStderr, 2);
        ::close(savedStderr);
        qInstallMessageHandler(previous);
        QCOMPARE(error.kind, FsError::Cancelled);
        QCOMPARE(asker.asked.size(), 4);
        QCOMPARE(fake.passwordsTried(), 2);
        stderrCopy.seek(0);
        const QString written = QString::fromUtf8(stderrCopy.readAll());
        QVERIFY(written.startsWith("captured"));
        const QString everything = error.message + error.detail + logged.join('\n') + written;
        for (const QVariantMap &question : std::as_const(asker.asked))
            QVERIFY(!QJsonDocument(QJsonObject::fromVariantMap(question)).toJson().contains("pw-wrong"));
        QVERIFY2(!everything.contains("pw-wrong"), qPrintable(everything));
        QCOMPARE(secrets.lookup(s.passwordAccount()), std::nullopt);
    }

    void asksForTheSecondStepCode() {
        FakeSshServer fake({"hunter2", "424242", false});
        QVERIFY(fake.listening());
        Sshd client;
        Asker asker;
        MemorySecretStore secrets;
        Server s = server(client, Server::Password);
        s.port = fake.port();
        secrets.store(s.passwordAccount(), {}, "hunter2");

        asker.accept(); // the host key
        asker.accept({"000000"});
        FsError error = connectTo(*connect(s, client, asker, secrets));
        QCOMPARE(error.kind, FsError::AuthFailed);
        QCOMPARE(error.message, QString("web-01 didn't accept what you typed. Try again."));
        const QVariantMap code = asker.asked.last();
        QCOMPARE(code.value("title").toString(), QString("Two-step verification"));
        QCOMPARE(code.value("message").toString(), QString("Open your authenticator app."));
        const QVariantList fields = code.value("fields").toList();
        QCOMPARE(fields.size(), 1);
        QCOMPARE(fields[0].toMap().value("label").toString(), QString("Verification code"));
        QVERIFY(fields[0].toMap().value("hidden").toBool());
        // A code is never offered to the keyring.
        QVERIFY(!code.value("remember").toBool());

        asker.accept({"424242"});
        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(fake.codesTried(), 2);
    }

    void answersAnInteractivePasswordPromptAsAPassword() {
        FakeSshServer fake({"hunter2", {}, true});
        QVERIFY(fake.listening());
        Sshd client;
        Asker asker;
        MemorySecretStore secrets;
        Server s = server(client, Server::Password);
        s.port = fake.port();

        // Asked as a password, with Remember, though the server asked
        // through keyboard-interactive.
        asker.accept();
        asker.accept({"hunter2"}, true);
        FsError error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(asker.asked.last().value("title").toString(), QString("Sign in to web-01"));
        QCOMPARE(secrets.lookup(s.passwordAccount()), std::optional<QString>("hunter2"));

        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY(!error.failed());
        QCOMPARE(asker.asked.size(), 2);
    }

    void aDroppedConnectionIsListedAgainOnANewOne() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        const QString root = sshd.path("site");
        QDir().mkpath(root + "/a");
        FileEntries entries;
        QVERIFY(!list(*connection, root, entries).failed());

        // The network drops: the next listing connects again by itself.
        QVERIFY(!sshd.sessions().isEmpty());
        sshd.killSessions();
        QTRY_VERIFY(sshd.sessions().isEmpty());
        FsError error = list(*connection, root, entries);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(names(entries), QStringList({"a"}));
        QVERIFY(!sshd.sessions().isEmpty());

        // A change is never made twice: after a drop it says so instead.
        sshd.killSessions();
        QTRY_VERIFY(sshd.sessions().isEmpty());
        error = call(*connection, [root](FileSystem &fs, const CancelToken &t) { return fs.makeFolder(root + "/b", t); });
        QCOMPARE(error.kind, FsError::Network);
        QCOMPARE(error.message, QString("The connection to web-01 dropped. Check your connection, then try again."));
        QVERIFY(error.retryable);

        // The server gone altogether, then back.
        sshd.stop();
        error = list(*connection, root, entries);
        QCOMPARE(error.kind, FsError::Network);
        QCOMPARE(error.message, QString("127.0.0.1 refused the connection. Check the port, and that its SSH server is running."));
        QVERIFY(sshd.start());
        error = list(*connection, root, entries);
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
    }
};

int main(int argc, char **argv) {
    ssh_init();
    std::signal(SIGPIPE, SIG_IGN);
    QGuiApplication app(argc, argv);
    SftpTests tests;
    const int result = QTest::qExec(&tests, argc, argv);
    ssh_finalize();
    return result;
}

#include "sftp_tests.moc"
