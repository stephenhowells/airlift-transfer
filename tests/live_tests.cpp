// Checks Airlift against real servers, which bin/test can't assume exist.
// Each service runs only when its variables are set, and at least one must
// be, or a green run proves nothing:
//
//   AIRLIFT_LIVE_SFTP=user@host[:port]      signs in as Airlift does (agent,
//                                           ~/.ssh keys and config); the host
//                                           must already be in known_hosts
//   AIRLIFT_LIVE_FTP=user@host[:port]       with AIRLIFT_LIVE_FTP_PASSWORD;
//                                           AIRLIFT_LIVE_FTP_TLS=explicit (the
//                                           default), implicit or none; and
//                                           AIRLIFT_LIVE_FTP_PIN=sha256//… for
//                                           a certificate no CA signed
//   AIRLIFT_LIVE_S3_BUCKET, AIRLIFT_LIVE_S3_REGION,
//   AIRLIFT_LIVE_S3_ACCESS_KEY, AIRLIFT_LIVE_S3_SECRET_KEY
//                                           and AIRLIFT_LIVE_S3_ENDPOINT for a
//                                           service other than AWS (MinIO)
//   AIRLIFT_LIVE_R2_ACCOUNT, AIRLIFT_LIVE_R2_BUCKET,
//   AIRLIFT_LIVE_R2_ACCESS_KEY, AIRLIFT_LIVE_R2_SECRET_KEY
//
// AIRLIFT_LIVE_SFTP_FOLDER and AIRLIFT_LIVE_FTP_FOLDER choose where on the
// server to work (the home folder otherwise). Everything happens inside a
// new folder named airlift-live-<random>, which is deleted at the end, pass
// or fail; nothing outside it is read or written.
//
//   build/airlift_live_tests

#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QtTest>

#include "ftpfilesystem.h"
#include "localfilesystem.h"
#include "processsetup.h"
#include "s3filesystem.h"
#include "secretstore.h"
#include "sftpfilesystem.h"
#include "synchelpers.h"
#include "transfer.h"

class LiveTests : public QObject {
    Q_OBJECT

    MemorySecretStore m_secrets;

    static QString env(const char *name) { return qEnvironmentVariable(name); }

    // "user@host:port" into a server of `protocol`.
    static Server address(Server::Protocol protocol, const QString &text) {
        Server s;
        s.id = "live";
        s.protocol = protocol;
        const QUrl url(QStringLiteral("x://") + text);
        s.user = url.userName();
        s.host = url.host();
        s.port = url.port(0);
        s.name = s.host;
        return s;
    }

    // A folder on this computer like a small website, with a file large
    // enough to go in several parts (S3 multipart, SFTP's two channels).
    static QByteArray makeTree(const QString &here) {
        QDir().mkpath(here + "/docs");
        const qint64 t = QDateTime::currentMSecsSinceEpoch() - 3600000;
        writeAt(here + "/index.html", "<h1>Airlift</h1>\n", t);
        writeAt(here + "/docs/日本語 notes.md", "# メモ\n", t);
        QByteArray big(24 * 1000 * 1000, Qt::Uninitialized);
        QRandomGenerator::global()->fillRange(reinterpret_cast<quint32 *>(big.data()), big.size() / 4);
        writeAt(here + "/big.bin", big, t);
        return big;
    }

    // Sends the tree into a new folder under `folder`, compares again (and
    // finds nothing left to do), renames a file, reads the large one back
    // byte for byte, then deletes the folder and checks it is gone.
    void roundTrip(FileSystem &fs, const QString &folder) {
        const CancelToken token;
        const FsError connected = fs.connect(token);
        QVERIFY2(!connected.failed(), qPrintable(connected.message + " / " + connected.detail));
        const QString base = folder.isEmpty() ? fs.home() : folder;
        const QString prefix = Paths::join(base, "airlift-live-" + QUuid::createUuid().toString(QUuid::Id128).left(12));
        qInfo("Working in %s", qPrintable(prefix));

        exercise(fs, prefix);

        // Whatever happened, the folder goes.
        const FsError removed = fs.remove({prefix}, token);
        FileEntry gone;
        const FsError looked = fs.stat(prefix, gone, token);
        QVERIFY2(!removed.failed() || removed.kind == FsError::NotFound, qPrintable(removed.message + " / " + removed.detail));
        QVERIFY2(looked.kind == FsError::NotFound, qPrintable(prefix + " is still there: " + looked.message));
    }

    void exercise(FileSystem &fs, const QString &prefix) {
        const CancelToken token;
        QTemporaryDir dir;
        const QString here = dir.filePath("site");
        const QByteArray big = makeTree(here);

        // A sync compares two folders that are there, as the panes show them.
        const FsError made = fs.makeFolder(prefix, token);
        QVERIFY2(!made.failed(), qPrintable(made.message + " / " + made.detail));
        const SyncRound round = syncRound(fs, here, prefix);
        QVERIFY2(!round.error.failed(), qPrintable(round.error.message + " / " + round.error.detail));
        QCOMPARE(round.first, QStringList({"New big.bin", "New docs", "New docs/日本語 notes.md", "New index.html"}));
        QVERIFY2(!round.prepared.error.failed(), qPrintable(round.prepared.error.message));
        QVERIFY2(round.failures.isEmpty(), qPrintable(round.failures.join('\n')));
        QVERIFY2(round.second.isEmpty(), qPrintable(round.second.join('\n')));

        const FsError renamed = fs.rename(Paths::join(prefix, "index.html"), Paths::join(prefix, "home.html"), token);
        QVERIFY2(!renamed.failed(), qPrintable(renamed.message + " / " + renamed.detail));
        FileEntry entry;
        const FsError looked = fs.stat(Paths::join(prefix, "home.html"), entry, token);
        QVERIFY2(!looked.failed(), qPrintable(looked.message));
        QCOMPARE(entry.size, qint64(17));

        LocalFileSystem local;
        TransferPlan back;
        back.id = QUuid::createUuid().toString(QUuid::Id128);
        back.sourcePath = Paths::join(prefix, "big.bin");
        back.destPath = dir.filePath("big-back.bin");
        TransferProgress progress;
        const TransferOutcome out = runTransfer(
            fs, local, back, progress, [](const QString &, const QString &, qint64, qint64, qint64, const QString &) {}, token);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QFile copy(back.destPath);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QVERIFY2(copy.readAll() == big, "the large file came back different");
    }

private slots:
    void initTestCase() {
        const bool any = !env("AIRLIFT_LIVE_SFTP").isEmpty() || !env("AIRLIFT_LIVE_FTP").isEmpty()
                      || !env("AIRLIFT_LIVE_S3_BUCKET").isEmpty() || !env("AIRLIFT_LIVE_R2_BUCKET").isEmpty();
        QVERIFY2(any, "set AIRLIFT_LIVE_SFTP, AIRLIFT_LIVE_FTP, AIRLIFT_LIVE_S3_BUCKET or AIRLIFT_LIVE_R2_BUCKET (see the file's header)");
    }

    void sendsToAnSftpServerAndBack() {
        if (env("AIRLIFT_LIVE_SFTP").isEmpty())
            QSKIP("AIRLIFT_LIVE_SFTP isn't set");
        // The person's own agent, keys, config and known_hosts, as the app
        // uses them; no prompter, so an unknown host fails rather than asks.
        SftpFileSystem fs(address(Server::Sftp, env("AIRLIFT_LIVE_SFTP")), SshSettings(), nullptr, &m_secrets);
        roundTrip(fs, env("AIRLIFT_LIVE_SFTP_FOLDER"));
    }

    void sendsToAnFtpServerAndBack() {
        if (env("AIRLIFT_LIVE_FTP").isEmpty())
            QSKIP("AIRLIFT_LIVE_FTP isn't set");
        Server s = address(Server::Ftp, env("AIRLIFT_LIVE_FTP"));
        s.signIn = Server::Password;
        const QString tls = env("AIRLIFT_LIVE_FTP_TLS");
        s.tls = tls == "implicit" ? Server::ImplicitTls : tls == "none" ? Server::NoTls : Server::ExplicitTls;
        s.pin = env("AIRLIFT_LIVE_FTP_PIN");
        m_secrets.store(s.passwordAccount(), "live", env("AIRLIFT_LIVE_FTP_PASSWORD"));
        FtpFileSystem fs(s, nullptr, &m_secrets);
        roundTrip(fs, env("AIRLIFT_LIVE_FTP_FOLDER"));
    }

    void sendsToAnS3BucketAndBack() {
        if (env("AIRLIFT_LIVE_S3_BUCKET").isEmpty())
            QSKIP("AIRLIFT_LIVE_S3_BUCKET isn't set");
        Server s;
        s.id = "live-s3";
        s.protocol = Server::S3;
        s.bucket = env("AIRLIFT_LIVE_S3_BUCKET");
        s.region = env("AIRLIFT_LIVE_S3_REGION");
        s.accessKey = env("AIRLIFT_LIVE_S3_ACCESS_KEY");
        s.endpoint = env("AIRLIFT_LIVE_S3_ENDPOINT");
        s.pathStyle = !s.endpoint.isEmpty();
        m_secrets.store(s.secretAccount(), "live", env("AIRLIFT_LIVE_S3_SECRET_KEY"));
        S3FileSystem fs(s, nullptr, &m_secrets);
        roundTrip(fs, "/" + s.bucket);
    }

    void sendsToAnR2BucketAndBack() {
        if (env("AIRLIFT_LIVE_R2_BUCKET").isEmpty())
            QSKIP("AIRLIFT_LIVE_R2_BUCKET isn't set");
        Server s;
        s.id = "live-r2";
        s.protocol = Server::R2;
        s.account = env("AIRLIFT_LIVE_R2_ACCOUNT");
        s.bucket = env("AIRLIFT_LIVE_R2_BUCKET");
        s.accessKey = env("AIRLIFT_LIVE_R2_ACCESS_KEY");
        m_secrets.store(s.secretAccount(), "live", env("AIRLIFT_LIVE_R2_SECRET_KEY"));
        S3FileSystem fs(s, nullptr, &m_secrets);
        roundTrip(fs, "/" + s.bucket);
    }
};

int main(int argc, char *argv[]) {
    const ProcessSetup setup;
    QCoreApplication app(argc, argv);
    LiveTests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests, argc, argv);
}
#include "live_tests.moc"
