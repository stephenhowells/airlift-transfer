// The fake server needs libssh's server half of sftp.h, and its message
// API, which 0.11 marks deprecated but still needs for keyboard-interactive.
#define WITH_SERVER 1
#define SSH_SUPPRESS_DEPRECATED 1

#include <QCryptographicHash>
#include <QGuiApplication>
#include <QProcess>
#include <QSignalSpy>
#include <QTcpServer>
#include <QtTest>

#include <libssh/libssh.h>



#include "connection.h"
#include "processsetup.h"
#include "prompter.h"
#include "secretstore.h"
#include "sftpfilesystem.h"
#include "localfilesystem.h"
#include "transfer.h"
#include "fakesshserver.h"
#include "sshd.h"
#include "synchelpers.h"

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

QByteArray noise(qint64 size, quint32 seed) {
    QByteArray bytes(size, Qt::Uninitialized);
    quint32 x = seed * 2654435761u + 1;
    for (qint64 i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        bytes[i] = char(x);
    }
    return bytes;
}

QByteArray sha256(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return hash.result().toHex();
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(bytes);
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

    // Sends one file between this computer and the server on the
    // connection's thread. `up` sends local to remote. `stopAt` stops the
    // token (suspending or cancelling) at the first checkpoint past it;
    // `onCheckpoint` runs there too.
    struct Send {
        TransferPlan plan;
        bool up = true;
        qint64 stopAt = -1;
        bool suspend = true;
        std::function<void()> onCheckpoint;
    };
    TransferOutcome send(Connection &connection, Send &job, int timeoutMs = 60000) {
        auto out = std::make_shared<TransferOutcome>();
        auto plan = std::make_shared<TransferPlan>(job.plan);
        const bool up = job.up, suspend = job.suspend;
        const qint64 stopAt = job.stopAt;
        const auto onCheckpoint = job.onCheckpoint;
        call(
            connection,
            [=](FileSystem &remote, const CancelToken &token) {
                LocalFileSystem local;
                TransferProgress progress;
                const auto sink = [&](const QString &, const QString &partial, qint64 landed, qint64 size, qint64 modified,
                                const QString &version) {
                    plan->partial = partial;
                    plan->checkpoint = landed;
                    plan->size = size;
                    plan->modified = modified;
                    plan->version = version;
                    if (stopAt >= 0 && landed > stopAt) {
                        if (onCheckpoint)
                            onCheckpoint();
                        suspend ? token.suspend() : token.cancel();
                    }
                };
                *out = up ? runTransfer(local, remote, *plan, progress, sink, token)
                          : runTransfer(remote, local, *plan, progress, sink, token);
                return out->error;
            },
            timeoutMs);
        job.plan = *plan;
        return *out;
    }

private slots:
    // A sync to a server sends what's new and changed, keeping each file's
    // modified time, deletes what is only there, folders with what is in
    // them, and leaves nothing for a second comparison to find.
    void aSyncToAServerLeavesNothingToDo() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        QTemporaryDir dir;
        const QString here = dir.filePath("site"), there = sshd.path("www");
        const qint64 t = QDateTime::currentMSecsSinceEpoch() - 3600000;
        QDir().mkpath(here + "/images");
        QDir().mkpath(there + "/old/drafts");
        QVERIFY(writeAt(here + "/index.html", "<h1>new</h1>", t + 60000));
        QVERIFY(writeAt(there + "/index.html", "<h1>old</h1>", t));
        QVERIFY(writeAt(here + "/images/logo.png", "png", t));
        QVERIFY(writeAt(here + "/same.txt", "same", t));
        QVERIFY(writeAt(there + "/same.txt", "same", t));
        QVERIFY(writeAt(there + "/stale.txt", "stale", t));
        QVERIFY(writeAt(there + "/old/drafts/a.md", "draft", t));
        SyncRound round;
        QVERIFY(!call(*connection, [&](FileSystem &remote, const CancelToken &) {
                    round = syncRound(remote, here, there);
                    return round.error;
                }).failed());
        QCOMPARE(round.first, QStringList({"New images", "New images/logo.png", "Changed index.html", "Extra old, 2 inside",
                                           "Extra stale.txt"}));
        QVERIFY2(!round.prepared.error.failed(), qPrintable(round.prepared.error.message));
        QCOMPARE(round.prepared.removed, 4);
        QVERIFY2(round.failures.isEmpty(), qPrintable(round.failures.join('\n')));
        QVERIFY2(round.second.isEmpty(), qPrintable(round.second.join('\n')));
        QFile index(there + "/index.html");
        QVERIFY(index.open(QIODevice::ReadOnly));
        QCOMPARE(index.readAll(), QByteArray("<h1>new</h1>"));
        QVERIFY(QFile::exists(there + "/images/logo.png"));
        QVERIFY(!QFile::exists(there + "/old") && !QFile::exists(there + "/stale.txt"));
    }

    // Up and down through a partial, carrying on after a stop from what
    // the server acknowledged, and a cancelled Replace that leaves the
    // server's file as it was.
    void sendsFilesBothWaysAndCarriesOn() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        const QString remote = sshd.path("site"), local = sshd.path("local");
        QDir().mkpath(remote);
        QDir().mkpath(local);
        writeFile(local + "/hero.mp4", noise(160 << 20, 7));

        Send up;
        up.plan.id = "u1";
        up.plan.sourcePath = local + "/hero.mp4";
        up.plan.destPath = remote + "/hero.mp4";
        up.stopAt = 0;
        TransferOutcome out = send(*connection, up);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        QVERIFY(out.checkpoint > 0 && out.checkpoint < (160 << 20));
        QVERIFY(QFile::exists(remote + "/" + out.partial));
        QVERIFY(!QFile::exists(remote + "/hero.mp4"));
        const qint64 landed = out.checkpoint;
        up.stopAt = -1;
        out = send(*connection, up);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QCOMPARE(out.resumedFrom, landed);
        QCOMPARE(sha256(remote + "/hero.mp4"), sha256(local + "/hero.mp4"));
        QCOMPARE(QFileInfo(remote + "/hero.mp4").lastModified().toSecsSinceEpoch(),
                 QFileInfo(local + "/hero.mp4").lastModified().toSecsSinceEpoch());
        QCOMPARE(QDir(remote).entryList(QDir::Files | QDir::Hidden), QStringList({"hero.mp4"}));

        Send down;
        down.up = false;
        down.plan.id = "d1";
        down.plan.sourcePath = remote + "/hero.mp4";
        down.plan.destPath = local + "/back.mp4";
        down.stopAt = 0;
        out = send(*connection, down);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        down.stopAt = -1;
        out = send(*connection, down);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QVERIFY(out.resumedFrom > 0);
        QCOMPARE(sha256(local + "/back.mp4"), sha256(local + "/hero.mp4"));
        // OpenSSH offers no checksum, and the details say so.
        QVERIFY2(out.notes.join(" ").contains("Checked by size only"), qPrintable(out.notes.join(" ")));

        writeFile(remote + "/old.mp4", "the old one\n");
        Send replace;
        replace.plan.id = "r1";
        replace.plan.sourcePath = local + "/hero.mp4";
        replace.plan.destPath = remote + "/old.mp4";
        replace.plan.conflict = ConflictChoice::Replace;
        replace.stopAt = 0;
        replace.suspend = false;
        out = send(*connection, replace);
        QCOMPARE(out.error.kind, FsError::Cancelled);
        QFile kept(remote + "/old.mp4");
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("the old one\n"));
        QCOMPARE(QDir(remote).entryList(QDir::Files | QDir::Hidden), QStringList({"hero.mp4", "old.mp4"}));

        // Keep both beside a taken name on the server.
        replace.plan.conflict = ConflictChoice::KeepBoth;
        replace.stopAt = -1;
        out = send(*connection, replace);
        QCOMPARE(out.result, TransferOutcome::Done);
        QCOMPARE(out.finalPath, remote + "/old (2).mp4");
    }

    // A refused connection fails the transfer, to be tried again; it never
    // cancels it, which would drop it from the queue and the journal.
    void aRefusedConnectionFailsTheTransferInsteadOfCancellingIt() {
        Sshd sshd;
        QTcpServer closed;
        QVERIFY(closed.listen(QHostAddress::LocalHost));
        Server s = server(sshd);
        s.port = closed.serverPort();
        closed.close();
        Asker asker;
        MemorySecretStore secrets;
        auto connection = connect(s, sshd, asker, secrets);
        const QString local = sshd.path("local");
        QDir().mkpath(local);
        Send down;
        down.up = false;
        down.plan.id = "r1";
        down.plan.sourcePath = "/srv/site/index.html";
        down.plan.destPath = local + "/index.html";
        const TransferOutcome out = send(*connection, down);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY2(out.error.kind != FsError::Cancelled && out.error.retryable, qPrintable(out.error.message));
    }

    // The connection drops partway through an upload: the failure says a
    // retry can help, keeps what landed, and the next go carries on.
    void aDroppedUploadCarriesOnWhereItLanded() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        const QString remote = sshd.path("site"), local = sshd.path("local");
        QDir().mkpath(remote);
        QDir().mkpath(local);
        writeFile(local + "/backup.tar", noise(160 << 20, 9));

        Send up;
        up.plan.id = "x1";
        up.plan.sourcePath = local + "/backup.tar";
        up.plan.destPath = remote + "/backup.tar";
        Sshd *server = &sshd;
        bool dropped = false;
        up.stopAt = 0;
        up.suspend = true;
        // Dropped at the first checkpoint, before the stop takes effect.
        up.onCheckpoint = [server, &dropped] {
            if (!dropped)
                server->killSessions();
            dropped = true;
        };
        TransferOutcome out = send(*connection, up);
        QVERIFY(dropped);
        QVERIFY(!out.partial.isEmpty());
        QVERIFY(out.checkpoint > 0);
        up.stopAt = -1;
        up.onCheckpoint = {};
        out = send(*connection, up);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QVERIFY(out.resumedFrom > 0);
        QCOMPARE(sha256(remote + "/backup.tar"), sha256(local + "/backup.tar"));
    }

    // An earlier try that made its partial but lost the answer (the
    // connection dropped) leaves it behind; the next try starts it over
    // instead of failing because it exists.
    void aPartialLeftByALostAnswerIsStartedOver() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        const QString remote = sshd.path("site"), local = sshd.path("local");
        QDir().mkpath(remote);
        QDir().mkpath(local);
        writeFile(local + "/notes.txt", "the new notes\n");
        writeFile(remote + "/" + partialName("notes.txt", "p1"), "left from the lost try, and longer\n");
        Send up;
        up.plan.id = "p1";
        up.plan.sourcePath = local + "/notes.txt";
        up.plan.destPath = remote + "/notes.txt";
        const TransferOutcome out = send(*connection, up);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QCOMPARE(sha256(remote + "/notes.txt"), sha256(local + "/notes.txt"));
        QCOMPARE(QDir(remote).entryList(QDir::Files | QDir::Hidden), QStringList({"notes.txt"}));
    }

    // The same for a download, whose reads in flight when the connection
    // drops are freed, not leaked (LeakSanitizer catches that).
    void aDroppedDownloadCarriesOnWhereItLanded() {
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(server(sshd), sshd, asker, secrets);
        const QString remote = sshd.path("site"), local = sshd.path("local");
        QDir().mkpath(remote);
        QDir().mkpath(local);
        writeFile(remote + "/backup.tar", noise(160 << 20, 10));

        Send down;
        down.up = false;
        down.plan.id = "x2";
        down.plan.sourcePath = remote + "/backup.tar";
        down.plan.destPath = local + "/backup.tar";
        Sshd *server = &sshd;
        bool dropped = false;
        down.stopAt = 0;
        down.suspend = true;
        down.onCheckpoint = [server, &dropped] {
            if (!dropped)
                server->killSessions();
            dropped = true;
        };
        TransferOutcome out = send(*connection, down);
        QVERIFY(dropped);
        QVERIFY(!out.partial.isEmpty());
        QVERIFY(out.checkpoint > 0);
        down.stopAt = -1;
        down.onCheckpoint = {};
        out = send(*connection, down);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QVERIFY(out.resumedFrom > 0);
        QCOMPARE(sha256(local + "/backup.tar"), sha256(remote + "/backup.tar"));
    }

    // A large download reads over a second channel; a server that allows
    // one channel per connection still gets the whole file, over one.
    void aServerWithOneChannelStillSendsLargeFiles() {
        for (const QString &extra : {QString(), QString("MaxSessions 1\n")}) {
            Sshd sshd;
            sshd.authorize(sshd.makeKey("id_ed25519"));
            QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
            QVERIFY(sshd.start("host_ed25519", extra));
            Asker asker;
            MemorySecretStore secrets;
            asker.accept();
            auto connection = connect(server(sshd), sshd, asker, secrets);
            const QString remote = sshd.path("site"), local = sshd.path("local");
            QDir().mkpath(remote);
            QDir().mkpath(local);
            // Not a whole number of reads, so the last answer is short.
            writeFile(remote + "/archive.tar", noise((48 << 20) + 12345, 9));
            Send down;
            down.up = false;
            down.plan.id = "d9";
            down.plan.sourcePath = remote + "/archive.tar";
            down.plan.destPath = local + "/archive.tar";
            const TransferOutcome out = send(*connection, down);
            QVERIFY2(out.result == TransferOutcome::Done, qPrintable(extra + out.error.message + " / " + out.error.detail));
            QCOMPARE(sha256(local + "/archive.tar"), sha256(remote + "/archive.tar"));
        }
    }

    // Brief, phase 3: at least 80% of OpenSSH's sftp on the same link,
    // both with the cipher Airlift prefers. Slow, so only with
    // AIRLIFT_BENCH=1 (AIRLIFT_BENCH_MB sets the size, 512 by default).
    void sendsAsFastAsOpenSsh() {
        if (!qEnvironmentVariableIsSet("AIRLIFT_BENCH"))
            QSKIP("Set AIRLIFT_BENCH=1 to measure throughput.");
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        QVERIFY(sshd.start());
        // AIRLIFT_BENCH_DELAY_MS puts a round trip between both clients and
        // the server, as a distant one has.
        Server target = server(sshd);
        QProcess proxy;
        if (qEnvironmentVariableIsSet("AIRLIFT_BENCH_DELAY_MS")) {
            proxy.start("python3", {"-I", QFINDTESTDATA("tests/delay_proxy.py"), QString::number(sshd.port()),
                                    qEnvironmentVariable("AIRLIFT_BENCH_DELAY_MS")});
            QVERIFY(proxy.waitForReadyRead(5000));
            target.port = proxy.readLine().trimmed().toInt();
            QVERIFY(target.port > 0);
        }
        Asker asker;
        MemorySecretStore secrets;
        asker.accept();
        auto connection = connect(target, sshd, asker, secrets);
        const QString remote = sshd.path("site"), local = sshd.path("local");
        QDir().mkpath(remote);
        QDir().mkpath(local);
        const qint64 size = qint64(qEnvironmentVariableIntValue("AIRLIFT_BENCH_MB") ?: 512) << 20;
        writeFile(local + "/big.bin", noise(size, 11));
        connectTo(*connection);

        const auto openssh = [&](const QString &command) {
            QFile batch(sshd.path("batch"));
            if (!batch.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return qint64(-1);
            batch.write(command.toUtf8());
            batch.close();
            QElapsedTimer timer;
            timer.start();
            const int rc = QProcess::execute("sftp", {"-q", "-b", sshd.path("batch"), "-P", QString::number(target.port),
                                                      "-i", sshd.path("id_ed25519"), "-c", "aes128-gcm@openssh.com", "-o", "StrictHostKeyChecking=no",
                                                      "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
                                                      Sshd::user() + "@127.0.0.1"});
            return rc == 0 ? timer.elapsed() : -1;
        };
        const auto ours = [&](bool up, const QString &from, const QString &to) {
            Send job;
            job.up = up;
            job.plan.id = QString::number(QDateTime::currentMSecsSinceEpoch());
            job.plan.sourcePath = from;
            job.plan.destPath = to;
            QElapsedTimer timer;
            timer.start();
            const TransferOutcome out = send(*connection, job, 600000);
            return out.result == TransferOutcome::Done ? timer.elapsed() : -1;
        };
        const double mb = double(size) / (1 << 20);
        // Best of three each, alternating, so a busy moment counts against neither.
        qint64 sshUp = LLONG_MAX, ourUp = LLONG_MAX, sshDown = LLONG_MAX, ourDown = LLONG_MAX;
        for (int i = 0; i < 3; ++i) {
            QFile::remove(remote + "/ssh.bin");
            QFile::remove(remote + "/ours.bin");
            QFile::remove(local + "/ssh-back.bin");
            QFile::remove(local + "/ours-back.bin");
            sshUp = std::min(sshUp, openssh(QStringLiteral("put %1/big.bin %2/ssh.bin\n").arg(local, remote)));
            ourUp = std::min(ourUp, ours(true, local + "/big.bin", remote + "/ours.bin"));
            sshDown = std::min(sshDown, openssh(QStringLiteral("get %1/ssh.bin %2/ssh-back.bin\n").arg(remote, local)));
            ourDown = std::min(ourDown, ours(false, remote + "/ours.bin", local + "/ours-back.bin"));
        }
        QVERIFY(sshUp > 0 && ourUp > 0 && sshDown > 0 && ourDown > 0);
        qInfo("upload:   OpenSSH %.0f MB/s, Airlift %.0f MB/s (%.0f%%)", mb * 1000 / sshUp, mb * 1000 / ourUp, 100.0 * sshUp / ourUp);
        qInfo("download: OpenSSH %.0f MB/s, Airlift %.0f MB/s (%.0f%%)", mb * 1000 / sshDown, mb * 1000 / ourDown,
              100.0 * sshDown / ourDown);
        QCOMPARE(sha256(local + "/ours-back.bin"), sha256(local + "/big.bin"));
        QVERIFY(double(sshUp) / ourUp >= 0.8);
        QVERIFY(double(sshDown) / ourDown >= 0.8);
    }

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
        QVERIFY(askpass.open(QIODevice::WriteOnly));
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
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write(QStringLiteral("Include config.d/*\n\nHost other\n  HostName 192.0.2.1\n\nHost staging\n  HostName 127.0.0.1\n  Port %1\n"
                                    "  User %2\n  IdentityFile %3\n\nHost *\n  ServerAliveInterval 30\n")
                         .arg(sshd.port())
                         .arg(Sshd::user(), key)
                         .toUtf8());
        config.close();
        // Included files count where the Include is; patterns aren't hosts.
        QDir(sshd.clientDir()).mkpath("config.d");
        QFile work(sshd.clientDir() + "/config.d/work");
        QVERIFY(work.open(QIODevice::WriteOnly));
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
        QVERIFY(QFile(root + "/assets/img/logo.png").open(QIODevice::WriteOnly));
        QFile index(root + "/index.html");
        QVERIFY(index.open(QIODevice::WriteOnly));
        index.write(QByteArray(12000, 'x'));
        index.close();
        QVERIFY(QFile(root + "/写真\nnotes.txt").open(QIODevice::WriteOnly));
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
        QVERIFY(config.open(QIODevice::WriteOnly));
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

    // A password typed in the server form reaches the keyring only once
    // the server takes it; one it refuses never gets there.
    void aFormPasswordIsKeptOnlyOnceTheServerTakesIt() {
        FakeSshServer fake({});
        QVERIFY(fake.listening());
        Sshd client;
        Asker asker;
        auto keyring = std::make_shared<MemorySecretStore>();
        QueuedSecretStore secrets(keyring);
        Server s = server(client, Server::Password);
        s.port = fake.port();
        const QString account = s.passwordAccount();

        secrets.hold(account, "Airlift: web-01", "wrong");
        asker.accept(); // the host key
        asker.decline(); // asked again once the server refuses it
        FsError error = connectTo(*connect(s, client, asker, secrets));
        QCOMPARE(error.kind, FsError::Cancelled);
        QCOMPARE(keyring->lookup(account), std::nullopt);

        secrets.hold(account, "Airlift: web-01", "hunter2");
        // Held, it isn't in the keyring yet, but signing in finds it.
        QCOMPARE(keyring->lookup(account), std::nullopt);
        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY2(!error.failed(), qPrintable(error.message + " / " + error.detail));
        QCOMPARE(keyring->lookup(account), std::optional<QString>("hunter2"));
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

        // A saved password the server no longer takes is forgotten, not
        // tried again on every reconnect.
        secrets.store(s.passwordAccount(), {}, "old");
        asker.decline();
        error = connectTo(*connect(s, client, asker, secrets));
        QVERIFY(error.failed());
        QCOMPARE(secrets.lookup(s.passwordAccount()), std::nullopt);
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
    const ProcessSetup setup;
    QGuiApplication app(argc, argv);
    SftpTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "sftp_tests.moc"
