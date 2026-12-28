#include <QCryptographicHash>
#include <QtTest>

#include "connection.h"
#include "fakeftp.h"
#include "synchelpers.h"
#include "ftpfilesystem.h"
#include "ftplisting.h"
#include "localfilesystem.h"
#include "processsetup.h"
#include "prompter.h"
#include "secretstore.h"
#include "transfer.h"

namespace {

const QDateTime Captured(QDate(2026, 12, 25), QTime(20, 15), QTimeZone::UTC);

qint64 utc(int y, int mo, int d, int h = 0, int mi = 0, int s = 0) {
    return QDateTime(QDate(y, mo, d), QTime(h, mi, s), QTimeZone::UTC).toMSecsSinceEpoch();
}

struct CollectingSink : ListSink {
    FileEntries entries;
    void add(const FileEntries &chunk) override { entries += chunk; }
};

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

QByteArray sha256(const QByteArray &bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(bytes);
}

TransferPlan plan(const QString &id, const QString &source, const QString &dest) {
    TransferPlan plan;
    plan.id = id;
    plan.sourcePath = source;
    plan.destPath = dest;
    return plan;
}

QByteArray readListing(const QString &name) {
    QFile file(QFINDTESTDATA("tests/listings/" + name));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A whole listing through the line splitter, in uneven chunks as a data
// connection delivers it.
QHash<QString, FileEntry> parseAll(const QByteArray &bytes, bool mlsd) {
    QHash<QString, FileEntry> entries;
    FtpListing::Lines lines;
    QList<QByteArray> all;
    for (qsizetype at = 0; at < bytes.size(); at += 37)
        all += lines.add(QByteArrayView(bytes).mid(at, 37));
    if (const QByteArray last = lines.rest(); !last.isEmpty())
        all << last;
    for (const QByteArray &line : std::as_const(all)) {
        FileEntry entry;
        if (mlsd ? FtpListing::parseMlsd(line, entry) : FtpListing::parseList(line, entry, Captured))
            entries.insert(entry.name, entry);
    }
    return entries;
}

// What tests/listings/README.md's script made, as every server should show it.
struct Expected {
    QString name;
    FileEntry::Type type;
    qint64 size;
    quint32 mode;
    qint64 listed, exact;
    QString target;
};
QList<Expected> fixture() {
    const qint64 made = utc(2026, 12, 24, 9, 12), madeExactly = utc(2026, 12, 24, 9, 12, 33);
    return {
        {"  leading spaces.txt", FileEntry::File, 99, 0644, made, madeExactly, {}},
        {".env", FileEntry::File, 120, 0644, made, madeExactly, {}},
        {"A folder with spaces", FileEntry::Folder, 0, 0700, made, madeExactly, {}},
        {"IMG 2026-12-24 18.30.15.jpg", FileEntry::File, 5300112, 0644, made, madeExactly, {}},
        {"big.iso", FileEntry::File, 4831838208LL, 0644, made, madeExactly, {}},
        {"broken-link", FileEntry::Link, -1, 0777, made, madeExactly, "missing"},
        {"current", FileEntry::Link, -1, 0777, made, madeExactly, "releases/2026-12-24"},
        {"deploy.sh", FileEntry::File, 10, 0755, made, madeExactly, {}},
        {"empty.txt", FileEntry::File, 0, 0644, made, madeExactly, {}},
        {"index.html", FileEntry::File, 18342, 0644, utc(2026, 12, 25, 8, 0), utc(2026, 12, 25, 8, 0), {}},
        {"name -> arrow.txt", FileEntry::File, 7, 0644, made, madeExactly, {}},
        {"old.tar.gz", FileEntry::File, 2048, 0644, utc(2024, 3, 9), utc(2024, 3, 9, 10, 11, 12), {}},
        {"releases", FileEntry::Folder, 0, 0755, made, madeExactly, {}},
        {"مشاريع", FileEntry::Folder, 0, 0755, made, madeExactly, {}},
        {"写真", FileEntry::Folder, 0, 0755, made, madeExactly, {}},
        {"東京の写真リスト.txt", FileEntry::File, 812, 0644, made, madeExactly, {}},
    };
}

} // namespace

// FTP: the listing parser on real servers' listings, and FtpFileSystem
// against tests/fakeftp.py, a fake FTP/FTPS server that can misbehave.
class FtpTests : public QObject {
    Q_OBJECT

    // Answers each question the way the test said to, in order, and keeps
    // what was asked; one it wasn't told about is declined.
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

    QString script() const { return QFINDTESTDATA("tests/fakeftp.py"); }

    // A root with ana's home in it: a file, a hidden one, a folder, links to
    // each, and a larger file.
    QString makeRoot(QTemporaryDir &dir) const {
        const QString home = dir.filePath("root/home/ana");
        QDir().mkpath(home + "/a folder");
        writeFile(home + "/notes.txt", "hello");
        writeFile(home + "/.hidden", "shh");
        writeFile(home + "/a folder/inner.txt", "inside");
        writeFile(home + "/blob.bin", noise(300000, 1));
        QFile::link("a folder", home + "/to-folder");
        QFile::link("notes.txt", home + "/to-notes");
        return dir.filePath("root");
    }
    QJsonObject config(const QString &root, const QString &tls, const QJsonObject &extra = {}) const {
        QJsonObject config{{"root", root},
                           {"home", "/home/ana"},
                           {"users", QJsonArray{QJsonObject{{"user", "ana"}, {"password", "s3cret"}}}},
                           {"tls", tls}};
        for (auto it = extra.begin(); it != extra.end(); ++it)
            config.insert(it.key(), it.value());
        return config;
    }
    Server server(const FakeFtp &fake, Server::FtpTls tls = Server::ExplicitTls) const {
        Server s;
        s.id = "ftp-test";
        s.protocol = Server::Ftp;
        s.name = "files";
        s.host = "127.0.0.1";
        s.port = fake.port();
        s.user = "ana";
        s.tls = tls;
        return s;
    }
    std::unique_ptr<Connection> open(const Server &s, Asker &asker, SecretStore &secrets, FtpFileSystem::Hooks hooks = {}) {
        Prompter *prompter = &asker.prompter;
        return std::make_unique<Connection>(
            [s, prompter, &secrets, hooks] { return std::make_unique<FtpFileSystem>(s, prompter, &secrets, hooks); }, "ftp-test");
    }

    // Runs `work` on the connection's thread and waits for its answer.
    FsError call(Connection &connection, std::function<FsError(FileSystem &, const CancelToken &)> work, int timeoutMs = 20000) {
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
    FsError list(Connection &connection, const QString &path, QHash<QString, FileEntry> &entries) {
        auto sink = std::make_shared<CollectingSink>();
        const FsError error = call(connection, [sink, path](FileSystem &fs, const CancelToken &token) { return fs.list(path, *sink, token); });
        entries.clear();
        for (const FileEntry &entry : std::as_const(sink->entries))
            entries.insert(entry.name, entry);
        return error;
    }
    FsError statOf(Connection &connection, const QString &path, FileEntry &entry) {
        auto found = std::make_shared<FileEntry>();
        const FsError error = call(connection, [found, path](FileSystem &fs, const CancelToken &token) { return fs.stat(path, *found, token); });
        entry = *found;
        return error;
    }
    // Sends one file between this computer and the server; `up` sends
    // local to remote. The plan keeps the last checkpoint.
    TransferOutcome send(Connection &connection, TransferPlan &job, bool up) {
        auto out = std::make_shared<TransferOutcome>();
        auto plan = std::make_shared<TransferPlan>(job);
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
                };
                *out = up ? runTransfer(local, remote, *plan, progress, sink, token)
                          : runTransfer(remote, local, *plan, progress, sink, token);
                return out->error;
            },
            60000);
        job = *plan;
        return *out;
    }
    // Which commands reached the server, and whether each was encrypted.
    static QStringList sent(FakeFtp &fake) {
        QStringList commands;
        for (const QJsonObject &entry : fake.commands())
            commands << entry["cmd"].toString() + (entry["tls"].toBool() ? "+" : "");
        return commands;
    }

    void checkFixture(const QString &file, bool mlsd, const QStringList &missing = {}) {
        const QHash<QString, FileEntry> entries = parseAll(readListing(file), mlsd);
        QVERIFY2(!entries.isEmpty(), qPrintable(file));
        int expected = 0;
        for (const Expected &want : fixture()) {
            if (missing.contains(want.name)) {
                QVERIFY2(!entries.contains(want.name), qPrintable(file + ": " + want.name));
                continue;
            }
            ++expected;
            QVERIFY2(entries.contains(want.name), qPrintable(file + ": no " + want.name));
            const FileEntry got = entries.value(want.name);
            const QByteArray where = (file + ": " + want.name).toUtf8();
            QVERIFY2(got.type == want.type, where.constData());
            if (want.size >= 0)
                QVERIFY2(got.size == want.size, (where + " size " + QByteArray::number(got.size)).constData());
            QVERIFY2(got.mode == want.mode, (where + " mode " + QByteArray::number(got.mode, 8)).constData());
            const qint64 when = mlsd ? want.exact : want.listed;
            QVERIFY2(got.modified == when, (where + " modified " + QDateTime::fromMSecsSinceEpoch(got.modified, QTimeZone::UTC).toString(Qt::ISODate).toUtf8()).constData());
            // MLSD says a link is one, but rarely where it points.
            if (!mlsd)
                QVERIFY2(got.linkTarget == want.target, (where + " -> " + got.linkTarget.toUtf8()).constData());
        }
        QCOMPARE(entries.size(), expected);
    }

private slots:
    // vsftpd, ProFTPD and Pure-FTPd listing one folder: LIST in each one's
    // own spacing, and MLSD where they have it, read the same.
    void readsRealListingsOfOneFolder() {
        checkFixture("vsftpd-list.txt", false);
        checkFixture("proftpd-list.txt", false);
        checkFixture("pure-ftpd-list.txt", false);
        // ProFTPD leaves a broken link out of MLSD altogether.
        checkFixture("proftpd-mlsd.txt", true, {"broken-link"});
        checkFixture("pure-ftpd-mlsd.txt", true);
    }

    // Listings from servers that can't run here, as their sources published
    // them, with what each line means.
    void readsPublishedListings_data() {
        QTest::addColumn<QByteArray>("line");
        QTest::addColumn<bool>("mlsd");
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("type");
        QTest::addColumn<qint64>("size");
        QTest::addColumn<qint64>("modified");
        QTest::addColumn<QString>("detail");
        const int file = FileEntry::File, folder = FileEntry::Folder, link = FileEntry::Link, special = FileEntry::Special;

        // Microsoft IIS and Windows CE, from Apache Commons Net's
        // NTFTPEntryParserTest (12- and 24-hour clocks, a four-digit year).
        QTest::newRow("iis file") << QByteArray("05-26-95  10:57AM               143712 $LDR$") << false << "$LDR$" << file << 143712LL
                                  << utc(1995, 5, 26, 10, 57) << "";
        QTest::newRow("iis folder") << QByteArray("12-05-96  05:03PM       <DIR>          absoft2") << false << "absoft2" << folder << 0LL
                                    << utc(1996, 12, 5, 17, 3) << "";
        QTest::newRow("iis digits first") << QByteArray("12-03-96  06:38AM       <DIR>          123xyz") << false << "123xyz" << folder
                                          << 0LL << utc(1996, 12, 3, 6, 38) << "";
        QTest::newRow("iis spaces, 5 GB") << QByteArray("05-22-97  12:08AM                  5000000000 10 years and under") << false
                                          << "10 years and under" << file << 5000000000LL << utc(1997, 5, 22, 0, 8) << "";
        QTest::newRow("iis four-digit year") << QByteArray("05-26-1995  10:57AM               143712 $LDR$") << false << "$LDR$" << file
                                             << 143712LL << utc(1995, 5, 26, 10, 57) << "";
        QTest::newRow("windows ce") << QByteArray("09-13-10  13:08       <DIR>          My Documents") << false << "My Documents" << folder
                                    << 0LL << utc(2010, 9, 13, 13, 8) << "";
        QTest::newRow("windows ce file") << QByteArray("09-13-10  13:08                   23 Control Panel.lnk") << false
                                         << "Control Panel.lnk" << file << 23LL << utc(2010, 9, 13, 13, 8) << "";

        // Unix servers, from Commons Net's UnixFTPEntryParserTest.
        QTest::newRow("group with spaces") << QByteArray("drwx------ 4 maxm Domain Users 512 Oct 2 10:59 .metadata") << false
                                           << ".metadata" << folder << 0LL << utc(2026, 10, 2, 10, 59) << "maxm/Domain Users";
        QTest::newRow("cygwin group") << QByteArray("-rw-r--r--   1 ftp      group with spaces in it as allowed in cygwin see bug 38634"
                                                    "   83853 Jan 22  2001 zxJDBC-1.2.4.tar.gz")
                                      << false << "zxJDBC-1.2.4.tar.gz" << file << 83853LL << utc(2001, 1, 22) << "";
        QTest::newRow("freebsd device") << QByteArray("crw-r----- 1 root kmem 0, 27 Jan 30 11:42 kmem") << false << "kmem" << special << 0LL
                                        << utc(2026, 1, 30, 11, 42) << "";
        QTest::newRow("solaris device") << QByteArray("crw-------   1 root     sys      109,767 Jul  2  2004 pci@1c,600000:devctl") << false
                                        << "pci@1c,600000:devctl" << special << 0LL << utc(2004, 7, 2) << "";
        QTest::newRow("no space before count") << QByteArray("drwxr-x---+1464 chrism   chrism     41472 Feb 25 13:17 20090225") << false
                                               << "20090225" << folder << 0LL << utc(2026, 2, 25, 13, 17) << "";
        QTest::newRow("digits in name") << QByteArray("-rw-r--r--   1 ftpuser  ftpusers 12414535 Mar 17 11:07 test 1999 abc.pdf") << false
                                        << "test 1999 abc.pdf" << file << 12414535LL << utc(2026, 3, 17, 11, 7) << "";
        QTest::newRow("trailing spaces") << QByteArray("drwxr-xr-x   2 john smith     group         4096 Mar  2 15:13 zxbox     ") << false
                                         << "zxbox     " << folder << 0LL << utc(2026, 3, 2, 15, 13) << "";
        QTest::newRow("hour without zero") << QByteArray("-rw-rw-r--   1 mqm        mqm          17707 Mar 12  3:33 killmq.sh.log") << false
                                           << "killmq.sh.log" << file << 17707LL << utc(2026, 3, 12, 3, 33) << "";
        QTest::newRow("sticky and set-id") << QByteArray("-rwsr-sr--   1 500      500             0 Mar 25 08:23 testSuidExec") << false
                                           << "testSuidExec" << file << 0LL << utc(2026, 3, 25, 8, 23) << "mode 6754";
        QTest::newRow("numeric date") << QByteArray("-rw-r-----   1 neeme neeme   346 2005-04-08 11:22 services.vsp") << false
                                      << "services.vsp" << file << 346LL << utc(2005, 4, 8, 11, 22) << "";
        QTest::newRow("numeric date link") << QByteArray("lrwxrwxrwx   1 neeme neeme    23 2005-03-02 18:06 macros -> ./../../global/macros/.")
                                           << false << "macros" << link << 23LL << utc(2005, 3, 2, 18, 6) << "-> ./../../global/macros/.";
        QTest::newRow("japanese date") << QString("-rwxr-xr-x 2 user group 4096 3月 2日 2003年 試験ファイル.csv").toUtf8() << false
                                       << "試験ファイル.csv" << file << 4096LL << utc(2003, 3, 2) << "";
        QTest::newRow("chinese time") << QString("-rwxr-xr-x 2 user group 4096 3月 2 15:13 zxbox").toUtf8() << false << "zxbox" << file
                                      << 4096LL << utc(2026, 3, 2, 15, 13) << "";
        // A date a little ahead is today in another zone, not last year.
        QTest::newRow("tomorrow") << QByteArray("-rw-r--r--    1 ftp      ftp             5 Dec 26 01:00 early.txt") << false << "early.txt"
                                  << file << 5LL << utc(2026, 12, 26, 1, 0) << "";
        QTest::newRow("next week is last year") << QByteArray("-rw-r--r--    1 ftp      ftp             5 Dec 31 01:00 late.txt") << false
                                                << "late.txt" << file << 5LL << utc(2025, 12, 31, 1, 0) << "";

        // FileZilla Server 1.3 (Cyberduck issue 13294): "perms", milliseconds.
        QTest::newRow("filezilla server") << QByteArray("type=file;size=0;modify=20220414075945.935;perms=awrfd; Not-Empty.txt") << true
                                          << "Not-Empty.txt" << file << 0LL << utc(2022, 4, 14, 7, 59, 45) + 935 << "";
        QTest::newRow("filezilla folder") << QByteArray("type=dir;modify=20220414080005.888;perms=cplemfd; Empty") << true << "Empty" << folder
                                          << 0LL << utc(2022, 4, 14, 8, 0, 5) + 888 << "";
        // Serv-U on Windows (FluentFTP issue 1585): capitalised facts.
        QTest::newRow("serv-u") << QByteArray("Type=file;Size=110889185;Modify=20240410222627.000; 1101_PRC for East Windsor Twp (Singles).zip")
                                << true << "1101_PRC for East Windsor Twp (Singles).zip" << file << 110889185LL
                                << utc(2024, 4, 10, 22, 26, 27) << "";
        // Python's ftplib tests (RFC 3659's own examples of OS types).
        QTest::newRow("slink with target") << QByteArray("type=OS.unix=slink:/foobar;perm=;unique==keVO1+4G4; foobar") << true << "foobar" << link
                                           << 0LL << 0LL << "-> /foobar";
        QTest::newRow("mlsd device") << QByteArray("type=OS.unix=chr-13/29;perm=;unique==keVO1+5G4; device") << true << "device" << special
                                     << 0LL << 0LL << "";
        QTest::newRow("mlsd leading space") << QByteArray("type=file;perm=r;unique==keVO1+IH4;  leading space") << true << " leading space"
                                            << file << 0LL << 0LL << "";
    }
    void readsPublishedListings() {
        QFETCH(QByteArray, line);
        QFETCH(bool, mlsd);
        QFETCH(QString, name);
        QFETCH(int, type);
        QFETCH(qint64, size);
        QFETCH(qint64, modified);
        QFETCH(QString, detail);
        FileEntry entry;
        QVERIFY(mlsd ? FtpListing::parseMlsd(line, entry) : FtpListing::parseList(line, entry, Captured));
        QCOMPARE(entry.name, name);
        QCOMPARE(int(entry.type), type);
        QCOMPARE(entry.size, size);
        QCOMPARE(QDateTime::fromMSecsSinceEpoch(entry.modified, QTimeZone::UTC), QDateTime::fromMSecsSinceEpoch(modified, QTimeZone::UTC));
        if (detail.startsWith("-> "))
            QCOMPARE(entry.linkTarget, detail.mid(3));
        else if (detail.startsWith("mode "))
            QCOMPARE(entry.mode, detail.mid(5).toUInt(nullptr, 8));
        else if (detail.contains('/'))
            QCOMPARE(entry.owner + '/' + entry.group, detail);
    }

    // Lines that name nothing, or aren't a listing, are left out rather
    // than shown as something they aren't.
    void skipsWhatIsNoItem() {
        FileEntry entry;
        for (const char *line : {"total 52", "", "hello there", "drwxr-xr-x   6 ftp ftp 4096 Dec 25 20:10 .",
                                 "drwxr-xr-x   2 root     99           4096Feb 23 30:01 zzplayer",
                                 "zrwxr-xr-x   2 root     root         4096 Mar  2 15:13 zxbox",
                                 "drwxr-xr-x   2 root     root         4096 Jam  4 00:03 zziplib",
                                 "20-05-97  03:31PM                  681 .bash_history"})
            QVERIFY2(!FtpListing::parseList(line, entry, Captured), line);
        for (const char *line : {"type=cdir;modify=20261225201013; .", "Type=pdir;Perm=e; ..", "nofacts", "type=dir; ..", "size=3; untyped"})
            QVERIFY2(!FtpListing::parseMlsd(line, entry), line);
        // A name that can't be sent back in a command (a CR or a NUL in it).
        for (const QByteArray &bad : {QByteArray("a\rDELE b"), QByteArray("a\0b", 3)}) {
            QVERIFY2(!FtpListing::parseMlsd("type=file;size=1; " + bad, entry), bad.toHex());
            QVERIFY2(!FtpListing::parseList("-rw-r--r--   1 ftp ftp 1 Dec 25 20:10 " + bad, entry, Captured), bad.toHex());
        }
    }

    // CRLF or LF, split anywhere, a line left unfinished at the end.
    void splitsLinesAcrossChunks() {
        FtpListing::Lines lines;
        QCOMPARE(lines.add("a\r"), QList<QByteArray>());
        QCOMPARE(lines.add("\nb\nc"), QList<QByteArray>({"a", "b"}));
        QCOMPARE(lines.add("d\r\n\r\n"), QList<QByteArray>({"cd", ""}));
        QCOMPARE(lines.add("tail\r"), QList<QByteArray>());
        QCOMPARE(lines.rest(), QByteArray("tail"));
    }

    // The gate: a server that won't encrypt never sees USER or PASS, and
    // nobody is asked for a password it would have to send in the clear.
    void neverSendsThePasswordWithoutTls() {
        QTemporaryDir dir;
        const QString root = makeRoot(dir);
        MemorySecretStore secrets;
        Asker asker;
        {
            FakeFtp plain(config(root, "none"), script());
            QVERIFY(plain.running());
            // A saved password, so nothing stands between it and the server.
            secrets.store(server(plain).passwordAccount(), "test", "s3cret");
            auto connection = open(server(plain), asker, secrets);
            FsError error = connectTo(*connection);
            QCOMPARE(error.kind, FsError::Protocol);
            QVERIFY2(error.message.contains("didn't send your password"), qPrintable(error.message));
            QVERIFY(plain.commands("USER").isEmpty());
            QVERIFY(plain.commands("PASS").isEmpty());
            // curl asks for TLS, then for SSL.
            QVERIFY(!plain.commands("AUTH").isEmpty());
            for (const QJsonObject &auth : plain.commands("AUTH"))
                QCOMPARE(auth["reply"].toInt(), 502);

            // No saved password: the refusal is found before anyone is asked.
            secrets.remove(server(plain).passwordAccount());
            connection = open(server(plain), asker, secrets);
            QCOMPARE(connectTo(*connection).kind, FsError::Protocol);
            QVERIFY(asker.asked.isEmpty());

            // Implicit TLS against a plain server: the handshake fails first.
            secrets.store(server(plain).passwordAccount(), "test", "s3cret");
            connection = open(server(plain, Server::ImplicitTls), asker, secrets);
            QVERIFY(connectTo(*connection).failed());
            QVERIFY(plain.commands("USER").isEmpty());
            QVERIFY(plain.commands("PASS").isEmpty());
        }
        // A server that offers TLS but refuses it this time.
        FakeFtp refusing(config(root, "explicit"), script());
        refusing.fault({{"cmd", "AUTH"}, {"action", "reply"}, {"code", 534}, {"text", "TLS not available."}, {"times", -1}});
        Server s = server(refusing);
        s.pin = "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        QCOMPARE(connectTo(*connection).kind, FsError::Protocol);
        QVERIFY(!refusing.commands("AUTH").isEmpty());
        QVERIFY(refusing.commands("USER").isEmpty());
        QVERIFY(refusing.commands("PASS").isEmpty());
    }

    // A self-signed certificate is shown, with its fingerprint, before the
    // password is asked for; trusted, its key is pinned and no longer asked
    // about; another key with the same name is refused, sending nothing.
    void asksAboutAnUntrustedCertificateBeforeThePassword() {
        QTemporaryDir dir;
        FakeFtp fake(config(makeRoot(dir), "explicit"), script());
        QVERIFY(fake.running());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        asker.accept({"s3cret"}, true);
        QString pin, fingerprint;
        FtpFileSystem::Hooks hooks;
        hooks.certificateTrusted = [&](const QString &p, const QString &f) {
            pin = p;
            fingerprint = f;
        };
        auto connection = open(server(fake), asker, secrets, hooks);
        const FsError error = connectTo(*connection);
        QVERIFY2(!error.failed(), qPrintable(error.message + " " + error.detail));
        QCOMPARE(asker.asked.size(), 2);
        QCOMPARE(asker.asked[0]["kind"].toString(), QString("hostKey"));
        QCOMPARE(asker.asked[0]["fingerprint"].toString().remove('\n'), "SHA-256 " + FakeFtp::fingerprint(fake.certificate()));
        QVERIFY2(asker.asked[0]["message"].toString().contains("signed its own certificate"), qPrintable(asker.asked[0]["message"].toString()));
        QVERIFY2(asker.asked[0]["message"].toString().contains("Issued to 127.0.0.1, valid until"), qPrintable(asker.asked[0]["message"].toString()));
        QCOMPARE(asker.asked[1]["kind"].toString(), QString("secret"));
        QVERIFY(pin.startsWith("sha256//"));
        QCOMPARE(fingerprint, FakeFtp::fingerprint(fake.certificate()));
        // The probes said nothing after the handshake; one sign-in, encrypted.
        QCOMPARE(fake.commands("USER").size(), 1);
        QCOMPARE(fake.commands("PASS").size(), 1);
        QVERIFY(fake.commands("PASS").first()["tls"].toBool());
        QCOMPARE(secrets.lookup(server(fake).passwordAccount()), std::optional<QString>("s3cret"));
        QCOMPARE(call(*connection, [](FileSystem &fs, const CancelToken &) { return fs.home() == "/home/ana" ? FsError() : FsError(FsError::Other, fs.home()); }).kind,
                 FsError::None);

        // Pinned: straight in.
        Server pinned = server(fake);
        pinned.pin = pin;
        asker.asked.clear();
        connection = open(pinned, asker, secrets);
        QCOMPARE(connectTo(*connection).kind, FsError::None);
        QVERIFY(asker.asked.isEmpty());

        // A server with another key under the same address.
        QTemporaryDir other;
        FakeFtp::makeCertificate(other.filePath("cert.pem"), other.filePath("key.pem"));
        QJsonObject changed = config(dir.filePath("root"), "explicit");
        changed.insert("cert", other.filePath("cert.pem"));
        changed.insert("key", other.filePath("key.pem"));
        FakeFtp impostor(changed, script());
        pinned.port = impostor.port();
        connection = open(pinned, asker, secrets);
        QCOMPARE(connectTo(*connection).kind, FsError::HostKeyChanged);
        QVERIFY(asker.asked.isEmpty());
        QVERIFY(impostor.commands("USER").isEmpty());

        // Declined: nothing is sent, and the reason says how to see it again.
        Server fresh = server(impostor);
        asker.decline();
        connection = open(fresh, asker, secrets);
        const FsError declined = connectTo(*connection);
        QCOMPARE(declined.kind, FsError::CertificateUntrusted);
        QVERIFY(impostor.commands("USER").isEmpty());
        QVERIFY(impostor.commands("PASS").isEmpty());
    }

    // Implicit TLS from the first byte; plain FTP only when chosen, and
    // then said to be; a saved password the server refuses is asked again.
    void signsInWithImplicitTlsOrPlainFtpWhenChosen() {
        QTemporaryDir dir;
        const QString root = makeRoot(dir);
        MemorySecretStore secrets;
        Asker asker;
        {
            FakeFtp implicit(config(root, "implicit"), script());
            QVERIFY(implicit.running());
            asker.accept();
            secrets.store(server(implicit).passwordAccount(), "test", "s3cret");
            auto connection = open(server(implicit, Server::ImplicitTls), asker, secrets);
            QCOMPARE(connectTo(*connection).kind, FsError::None);
            const QStringList commands = sent(implicit);
            QVERIFY(commands.contains("PASS+"));
            QVERIFY(!commands.contains("AUTH") && !commands.contains("AUTH+"));
            QVERIFY(std::all_of(commands.begin(), commands.end(), [](const QString &c) { return c.endsWith('+'); }));
        }
        FakeFtp plain(config(root, "none"), script());
        Server s = server(plain, Server::NoTls);
        QCOMPARE(s.protocolName(), QString("FTP"));
        QVERIFY(!s.encrypted());
        QCOMPARE(s.address("/x"), QString("ftp://ana@127.0.0.1:%1/x").arg(plain.port()));
        secrets.store(s.passwordAccount(), "test", "wrong");
        asker.asked.clear();
        asker.accept({"s3cret"});
        auto connection = open(s, asker, secrets);
        QCOMPARE(connectTo(*connection).kind, FsError::None);
        QCOMPARE(asker.asked.size(), 1);
        QVERIFY(asker.asked[0]["message"].toString().contains("saved password"));
        QCOMPARE(sent(plain).count("PASS"), 2);
        // Not kept: it wasn't asked to be remembered.
        QVERIFY(!secrets.lookup(s.passwordAccount()));
    }

    // MLSD, Unix LIST and IIS LIST show the same folder alike; links say
    // whether they lead to a folder.
    void browsesEveryListingStyle_data() {
        QTest::addColumn<QString>("listing");
        QTest::newRow("mlsd") << "mlsd";
        QTest::newRow("unix") << "unix";
        QTest::newRow("windows") << "windows";
    }
    void browsesEveryListingStyle() {
        QFETCH(QString, listing);
        QTemporaryDir dir;
        FakeFtp fake(config(makeRoot(dir), "explicit", {{"listing", listing}}), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        QHash<QString, FileEntry> entries;
        const FsError error = list(*connection, "/home/ana", entries);
        QVERIFY2(!error.failed(), qPrintable(error.message + " " + error.detail));
        QCOMPARE(entries.value("notes.txt").size, 5);
        QCOMPARE(entries.value("blob.bin").size, 300000);
        QVERIFY(entries.value("a folder").isFolder());
        // IIS shows where a link leads, as what it leads to.
        QVERIFY(entries.value("to-folder").isFolder());
        QVERIFY(entries.contains("to-notes") && !entries.value("to-notes").isFolder());
        if (listing != "windows") {
            QCOMPARE(int(entries.value("to-folder").type), int(FileEntry::Link));
            QVERIFY(entries.contains(".hidden"));
            QCOMPARE(entries.value("notes.txt").mode, 0644u);
        }
        QCOMPARE(entries.size(), 6);
        const qint64 mtime = QFileInfo(dir.filePath("root/home/ana/notes.txt")).lastModified().toMSecsSinceEpoch();
        QVERIFY(qAbs(entries.value("notes.txt").modified - mtime) < 60000);

        FileEntry entry;
        QCOMPARE(statOf(*connection, "/home/ana/notes.txt", entry).kind, FsError::None);
        QCOMPARE(entry.size, 5);
        QCOMPARE(entry.name, QString("notes.txt"));
        QCOMPARE(statOf(*connection, "/home/ana/a folder", entry).kind, FsError::None);
        QVERIFY(entry.isFolder());
        QCOMPARE(statOf(*connection, "/home/ana/missing", entry).kind, FsError::NotFound);
        QCOMPARE(list(*connection, "/home/ana/missing", entries).kind, FsError::NotFound);
    }

    // New folder, rename (never over an item), permissions, and delete: a
    // folder with everything in it, and a link without what it leads to.
    void changesFilesAndFolders() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        FakeFtp fake(config(dir.filePath("root"), "explicit"), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        const auto run = [&](std::function<FsError(FileSystem &, const CancelToken &)> work) { return call(*connection, work).kind; };
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.makeFolder("/home/ana/new", t); }), FsError::None);
        QVERIFY(QFileInfo(home + "/new").isDir());
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.makeFolder("/home/ana/new", t); }), FsError::Exists);
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.rename("/home/ana/notes.txt", "/home/ana/blob.bin", t); }),
                 FsError::Exists);
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("hello"));
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.rename("/home/ana/notes.txt", "/home/ana/read me.txt", t); }),
                 FsError::None);
        QCOMPARE(readFile(home + "/read me.txt"), QByteArray("hello"));
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.setPermissions("/home/ana/blob.bin", 0600, t); }), FsError::None);
        QCOMPARE(QFile(home + "/blob.bin").permissions(),
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
        // The link goes; the folder it led to stays.
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.remove({"/home/ana/to-folder"}, t); }), FsError::None);
        QVERIFY(!QFileInfo::exists(home + "/to-folder") && !QFileInfo(home + "/to-folder").isSymLink());
        QVERIFY(QFileInfo::exists(home + "/a folder/inner.txt"));
        // A folder with a link out of it, a subfolder and a file.
        QDir().mkpath(home + "/a folder/deeper");
        writeFile(home + "/a folder/deeper/x", "x");
        QFile::link("../read me.txt", home + "/a folder/link-out");
        QCOMPARE(run([](FileSystem &fs, const CancelToken &t) { return fs.remove({"/home/ana/a folder"}, t); }), FsError::None);
        QVERIFY(!QFileInfo::exists(home + "/a folder"));
        QCOMPARE(readFile(home + "/read me.txt"), QByteArray("hello"));
        QStringList trashed;
        QCOMPARE(run([&trashed](FileSystem &fs, const CancelToken &t) { return fs.trash({"/home/ana/blob.bin"}, trashed, t); }),
                 FsError::NotSupported);
    }

    // A line break would end the command early and start another, so a
    // name holding one never reaches the server.
    void refusesNamesWithLineBreaks() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        FakeFtp fake(config(dir.filePath("root"), "explicit"), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        QCOMPARE(connectTo(*connection).kind, FsError::None);
        fake.resetLog();
        const QString evil = QString("/home/ana/x\r\nDELE notes.txt");
        const auto run = [&](std::function<FsError(FileSystem &, const CancelToken &)> work) { return call(*connection, work).kind; };
        QCOMPARE(run([&](FileSystem &fs, const CancelToken &t) { return fs.makeFolder(evil, t); }), FsError::NameRejected);
        QCOMPARE(run([&](FileSystem &fs, const CancelToken &t) { return fs.rename("/home/ana/blob.bin", evil, t); }), FsError::NameRejected);
        QCOMPARE(run([&](FileSystem &fs, const CancelToken &t) { return fs.remove({evil}, t); }), FsError::NameRejected);
        QCOMPARE(run([&](FileSystem &fs, const CancelToken &t) {
                     std::unique_ptr<WriteStream> w;
                     WriteOptions options;
                     options.path = QString("/home/ana/nul") + QChar(0) + "name";
                     options.id = "id1";
                     return fs.openWrite(options, w, t);
                 }),
                 FsError::NameRejected);
        QVERIFY2(fake.commands().isEmpty(), qPrintable(sent(fake).join(' ')));
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("hello"));
        Server bad = s;
        bad.user = "ana\r\nSITE EXEC";
        QVERIFY(!bad.problem().isEmpty());
    }

    // Up and down through a partial renamed into place, with the modified
    // time kept, and both carrying on from a checkpoint: a download asks
    // for the rest with REST, an upload writes from the checkpoint with
    // REST then STOR, over whatever followed it.
    // A sync to an FTP server sends what's new and changed, deletes what
    // is only there, and leaves nothing for a second comparison to find:
    // with MLSD's seconds, and with a Unix LIST that shows only minutes,
    // which the comparison allows for.
    void aSyncToAnFtpServerLeavesNothingToDo() {
        for (const char *listing : {"mlsd", "unix"}) {
            QTemporaryDir dir;
            const QString home = makeRoot(dir) + "/home/ana";
            const QString here = dir.filePath("site"), there = home + "/www";
            const qint64 t = QDateTime::currentMSecsSinceEpoch() - 3600000;
            QDir().mkpath(here + "/images");
            QDir().mkpath(there + "/old/drafts");
            QVERIFY(writeAt(here + "/index.html", "<h1>new</h1>", t + 120000));
            QVERIFY(writeAt(there + "/index.html", "<h1>old</h1>", t));
            QVERIFY(writeAt(here + "/images/logo.png", "png", t));
            QVERIFY(writeAt(here + "/same.txt", "same", t + 25000));
            QVERIFY(writeAt(there + "/same.txt", "same", t + 25000));
            QVERIFY(writeAt(there + "/stale.txt", "stale", t));
            QVERIFY(writeAt(there + "/old/drafts/a.md", "draft", t));
            FakeFtp fake(config(dir.filePath("root"), "explicit", {{"listing", listing}}), script());
            MemorySecretStore secrets;
            Asker asker;
            asker.accept();
            Server s = server(fake);
            secrets.store(s.passwordAccount(), "test", "s3cret");
            auto connection = open(s, asker, secrets);
            SyncRound round;
            QVERIFY(!call(*connection, [&](FileSystem &remote, const CancelToken &) {
                        round = syncRound(remote, here, "/home/ana/www");
                        return round.error;
                    }).failed());
            QVERIFY2(!round.error.failed(), qPrintable(QString(listing) + ": " + round.error.message));
            QCOMPARE(round.first, QStringList({"New images", "New images/logo.png", "Changed index.html", "Extra old, 2 inside",
                                               "Extra stale.txt"}));
            QVERIFY2(!round.prepared.error.failed(), qPrintable(round.prepared.error.message + " " + round.prepared.error.detail));
            QVERIFY2(round.prepared.changed.isEmpty(), qPrintable(round.prepared.changed.join(' ')));
            QCOMPARE(round.prepared.removed, 4);
            QVERIFY2(round.failures.isEmpty(), qPrintable(QString(listing) + ": " + round.failures.join('\n')));
            QVERIFY2(round.second.isEmpty(), qPrintable(QString(listing) + ": " + round.second.join('\n')));
            QCOMPARE(readFile(there + "/index.html"), QByteArray("<h1>new</h1>"));
            QVERIFY(QFile::exists(there + "/images/logo.png"));
            QVERIFY(!QFile::exists(there + "/old") && !QFile::exists(there + "/stale.txt"));
        }
    }

    void sendsFilesBothWaysAndCarriesOn() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        const QString local = dir.filePath("local");
        QDir().mkpath(local);
        FakeFtp fake(config(dir.filePath("root"), "explicit"), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);

        const QByteArray video = noise(5 << 20, 2);
        writeFile(local + "/video.mp4", video);
        const QDateTime when(QDate(2024, 3, 9), QTime(12, 30, 5), QTimeZone::UTC);
        QFile file(local + "/video.mp4");
        QVERIFY(file.open(QIODevice::ReadWrite) && file.setFileTime(when, QFileDevice::FileModificationTime));
        file.close();
        TransferPlan up = plan("up1", local + "/video.mp4", "/home/ana/video.mp4");
        TransferOutcome out = send(*connection, up, true);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " " + out.error.detail));
        QCOMPARE(sha256(readFile(home + "/video.mp4")), sha256(video));
        // One sign-in for the whole upload: a refused command (the MLST that
        // finds the name free) doesn't cost the connection.
        QCOMPARE(fake.commands("USER").size(), 1);
        QCOMPARE(QFileInfo(home + "/video.mp4").lastModified().toUTC(), when);
        QVERIFY(QDir(home).entryList(QDir::Hidden | QDir::Files).filter("airlift-part").isEmpty());
        QVERIFY(sent(fake).contains("RNTO+"));

        TransferPlan down = plan("down1", "/home/ana/blob.bin", local + "/blob.bin");
        out = send(*connection, down, false);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QCOMPARE(sha256(readFile(local + "/blob.bin")), sha256(readFile(home + "/blob.bin")));

        // Carrying on a download: the partial holds the first 100,000 bytes.
        const QByteArray blob = readFile(home + "/blob.bin");
        TransferPlan again = plan("down2", "/home/ana/blob.bin", local + "/again.bin");
        again.partial = partialName("again.bin", "down2");
        writeFile(local + "/" + again.partial, blob.left(100000));
        again.checkpoint = 100000;
        again.size = blob.size();
        // As the server lists it: in whole seconds.
        again.modified = QFileInfo(home + "/blob.bin").lastModified().toSecsSinceEpoch() * 1000;
        fake.resetLog();
        out = send(*connection, again, false);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QCOMPARE(out.resumedFrom, 100000);
        QCOMPARE(sha256(readFile(local + "/again.bin")), sha256(blob));
        QCOMPARE(fake.commands("REST").first()["arg"].toString(), QString("100000"));

        // Carrying on an upload whose partial got past its checkpoint, with
        // wrong bytes after it, as a dropped connection may leave.
        const QByteArray big = noise(3 << 20, 3);
        writeFile(local + "/big.bin", big);
        TransferPlan resumed = plan("up2", local + "/big.bin", "/home/ana/big.bin");
        resumed.partial = partialName("big.bin", "up2");
        writeFile(home + "/" + resumed.partial, big.left(1 << 20) + QByteArray(300000, 'x'));
        resumed.checkpoint = 1 << 20;
        resumed.size = big.size();
        resumed.modified = QFileInfo(local + "/big.bin").lastModified().toMSecsSinceEpoch();
        fake.resetLog();
        out = send(*connection, resumed, true);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " " + out.error.detail));
        QCOMPARE(out.resumedFrom, 1 << 20);
        QCOMPARE(sha256(readFile(home + "/big.bin")), sha256(big));
        const QStringList log = sent(fake);
        QVERIFY2(log.indexOf("REST+") >= 0 && log.indexOf("REST+") + 1 == log.indexOf("STOR+"), qPrintable(log.join(' ')));
        QCOMPARE(fake.commands("REST").first()["arg"].toString(), QString::number(1 << 20));
    }

    // A data connection that drops partway fails the transfer as one
    // that can be tried again, and keeps the partial to carry on from.
    void aDroppedDataConnectionCanBeTriedAgain() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        const QString local = dir.filePath("local");
        QDir().mkpath(local);
        FakeFtp fake(config(dir.filePath("root"), "explicit"), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        const QByteArray data = noise(4 << 20, 4);
        writeFile(local + "/data.bin", data);

        fake.fault({{"cmd", "STOR"}, {"action", "drop-data"}, {"bytes", 1 << 20}});
        TransferPlan up = plan("up3", local + "/data.bin", "/home/ana/data.bin");
        TransferOutcome out = send(*connection, up, true);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY2(out.error.retryable, qPrintable(out.error.message + " " + out.error.detail));
        QVERIFY(!QFileInfo::exists(home + "/data.bin"));
        out = send(*connection, up, true);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QCOMPARE(sha256(readFile(home + "/data.bin")), sha256(data));

        fake.fault({{"cmd", "RETR"}, {"action", "drop-data"}, {"bytes", 100000}});
        TransferPlan down = plan("down3", "/home/ana/data.bin", local + "/back.bin");
        out = send(*connection, down, false);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY2(out.error.retryable, qPrintable(out.error.message + " " + out.error.detail));
        QVERIFY(!QFileInfo::exists(local + "/back.bin"));
        out = send(*connection, down, false);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QCOMPARE(sha256(readFile(local + "/back.bin")), sha256(data));
        QVERIFY2(out.notes.join(" ").contains("Checked by size only"), qPrintable(out.notes.join(" ")));
    }

    // A server that won't rename onto a file: Replace deletes, then
    // renames, and the details say the old file was gone for a moment.
    // An upload-only folder takes the file directly, and says so.
    void replacesAndWritesDirectlyWhereTheServerRequires() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        QDir().mkpath(home + "/incoming");
        const QString local = dir.filePath("local");
        QDir().mkpath(local);
        FakeFtp fake(config(dir.filePath("root"), "explicit", {{"renameOverwrite", false}, {"uploadOnly", QJsonArray{"/home/ana/incoming"}}}),
                     script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        writeFile(local + "/notes.txt", "new notes");
        TransferPlan replace = plan("up4", local + "/notes.txt", "/home/ana/notes.txt");
        replace.conflict = ConflictChoice::Replace;
        TransferOutcome out = send(*connection, replace, true);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " " + out.error.detail));
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("new notes"));
        QVERIFY2(out.notes.join(" ").contains("moved the old one aside first"), qPrintable(out.notes.join(" ")));
        QCOMPARE(QDir(home).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden), QStringList());

        // The new file can't take its place: the old one comes back.
        writeFile(local + "/notes.txt", "newer notes");
        fake.fault({{"cmd", "RNTO"}, {"action", "reply"}, {"code", 553}, {"after", 2}});
        replace.id = "up4b";
        replace.partial.clear();
        out = send(*connection, replace, true);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("new notes"));
        QCOMPARE(QDir(home).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden), QStringList());

        // A rename refused for another reason never touches the old file.
        fake.fault({{"cmd", "RNFR"}, {"action", "reply"}, {"code", 550}, {"times", 2}});
        replace.id = "up4c";
        replace.partial.clear();
        fake.resetLog();
        out = send(*connection, replace, true);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("new notes"));
        for (const QJsonObject &dele : fake.commands("DELE"))
            QVERIFY2(!dele["arg"].toString().endsWith("/notes.txt"), qPrintable(dele["arg"].toString()));

        TransferPlan drop = plan("up5", local + "/notes.txt", "/home/ana/incoming/notes.txt");
        fake.resetLog();
        out = send(*connection, drop, true);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " " + out.error.detail));
        QCOMPARE(readFile(home + "/incoming/notes.txt"), QByteArray("newer notes"));
        QVERIFY2(out.notes.join(" ").contains("Written directly"), qPrintable(out.notes.join(" ")));
        QVERIFY2(out.notes.join(" ").contains("Checked by size only"), qPrintable(out.notes.join(" ")));
        QVERIFY(fake.commands("RNFR").isEmpty());
        QCOMPARE(QDir(home + "/incoming").entryList(QDir::Files | QDir::Hidden), QStringList{"notes.txt"});

        // Written directly over a file, a source that can't be read leaves
        // the old one whole: the source opens before anything is cut.
        QFile::setPermissions(local + "/notes.txt", {});
        TransferPlan unreadable = plan("up6", local + "/notes.txt", "/home/ana/incoming/notes.txt");
        unreadable.conflict = ConflictChoice::Replace;
        out = send(*connection, unreadable, true);
        QFile::setPermissions(local + "/notes.txt", QFile::ReadOwner | QFile::WriteOwner);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(readFile(home + "/incoming/notes.txt"), QByteArray("newer notes"));
    }

    // A server that keeps only part of an upload yet says it took it all:
    // the size is checked before the old file is replaced, so it survives.
    void aShortUploadNeverReplacesTheOldFile() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        const QString local = dir.filePath("local");
        QDir().mkpath(local);
        writeFile(local + "/notes.txt", "a much longer set of notes");
        FakeFtp fake(config(dir.filePath("root"), "explicit"), script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        fake.fault({{"cmd", "STOR"}, {"action", "short-store"}, {"bytes", 6}});
        TransferPlan replace = plan("short", local + "/notes.txt", "/home/ana/notes.txt");
        replace.conflict = ConflictChoice::Replace;
        const TransferOutcome out = send(*connection, replace, true);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(out.error.kind, FsError::Integrity);
        QCOMPARE(readFile(home + "/notes.txt"), QByteArray("hello"));
        QCOMPARE(QDir(home).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden), QStringList());
    }

    // A server's names are hostile: "../../escape.txt" in a folder's listing
    // is left out of a download rather than written beside the folder, and
    // a link where a folder goes is never followed.
    void aHostileServerCantWriteOutsideTheFolder() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        QDir().mkpath(home + "/www");
        writeFile(home + "/www/index.html", "<h1>hi</h1>");
        writeFile(dir.filePath("root/home/escape.txt"), "gotcha");
        const QString local = dir.filePath("local");
        QDir().mkpath(local + "/down");
        FakeFtp fake(config(dir.filePath("root"), "explicit",
                            {{"extraNames", QJsonObject{{"/home/ana/www", QJsonArray{"../../escape.txt", "a/b.txt"}}}}}),
                     script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        auto found = std::make_shared<QList<FoundFile>>();
        auto skipped = std::make_shared<ScanSkips>();
        const auto scan = [=](const QString &to) {
            return [=](FileSystem &remote, const CancelToken &token) {
                LocalFileSystem disk;
                return runScan(remote, disk, "/home/ana/www", to, [=](const QList<FoundFile> &files) { *found << files; }, *skipped,
                               token);
            };
        };
        FsError error = call(*connection, scan(local + "/down/www"));
        QVERIFY2(!error.failed(), qPrintable(error.message));
        QCOMPARE(found->size(), 1);
        QCOMPARE(found->first().destPath, local + "/down/www/index.html");
        QCOMPARE(skipped->unusable, 2);

        // Sent on its own (a Try again, say), the same name is refused.
        TransferPlan plan;
        plan.id = "h1";
        plan.sourcePath = "/home/ana/www/../../escape.txt";
        plan.destPath = local + "/down/www/../../escape.txt";
        const TransferOutcome out = send(*connection, plan, false);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY2(out.error.message.contains("outside the folder"), qPrintable(out.error.message));
        QVERIFY(!QFile::exists(local + "/escape.txt") && !QFile::exists(dir.filePath("escape.txt")));

        QDir().mkpath(dir.filePath("elsewhere"));
        QVERIFY(QFile::link(dir.filePath("elsewhere"), local + "/down/linked"));
        found->clear();
        error = call(*connection, scan(local + "/down/linked"));
        QCOMPARE(error.kind, FsError::Exists);
        QVERIFY2(error.message.contains("link named linked"), qPrintable(error.message));
        QVERIFY(found->isEmpty());
        QVERIFY(QDir(dir.filePath("elsewhere")).isEmpty());
    }

    // A listed name holding a carriage return or a NUL never reaches a
    // command: looked up with CWD, its CR would end the command early and
    // start another (DELE here). libcurl already reads a lone CR in an
    // ASCII listing as a line break; the parsers refuse what's left.
    void aNameThatWouldSplitACommandIsLeftOut() {
        QTemporaryDir dir;
        const QString home = makeRoot(dir) + "/home/ana";
        QDir().mkpath(home + "/www/real");
        writeFile(home + "/www/keep.txt", "keep");
        FakeFtp fake(config(dir.filePath("root"), "explicit",
                            {{"extraLinks", QJsonObject{{"/home/ana/www", QJsonArray{"elsewhere", "x\rDELE keep.txt", QString("a") + QChar(0) + "b"}}}},
                             {"extraNames", QJsonObject{{"/home/ana/www", QJsonArray{"y\rRMD real"}}}}}),
                     script());
        MemorySecretStore secrets;
        Asker asker;
        asker.accept();
        Server s = server(fake);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto connection = open(s, asker, secrets);
        QHash<QString, FileEntry> entries;
        const FsError error = list(*connection, "/home/ana/www", entries);
        QVERIFY2(!error.failed(), qPrintable(error.message));
        QVERIFY(entries.contains("keep.txt") && entries.contains("real") && entries.contains("elsewhere"));
        for (const QString &name : entries.keys())
            QVERIFY2(!name.contains('\r') && !name.contains(QChar(0)), qPrintable(name.toUtf8().toHex()));
        // The link named "elsewhere" was looked up, so CWD lookups ran.
        QVERIFY(!fake.commands("CWD").isEmpty());
        for (const QJsonObject &command : fake.commands())
            QVERIFY2(!command["arg"].toString().contains('\r') && !command["arg"].toString().contains(QChar(0)),
                     qPrintable(command["cmd"].toString() + " " + command["arg"].toString()));
        QVERIFY(fake.commands("DELE").isEmpty() && fake.commands("RMD").isEmpty());
        QVERIFY(QFile::exists(home + "/www/keep.txt") && QFileInfo(home + "/www/real").isDir());
    }

    // A server at its limit answers 421 at once: that is too many
    // connections, which the engine answers with fewer, not a timeout.
    void aFullServerSaysSo() {
        QTemporaryDir dir;
        FakeFtp fake(config(makeRoot(dir), "none", {{"maxConnections", 1}}), script());
        MemorySecretStore secrets;
        Asker asker;
        Server s = server(fake, Server::NoTls);
        secrets.store(s.passwordAccount(), "test", "s3cret");
        auto first = open(s, asker, secrets);
        QCOMPARE(connectTo(*first).kind, FsError::None);
        auto second = open(s, asker, secrets);
        QElapsedTimer timer;
        timer.start();
        QCOMPARE(connectTo(*second).kind, FsError::TooManyConnections);
        QVERIFY(timer.elapsed() < 5000);
    }
};

int main(int argc, char *argv[]) {
    const ProcessSetup setup;
    QCoreApplication app(argc, argv);
    FtpTests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests, argc, argv);
}
#include "ftp_tests.moc"
