#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QJsonDocument>
#include <QJsonObject>
#include <QClipboard>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtConcurrent/QtConcurrentRun>
#include <QtTest>
#include <cmath>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "backend.h"
#include "batchrename.h"
#include "connection.h"
#include "fakefilesystem.h"
#include "filelistmodel.h"
#include "localfilesystem.h"
#include "pane.h"
#include "preview.h"
#include "processsetup.h"
#include "secretstore.h"
#include "singleinstance.h"
#include "sshd.h"
#include "fakes3.h"
#include "fakeftp.h"
#include "swipegesture.h"
#include "sync.h"
#include "synchelpers.h"
#include "theme.h"
#include "transfer.h"
#include "translator.h"
#include "wheelclock.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

// One side of a sync, as a walk would give it.
SyncTree treeOf(const QList<FileEntry> &entries) {
    SyncTree tree;
    for (const FileEntry &entry : entries)
        tree.items.insert(entry.name, entry);
    return tree;
}

// A file or folder of a sync tree, by its path.
FileEntry syncEntry(const QString &path, qint64 size, qint64 modified, FileEntry::Type type = FileEntry::File, qint64 within = 0) {
    FileEntry entry = fakeEntry(path, type, size, modified);
    entry.modifiedWithin = within;
    return entry;
}

// The local disk, but one folder's listing fails: at once, or after giving
// half of what is in it, as a connection that drops partway does.
struct FailingListing : LocalFileSystem {
    QString folder;
    bool partway = false;
    FsError list(const QString &path, ListSink &sink, const CancelToken &token) override {
        if (path != folder)
            return LocalFileSystem::list(path, sink, token);
        if (partway) {
            struct All : ListSink {
                FileEntries entries;
                void add(const FileEntries &chunk) override { entries += chunk; }
            } all;
            LocalFileSystem::list(path, all, token);
            std::sort(all.entries.begin(), all.entries.end(), [](const FileEntry &a, const FileEntry &b) { return a.name < b.name; });
            sink.add(all.entries.mid(0, all.entries.size() / 2));
        }
        return FsError(FsError::Network, "The connection to a server dropped.");
    }
};

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
// WCAG's contrast ratio between two colours.
double contrastOf(const QColor &a, const QColor &b) {
    const auto luminance = [](const QColor &c) {
        const auto f = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
        return .2126 * f(c.redF()) + .7152 * f(c.greenF()) + .0722 * f(c.blueF());
    };
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + .05) / (std::min(x, y) + .05);
}

QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// How many of the items with this objectName are shown, as each row of a
// list has its own.
int shown(QQuickItem *from, const QString &name) {
    int count = 0;
    for (auto *child : from->childItems())
        count += (child->objectName() == name && child->isVisible()) + shown(child, name);
    return count;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
// (Paper's, unchanged.)
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

// Collects a listing, as a pane would.
struct CollectingSink : ListSink {
    FileEntries entries;
    int chunks = 0;
    void add(const FileEntries &more) override {
        entries += more;
        ++chunks;
    }
    const FileEntry *find(const QString &name) const {
        for (const FileEntry &entry : entries)
            if (entry.name == name)
                return &entry;
        return nullptr;
    }
};

QStringList names(const FileEntries &entries) {
    QStringList list;
    for (const FileEntry &entry : entries)
        list << entry.name;
    return list;
}

QStringList rowNames(const FileListModel &model) {
    QStringList list;
    for (int i = 0; i < model.rowCount(); ++i)
        list << model.nameAt(i);
    return list;
}

// A home folder to look around in: a project with folders and files, a
// hidden file, Downloads with one file, and an empty folder.
void makeHome(const QString &home) {
    QDir(home).mkpath("Code/site/assets");
    QDir(home).mkpath("Code/site/src");
    QDir(home).mkpath("Downloads");
    QDir(home).mkpath("Empty");
    write(home + "/Code/site/index.html", QByteArray(12000, 'x'));
    write(home + "/Code/site/notes.md", QByteArray(3000, 'x'));
    write(home + "/Code/site/.env", "SECRET=no\n");
    write(home + "/Downloads/hero.mp4", QByteArray(4096, 'v'));
}

// A file of `size` bytes no two runs share, so a stale copy can't pass.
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

// The same for a file too big to build in memory, a megabyte at a time.
bool bigFile(const QString &path, qint64 size, quint64 seed) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    quint64 x = seed * 0x9E3779B97F4A7C15ull + 1;
    std::vector<quint64> block(1 << 17);
    for (qint64 left = size; left > 0;) {
        for (quint64 &word : block) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            word = x;
        }
        const qint64 n = std::min<qint64>(left, qint64(block.size() * sizeof(quint64)));
        if (file.write(reinterpret_cast<const char *>(block.data()), n) != n)
            return false;
        left -= n;
    }
    return true;
}

QByteArray sha256(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return hash.result().toHex();
}

// runTransfer between two local paths, on this thread. `stopAt` cancels or
// suspends the token at the first checkpoint past that many bytes.
struct LocalSend {
    TransferPlan plan;
    QList<qint64> checkpoints;
    TransferOutcome run(qint64 stopAt = -1, bool suspend = false) {
        LocalFileSystem source, dest;
        TransferProgress progress;
        CancelToken token;
        const auto sink = [&](const QString &, const QString &partial, qint64 landed, qint64 size, qint64 modified,
                                const QString &version) {
            checkpoints << landed;
            plan.partial = partial;
            plan.checkpoint = landed;
            plan.size = size;
            plan.modified = modified;
            plan.version = version;
            if (stopAt >= 0 && landed > stopAt)
                suspend ? token.suspend() : token.cancel();
        };
        return runTransfer(source, dest, plan, progress, sink, token);
    }
};

// A queue on this computer alone, its journal at `journal`. `local` makes
// its sessions, so a test can make one fail.
std::unique_ptr<TransferEngine> localEngine(const QString &journal, TransferSlot::Factory local = {}) {
    if (!local)
        local = [] { return std::make_unique<LocalFileSystem>(); };
    TransferEngine::Ends ends;
    ends.factory = [local](const QString &) { return local; };
    ends.label = [](const QString &) { return QString("a server"); };
    return std::make_unique<TransferEngine>(ends, journal);
}

// Refuses to write the first `failures` times, as a dropped connection does.
struct FlakyFileSystem : LocalFileSystem {
    std::shared_ptr<std::atomic<int>> failures;
    explicit FlakyFileSystem(std::shared_ptr<std::atomic<int>> failures) : failures(std::move(failures)) {}
    FsError openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) override {
        if (failures->fetch_sub(1) > 0)
            return FsError(FsError::Network, "The connection to a server dropped.");
        return LocalFileSystem::openWrite(options, stream, token);
    }
};

// The app's Backend without a window, in `home`, as main.cpp makes it.
std::unique_ptr<Backend> headlessBackend(const QString &home) {
    Backend::Ssh ssh;
    ssh.settings.sshDir = home + "/.ssh";
    ssh.settings.identityAgent = home + "/.ssh/no-agent";
    ssh.secrets = std::make_shared<MemorySecretStore>();
    return std::make_unique<Backend>(
        Backend::Folders{home + "/.config/airlift-transfer", home + "/.local/state/airlift-transfer", home, home + "/.cache/airlift-transfer"},
        ssh);
}

// The first half of the kill-and-restart gate, in a process of its own:
// the Backend sends from/big.bin into to/, says so, and carries on until
// the test kills it.
int sendUntilKilled(const QString &home) {
    auto backend = headlessBackend(home);
    backend->left()->open(home + "/from");
    backend->right()->open(home + "/to");
    if (!QTest::qWaitFor([&] { return backend->left()->model()->find("big.bin") >= 0 && backend->right()->path() == home + "/to"; },
                         10000))
        return 2;
    backend->transfer(0, {"big.bin"});
    std::puts("sending");
    std::fflush(stdout);
    return QCoreApplication::exec();
}

// QTest::keyClicks takes only widgets; a Quick window gets one key at a time.
void typeText(QWindow *window, const QString &text) {
    for (const QChar c : text)
        QTest::keyClick(window, c.toLatin1());
}

// The real Main.qml with a real Theme, Translator and Backend, in a temp
// home so the desktop's own theme, language, files, settings and trash
// never count, collecting every warning the engine reports.
struct Window {
    QByteArray oldHome;
    Translator translator;
    Theme theme;
    std::unique_ptr<Backend> backend;
    SwipeGesture paneSwipe;
    WheelClock wheelClock;
    QQmlApplicationEngine engine;
    QStringList warnings;
    QStringList opened, edited;
    QQuickWindow *window = nullptr;

    // SSH reads the temp home's .ssh and keeps secrets in memory, unless
    // the test points it at a server's client folder.
    Window(QTemporaryDir &dir, Backend::Ssh ssh = {})
        : oldHome(qgetenv("HOME")), translator((qputenv("HOME", dir.path().toUtf8()), dir.filePath("language"))),
          theme(dir.path()) {
        if (ssh.settings.sshDir.isEmpty())
            ssh.settings.sshDir = dir.filePath(".ssh");
        if (ssh.settings.identityAgent.isEmpty())
            ssh.settings.identityAgent = ssh.settings.sshDir + "/no-agent";
        if (!ssh.secrets)
            ssh.secrets = std::make_shared<MemorySecretStore>();
        backend = std::make_unique<Backend>(Backend::Folders{dir.filePath(".config/airlift-transfer"),
                                                             dir.filePath(".local/state/airlift-transfer"), dir.path(),
                                                             dir.filePath(".cache/airlift-transfer")},
                                            ssh);
        backend->opener = [this](const QUrl &url) {
            opened << url.toLocalFile();
            return true;
        };
        backend->editor = [this](const QString &path) {
            edited << path;
            return true;
        };
        QCoreApplication::installTranslator(&translator);
        QObject::connect(&engine, &QQmlEngine::warnings, [this](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", backend.get());
        engine.rootContext()->setContextProperty("paneSwipe", &paneSwipe);
        engine.rootContext()->setContextProperty("wheelClock", &wheelClock);
        engine.addImageProvider("preview", backend->takePreviewImages());
        engine.load(QUrl("qrc:/Main.qml"));
        if (engine.rootObjects().isEmpty())
            return;
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        if (!window || !QTest::qWaitForWindowExposed(window))
            return;
        window->requestActivate();
        if (!QTest::qWaitForWindowActive(window))
            window = nullptr;
    }
    ~Window() {
        QCoreApplication::removeTranslator(&translator);
        qputenv("HOME", oldHome);
    }
    QObject *popup(const char *name) const { return window->findChild<QObject *>(name); }
};

} // namespace

class AirliftTests : public QObject {
    Q_OBJECT

    // Every XDG folder points here, so nothing a test does reaches the
    // real config, state or trash.
    QTemporaryDir m_xdg;

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        for (const char *name : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"}) {
            const QString path = m_xdg.filePath(name);
            QDir().mkpath(path);
            qputenv(name, path.toUtf8());
        }
    }

    // Hostile names are shown as what they are: a newline as ␊, and a
    // right-to-left override spelled out, so "gpj.exe" can't pose as
    // "exe.jpg".
    void namesAreMadeVisible() {
        QCOMPARE(FileEntry::visibleName("notes.md"), QString("notes.md"));
        QCOMPARE(FileEntry::visibleName(QString("two\nlines")), QString("two␊lines"));
        QCOMPARE(FileEntry::visibleName(QString("bell\x07")), QString("bell␇"));
        QCOMPARE(FileEntry::visibleName(QString("photo") + QChar(0x202E) + "gpj.exe"), QString("photo‹U+202E›gpj.exe"));
        QCOMPARE(FileEntry::visibleName(QString("a") + QChar(0x2066) + "b"), QString("a‹U+2066›b"));
        // Letters of any script are left alone.
        QCOMPARE(FileEntry::visibleName("Ελληνικά 日本語 العربية"), QString("Ελληνικά 日本語 العربية"));
    }

    void localListingSeesEveryKindOfItem() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("folder");
        QVERIFY(write(dir.filePath("file.txt"), QByteArray(1234, 'x')));
        QVERIFY(write(dir.filePath(".hidden"), "h"));
        QVERIFY(write(dir.filePath(QString("two\nlines")), ""));
        QVERIFY(write(dir.filePath("日本語.txt"), "jp"));
        QVERIFY(QFile::link(dir.filePath("folder"), dir.filePath("to-folder")));
        QVERIFY(QFile::link(dir.filePath("file.txt"), dir.filePath("to-file")));
        QVERIFY(QFile::link(dir.filePath("nowhere"), dir.filePath("broken")));
        const QDateTime then = QDateTime::fromString("2024-03-01T10:00:00Z", Qt::ISODate);
        QFile file(dir.filePath("file.txt"));
        QVERIFY(file.open(QIODevice::ReadWrite) && file.setFileTime(then, QFileDevice::FileModificationTime));
        file.close();

        LocalFileSystem fs;
        CollectingSink sink;
        QVERIFY(!fs.list(dir.path(), sink, CancelToken()).failed());
        QCOMPARE(sink.entries.size(), 8);
        QVERIFY(sink.find("folder")->isFolder());
        QCOMPARE(sink.find("file.txt")->size, 1234);
        QCOMPARE(sink.find("file.txt")->modified, then.toMSecsSinceEpoch());
        QVERIFY(sink.find(".hidden")->hidden());
        QVERIFY(sink.find(QString("two\nlines")));
        QVERIFY(sink.find("日本語.txt"));
        QCOMPARE(sink.find("to-folder")->type, FileEntry::Link);
        QVERIFY(sink.find("to-folder")->isFolder());
        // A link to a file is as big as the file.
        QCOMPARE(sink.find("to-file")->size, 1234);
        QVERIFY(!sink.find("to-file")->isFolder());
        QCOMPARE(sink.find("broken")->type, FileEntry::Link);
        QVERIFY(!sink.find("broken")->isFolder());
    }

    void localListingComesInChunksAndStopsWhenCancelled() {
        QTemporaryDir dir;
        for (int i = 0; i < 2500; ++i)
            QVERIFY(write(dir.filePath(QString("f%1").arg(i)), ""));
        LocalFileSystem fs;
        CollectingSink sink;
        QVERIFY(!fs.list(dir.path(), sink, CancelToken()).failed());
        QCOMPARE(sink.entries.size(), 2500);
        QVERIFY(sink.chunks >= 3);

        CancelToken token;
        token.cancel();
        CollectingSink stopped;
        QCOMPARE(fs.list(dir.path(), stopped, token).kind, FsError::Cancelled);
        QVERIFY(stopped.entries.size() < 2500);
    }

    // Each failure says what happened to what, and what to do; the system's
    // own words go in the detail.
    void localErrorsNameTheThingAndTheRemedy() {
        QTemporaryDir dir;
        LocalFileSystem fs;
        CollectingSink sink;
        const FsError missing = fs.list(dir.filePath("Gone"), sink, CancelToken());
        QCOMPARE(missing.kind, FsError::NotFound);
        QCOMPARE(missing.message, QString("Gone isn't there any more."));
        QVERIFY(missing.detail.contains("No such file"));
        QVERIFY(!missing.retryable);

        QVERIFY(write(dir.filePath("plain.txt"), ""));
        QCOMPARE(fs.list(dir.filePath("plain.txt"), sink, CancelToken()).kind, FsError::NotAFolder);

        if (geteuid() != 0) {
            QDir(dir.path()).mkpath("Private");
            QFile::setPermissions(dir.filePath("Private"), QFileDevice::Permissions());
            const FsError denied = fs.list(dir.filePath("Private"), sink, CancelToken());
            QFile::setPermissions(dir.filePath("Private"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            QCOMPARE(denied.kind, FsError::PermissionDenied);
            QCOMPARE(denied.message, QString("You can't open Private. Check its permissions, or choose another folder."));
        }
    }

    // A rename never replaces what is already there, on any disk.
    void renameNeverReplaces() {
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("a.txt"), "a"));
        QVERIFY(write(dir.filePath("b.txt"), "b"));
        LocalFileSystem fs;
        const FsError taken = fs.rename(dir.filePath("a.txt"), dir.filePath("b.txt"), CancelToken());
        QCOMPARE(taken.kind, FsError::Exists);
        QCOMPARE(taken.message, QString("There's already an item named b.txt here. Choose another name."));
        QFile b(dir.filePath("b.txt"));
        QVERIFY(b.open(QIODevice::ReadOnly) && b.readAll() == "b");
        QVERIFY(QFile::exists(dir.filePath("a.txt")));

        QCOMPARE(LocalFileSystem::checkName("x/y").kind, FsError::NameRejected);
        QCOMPARE(LocalFileSystem::checkName(" ").kind, FsError::NameRejected);
        QCOMPARE(fs.rename(dir.filePath("a.txt"), dir.filePath(".."), CancelToken()).kind, FsError::NameRejected);
        QVERIFY(!fs.rename(dir.filePath("a.txt"), dir.filePath("c.txt"), CancelToken()).failed());
        QVERIFY(QFile::exists(dir.filePath("c.txt")) && !QFile::exists(dir.filePath("a.txt")));

        QVERIFY(!fs.makeFolder(dir.filePath("New"), CancelToken()).failed());
        QCOMPARE(fs.makeFolder(dir.filePath("New"), CancelToken()).kind, FsError::Exists);
    }

    // Moved to the trash and put back, with the trash's note of where it
    // came from gone too.
    void trashedItemsComeBack() {
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("old.txt"), "keep me"));
        LocalFileSystem fs;
        QStringList trashed;
        QVERIFY(!fs.trash({dir.filePath("old.txt")}, trashed, CancelToken()).failed());
        QCOMPARE(trashed.size(), 1);
        QVERIFY(!QFile::exists(dir.filePath("old.txt")));
        QVERIFY(QFile::exists(trashed[0]));
        // In the test's own trash, never the user's.
        QVERIFY(trashed[0].startsWith(qEnvironmentVariable("XDG_DATA_HOME")) || trashed[0].startsWith(dir.path()));
        const QString info = QFileInfo(trashed[0]).absolutePath() + "/../info/" + QFileInfo(trashed[0]).fileName() + ".trashinfo";
        QVERIFY(QFile::exists(info));

        QVERIFY(!fs.restore(trashed[0], dir.filePath("old.txt"), CancelToken()).failed());
        QFile back(dir.filePath("old.txt"));
        QVERIFY(back.open(QIODevice::ReadOnly) && back.readAll() == "keep me");
        QVERIFY(!QFile::exists(info));
    }

    // Folders first, then natural order, ignoring case: file2 before file10.
    void sortingPutsFoldersFirstInNaturalOrder() {
        FileEntries entries{fakeEntry("file10", FileEntry::File, 10, 3000), fakeEntry("file2", FileEntry::File, 300, 1000),
                            fakeEntry("File1", FileEntry::File, 20, 2000), fakeEntry("b", FileEntry::File, 1, 4000),
                            fakeEntry("z dir", FileEntry::Folder, 0, 100), fakeEntry("A dir", FileEntry::Folder, 0, 5000)};
        QCOMPARE(names(FileListModel::sorted(entries, {})), QStringList({"A dir", "z dir", "b", "File1", "file2", "file10"}));
        QCOMPARE(names(FileListModel::sorted(entries, {SortOrder::Name, true})),
                 QStringList({"z dir", "A dir", "file10", "file2", "File1", "b"}));
        // Size sorts files only; folders keep their names' order.
        QCOMPARE(names(FileListModel::sorted(entries, {SortOrder::Size, true})),
                 QStringList({"A dir", "z dir", "file2", "File1", "file10", "b"}));
        QCOMPARE(names(FileListModel::sorted(entries, {SortOrder::Modified, false})),
                 QStringList({"z dir", "A dir", "file2", "File1", "file10", "b"}));
    }

    // A refresh of the folder shown changes rows in place, so the view keeps
    // its place; marks are kept by name.
    void aRefreshChangesRowsInPlace() {
        FileListModel model;
        FileEntries entries;
        for (int i = 0; i < 200; ++i)
            entries << fakeEntry(QString("file%1").arg(i, 3, 10, QChar('0')), FileEntry::File, i);
        model.setEntries(entries, false);
        QTRY_COMPARE(model.rowCount(), 200);
        model.setMarked(model.find("file150"), true);

        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        FileEntries next = entries;
        next.removeAt(10);
        next[20].size = 9999;
        next << fakeEntry("file050b") << fakeEntry("new folder", FileEntry::Folder);
        model.setEntries(next, true);
        QTRY_COMPARE(model.rowCount(), 201);
        QCOMPARE(resets.size(), 0);
        QCOMPARE(removed.size(), 1);
        QCOMPARE(inserted.size(), 2);
        QVERIFY(changed.size() >= 1);
        QCOMPARE(model.nameAt(0), QString("new folder"));
        QCOMPARE(model.at(model.find("file021")).size, 9999);
        QVERIFY(model.find("file010") < 0);
        QCOMPARE(rowNames(model), names(FileListModel::sorted(next, {})));
        QCOMPARE(model.markedNames(), QStringList{"file150"});

        // Most of the folder changed: one reset is cheaper than many moves.
        FileEntries other;
        for (int i = 0; i < 150; ++i)
            other << fakeEntry(QString("other%1").arg(i));
        model.setEntries(other, true);
        QTRY_COMPARE(model.rowCount(), 150);
        QCOMPARE(resets.size(), 1);
        QCOMPARE(model.markedCount(), 0);
    }

    // Hidden files and the filter shape the rows without another listing.
    void hiddenFilesAndTheFilterShapeTheRows() {
        FileListModel model;
        model.setEntries({fakeEntry(".env"), fakeEntry("notes.md"), fakeEntry("Notebook", FileEntry::Folder), fakeEntry("index.html")}, false);
        QTRY_COMPARE(model.rowCount(), 3);
        QCOMPARE(model.hiddenCount(), 1);
        model.setShowHidden(true);
        QCOMPARE(model.rowCount(), 4);
        model.setFilter("NOTE");
        QCOMPARE(rowNames(model), QStringList({"Notebook", "notes.md"}));
        QCOMPARE(model.total(), 4);
        model.setFilter("");
        QCOMPARE(model.rowCount(), 4);
    }

    // Leaving a folder cancels its listing, and an answer that comes late
    // anyway is dropped: the pane shows only the folder it is on.
    void aLateListingIsDropped() {
        auto state = std::make_shared<FakeFileSystem::State>();
        state->folders["/slow"] = {fakeEntry("slow-1"), fakeEntry("slow-2")};
        state->folders["/fast"] = {fakeEntry("fast-1")};
        state->delayMs["/slow"] = 500;
        Connection connection([state] { return std::make_unique<FakeFileSystem>(state); }, "fake");
        Pane pane(&connection, "/home", false);
        QStringList seen;
        connect(pane.model(), &QAbstractItemModel::rowsInserted, this, [&] { seen << rowNames(*pane.model()); });
        connect(pane.model(), &QAbstractItemModel::modelReset, this, [&] { seen << rowNames(*pane.model()); });

        pane.open("/slow");
        QTest::qWait(50);
        pane.open("/fast");
        QTRY_COMPARE(rowNames(*pane.model()), QStringList{"fast-1"});
        QTRY_COMPARE(state->cancelled, 1);
        QTest::qWait(600);
        QCOMPARE(rowNames(*pane.model()), QStringList{"fast-1"});
        QVERIFY(!seen.join(',').contains("slow"));

        // A folder opened again shows its last listing at once.
        pane.open("/slow");
        QTRY_COMPARE(rowNames(*pane.model()), QStringList({"slow-1", "slow-2"}));
        pane.back();
        QTRY_COMPARE(rowNames(*pane.model()), QStringList{"fast-1"});
        QCOMPARE(pane.path(), QString("/fast"));
    }

    void aFailedListingSaysWhy() {
        auto state = std::make_shared<FakeFileSystem::State>();
        state->errors["/locked"] = FsError(FsError::PermissionDenied, "You can't open locked.", "Permission denied");
        Connection connection([state] { return std::make_unique<FakeFileSystem>(state); }, "fake");
        Pane pane(&connection, "/home", false);
        pane.open("/locked");
        QTRY_VERIFY(pane.error().failed());
        QCOMPARE(pane.error().message, QString("You can't open locked."));
        QCOMPARE(pane.model()->rowCount(), 0);
    }

    // The gate: 50,000 files list, sort and show quickly, and scroll to the
    // end with the keyboard. Timings are printed for the report.
    void aFolderOfFiftyThousandFilesShowsQuickly() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString big = dir.filePath("Big");
        QDir().mkpath(big);
        QElapsedTimer made;
        made.start();
        for (int i = 0; i < 50000; ++i) {
            const QByteArray name = QFile::encodeName(big + QString("/photo-%1.jpg").arg(i));
            const int fd = ::open(name.constData(), O_CREAT | O_WRONLY, 0644);
            QVERIFY(fd >= 0);
            ::close(fd);
        }
        qInfo("made 50,000 files in %lld ms", made.elapsed());

        Window w(dir);
        QVERIFY(w.window);
        Pane *pane = w.backend->left();
        QTRY_VERIFY(pane->model()->rowCount() > 0);
        QElapsedTimer shown;
        shown.start();
        pane->open(big);
        QTRY_VERIFY_WITH_TIMEOUT(pane->model()->rowCount() == 50000, 10000);
        const qint64 ms = shown.elapsed();
        qInfo("listed, sorted and showed 50,000 files in %lld ms", ms);
        QVERIFY2(ms < 3000, qPrintable(QString::number(ms)));
        QCOMPARE(pane->model()->nameAt(0), QString("photo-0.jpg"));
        QCOMPARE(pane->model()->nameAt(9), QString("photo-9.jpg"));
        QCOMPARE(pane->model()->nameAt(10), QString("photo-10.jpg"));

        // The keyboard reaches the end, and the view follows it.
        auto *list = item(w.window->contentItem(), "fileList");
        QVERIFY(list);
        QTest::keyClick(w.window, Qt::Key_End);
        QCOMPARE(pane->currentIndex(), 49999);
        QTRY_VERIFY(list->property("contentY").toReal() > 50000 * 20);
        // Frames while scrolling a page at a time, drawn and timed.
        QElapsedTimer frames;
        frames.start();
        for (int i = 0; i < 60; ++i) {
            QTest::keyClick(w.window, Qt::Key_PageUp);
            w.window->grabWindow();
        }
        qInfo("60 page-up frames: %.1f ms a frame (software renderer, grab included)", frames.elapsed() / 60.0);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // The real window, from the keyboard: moving, opening, selecting,
    // filtering, hidden files, history and panes, with no QML warning.
    void windowWorksFromTheKeyboard() {
        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        QTRY_COMPARE(left->path(), dir.path());
        QTRY_COMPARE(rowNames(*left->model()), QStringList({"Code", "Downloads", "Empty"}));

        QCOMPARE(left->currentIndex(), 0);
        QTest::keyClick(window, Qt::Key_J);
        QCOMPARE(left->currentIndex(), 1);
        QTest::keyClick(window, Qt::Key_K);
        QCOMPARE(left->currentIndex(), 0);
        // Into Code, then site, and back out to land on site.
        QTest::keyClick(window, Qt::Key_L);
        QTRY_COMPARE(left->path(), dir.filePath("Code"));
        QTRY_COMPARE(left->model()->rowCount(), 1);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(left->path(), dir.filePath("Code/site"));
        QTRY_COMPARE(rowNames(*left->model()), QStringList({"assets", "src", "index.html", "notes.md"}));
        QTest::keyClick(window, Qt::Key_H);
        QTRY_COMPARE(left->path(), dir.filePath("Code"));
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("site"));
        QTest::keyClick(window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE(left->path(), dir.filePath("Code/site"));
        QTest::keyClick(window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE(left->path(), dir.filePath("Code"));
        // Right opens the row with the keyboard, once the listing is back.
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("site"));
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(left->path(), dir.filePath("Code/site"));
        QTRY_COMPARE(left->model()->rowCount(), 4);

        // Enter on a file opens it in its app.
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(w.opened, QStringList{dir.filePath("Code/site/notes.md")});

        // Marks: one, extended, all and none; Esc clears them.
        left->setCurrentIndex(0);
        QTest::keyClick(window, Qt::Key_X);
        QCOMPARE(left->model()->markedCount(), 1);
        QTest::keyClick(window, Qt::Key_J, Qt::ShiftModifier);
        QCOMPARE(left->model()->markedCount(), 2);
        QCOMPARE(left->selection(), QStringList({"assets", "src"}));
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(left->model()->markedCount(), 4);
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(left->model()->markedCount(), 0);
        QTest::keyClick(window, Qt::Key_X);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(left->model()->markedCount(), 0);

        // The filter narrows the rows as it is typed; Esc in it clears it.
        QTest::keyClick(window, Qt::Key_Slash);
        auto *filter = item(window->contentItem(), "filterField");
        QTRY_VERIFY(filter->hasActiveFocus());
        typeText(window, "no");
        QTRY_COMPARE(rowNames(*left->model()), QStringList{"notes.md"});
        // Single keys type while the filter has the keyboard.
        QTest::keyClick(window, Qt::Key_J);
        QCOMPARE(left->filter(), QString("noj"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_COMPARE(left->model()->rowCount(), 4);
        QVERIFY(!filter->isVisible());

        // Hidden files show and hide, for both panes, and are remembered.
        QTest::keyClick(window, Qt::Key_Period);
        QTRY_COMPARE(left->model()->rowCount(), 5);
        QVERIFY(w.backend->showHidden());
        QTest::keyClick(window, Qt::Key_Period);
        QTRY_COMPARE(left->model()->rowCount(), 4);

        // Tab moves the keyboard to the other pane.
        QCOMPARE(window->property("side").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Tab);
        QCOMPARE(window->property("side").toInt(), 1);
        Pane *right = w.backend->right();
        QTRY_COMPARE(right->path(), dir.filePath("Downloads"));
        QTest::keyClick(window, Qt::Key_J);
        QCOMPARE(left->currentIndex(), 0);
        QTest::keyClick(window, Qt::Key_Tab);
        QCOMPARE(window->property("side").toInt(), 0);

        // 1, 2 and 3 choose what shows.
        auto *sidebar = item(window->contentItem(), "sidebar");
        auto *rightPane = item(window->contentItem(), "rightPane");
        QTest::keyClick(window, Qt::Key_1);
        QTRY_VERIFY(!sidebar->isVisible() && !rightPane->isVisible());
        QTest::keyClick(window, Qt::Key_2);
        QTRY_VERIFY(!sidebar->isVisible() && rightPane->isVisible());
        QTest::keyClick(window, Qt::Key_3);
        QTRY_VERIFY(sidebar->isVisible() && rightPane->isVisible());

        // D, ? and O.
        const bool light = w.theme.light();
        QTest::keyClick(window, Qt::Key_D);
        QCOMPARE(w.theme.light(), !light);
        QTest::keyClick(window, Qt::Key_Question);
        QTRY_VERIFY(w.popup("help")->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Question);
        QTRY_VERIFY(!w.popup("help")->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_O);
        QTRY_VERIFY(w.popup("optionsMenu")->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!w.popup("optionsMenu")->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Rename, new folder and trash, each with its key, and Z to undo.
    void windowRenamesMakesFoldersAndTrashes() {
        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        left->open(dir.filePath("Code/site"));
        QTRY_COMPARE(left->model()->rowCount(), 4);
        auto *names = w.popup("nameDialog");

        // F2 starts with the name, its extension left out of the selection.
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_F2);
        QTRY_VERIFY(names->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Backspace);
        typeText(window, "readme");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!names->property("visible").toBool());
        QTRY_VERIFY(QFile::exists(dir.filePath("Code/site/readme.md")));
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("readme.md"));
        QTRY_VERIFY(w.backend->undoable());
        QTest::keyClick(window, Qt::Key_Z);
        QTRY_VERIFY(QFile::exists(dir.filePath("Code/site/notes.md")));
        QVERIFY(!QFile::exists(dir.filePath("Code/site/readme.md")));

        // A name that is taken keeps the dialog up and says so.
        QTRY_COMPARE(left->model()->find("notes.md") >= 0, true);
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_F2);
        QTRY_VERIFY(names->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "index.html");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(names->property("error").toString(), QString("There's already an item named index.html here. Choose another name."));
        QVERIFY(names->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!names->property("visible").toBool());

        // Shift+N makes a folder and puts the keyboard on it.
        QTest::keyClick(window, Qt::Key_N, Qt::ShiftModifier);
        QTRY_VERIFY(names->property("visible").toBool());
        typeText(window, "drafts");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(QFileInfo(dir.filePath("Code/site/drafts")).isDir());
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("drafts"));
        QTRY_VERIFY(!names->property("visible").toBool());

        // Delete asks, then moves both marked items to the trash; Z puts them back.
        left->setCurrentIndex(left->model()->find("index.html"));
        QTest::keyClick(window, Qt::Key_X);
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_X);
        QTest::keyClick(window, Qt::Key_Delete);
        auto *confirm = w.popup("confirm");
        QTRY_VERIFY(confirm->property("visible").toBool());
        QCOMPARE(confirm->property("title").toString(), QString("Move 2 items to the trash?"));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!QFile::exists(dir.filePath("Code/site/index.html")));
        QVERIFY(!QFile::exists(dir.filePath("Code/site/notes.md")));
        QTRY_COMPARE(left->model()->rowCount(), 3);
        QTRY_VERIFY(w.backend->undoable());
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Z);
        QTRY_VERIFY(QFile::exists(dir.filePath("Code/site/index.html")) && QFile::exists(dir.filePath("Code/site/notes.md")));
        QTRY_COMPARE(left->model()->rowCount(), 5);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Each rule changes the part of the name it should: find and replace
    // the whole name, case, prefix and suffix the name before its
    // extension (a folder's or dotfile's name is all name), numbers padded
    // to the widest, in the order given.
    void batchRenameRulesChangeTheRightPart() {
        const auto to = [](const QList<RenameItem> &items, const RenameRules &rules) {
            QStringList names;
            for (const RenameRow &row : BatchRename::plan(items, rules, {}))
                names << row.to;
            return names;
        };
        RenameRules upper;
        upper.letterCase = RenameRules::Upper;
        QCOMPARE(to({{"report.final.pdf", false}, {"v1.2", true}}, upper), QStringList({"REPORT.FINAL.pdf", "V1.2"}));
        RenameRules suffix;
        suffix.suffix = " old";
        QCOMPARE(to({{"v1.2", true}, {".bashrc", false}, {"a.tar.gz", false}}, suffix),
                 QStringList({"v1.2 old", ".bashrc old", "a.tar old.gz"}));
        RenameRules title;
        title.letterCase = RenameRules::Title;
        QCOMPARE(to({{"MY_holiday-photo.JPG", false}}, title), QStringList({"My_Holiday-Photo.JPG"}));
        RenameRules extension;
        extension.find = ".JPEG";
        extension.replace = ".jpg";
        QCOMPARE(to({{"cat.jpeg", false}, {"dog.JPEG", false}}, extension), QStringList({"cat.jpg", "dog.jpg"}));
        RenameRules numbered;
        numbered.prefix = "Trip ";
        numbered.numberFrom = 9;
        QCOMPARE(to({{"c.png", false}, {"a.png", false}, {"b.png", false}}, numbered),
                 QStringList({"Trip c 09.png", "Trip a 10.png", "Trip b 11.png"}));
        // Replaced with nothing, the number is the whole name.
        RenameRules bare;
        bare.find = "IMG_";
        bare.numberFrom = 1;
        QCOMPARE(to({{"IMG_.jpg", false}, {"img_.jpg", false}}, bare), QStringList({"1.jpg", "2.jpg"}));
    }

    // A name two items would share, or one already in the folder, blocks
    // the batch; a name an item is leaving doesn't.
    void batchRenameBlocksEveryCollision() {
        RenameRules lower;
        lower.letterCase = RenameRules::Lower;
        const QList<RenameRow> clash = BatchRename::plan({{"Notes.md", false}, {"NOTES.md", false}, {"Todo.md", false}}, lower, {"todo.md"});
        QVERIFY(!clash[0].problem.isEmpty());
        QVERIFY(!clash[1].problem.isEmpty());
        QCOMPARE(clash[2].problem, QString("This folder already has an item with this name."));
        // "a" becomes "a a" while "a a" becomes "a a a a": a chain, not a clash.
        RenameRules grow;
        grow.find = "a";
        grow.replace = "a a";
        const QList<RenameRow> chain = BatchRename::plan({{"a", false}, {"a a", false}}, grow, {"b"});
        QCOMPARE(chain[0].to, QString("a a"));
        QCOMPARE(chain[1].to, QString("a a a a"));
        QVERIFY(chain[0].problem.isEmpty() && chain[1].problem.isEmpty());
        // An unchanged item keeps its name, which no other may take.
        RenameRules strip;
        strip.find = "-copy";
        const QList<RenameRow> kept = BatchRename::plan({{"x.txt", false}, {"x-copy.txt", false}}, strip, {});
        QVERIFY(kept[0].problem.isEmpty());
        QVERIFY(!kept[1].problem.isEmpty());
        // A slash would move it elsewhere.
        RenameRules slash;
        slash.prefix = "a/";
        QCOMPARE(BatchRename::plan({{"x", false}}, slash, {}).first().problem, QString("A name can't contain a slash."));
    }

    // Whatever the moves, no step lands on a name still held, and every
    // item ends where it was meant to: run on a pretend folder.
    void batchRenameStepsNeverNeedToReplace() {
        const QList<QList<QPair<QString, QString>>> cases{
            {{"a", "b"}, {"b", "a"}},
            {{"a", "b"}, {"b", "c"}, {"c", "d"}},
            {{"1", "2"}, {"2", "3"}, {"3", "1"}, {"x", "y"}},
            {{"a", "b"}, {"b", "a"}, {"c", "d"}, {"d", "c"}, {"e", "e"}},
        };
        for (const auto &moves : cases) {
            QHash<QString, QString> folder; // name -> which item it is
            for (const auto &move : moves)
                folder.insert(move.first, move.first);
            for (const auto &[from, to] : BatchRename::steps(moves, "t1")) {
                QVERIFY2(folder.contains(from), qPrintable(from));
                QVERIFY2(!folder.contains(to), qPrintable(to + " is taken"));
                folder.insert(to, folder.take(from));
            }
            for (const auto &move : moves)
                QCOMPARE(folder.value(move.second), move.first);
            QCOMPARE(folder.size(), moves.size());
        }
    }

    // F2 with several selected: the list shows each name before and after
    // as the rules are typed, a clash blocks Rename, and Return renames
    // them all on disk, one name freed before another takes it; Z puts
    // every one back.
    void windowRenamesSeveralAtOnce() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString folder = dir.filePath("Shots");
        QDir().mkpath(folder);
        for (const QString &name : QStringList{"a.png", "aa.png", "b.png", "taken.png"})
            QVERIFY(write(folder + '/' + name, name.toUtf8()));
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        left->open(folder);
        QTRY_COMPARE(left->model()->rowCount(), 4);
        for (const QString &name : QStringList{"a.png", "aa.png", "b.png"}) {
            left->setCurrentIndex(left->model()->find(name));
            QTest::keyClick(window, Qt::Key_X);
        }
        QTest::keyClick(window, Qt::Key_F2);
        auto *dialog = w.popup("batchRename");
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("title").toString(), QString("Rename 3 items"));
        auto *button = dialog->findChild<QObject *>("renameButton");
        QVERIFY(!button->property("enabled").toBool());

        // "b" to "taken" clashes with an item left out.
        typeText(window, "b");
        QTest::keyClick(window, Qt::Key_Tab);
        typeText(window, "taken");
        QTRY_COMPARE(dialog->property("problems").toInt(), 1);
        QVERIFY(!button->property("enabled").toBool());
        auto *summary = dialog->findChild<QObject *>("renameSummary");
        QCOMPARE(summary->property("text").toString(), QString("1 name can't be used."));
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(dialog->property("visible").toBool());

        // "a" to "aa": "a.png", listed first, wants "aa.png", which must
        // move on first. "b" stays.
        dialog->findChild<QObject *>("findField")->setProperty("text", "a");
        dialog->findChild<QObject *>("replaceField")->setProperty("text", "aa");
        QMetaObject::invokeMethod(dialog, "refresh");
        QTRY_COMPARE(dialog->property("problems").toInt(), 0);
        QCOMPARE(dialog->property("changes").toInt(), 2);
        QHash<QString, QString> planned;
        for (const QVariant &row : dialog->property("rows").toList())
            planned.insert(row.toMap().value("from").toString(), row.toMap().value("to").toString());
        QCOMPARE(planned.value("a.png"), QString("aa.png"));
        QCOMPARE(planned.value("aa.png"), QString("aaaa.png"));
        QCOMPARE(planned.value("b.png"), QString("b.png"));
        QCOMPARE(summary->property("text").toString(), QString("2 names change."));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(QFile::exists(folder + "/aaaa.png"));
        QFile renamed(folder + "/aa.png");
        QVERIFY(renamed.open(QIODevice::ReadOnly));
        QCOMPARE(renamed.readAll(), QByteArray("a.png"));
        QVERIFY(!QFile::exists(folder + "/a.png"));
        QTRY_VERIFY(w.backend->undoable());
        QTest::keyClick(window, Qt::Key_Z);
        QTRY_VERIFY(QFile::exists(folder + "/a.png"));
        QFile back(folder + "/aa.png");
        QVERIFY(back.open(QIODevice::ReadOnly));
        QCOMPARE(back.readAll(), QByteArray("aa.png"));
        QVERIFY(!QFile::exists(folder + "/aaaa.png"));
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Space reads only what it shows: a text's first 128 KB, cut at a
    // line and never through a character; a picture whole, scaled to fit,
    // unless it is too large to read at all; and nothing past the first
    // bytes of anything else.
    void aPreviewReadsOnlyABoundedPart() {
        QTemporaryDir dir;
        // Counts what each read takes from the disk.
        struct Counting : LocalFileSystem {
            qint64 read = 0;
            struct Stream : ReadStream {
                std::unique_ptr<ReadStream> inner;
                qint64 *count;
                qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
                    const qint64 got = inner->read(buffer, size, error, token);
                    *count += std::max<qint64>(got, 0);
                    return got;
                }
            };
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream, const CancelToken &token) override {
                auto counted = std::make_unique<Stream>();
                counted->count = &read;
                const FsError error = LocalFileSystem::openRead(path, offset, counted->inner, token);
                stream = std::move(counted);
                return error;
            }
        };
        const auto look = [&](const QString &name, qint64 &read) {
            Counting fs;
            const Preview preview = PreviewReader::read(fs, dir.filePath(name), QFileInfo(dir.filePath(name)).size(), {});
            read = fs.read;
            return preview;
        };
        qint64 read = 0;

        QByteArray lines;
        for (int i = 0; lines.size() < 5'000'000; ++i)
            lines += "line " + QByteArray::number(i) + " of a long log\n";
        QVERIFY(write(dir.filePath("server.log"), lines));
        Preview text = look("server.log", read);
        QCOMPARE(text.kind, Preview::Text);
        QVERIFY(text.cut);
        QVERIFY(text.text.startsWith("line 0 of a long log\nline 1 "));
        QVERIFY(text.text.endsWith("of a long log\n"));
        QVERIFY(text.text.size() <= PreviewReader::TextLimit);
        QVERIFY2(read <= PreviewReader::TextLimit + 1, qPrintable(QString::number(read)));

        // One line, so the cut falls inside a two-byte character.
        QByteArray accents = "a";
        while (accents.size() < 300'000)
            accents += "é";
        QVERIFY(write(dir.filePath("accents.txt"), accents));
        text = look("accents.txt", read);
        QCOMPARE(text.kind, Preview::Text);
        QVERIFY(text.cut);
        QVERIFY(!text.text.contains(QChar(0xFFFD)));
        QVERIFY(text.text.endsWith(QString::fromUtf8("éé")));

        // Code with a type of its own is still text; a file with NULs isn't.
        QVERIFY(write(dir.filePath("app.json"), "{\"name\": \"airlift\"}\n"));
        QCOMPARE(look("app.json", read).kind, Preview::Text);
        QVERIFY(write(dir.filePath("blob.bin"), noise(1'000'000, 7)));
        const Preview binary = look("blob.bin", read);
        QCOMPARE(binary.kind, Preview::None);
        QCOMPARE(binary.message, QString("Airlift can't preview this kind of file."));
        QVERIFY(read <= 4096);
        QVERIFY(write(dir.filePath("empty.txt"), ""));
        QCOMPARE(look("empty.txt", read).message, QString("This file is empty."));

        QImage wide(3000, 1500, QImage::Format_RGB32);
        wide.fill(Qt::darkCyan);
        QVERIFY(wide.save(dir.filePath("wide.png")));
        const Preview picture = look("wide.png", read);
        QCOMPARE(picture.kind, Preview::Image);
        QCOMPARE(picture.image.size(), QSize(2048, 1024));
        QCOMPARE(picture.type, QString("PNG image"));

        // Too large to decode: only enough is read to know it's a picture.
        QFile huge(dir.filePath("huge.png"));
        QVERIFY(huge.open(QIODevice::WriteOnly));
        QFile small(dir.filePath("wide.png"));
        QVERIFY(small.open(QIODevice::ReadOnly));
        huge.write(small.readAll());
        huge.resize(PreviewReader::ImageLimit + 1);
        huge.close();
        const Preview tooLarge = look("huge.png", read);
        QCOMPARE(tooLarge.kind, Preview::None);
        QCOMPARE(tooLarge.message, QString("This picture is too large to preview."));
        QVERIFY(read <= 4096);

        // A damaged picture says so, rather than showing nothing.
        QFile whole(dir.filePath("wide.png"));
        QVERIFY(whole.open(QIODevice::ReadOnly));
        QVERIFY(write(dir.filePath("broken.png"), whole.read(200)));
        QCOMPARE(look("broken.png", read).message,
                 QString("This picture can't be read. It may be damaged, or in a form Airlift doesn't know."));
    }

    // Space shows the file the keyboard is on, J moves on to the next
    // and shows it, a folder says to open it, and Space closes.
    void windowPreviewsWithSpace() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString folder = dir.filePath("Look");
        QDir().mkpath(folder + "/album");
        QImage photo(1200, 800, QImage::Format_RGB32);
        photo.fill(Qt::darkMagenta);
        QVERIFY(photo.save(folder + "/beach.png"));
        QVERIFY(write(folder + "/notes.md", "# Notes\n\nPack the <b>camera</b>.\n"));
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        left->open(folder);
        QTRY_COMPARE(left->model()->rowCount(), 3);
        left->setCurrentIndex(left->model()->find("beach.png"));
        QTest::keyClick(window, Qt::Key_Space);
        auto *preview = w.popup("preview");
        QTRY_VERIFY(preview->property("visible").toBool());
        QTRY_COMPARE(preview->property("shown").toMap().value("kind").toString(), QString("image"));
        auto *content = preview->property("contentItem").value<QQuickItem *>();
        auto *image = item(content, "previewImage");
        QTRY_COMPARE(image->property("status").toInt(), 1); // Image.Ready
        QVERIFY(image->width() > 100);
        const QString detail = item(content, "previewDetail")->property("text").toString();
        QVERIFY2(detail.startsWith("PNG image  ·  ") && detail.endsWith("B  ·  1200 × 800"), qPrintable(detail));

        // J: on to notes.md, shown as text, its markup as written.
        QTest::keyClick(window, Qt::Key_J);
        QTRY_COMPARE(preview->property("shown").toMap().value("kind").toString(), QString("text"));
        QCOMPARE(left->model()->nameAt(left->currentIndex()), QString("notes.md"));
        QCOMPARE(item(content, "previewName")->property("text").toString().mid(1), QString("notes.md"));
        QCOMPARE(item(content, "previewText")->property("text").toString(), QString("# Notes\n\nPack the <b>camera</b>.\n"));
        QVERIFY(!image->isVisible());

        // K twice: back past the picture to the folder.
        QTest::keyClick(window, Qt::Key_K);
        QTest::keyClick(window, Qt::Key_K);
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("album"));
        QTRY_COMPARE(item(content, "previewMessage")->property("text").toString(),
                     QString("Folders have no preview. Press Enter to open this one."));
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!preview->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // E on a server's file opens a private copy; a save written into it
    // and one that replaces it are both sent back, through the transfer
    // engine; a file someone changed on the server meanwhile is asked
    // about before it is written over; a refused save keeps the changes;
    // and the copy goes when Airlift does. A local file opens as it is.
    void windowEditsAServerFileAndSendsEachSave() {
        if (!QFile::exists("/usr/sbin/sshd"))
            QSKIP("OpenSSH's sshd isn't installed.");
        qunsetenv("SSH_AUTH_SOCK");
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        const QString remote = sshd.path("site");
        QDir().mkpath(remote);
        QVERIFY(write(remote + "/notes.md", "first\n"));
        QVERIFY(sshd.start());
        const auto onServer = [&] {
            QFile file(remote + "/notes.md");
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(missing)");
        };

        QTemporaryDir dir;
        makeHome(dir.path());
        Backend::Ssh ssh;
        ssh.settings.sshDir = sshd.clientDir();
        ssh.settings.timeoutSeconds = 5;
        QString copy;
        {
            Window w(dir, ssh);
            QVERIFY(w.window);
            QQuickWindow *window = w.window;
            w.backend->edits()->setPause(150);
            Pane *left = w.backend->left();
            QTRY_COMPARE(left->model()->rowCount(), 3);

            // Here, E opens the file itself; a folder isn't edited.
            QTest::keyClick(window, Qt::Key_E);
            left->open(dir.filePath("Code/site"));
            QTRY_COMPARE(left->model()->rowCount(), 4);
            left->setCurrentIndex(left->model()->find("notes.md"));
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(w.edited, QStringList{dir.filePath("Code/site/notes.md")});
            w.edited.clear();

            const QString id = w.backend->saveServer({{"host", "127.0.0.1"}, {"port", QString::number(sshd.port())},
                                                      {"user", Sshd::user()}, {"name", "web-01"}, {"path", remote}})
                                   .value("id")
                                   .toString();
            QVERIFY(!id.isEmpty());
            w.backend->openServer(0, id);
            auto *signIn = w.popup("signIn");
            QTRY_VERIFY(signIn->property("visible").toBool());
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(!signIn->property("visible").toBool());
            QTRY_COMPARE(left->path(), remote);
            QTRY_COMPARE(left->model()->rowCount(), 1);
            left->setCurrentIndex(0);
            // A small file comes over the browsing connection, not the engine.
            QSignalSpy queued(w.backend->transfers(), &QAbstractItemModel::rowsInserted);
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(w.edited.size(), 1);
            QCOMPARE(queued.size(), 0);
            copy = w.edited.first();
            QVERIFY2(copy.startsWith(dir.filePath(".cache/airlift-transfer/edit/")), qPrintable(copy));
            QVERIFY(copy.endsWith("/notes.md"));
            QCOMPARE(QFileInfo(QFileInfo(copy).path()).permissions() & 0x0777, QFileDevice::ReadUser | QFileDevice::WriteUser | QFileDevice::ExeUser);
            QFile opened(copy);
            QVERIFY(opened.open(QIODevice::ReadOnly));
            QCOMPARE(opened.readAll(), QByteArray("first\n"));

            // Saved in place.
            QVERIFY(write(copy, "second\n"));
            QTRY_COMPARE(onServer(), QByteArray("second\n"));
            auto *toastText = item(window->contentItem(), "toastText");
            QTRY_COMPARE(toastText->property("text").toString(), QString("Saved notes.md to web-01."));

            // Saved the way many editors do: a new file renamed over it.
            auto *toast = item(window->contentItem(), "toast");
            toast->setProperty("shown", false);
            QVERIFY(write(copy + ".swp", "third\n"));
            QVERIFY(::rename(QFile::encodeName(copy + ".swp").constData(), QFile::encodeName(copy).constData()) == 0);
            QTRY_COMPARE(onServer(), QByteArray("third\n"));
            QTRY_VERIFY(toast->property("shown").toBool());

            // Someone else changes it on the server; the next save asks first.
            QSignalSpy asked(w.backend->edits(), &EditSessions::changedOnServer);
            QVERIFY(write(remote + "/notes.md", "theirs\n"));
            QVERIFY(write(copy, "fourth\n"));
            QTRY_COMPARE(asked.size(), 1);
            auto *confirm = w.popup("confirm");
            QTRY_VERIFY(confirm->property("visible").toBool());
            QCOMPARE(confirm->property("title").toString(), QString("notes.md changed on web-01"));
            QCOMPARE(onServer(), QByteArray("theirs\n"));
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_COMPARE(onServer(), QByteArray("fourth\n"));
            QTRY_VERIFY(!confirm->property("visible").toBool());

            // A save goes through the transfer engine: it shows in the strip,
            // waits there when paused, and the server's folder lists meanwhile.
            TransferEngine *engine = w.backend->transfers();
            const QMetaObject::Connection hold = QObject::connect(engine, &QAbstractItemModel::rowsInserted,
                                                                  [engine](const QModelIndex &, int first, int) { engine->pause(first); });
            QVERIFY(write(copy, "fifth\n"));
            QTRY_COMPARE(engine->rowCount(), 1);
            QObject::disconnect(hold);
            QCOMPARE(engine->data(engine->index(0), TransferEngine::NameRole).toString(), QString("notes.md"));
            QCOMPARE(engine->data(engine->index(0), TransferEngine::DetailRole).toString(), QString("web-01"));
            QCOMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
            QVERIFY(w.backend->edits()->sending());
            // E while it waits opens the copy, edits and all.
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(w.edited.size(), 2);
            QCOMPARE(w.edited.last(), copy);
            QVERIFY(write(remote + "/other.txt", "other\n"));
            left->reload();
            QTRY_COMPARE(left->model()->rowCount(), 2);
            QCOMPARE(onServer(), QByteArray("fourth\n"));
            // Quitting now says the save would stop, and where the copy is.
            window->close();
            QTRY_VERIFY(confirm->property("visible").toBool());
            QCOMPARE(confirm->property("message").toString(),
                     QString("A save from a file you're editing is still on its way. If you quit, it stops; your edited copy "
                             "stays in ~/.cache/airlift-transfer/edit."));
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!confirm->property("visible").toBool());
            engine->resume(0);
            QTRY_COMPARE(onServer(), QByteArray("fifth\n"));
            QTRY_VERIFY(!w.backend->edits()->sending());
            QTRY_COMPARE(engine->rowCount(), 0);

            // A save the server refuses says so and keeps the changes; the
            // next save tries again.
            toast->setProperty("shown", false);
            // Read-only, file and folder: no temporary file, and no direct write.
            QVERIFY(QFile::setPermissions(remote + "/notes.md", QFileDevice::ReadOwner));
            QVERIFY(QFile::setPermissions(remote, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
            QVERIFY(write(copy, "sixth\n"));
            QTRY_VERIFY(toast->property("shown").toBool());
            QVERIFY2(toastText->property("text").toString().endsWith(
                         "Your changes stay in the copy you're editing. Save again to try once more."),
                     qPrintable(toastText->property("text").toString()));
            QCOMPARE(onServer(), QByteArray("fifth\n"));
            QVERIFY(QFile::setPermissions(remote, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            QVERIFY(QFile::setPermissions(remote + "/notes.md", QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            QVERIFY(write(copy, "seventh\n"));
            QTRY_COMPARE(onServer(), QByteArray("seventh\n"));

            // E again opens the same copy, not another download.
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(w.edited.size(), 3);
            QCOMPARE(w.edited.last(), copy);

            // A large file comes through the transfer engine: it shows in
            // the strip, named for its server, and quitting while it comes
            // costs nothing. Cancelled, it leaves nothing behind.
            w.backend->edits()->setLargeAt(1024);
            const QByteArray big(4096, 'b');
            QVERIFY(write(remote + "/big.log", big));
            left->reload();
            QTRY_COMPARE(left->model()->rowCount(), 3);
            left->setCurrentIndex(left->model()->find("big.log"));
            const QMetaObject::Connection holdOpen = QObject::connect(engine, &QAbstractItemModel::rowsInserted,
                                                                      [engine](const QModelIndex &, int first, int) { engine->pause(first); });
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(engine->rowCount(), 1);
            QObject::disconnect(holdOpen);
            QCOMPARE(engine->data(engine->index(0), TransferEngine::NameRole).toString(), QString("big.log"));
            QCOMPARE(engine->data(engine->index(0), TransferEngine::DetailRole).toString(), QString("web-01"));
            QCOMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
            QVERIFY(!w.backend->edits()->sending());
            QVERIFY(!engine->active());
            const QDir edits(dir.filePath(".cache/airlift-transfer/edit"));
            QCOMPARE(edits.entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 2);
            engine->cancel(0);
            QTRY_COMPARE(engine->rowCount(), 0);
            QTRY_COMPARE(edits.entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
            QCOMPARE(w.edited.size(), 3);
            // E again downloads it afresh and opens it; its saves go back
            // over the file as it was read, without asking.
            QTest::keyClick(window, Qt::Key_E);
            QTRY_COMPARE(w.edited.size(), 4);
            const QString bigCopy = w.edited.last();
            QVERIFY(bigCopy.endsWith("/big.log") && bigCopy != copy);
            QFile bigOpened(bigCopy);
            QVERIFY(bigOpened.open(QIODevice::ReadOnly));
            QCOMPARE(bigOpened.readAll(), big);
            QVERIFY(write(bigCopy, "edited\n"));
            QTRY_COMPARE(toastText->property("text").toString(), QString("Saved big.log to web-01."));
            QFile bigOnServer(remote + "/big.log");
            QVERIFY(bigOnServer.open(QIODevice::ReadOnly));
            QCOMPARE(bigOnServer.readAll(), QByteArray("edited\n"));
            QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
        }
        // Every save reached the server, so the copy is gone.
        QVERIFY(!QFile::exists(copy));
        QVERIFY(!QFileInfo::exists(QFileInfo(copy).path()));
    }

    // The sync dialog from the keyboard: S lists every change, X unticks
    // one, S swaps the direction and back, deleting is off until asked for
    // and then confirmed with its count, and Enter sends what is ticked.
    // A folder that can't be listed says so and leaves deleting off, and
    // two folders one inside the other can't be synced.
    void windowSyncsTwoFolders() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString from = dir.filePath("Sync/site"), to = dir.filePath("Sync/backup");
        const qint64 t = QDateTime::currentMSecsSinceEpoch() - 3600000;
        QDir().mkpath(from + "/images");
        QDir().mkpath(from + "/node_modules/left-pad");
        QDir().mkpath(to);
        QVERIFY(writeAt(from + "/index.html", "<h1>new</h1>", t + 60000));
        QVERIFY(writeAt(to + "/index.html", "<h1>old</h1>", t));
        QVERIFY(writeAt(from + "/images/logo.png", "png", t));
        QVERIFY(writeAt(from + "/robots.txt", "robots", t));
        QVERIFY(writeAt(from + "/node_modules/left-pad/index.js", "pad", t));
        QVERIFY(writeAt(from + "/same.txt", "same", t));
        QVERIFY(writeAt(to + "/same.txt", "same", t));
        QVERIFY(writeAt(to + "/stale.txt", "stale", t));
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left(), *right = w.backend->right();
        left->open(from);
        right->open(to);
        QTRY_VERIFY(left->settled() && right->settled());
        SyncSession *sync = w.backend->sync();
        auto *dialog = w.popup("syncDialog");

        QTest::keyClick(window, Qt::Key_S);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_COMPARE(sync->phase(), int(SyncSession::Ready));
        // A new list puts its first row current on a later turn
        // (Qt.callLater); a real key press queues behind it, so let it run
        // before pressing one.
        QCoreApplication::processEvents();
        const auto paths = [sync] {
            QStringList all;
            for (int row = 0; row < sync->rowCount(); ++row)
                all << sync->data(sync->index(row), SyncSession::PathRole).toString()
                           + (sync->data(sync->index(row), SyncSession::TickedRole).toBool() ? "" : " (unticked)");
            return all;
        };
        QCOMPARE(paths(), QStringList({"images", "images/logo.png", "robots.txt", "index.html"}));
        auto *summary = item(dialog->property("contentItem").value<QQuickItem *>(), "syncSummary");
        QCOMPARE(summary->property("text").toString(), QString("Sends 4 items. Keeps 1 item only in backup."));
        QCOMPARE(dialog->findChild<QObject *>("syncTitle")->property("text").toString(), QString("Sync site to backup"));

        // J, J, X: robots.txt stays where it is.
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_X);
        QCOMPARE(paths(), QStringList({"images", "images/logo.png", "robots.txt (unticked)", "index.html"}));
        QCOMPARE(summary->property("text").toString(), QString("Sends 3 items. Keeps 1 item only in backup."));

        // S the other way: backup's stale.txt is the new one, and site's
        // newer index.html is listed but not ticked.
        QTest::keyClick(window, Qt::Key_S);
        QTRY_COMPARE(dialog->findChild<QObject *>("syncTitle")->property("text").toString(), QString("Sync backup to site"));
        QTRY_COMPARE(sync->phase(), int(SyncSession::Ready));
        QCOMPARE(paths(), QStringList({"stale.txt", "index.html (unticked)"}));
        QTest::keyClick(window, Qt::Key_S);
        QTRY_COMPARE(sync->phase(), int(SyncSession::Ready));
        QTRY_COMPARE(paths(), QStringList({"images", "images/logo.png", "robots.txt", "index.html"}));
        QCoreApplication::processEvents();
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_X);

        // Deleting what's only in backup lists it, ticked.
        auto *deleting = dialog->findChild<QObject *>("deleteExtras");
        QVERIFY(deleting && deleting->property("enabled").toBool() && !deleting->property("checked").toBool());
        sync->setDeleteExtras(true);
        QTRY_COMPARE(paths(), QStringList({"images", "images/logo.png", "robots.txt", "index.html", "stale.txt"}));
        QCOMPARE(summary->property("text").toString(), QString("Sends 4 items. Moves 1 item to the trash."));
        QCoreApplication::processEvents();
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_X);
        QCOMPARE(summary->property("text").toString(), QString("Sends 3 items. Moves 1 item to the trash."));

        // Enter asks first, with the count; Escape keeps the list.
        auto *confirm = w.popup("confirm");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(confirm->property("visible").toBool());
        QCOMPARE(confirm->property("title").toString(), QString("Move 1 item to the trash?"));
        QCOMPARE(confirm->property("message").toString(), QString("They're only in backup. You can put them back later from the trash."));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QVERIFY(dialog->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(confirm->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(QFile::exists(to + "/images/logo.png"));
        QTRY_VERIFY(!QFile::exists(to + "/stale.txt"));
        QTRY_VERIFY(w.backend->transfers()->idle());
        QFile index(to + "/index.html");
        QVERIFY(index.open(QIODevice::ReadOnly));
        QCOMPARE(index.readAll(), QByteArray("<h1>new</h1>"));
        QVERIFY(!QFile::exists(to + "/robots.txt"));
        QVERIFY(!QFile::exists(to + "/node_modules"));
        QTRY_COMPARE(right->model()->rowCount(), 3);

        // A folder that can't be listed: the rest is listed, and nothing
        // is deleted.
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QDir().mkpath(from + "/locked");
        QVERIFY(QFile::setPermissions(from + "/locked", QFileDevice::Permissions()));
        QVERIFY(writeAt(to + "/extra.txt", "extra", t));
        right->reload();
        QTRY_COMPARE(right->model()->rowCount(), 4);
        QTest::keyClick(window, Qt::Key_S);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_COMPARE(sync->phase(), int(SyncSession::Ready));
        auto *warning = item(dialog->property("contentItem").value<QQuickItem *>(), "syncWarning");
        QCOMPARE(warning->property("text").toString(), QString("locked in site couldn't be listed, so this sync deletes nothing."));
        QVERIFY(warning->isVisible());
        QVERIFY(!deleting->property("enabled").toBool());
        sync->setDeleteExtras(true);
        QTRY_COMPARE(sync->phase(), int(SyncSession::Ready));
        QCOMPARE(paths(), QStringList({"locked", "robots.txt"}));
        QCOMPARE(sync->deletions(), 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(QFile::setPermissions(from + "/locked", QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        // One inside the other.
        right->open(from + "/images");
        QTRY_VERIFY(right->settled());
        QTest::keyClick(window, Qt::Key_S);
        QTRY_COMPARE(item(window->contentItem(), "toastText")->property("text").toString(),
                     QString("One folder is inside the other, so they can't be synced. Choose two separate folders."));
        QTest::qWait(200);
        QVERIFY(!dialog->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Files dropped on a pane from another app are sent into its folder,
    // folders with everything in them, with an outline while they hover;
    // a drop of addresses from elsewhere says Airlift can't take them, and
    // one back where it came from does nothing. A drag out carries the
    // selection as file:// addresses.
    void windowTakesDroppedFilesAndDragsThemOut() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString elsewhere = dir.filePath("Elsewhere");
        QDir().mkpath(elsewhere + "/album");
        QVERIFY(write(elsewhere + "/50% off.txt", "half\n"));
        QVERIFY(write(elsewhere + "/album/one.jpg", "jpeg\n"));
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left(), *right = w.backend->right();
        left->open(dir.filePath("Code/site"));
        right->open(dir.filePath("Downloads"));
        QTRY_COMPARE(left->model()->rowCount(), 4);
        QTRY_COMPARE(right->model()->rowCount(), 1);

        auto *rightPane = item(window->contentItem(), "rightPane");
        const QPoint over = rightPane->mapToScene(QPointF(rightPane->width() / 2, rightPane->height() / 2)).toPoint();
        const auto dropAt = [&](const QList<QUrl> &urls, const QPoint &at, bool release = true) {
            QMimeData data;
            data.setUrls(urls);
            // Qt 6.8 has only the QPoint constructors, which 6.12 deprecates.
            QT_WARNING_PUSH
            QT_WARNING_DISABLE_DEPRECATED
            QDragEnterEvent enter(at, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &enter);
            QDragMoveEvent move(at, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
            QT_WARNING_POP
            QCoreApplication::sendEvent(window, &move);
            if (!release)
                return move.isAccepted();
            QDropEvent dropped(at, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &dropped);
            return dropped.isAccepted();
        };

        // Hovering shows where they'll go; leaving takes the outline away.
        auto *outline = item(rightPane, "dropOutline");
        QVERIFY(dropAt({QUrl::fromLocalFile(elsewhere + "/50% off.txt")}, over, false));
        QTRY_COMPARE(outline->property("opacity").toReal(), 1.0);
        QDragLeaveEvent leave;
        QCoreApplication::sendEvent(window, &leave);
        QTRY_COMPARE(outline->property("opacity").toReal(), 0.0);

        QVERIFY(dropAt({QUrl::fromLocalFile(elsewhere + "/50% off.txt"), QUrl::fromLocalFile(elsewhere + "/album")}, over));
        QTRY_VERIFY(QFile::exists(dir.filePath("Downloads/album/one.jpg")));
        QTRY_VERIFY(QFile::exists(dir.filePath("Downloads/50% off.txt")));
        QFile landed(dir.filePath("Downloads/50% off.txt"));
        QVERIFY(landed.open(QIODevice::ReadOnly));
        QCOMPARE(landed.readAll(), QByteArray("half\n"));
        // The pane that took them has the keyboard.
        QCOMPARE(window->property("side").toInt(), 1);
        QVERIFY(QFile::exists(elsewhere + "/50% off.txt"));
        QTRY_VERIFY(!w.backend->transfers()->active());

        // Web addresses aren't files here.
        QVERIFY(dropAt({QUrl("https://example.com/report.pdf")}, over));
        QTRY_COMPARE(item(window->contentItem(), "toastText")->property("text").toString(),
                     QString("Airlift takes files from this computer only."));

        // Dropped back on its own folder: nothing moves.
        auto *leftPane = item(window->contentItem(), "leftPane");
        const QPoint onLeft = leftPane->mapToScene(QPointF(leftPane->width() / 2, leftPane->height() / 2)).toPoint();
        QVERIFY(dropAt({QUrl::fromLocalFile(dir.filePath("Code/site/notes.md"))}, onLeft));
        QTest::qWait(200);
        QCOMPARE(w.backend->transfers()->rowCount(), 0);
        QVERIFY(!QFile::exists(dir.filePath("Code/site/notes (2).md")));

        // A drag out carries the marked rows, encoded for text/uri-list.
        left->setCurrentIndex(left->model()->find("index.html"));
        left->toggleMark(left->currentIndex());
        left->toggleMark(left->model()->find("notes.md"));
        QStringList carried = w.backend->dragUrls(0);
        carried.sort();
        QCOMPARE(carried, QStringList({QUrl::fromLocalFile(dir.filePath("Code/site/index.html")).toEncoded(),
                                       QUrl::fromLocalFile(dir.filePath("Code/site/notes.md")).toEncoded()}));
        // Dragging a row that isn't marked takes it alone, rather than
        // scrolling the list.
        auto *list = item(leftPane, "fileList");
        const int row = left->model()->find("src");
        QQuickItem *srcRow = nullptr;
        QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, srcRow), Q_ARG(int, row));
        QVERIFY(srcRow);
        const qreal top = list->property("contentY").toReal();
        const QPoint grab = srcRow->mapToScene(QPointF(srcRow->width() / 3, srcRow->height() / 2)).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, grab);
        for (int step = 1; step <= 6; ++step)
            QTest::mouseMove(window, grab + QPoint(step * 8, step * 6));
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, grab + QPoint(48, 36));
        QTRY_COMPARE(left->currentIndex(), row);
        QCOMPARE(left->model()->markedCount(), 0);
        QCOMPARE(list->property("contentY").toReal(), top);
        QCOMPARE(QStringList(w.backend->dragUrls(0)), QStringList{QString(QUrl::fromLocalFile(dir.filePath("Code/site/src")).toEncoded())});
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // A name that looks like markup is shown as it is, in the confirm
    // dialog's title as everywhere else, never as bold text.
    void windowShowsAMarkupNameAsItIs() {
        QTemporaryDir dir;
        makeHome(dir.path());
        // No closing tag: a file name can't hold its slash.
        const QString name = "<b>bold.txt";
        write(dir.filePath("Code/site/" + name), "hi\n");
        Window w(dir);
        QVERIFY(w.window);
        Pane *left = w.backend->left();
        left->open(dir.filePath("Code/site"));
        QTRY_COMPARE(left->model()->rowCount(), 5);
        left->setCurrentIndex(left->model()->find(name));
        QTest::keyClick(w.window, Qt::Key_Delete);
        auto *confirm = w.popup("confirm");
        QTRY_VERIFY(confirm->property("visible").toBool());
        QTRY_VERIFY(confirm->property("opened").toBool());
        // Every text on screen showing the name, the title among them.
        int shown = 0;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
            if (item->isVisible() && item->inherits("QQuickText") && item->property("text").toString().contains(name)) {
                ++shown;
                QVERIFY2(item->property("textFormat").toInt() == Qt::PlainText,
                         qPrintable(item->property("text").toString() + " in " + item->parentItem()->metaObject()->className()));
            }
            for (QQuickItem *child : item->childItems())
                walk(child);
        };
        walk(w.window->contentItem());
        QVERIFY2(shown >= 2, qPrintable(QString::number(shown)));
        QCOMPARE(confirm->property("title").toString(), QString("Move %1 to the trash?").arg(name));
        QTest::keyClick(w.window, Qt::Key_Escape);
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Ctrl+L takes a path; Ctrl+P and G G go to a place by part of its name.
    void windowGoesWhereItIsTold() {
        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        QTRY_COMPARE(left->model()->rowCount(), 3);

        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        auto *field = item(window->contentItem(), "pathField");
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "~/Nowhere");
        QTest::keyClick(window, Qt::Key_Return);
        auto *error = item(window->contentItem(), "pathError");
        QTRY_VERIFY(error->isVisible());
        QCOMPARE(error->property("text").toString(), QString("There's nothing at ~/Nowhere. Check the path."));
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "~/Code/site/notes.md");
        QTest::keyClick(window, Qt::Key_Return);
        // A file opens its folder, with the file selected.
        QTRY_COMPARE(left->path(), dir.filePath("Code/site"));
        QTRY_COMPARE(left->model()->nameAt(left->currentIndex()), QString("notes.md"));
        QTRY_VERIFY(!field->isVisible());

        QTest::keyClick(window, Qt::Key_G);
        QTest::keyClick(window, Qt::Key_G);
        auto *picker = w.popup("picker");
        QTRY_VERIFY(picker->property("visible").toBool());
        typeText(window, "down");
        // The highlighted row's text reads on the highlight, its quieter
        // detail and icon too.
        auto *list = picker->findChild<QQuickItem *>("pickerList");
        QTRY_VERIFY(list->property("currentItem").value<QQuickItem *>());
        QTest::qWait(150);
        std::function<void(QQuickItem *)> measure = [&](QQuickItem *it) {
            if (it->isVisible() && (it->inherits("QQuickText") || QByteArray(it->metaObject()->className()).startsWith("LineIcon"))) {
                const double needed = it->inherits("QQuickText") ? 4.5 : 3;
                const QColor color = it->property("color").value<QColor>();
                QVERIFY2(contrastOf(color, w.theme.selection()) >= needed - 0.01,
                         qPrintable(color.name() + " on " + w.theme.selection().name()));
            }
            for (QQuickItem *child : it->childItems())
                measure(child);
        };
        measure(list->property("currentItem").value<QQuickItem *>());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(left->path(), dir.filePath("Downloads"));
        QTRY_VERIFY(!picker->property("visible").toBool());

        // Pinned from the menu's action, a folder joins the places, and the
        // settings that keep it are the user's alone.
        left->open(dir.filePath("Code/site"));
        QTRY_COMPARE(left->path(), dir.filePath("Code/site"));
        w.backend->pin(0);
        QCOMPARE(w.backend->places().size(), 3);
        const QString config = dir.filePath(".config/airlift-transfer/config.json");
        QCOMPARE(QFile::permissions(config), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
        QCOMPARE(QFile::permissions(QFileInfo(config).absolutePath()) & 0x0077, QFileDevice::Permissions());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Two taken names in one send are asked about one after the other: the
    // second question shows though it comes while the first's dialog is
    // closing.
    void eachTakenNameIsAskedAbout() {
        QTemporaryDir dir;
        makeHome(dir.path());
        write(dir.filePath("Code/site/one.txt"), "new one\n");
        write(dir.filePath("Code/site/two.txt"), "new two\n");
        write(dir.filePath("Downloads/one.txt"), "old\n");
        write(dir.filePath("Downloads/two.txt"), "old\n");
        Window w(dir);
        QVERIFY(w.window);
        Pane *left = w.backend->left(), *right = w.backend->right();
        left->open(dir.filePath("Code/site"));
        right->open(dir.filePath("Downloads"));
        QTRY_VERIFY(left->model()->find("two.txt") >= 0);
        QTRY_VERIFY(right->model()->find("two.txt") >= 0);
        left->setCurrentIndex(left->model()->find("one.txt"));
        QTest::keyClick(w.window, Qt::Key_X);
        left->setCurrentIndex(left->model()->find("two.txt"));
        QTest::keyClick(w.window, Qt::Key_X);
        QTest::keyClick(w.window, Qt::Key_T);
        auto *conflict = w.popup("conflict");
        QTRY_VERIFY(conflict->property("opened").toBool());
        const QString first = conflict->property("title").toString();
        conflict->findChild<QQuickItem *>("conflictKeepBoth")->forceActiveFocus();
        QTest::keyClick(w.window, Qt::Key_Return);
        QTRY_VERIFY(conflict->property("title").toString() != first);
        QTRY_VERIFY(conflict->property("opened").toBool());
        QTest::qWait(400);
        QVERIFY(conflict->property("opened").toBool());
        conflict->findChild<QQuickItem *>("conflictKeepBoth")->forceActiveFocus();
        QTest::keyClick(w.window, Qt::Key_Return);
        QTRY_VERIFY(QFile::exists(dir.filePath("Downloads/one (2).txt")) && QFile::exists(dir.filePath("Downloads/two (2).txt")));
        QTRY_VERIFY(!conflict->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // The transfer list follows J and K past its edge.
    void theTransferListFollowsTheKeyboard() {
        QTemporaryDir dir;
        makeHome(dir.path());
        {
            // Thirty paused transfers, as a quit leaves them.
            Journal journal(dir.filePath(".local/state/airlift-transfer/journal.sqlite3"));
            for (int i = 0; i < 30; ++i) {
                JournalRow row;
                row.id = QString("job%1").arg(i);
                row.batch = "batch";
                row.position = i;
                row.sourcePath = dir.filePath(QString("Outbox/file%1.bin").arg(i));
                row.destPath = dir.filePath(QString("Downloads/file%1.bin").arg(i));
                // The first failed, the rest paused.
                row.state = i == 0 ? TransferEngine::Failed : TransferEngine::Paused;
                row.error = "Airlift couldn't read file0.bin.";
                row.size = 1000;
                journal.save(row);
            }
            journal.flush();
        }
        Window w(dir);
        QVERIFY(w.window);
        QTRY_COMPARE(w.backend->transfers()->rowCount(), 30);
        QTest::keyClick(w.window, Qt::Key_P);
        auto *list = item(w.window->contentItem(), "transferList");
        QTRY_VERIFY(list->isVisible() && list->hasActiveFocus());
        for (int i = 0; i < 29; ++i)
            QTest::keyClick(w.window, Qt::Key_J);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 29);
        auto *current = list->property("currentItem").value<QQuickItem *>();
        QVERIFY(current);
        const auto shown = [&] {
            const QRectF r = current->mapRectToItem(list, QRectF(0, 0, current->width(), current->height()));
            return r.top() >= -0.5 && r.bottom() <= list->height() + 0.5;
        };
        QTRY_VERIFY(shown());
        for (int i = 0; i < 29; ++i)
            QTest::keyClick(w.window, Qt::Key_K);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 0);
        current = list->property("currentItem").value<QQuickItem *>();
        QTRY_VERIFY(shown());

        // A failed one's menu offers Try Again, not Carry On as well.
        QTest::keyClick(w.window, Qt::Key_Menu);
        auto *menu = w.popup("transferMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(!menu->findChild<QQuickItem *>("transferPause")->isVisible());
        QTest::keyClick(w.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // A local folder's name in the pane's title shows its control
    // characters, as everywhere else, rather than breaking the line.
    void aFolderTitleShowsItsControlCharacters() {
        QTemporaryDir dir;
        makeHome(dir.path());
        const QString name = "two\nlines";
        QVERIFY(QDir(dir.path()).mkpath(name));
        Window w(dir);
        QVERIFY(w.window);
        w.backend->left()->open(dir.filePath(name));
        QTRY_COMPARE(w.backend->left()->title(), FileEntry::visibleName(name));
        QVERIFY(!w.backend->left()->title().contains('\n'));
    }

    // Info gives a file of 2 GiB or more its whole size in bytes.
    void infoGivesABigFileItsSize() {
        QTemporaryDir dir;
        makeHome(dir.path());
        QFile big(dir.filePath("Downloads/disk.img"));
        QVERIFY(big.open(QIODevice::WriteOnly) && big.resize(qint64(3) << 30));
        big.close();
        Window w(dir);
        QVERIFY(w.window);
        Pane *left = w.backend->left();
        left->open(dir.filePath("Downloads"));
        QTRY_VERIFY(left->model()->find("disk.img") >= 0);
        left->setCurrentIndex(left->model()->find("disk.img"));
        QTest::keyClick(w.window, Qt::Key_I);
        auto *info = w.popup("info");
        QTRY_VERIFY(info->property("visible").toBool());
        QString size;
        QTRY_VERIFY(!info->property("rows").toList().isEmpty());
        for (const QVariant &row : info->property("rows").toList())
            if (row.toMap().value("label") == "Size")
                size = row.toMap().value("value").toString();
        QCOMPARE(size, QLocale().toString(qlonglong(3) << 30) + " bytes");
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // An error's toast reads on the toast, in a red, though the theme's own
    // red is too pale for it.
    void anErrorToastReadsOnAnyTheme() {
        QTemporaryDir dir;
        makeHome(dir.path());
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml",
                      "background = \"#ffffff\"\nforeground = \"#202020\"\nselection_background = \"#c8c8c8\"\ncolor1 = \"#ff8080\"\n"));
        Window w(dir);
        QVERIFY(w.window);
        emit w.backend->notice("Airlift couldn't do that.", true, QString());
        auto *toast = item(w.window->contentItem(), "toast");
        QTRY_VERIFY(toast->isVisible());
        const QColor said = item(w.window->contentItem(), "toastText")->property("color").value<QColor>();
        QVERIFY2(contrastOf(said, toast->property("color").value<QColor>()) >= 4.5, qPrintable(said.name()));
        QVERIFY2(said.hsvSaturationF() > 0.2 && said.red() > said.green() * 1.5, qPrintable(said.name()));
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Airlift opens where it was left.
    void panesOpenWhereTheyWereLeft() {
        QTemporaryDir dir;
        makeHome(dir.path());
        {
            Window w(dir);
            QVERIFY(w.window);
            w.backend->left()->open(dir.filePath("Code/site"));
            QTRY_COMPARE(w.backend->left()->model()->rowCount(), 4);
        }
        const QString state = dir.filePath(".local/state/airlift-transfer/state.json");
        QCOMPARE(QFile::permissions(state) & 0x0077, QFileDevice::Permissions());
        Window w(dir);
        QVERIFY(w.window);
        QCOMPARE(w.backend->left()->path(), dir.filePath("Code/site"));
        QCOMPARE(w.backend->right()->path(), dir.filePath("Downloads"));
    }

    // A narrow tile drops the sidebar, then shows one pane, and Tab slides
    // to the other.
    void windowFitsANarrowTile() {
        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        auto *sidebar = item(window->contentItem(), "sidebar");
        auto *left = item(window->contentItem(), "leftPane");
        auto *right = item(window->contentItem(), "rightPane");

        window->resize(640, 460);
        QTRY_VERIFY(!sidebar->isVisible() && left->isVisible() && !right->isVisible());
        QTRY_COMPARE(left->width(), 640.0);
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(!left->isVisible() && right->isVisible());
        QTRY_COMPARE(right->width(), 640.0);
        QTest::keyClick(window, Qt::Key_J);
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(left->isVisible() && !right->isVisible());

        // The server form fits too: its fields scroll, and Save stays in
        // the window, for the tallest form (S3) as for SFTP.
        auto *form = w.popup("serverDialog");
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(form->property("opened").toBool());
        auto *save = form->findChild<QQuickItem *>("serverSave");
        auto *fields = form->findChild<QQuickItem *>("serverFields");
        const auto inside = [&](QQuickItem *it) {
            const QRectF r = it->mapRectToScene(QRectF(0, 0, it->width(), it->height()));
            return r.top() >= 0 && r.bottom() <= window->height() && r.left() >= 0 && r.right() <= window->width();
        };
        for (const int protocol : {0, 1, 3}) {
            form->setProperty("protocol", protocol);
            QTRY_VERIFY2(inside(save), qPrintable(QString("protocol %1").arg(protocol)));
        }
        QVERIFY(fields->property("contentHeight").toReal() > fields->height());
        // Tabbing to the last field brings it into view.
        QCOMPARE(fields->property("contentY").toReal(), 0.0);
        auto *last = form->findChild<QQuickItem *>("serverFolder");
        last->forceActiveFocus();
        QTRY_VERIFY(fields->property("contentY").toReal() > 0);
        QTRY_VERIFY(inside(last));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!form->property("visible").toBool());

        window->resize(900, 460);
        QTRY_VERIFY(!sidebar->isVisible() && left->isVisible() && right->isVisible());
        window->resize(1280, 800);
        QTRY_VERIFY(sidebar->isVisible() && left->isVisible() && right->isVisible());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // Arabic mirrors the window: the sidebar goes to the right, and nothing
    // in the layout complains.
    void windowReadsRightToLeft() {
        QTemporaryDir dir;
        makeHome(dir.path());
        QVERIFY(write(dir.filePath("language"), "ar\n"));
        Window w(dir);
        QVERIFY(w.window);
        auto *sidebar = item(w.window->contentItem(), "sidebar");
        auto *left = item(w.window->contentItem(), "leftPane");
        QTRY_VERIFY(sidebar->mapToScene({0, 0}).x() > left->mapToScene({0, 0}).x());
        QTRY_COMPARE(w.backend->left()->model()->rowCount(), 4);
        QTest::keyClick(w.window, Qt::Key_J);
        QTest::qWait(200);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
        QLocale::setDefault(QLocale(QLocale::English));
    }

    // The whole way to a server, from the keyboard, against a real sshd: N
    // adds it, the new host key is asked about, the pane browses, Delete
    // says it is for good, a dropped connection is listed again, and a
    // changed host key stops it with no prompt to click past.
    void windowAddsAServerAndWorksOnIt() {
        if (!QFile::exists("/usr/sbin/sshd"))
            QSKIP("OpenSSH's sshd isn't installed.");
        qunsetenv("SSH_AUTH_SOCK");
        Sshd sshd;
        sshd.authorize(sshd.makeKey("id_ed25519"));
        QFile::copy(sshd.path("id_ed25519"), sshd.clientDir() + "/id_ed25519");
        const QString remote = sshd.path("site");
        QDir().mkpath(remote + "/assets");
        write(remote + "/index.html", "<!doctype html>\n");
        write(remote + "/notes.md", "notes\n");
        QVERIFY(sshd.start());

        QTemporaryDir dir;
        makeHome(dir.path());
        Backend::Ssh ssh;
        ssh.settings.sshDir = sshd.clientDir();
        ssh.settings.timeoutSeconds = 5;
        Window w(dir, ssh);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        QTRY_COMPARE(left->model()->rowCount(), 3);

        auto *form = w.popup("serverDialog");
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(form->property("visible").toBool());
        typeText(window, "127.0.0.1");
        form->findChild<QObject *>("serverPort")->setProperty("text", QString::number(sshd.port()));
        form->findChild<QObject *>("serverUser")->setProperty("text", Sshd::user());
        form->findChild<QObject *>("serverName")->setProperty("text", "web-01");
        form->findChild<QObject *>("serverPath")->setProperty("text", remote);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!form->property("visible").toBool());
        QCOMPARE(w.backend->servers().size(), 1);
        const QString id = w.backend->servers().first().toMap().value("id").toString();

        // It opens where the keyboard was, and asks about the new host key.
        auto *signIn = w.popup("signIn");
        QTRY_VERIFY(signIn->property("visible").toBool());
        QCOMPARE(signIn->property("title").toString(), QString("Trust web-01?"));
        QCOMPARE(signIn->findChild<QObject *>("fingerprint")->property("text").toString(),
                 "ED25519\n" + sshd.fingerprint(sshd.path("host_ed25519")));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTRY_COMPARE(left->path(), remote);
        QTRY_COMPARE(left->model()->rowCount(), 3);
        QCOMPARE(left->sourceName(), QString("web-01"));
        QCOMPARE(left->protocol(), QString("SFTP"));
        QTRY_COMPARE(shown(window->contentItem(), "connectedDot"), 1);
        const QString knownHosts = sshd.clientDir() + "/known_hosts";
        QVERIFY(QFile::exists(knownHosts));

        // The server is in Go to by name.
        bool listed = false;
        for (const QVariant &entry : w.backend->goToItems())
            listed |= entry.toMap().value("value").toString() == "server:" + id;
        QVERIFY(listed);

        // P in Info opens Permissions…, which takes the mode as a number too.
        QFile::setPermissions(remote + "/index.html", QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup
                                                          | QFileDevice::ReadOther);
        left->reload();
        QTRY_VERIFY(left->settled());
        left->setCurrentIndex(left->model()->find("index.html"));
        QTest::keyClick(window, Qt::Key_I);
        auto *info = w.popup("info");
        QTRY_VERIFY(info->property("visible").toBool());
        QVERIFY(info->property("canChangePermissions").toBool());
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(!info->property("visible").toBool());
        auto *permissions = w.popup("permissions");
        QTRY_VERIFY(permissions->property("visible").toBool());
        QCOMPARE(permissions->property("title").toString(), QString("Permissions of index.html"));
        auto *octal = permissions->findChild<QObject *>("octalField");
        QCOMPARE(octal->property("text").toString(), QString("644"));
        QTRY_VERIFY(octal->property("activeFocus").toBool());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "640");
        auto *grid = permissions->property("contentItem").value<QQuickItem *>();
        QVERIFY(item(grid, "permission3")->property("checked").toBool());
        QVERIFY(!item(grid, "permission6")->property("checked").toBool());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!permissions->property("visible").toBool());
        QCOMPARE(QFile::permissions(remote + "/index.html") & 0x7077,
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup);

        // A server has no trash: Delete says so, and it is gone for good.
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_Delete);
        auto *confirm = w.popup("confirm");
        QTRY_VERIFY(confirm->property("visible").toBool());
        QCOMPARE(confirm->property("title").toString(), QString("Delete notes.md for good?"));
        QCOMPARE(confirm->property("message").toString(),
                 QString("web-01 has no trash, so this can't be undone. Folders go with everything in them."));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!QFile::exists(remote + "/notes.md"));
        QTRY_COMPARE(left->model()->rowCount(), 2);
        QVERIFY(!w.backend->undoable());

        // An sftp:// address, as a second launch hands over, opens the saved
        // server that matches; a password in it is ignored.
        w.backend->openArguments({QStringLiteral("sftp://%1:pw-in-link@127.0.0.1:%2%3/assets")
                                      .arg(Sshd::user())
                                      .arg(sshd.port())
                                      .arg(remote)},
                                 dir.path());
        QTRY_COMPARE(left->path(), remote + "/assets");
        QCOMPARE(left->source(), id);
        QCOMPARE(w.backend->servers().size(), 1);
        QVERIFY(!signIn->property("visible").toBool());
        left->back();
        QTRY_COMPARE(left->path(), remote);

        // The connection drops; the next listing connects again by itself.
        write(remote + "/after.txt", "after\n");
        sshd.killSessions();
        left->reload();
        QTRY_COMPARE_WITH_TIMEOUT(left->model()->rowCount(), 3, 15000);
        QVERIFY(!left->failed());

        // The server is set up again with a new host key: the pane says
        // why it stopped, and nothing offers to trust the new key. It goes
        // down first, so the pane's reconnect can't reach the old one.
        sshd.stop();
        w.backend->disconnectServer(id);
        QVERIFY(sshd.start("host2_ed25519"));
        left->reload();
        QTRY_VERIFY2_WITH_TIMEOUT(left->errorMessage().startsWith("web-01's host key has changed since you last connected."),
                                  qPrintable(left->errorMessage()), 15000);
        QVERIFY(left->failed());
        QVERIFY(!signIn->property("visible").toBool());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // A bucket, from the keyboard, against the fake S3: N with the S3
    // fields, a key that can't list buckets asks which and remembers the
    // answer, C asks how long a link lasts, and F2 on a folder says how
    // many items it will copy before renaming them.
    void windowAddsABucketAndWorksOnIt() {
        const QString key = "AKIAFAKEFAKESCOPED01", secret = "scoped-secret";
        FakeS3 fake({{"flavor", "aws"},
                     {"credentials", QJsonArray{QJsonObject{{"accessKey", key}, {"secretKey", secret}, {"buckets", QJsonArray{"media"}},
                                                            {"listBuckets", false}}}},
                     {"buckets", QJsonObject{{"media", QJsonObject{}}}}},
                    QFINDTESTDATA("tests/fakes3.py"));
        QVERIFY(fake.running());
        fake.put("media", "photos/a.jpg", "a");
        fake.put("media", "photos/b.jpg", "b");
        fake.put("media", "readme.txt", "read me");

        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        QTRY_COMPARE(left->model()->rowCount(), 3);

        auto *form = w.popup("serverDialog");
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(form->property("visible").toBool());
        form->setProperty("protocol", 1);
        form->findChild<QObject *>("serverEndpoint")->setProperty("text", fake.endpoint());
        form->findChild<QObject *>("serverPathStyle")->setProperty("checked", true);
        form->findChild<QObject *>("serverSecret")->setProperty("text", secret);
        form->findChild<QObject *>("serverName")->setProperty("text", "Media");
        QTRY_VERIFY(form->findChild<QQuickItem *>("serverAccessKey")->hasActiveFocus());
        typeText(window, key);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!form->property("visible").toBool());
        const QString id = w.backend->servers().first().toMap().value("id").toString();
        QCOMPARE(w.backend->servers().first().toMap().value("detail").toString(), QString("127.0.0.1"));

        auto *signIn = w.popup("signIn");
        QTRY_VERIFY(signIn->property("visible").toBool());
        QCOMPARE(signIn->property("title").toString(), QString("Which bucket?"));
        QCOMPARE(signIn->findChild<QObject *>("signInButton")->property("text").toString(), QString("Open"));
        typeText(window, "media");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTRY_COMPARE(left->path(), QString("/media"));
        QTRY_COMPARE(left->model()->rowCount(), 2);
        QCOMPARE(left->protocol(), QString("S3"));
        QTRY_COMPARE(w.backend->serverForm(id).value("bucket").toString(), QString("media"));

        // C on a file: how long the link lasts, then a link that works.
        left->setCurrentIndex(left->model()->find("readme.txt"));
        QTest::keyClick(window, Qt::Key_C);
        auto *picker = w.popup("picker");
        QTRY_VERIFY(picker->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(QGuiApplication::clipboard()->text().contains("X-Amz-Expires=86400"));
        QTRY_VERIFY(!picker->property("visible").toBool());
        HttpClient http;
        const HttpResponse got = http.perform({"GET", QGuiApplication::clipboard()->text().toUtf8(), {}, {}}, CancelToken());
        QCOMPARE(got.status, 200);
        QCOMPARE(got.body, QByteArray("read me"));

        // C on a folder: a bucket's folder is only a prefix, with nothing
        // to link to, and it says so.
        QSignalSpy said(w.backend.get(), &Backend::notice);
        left->setCurrentIndex(left->model()->find("photos"));
        QTest::keyClick(window, Qt::Key_C);
        QTRY_COMPARE(said.size(), 1);
        QCOMPARE(said.first().at(0).toString(), QString("Links are to files. Choose files, not folders."));
        QVERIFY(!picker->property("visible").toBool());

        // A key's "." and ".." are names, not steps: the path stays as
        // typed.
        left->open("/media/photos/../x");
        QTRY_COMPARE(left->path(), QString("/media/photos/../x"));
        left->back();
        QTRY_COMPARE(left->path(), QString("/media"));
        QTRY_VERIFY(left->model()->find("photos") >= 0);

        // F2 on a folder: the count first, then the copy.
        auto *names = w.popup("nameDialog");
        auto *confirm = w.popup("confirm");
        left->setCurrentIndex(left->model()->find("photos"));
        QTest::keyClick(window, Qt::Key_F2);
        QTRY_VERIFY(names->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "pictures");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(confirm->property("visible").toBool());
        QCOMPARE(confirm->property("title").toString(), QString("Rename photos to pictures?"));
        QCOMPARE(confirm->property("message").toString(),
                 QString("Media can't rename a folder, so Airlift copies its 2 items to the new name, then deletes the originals."));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(left->model()->find("pictures") >= 0, true);
        QCOMPARE(left->model()->find("photos"), -1);
        QCOMPARE(fake.objects("media").value("pictures/b.jpg").value("size").toInt(), 1);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // An FTP server from the form: the certificate is asked about first,
    // then the password; the pane says FTPS. A plain one says it isn't
    // encrypted, in the form and in the pane, and ftp:// opens with TLS.
    void windowAddsAnFtpServer() {
        QTemporaryDir site;
        QDir().mkpath(site.filePath("root/home/ana/www"));
        write(site.filePath("root/home/ana/notes.md"), "notes\n");
        write(site.filePath("root/home/ana/www/index.html"), "<h1>hi</h1>\n");
        write(site.filePath("root/home/ana/www/app.css"), "body {}\n");
        const QJsonObject users{{"user", "ana"}, {"password", "s3cret"}};
        FakeFtp fake({{"root", site.filePath("root")}, {"home", "/home/ana"}, {"users", QJsonArray{users}}, {"tls", "explicit"}},
                     QFINDTESTDATA("tests/fakeftp.py"));
        QVERIFY(fake.running());

        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left();
        QTRY_COMPARE(left->model()->rowCount(), 3);

        auto *form = w.popup("serverDialog");
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(form->property("visible").toBool());
        form->setProperty("protocol", 3);
        QTRY_VERIFY(form->findChild<QQuickItem *>("serverHost")->hasActiveFocus());
        typeText(window, "127.0.0.1");
        form->findChild<QObject *>("serverPort")->setProperty("text", QString::number(fake.port()));
        form->findChild<QObject *>("serverUser")->setProperty("text", "ana");
        form->findChild<QObject *>("serverName")->setProperty("text", "files");
        QVERIFY(!form->findChild<QQuickItem *>("notEncryptedWarning")->isVisible());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!form->property("visible").toBool());
        const QString id = w.backend->servers().first().toMap().value("id").toString();
        QCOMPARE(w.backend->servers().first().toMap().value("detail").toString(), QString("ana@127.0.0.1 · FTPS"));

        auto *signIn = w.popup("signIn");
        QTRY_VERIFY(signIn->property("visible").toBool());
        QCOMPARE(signIn->property("title").toString(), QString("Trust files's certificate?"));
        const QString fingerprint = FakeFtp::fingerprint(fake.certificate());
        QCOMPARE(signIn->findChild<QObject *>("fingerprint")->property("text").toString(),
                 "SHA-256\n" + fingerprint.left(48) + "\n" + fingerprint.mid(48));
        QVERIFY(fake.commands("USER").isEmpty());
        QTest::keyClick(window, Qt::Key_Return);
        // Then the password, asked once the connection is known to be private:
        // the dialog, still closing from the first question, opens again.
        QTRY_VERIFY(signIn->property("opened").toBool() && signIn->property("title").toString() == "Sign in to files");
        typeText(window, "s3cret");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(left->path(), QString("/home/ana"));
        QTRY_COMPARE(left->model()->rowCount(), 2);
        QCOMPARE(left->protocol(), QString("FTPS"));
        QVERIFY(fake.commands("PASS").first()["tls"].toBool());
        QTRY_COMPARE(w.backend->serverForm(id).value("pinFingerprint").toString(), fingerprint);

        // FTP has no checksum: the batch's message says so, once.
        QTRY_VERIFY(!signIn->property("visible").toBool());
        left->setCurrentIndex(left->model()->find("www"));
        QTest::keyClick(window, Qt::Key_T);
        const QString here = w.backend->right()->path();
        QTRY_VERIFY(QFile::exists(here + "/www/index.html") && QFile::exists(here + "/www/app.css"));
        auto *strip = item(window->contentItem(), "transferText");
        QTRY_VERIFY2(strip->property("text").toString().startsWith("Sent 2 items to "), qPrintable(strip->property("text").toString()));
        QCOMPARE(strip->property("text").toString().count("Checked by size only, not by checksum."), 1);

        // Plain FTP, when chosen: the form warns, and the pane says so.
        FakeFtp plain({{"root", site.filePath("root")}, {"home", "/home/ana"}, {"users", QJsonArray{users}}, {"tls", "none"}},
                      QFINDTESTDATA("tests/fakeftp.py"));
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(form->property("visible").toBool());
        form->setProperty("protocol", 3);
        form->setProperty("tls", 2);
        QTRY_VERIFY(form->findChild<QQuickItem *>("notEncryptedWarning")->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!form->property("visible").toBool());
        const QString plainId = w.backend
                                    ->saveServer({{"protocol", 3}, {"host", "127.0.0.1"}, {"port", QString::number(plain.port())},
                                                  {"user", "ana"}, {"password", "s3cret"}, {"tls", 2}, {"name", "old box"}})
                                    .value("id")
                                    .toString();
        QVERIFY(!plainId.isEmpty());
        Pane *right = w.backend->right();
        w.backend->openServer(1, plainId);
        QTRY_COMPARE(right->path(), QString("/home/ana"));
        QCOMPARE(right->protocol(), QString("FTP  ·  Not encrypted"));
        // A visible footer, in the visual tree, that ends with it.
        std::function<bool(QQuickItem *, const QString &)> footerSays = [&](QQuickItem *from, const QString &text) {
            for (QQuickItem *child : from->childItems())
                if ((child->objectName() == "footerText" && child->isVisible() && child->property("text").toString().endsWith(text))
                    || footerSays(child, text))
                    return true;
            return false;
        };
        QTRY_VERIFY(footerSays(window->contentItem(), "2 items  ·  FTP  ·  Not encrypted"));

        // Kept across a restart: the encryption and the trusted key in the
        // settings, the password only in the keyring.
        QFile config(dir.filePath(".config/airlift-transfer/config.json"));
        QVERIFY(config.open(QIODevice::ReadOnly));
        const QByteArray saved = config.readAll();
        QVERIFY(!saved.contains("s3cret"));
        QHash<QString, Server> kept;
        for (const QJsonValue &value : QJsonDocument::fromJson(saved).object().value("servers").toArray())
            kept.insert(value["id"].toString(), Server::fromJson(value.toObject()));
        QCOMPARE(kept.value(id).tls, Server::ExplicitTls);
        QVERIFY(kept.value(id).pin.startsWith("sha256//"));
        QCOMPARE(kept.value(id).pinFingerprint, fingerprint);
        QCOMPARE(kept.value(plainId).tls, Server::NoTls);
        QVERIFY(kept.value(plainId).pin.isEmpty());

        // An ftp:// address opens with TLS required; ftps:// with implicit TLS.
        QSignalSpy opened(w.backend.get(), &Backend::serverOpenRequested);
        w.backend->openArguments({"ftp://bob@files.example.test/pub"}, dir.path());
        w.backend->openArguments({"ftps://files.example.test:990/"}, dir.path());
        QCOMPARE(opened.size(), 2);
        const QVariantMap explicitForm = w.backend->serverForm(opened[0][0].toString());
        QCOMPARE(explicitForm.value("protocol").toInt(), 3);
        QCOMPARE(explicitForm.value("tls").toInt(), 0);
        QCOMPARE(opened[0][1].toString(), QString("/pub"));
        const QVariantMap implicitForm = w.backend->serverForm(opened[1][0].toString());
        QCOMPARE(implicitForm.value("tls").toInt(), 1);
        QCOMPARE(implicitForm.value("port").toString(), QString());
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // A password typed into the server form never reaches the settings, nor
    // the keyring before a sign-in takes it.
    void aServerPasswordGoesOnlyToTheKeyring() {
        QTemporaryDir dir;
        auto secrets = std::make_shared<MemorySecretStore>();
        Backend::Ssh ssh;
        ssh.settings.sshDir = dir.filePath(".ssh");
        ssh.secrets = secrets;
        Backend backend(Backend::Folders{dir.filePath("config"), dir.filePath("state"), dir.path(), dir.filePath("cache")}, ssh);
        const QString id = backend
                               .saveServer({{"host", "files.example.test"},
                                            {"user", "ana"},
                                            {"signIn", 2},
                                            {"password", "pw-7d3f-hunter2"}})
                               .value("id")
                               .toString();
        QVERIFY(!id.isEmpty());
        const QString account = "server:" + id + ":password";
        // Not even the keyring, until the server takes it
        // (aFormPasswordIsKeptOnlyOnceTheServerTakesIt).
        QTest::qWait(200);
        QCOMPARE(secrets->lookup(account), std::nullopt);
        QFile config(dir.filePath("config/config.json"));
        QVERIFY(config.open(QIODevice::ReadOnly));
        const QByteArray saved = config.readAll();
        QVERIFY(saved.contains("files.example.test"));
        QVERIFY(!saved.contains("pw-7d3f"));

        // Taken by the server, it is in the keyring; renamed, the server
        // keeps it; given another host, the password isn't sent there.
        secrets->store(account, "test", "pw-7d3f-hunter2");
        QCOMPARE(backend.saveServer({{"id", id}, {"name", "Files"}, {"host", "files.example.test"}, {"user", "ana"}, {"signIn", 2}})
                     .value("id").toString(), id);
        QTest::qWait(200);
        QCOMPARE(secrets->lookup(account), std::optional<QString>("pw-7d3f-hunter2"));
        backend.saveServer({{"id", id}, {"host", "elsewhere.example.test"}, {"user", "ana"}, {"signIn", 2}});
        QTRY_COMPARE(secrets->lookup(account), std::nullopt);

        secrets->store(account, "test", "pw-7d3f-hunter2");
        backend.removeServer(id);
        QTRY_COMPARE(secrets->lookup(account), std::nullopt);
        QVERIFY(backend.servers().isEmpty());
    }

    // A server's own words, shown behind Show details, can't hide as
    // something else: no control characters or direction overrides, and
    // not a page long.
    void aServersWordsAreShownAsTheyAre() {
        const QString raw = QString("550 \x1b[2Jcleared\r\nfile ") + QChar(0x202E) + "gnp.exe" + QChar(0x85) + QString(5000, 'x');
        const FsError error(FsError::PermissionDenied, "Airlift's sentence.", raw);
        QCOMPARE(error.message, QString("Airlift's sentence."));
        QVERIFY(error.detail.startsWith(QString("550 ") + QChar(0xFFFD) + "[2Jcleared" + QChar(0xFFFD) + "\nfile " + QChar(0xFFFD) + "gnp.exe" + QChar(0xFFFD)));
        QCOMPARE(error.detail.size(), 2001);
        QVERIFY(error.detail.endsWith(QChar(0x2026)));
    }

    // A bucket is kept across a restart: its fields in the settings, its
    // secret key and session token in the keyring alone. An R2 address
    // pasted whole gives the account, jurisdiction and bucket.
    void aBucketIsKeptAcrossARestart() {
        QTemporaryDir dir;
        auto secrets = std::make_shared<MemorySecretStore>();
        Backend::Ssh ssh;
        ssh.settings.sshDir = dir.filePath(".ssh");
        ssh.secrets = secrets;
        const Backend::Folders folders{dir.filePath("config"), dir.filePath("state"), dir.path(), dir.filePath("cache")};
        QString s3, r2;
        {
            Backend backend(folders, ssh);
            QCOMPARE(backend.saveServer({{"protocol", 1}, {"accessKey", "AKIAKEPT"}}).value("problem").toString(),
                     QString("Type the secret access key."));
            s3 = backend
                     .saveServer({{"protocol", 1},
                                  {"accessKey", "AKIAKEPT"},
                                  {"secret", "sk-9f2-kept"},
                                  {"token", "tok-41c-kept"},
                                  {"region", "eu-west-1"},
                                  {"endpoint", "https://s3.example.test"},
                                  {"pathStyle", true}})
                     .value("id")
                     .toString();
            r2 = backend
                     .saveServer({{"protocol", 2},
                                  {"account", "https://4a5b6c7d8e9f00112233445566778899.eu.r2.cloudflarestorage.com/assets"},
                                  {"accessKey", "r2key"},
                                  {"secret", "r2-secret-kept"}})
                     .value("id")
                     .toString();
            QVERIFY(!s3.isEmpty() && !r2.isEmpty());
            QTRY_COMPARE(secrets->lookup("server:" + s3 + ":secret"), std::optional<QString>("sk-9f2-kept"));
            QTRY_COMPARE(secrets->lookup("server:" + s3 + ":token"), std::optional<QString>("tok-41c-kept"));
        }
        QFile config(dir.filePath("config/config.json"));
        QVERIFY(config.open(QIODevice::ReadOnly));
        const QByteArray saved = config.readAll();
        QVERIFY(!saved.contains("kept\""));

        Backend backend(folders, ssh);
        QCOMPARE(backend.servers().size(), 2);
        const QVariantMap form = backend.serverForm(s3);
        QCOMPARE(form.value("protocol").toInt(), 1);
        QCOMPARE(form.value("region").toString(), QString("eu-west-1"));
        QCOMPARE(form.value("endpoint").toString(), QString("https://s3.example.test"));
        QVERIFY(form.value("pathStyle").toBool());
        const QVariantMap bucket = backend.serverForm(r2);
        QCOMPARE(bucket.value("account").toString(), QString("4a5b6c7d8e9f00112233445566778899"));
        QCOMPARE(bucket.value("jurisdiction").toString(), QString("eu"));
        QCOMPARE(bucket.value("bucket").toString(), QString("assets"));

        backend.removeServer(s3);
        QTRY_COMPARE(secrets->lookup("server:" + s3 + ":secret"), std::nullopt);
        QTRY_COMPARE(secrets->lookup("server:" + s3 + ":token"), std::nullopt);
    }

    // A folder that can't be opened says why and what to do, with the
    // system's words behind Show details.
    void windowSaysWhyAFolderCantBeOpened() {
        if (geteuid() == 0)
            QSKIP("root can open any folder");
        QTemporaryDir dir;
        makeHome(dir.path());
        QDir(dir.path()).mkpath("Private");
        QFile::setPermissions(dir.filePath("Private"), QFileDevice::Permissions());
        Window w(dir);
        QVERIFY(w.window);
        w.backend->left()->open(dir.filePath("Private"));
        auto *text = item(w.window->contentItem(), "emptyText");
        QTRY_VERIFY(text->isVisible());
        // Shown once the folder has answered, never "empty" before it does.
        QCOMPARE(text->property("text").toString(), QString("You can't open Private. Check its permissions, or choose another folder."));
        QVERIFY(item(w.window->contentItem(), "showDetails")->isVisible());
        QFile::setPermissions(dir.filePath("Private"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // T sends what is selected to the other pane: its row appears there and
    // fills as it lands, the strip says what is moving, P opens the list
    // where Space pauses and carries on, and a taken name is asked about.
    // The row menu sends too, for the pointer: the marked items go to the
    // other pane, as with T.
    void windowSendsFromTheRowMenu() {
        QTemporaryDir dir;
        makeHome(dir.path());
        Window w(dir);
        QVERIFY(w.window);
        Pane *left = w.backend->left(), *right = w.backend->right();
        left->open(dir.filePath("Code/site"));
        right->open(dir.filePath("Downloads"));
        QTRY_COMPARE(left->model()->rowCount(), 4);
        QTRY_COMPARE(right->model()->rowCount(), 1);
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(w.window, Qt::Key_F10, Qt::ShiftModifier);
        auto *menu = w.popup("rowMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *send = menu->findChild<QQuickItem *>("rowSend");
        QVERIFY(send && send->isEnabled());
        QMetaObject::invokeMethod(send, "click");
        QTRY_VERIFY(QFile::exists(dir.filePath("Downloads/notes.md")));
        QTRY_VERIFY(right->model()->find("notes.md") >= 0);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    void windowSendsWithTAndAsksAboutTakenNames() {
        QTemporaryDir dir;
        makeHome(dir.path());
        QDir(dir.path()).mkpath("Outbox");
        QVERIFY(bigFile(dir.filePath("Outbox/disk.img"), qint64(1024) << 20, 21));
        write(dir.filePath("Downloads/notes.md"), "old\n");
        Window w(dir);
        QVERIFY(w.window);
        QQuickWindow *window = w.window;
        Pane *left = w.backend->left(), *right = w.backend->right();
        TransferEngine *engine = w.backend->transfers();
        left->open(dir.filePath("Outbox"));
        right->open(dir.filePath("Downloads"));
        QTRY_COMPARE(rowNames(*left->model()), QStringList{"disk.img"});
        QTRY_COMPARE(rowNames(*right->model()), QStringList({"hero.mp4", "notes.md"}));

        QTest::keyClick(window, Qt::Key_T);
        QTRY_VERIFY(right->model()->find("disk.img") >= 0);
        const auto arriving = [&](const QString &name) {
            return right->model()->index(right->model()->find(name)).data(FileListModel::ArrivingRole).toBool();
        };
        QVERIFY(arriving("disk.img"));
        QVERIFY(!QFile::exists(dir.filePath("Downloads/disk.img")));
        // Its name is quieter while it arrives, and still reads on its
        // fill, dark or light.
        for (int appearance = 0; appearance < 2; ++appearance) {
            QTest::qWait(250);
            const QColor accent = w.theme.accent();
            const QColor ground = QColor::fromRgbF(accent.redF() * .14 + w.theme.background().redF() * .86,
                                                   accent.greenF() * .14 + w.theme.background().greenF() * .86,
                                                   accent.blueF() * .14 + w.theme.background().blueF() * .86);
            int names = 0;
            std::function<void(QQuickItem *)> measure = [&](QQuickItem *it) {
                if (it->isVisible() && it->inherits("QQuickText") && it->property("text").toString().endsWith("disk.img")) {
                    ++names;
                    const QColor c = it->property("color").value<QColor>();
                    const qreal o = it->opacity();
                    const QColor seen = QColor::fromRgbF(c.redF() * o + ground.redF() * (1 - o), c.greenF() * o + ground.greenF() * (1 - o),
                                                         c.blueF() * o + ground.blueF() * (1 - o));
                    QVERIFY2(contrastOf(seen, ground) >= 4.5, qPrintable(seen.name() + " on " + ground.name()));
                    QVERIFY(contrastOf(seen, ground) < contrastOf(w.theme.foreground(), ground));
                }
                for (QQuickItem *child : it->childItems())
                    measure(child);
            };
            measure(item(window->contentItem(), "rightPane"));
            QCOMPARE(names, 1);
            w.theme.toggleAppearance();
        }
        auto *text = item(window->contentItem(), "transferText");
        QTRY_COMPARE(text->property("text").toString(), QString("disk.img  →  Downloads"));
        QTest::keyClick(window, Qt::Key_P);
        auto *panel = item(window->contentItem(), "transferPanel");
        QTRY_VERIFY(panel->isVisible());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
        // With the list open, the strip doesn't tell you to open it.
        QTRY_COMPARE(text->property("text").toString(), QString("1 transfer paused."));
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(!panel->isVisible());
        QTRY_COMPARE(text->property("text").toString(), QString("1 transfer paused. Press P to carry on."));
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(panel->isVisible());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 0, 30000);
        QTRY_VERIFY(!panel->isVisible());
        QTRY_VERIFY(!arriving("disk.img"));
        QCOMPARE(sha256(dir.filePath("Downloads/disk.img")), sha256(dir.filePath("Outbox/disk.img")));
        QTRY_COMPARE(text->property("text").toString(), QString("Sent disk.img to Downloads."));

        left->open(dir.filePath("Code/site"));
        QTRY_VERIFY(left->model()->find("notes.md") >= 0);
        left->setCurrentIndex(left->model()->find("notes.md"));
        QTest::keyClick(window, Qt::Key_T);
        auto *conflict = w.popup("conflict");
        QTRY_VERIFY(conflict->property("visible").toBool());
        QCOMPARE(conflict->property("title").toString(), QString("notes.md is already in Downloads"));
        QCOMPARE(conflict->findChild<QObject *>("oldSize")->property("text").toString(), QString("4 B"));
        QCOMPARE(conflict->findChild<QObject *>("newSize")->property("text").toString(), QString("3 KB"));
        conflict->findChild<QQuickItem *>("conflictKeepBoth")->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!conflict->property("visible").toBool());
        QTRY_VERIFY(QFile::exists(dir.filePath("Downloads/notes (2).md")));
        QFile old(dir.filePath("Downloads/notes.md"));
        QVERIFY(old.open(QIODevice::ReadOnly));
        QCOMPARE(old.readAll(), QByteArray("old\n"));
        QTRY_VERIFY(right->model()->find("notes (2).md") >= 0);
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join('\n')));
    }

    // A second launch hands its arguments to the first and is done.
    void aSecondLaunchHandsOver() {
        QTemporaryDir dir;
        const QString socket = dir.filePath("airlift.socket");
        SingleInstance first(socket);
        QVERIFY(first.listen());
        QSignalSpy launched(&first, &SingleInstance::launched);
        // A launch of its own, as a second process would be: handOver waits
        // for the first's answer, which comes from this thread's event loop.
        QFuture<bool> taken = QtConcurrent::run([socket] {
            SingleInstance second(socket);
            return second.handOver({"/tmp/somewhere"}, "/home");
        });
        QTRY_COMPARE(launched.size(), 1);
        QTRY_VERIFY(taken.isFinished());
        QVERIFY(taken.result());
        QCOMPARE(launched[0][0].toStringList(), QStringList{"/tmp/somewhere"});
        QCOMPARE(launched[0][1].toString(), QString("/home"));
        // Nothing listening: the launch carries on by itself.
        SingleInstance alone(dir.filePath("nobody.socket"));
        QVERIFY(!alone.handOver({}, "/"));
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.corner(), 6);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\naccent = \"#112233\"\nbg = #fafafa # paper\n"
                                                         "foreground = '#202020'\ncolor1 = \"#aa0000\"\n"));
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    // D shows the other side, is remembered in a file only the user can read,
    // and a second D follows the desktop again.
    void appearanceTogglesAndIsRemembered() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#7a1f9c\"\nbackground = \"#101010\"\nforeground = \"#eeeeee\"\n"));
        {
            Theme theme(dir.path());
            theme.toggleAppearance();
            QVERIFY(theme.light());
            QCOMPARE(QFile::permissions(dir.filePath("settings.ini")) & 0x0077, QFileDevice::Permissions());
        }
        Theme theme(dir.path());
        QVERIFY(theme.light());
        QCOMPARE(theme.accent(), QColor("#7a1f9c"));
        theme.toggleAppearance();
        QCOMPARE(theme.appearance(), QString("desktop"));
        QVERIFY(!theme.light());
    }

    // Quiet text is as quiet as asked, until that would drop below 4.5:1.
    void quietTextKeepsItsContrast() {
        const auto contrast = [](QColor a, QColor b) {
            const auto lum = [](QColor c) {
                const auto f = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
                return .2126 * f(c.redF()) + .7152 * f(c.greenF()) + .0722 * f(c.blueF());
            };
            const double x = lum(a), y = lum(b);
            return (std::max(x, y) + .05) / (std::min(x, y) + .05);
        };
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "background = \"#ffffff\"\nforeground = \"#000000\"\n"
                                                         "selection_background = \"#c8c8c8\"\n"));
        Theme light(dir.path());
        const QColor selection("#c8c8c8");
        QVERIFY(contrast(light.quiet(0.2), QColor("#ffffff")) >= 4.5);
        QVERIFY(contrast(light.quiet(0.4, selection), selection) >= 4.5);
        QVERIFY(contrast(light.quiet(0.2, selection, 3), selection) >= 3);

        // An error's red on a selected row reads, and is still a red, on
        // a dark theme and a light one.
        QVERIFY(write(dir.path() + "/theme/colors.toml", "background = \"#1a1b26\"\nforeground = \"#c0caf5\"\n"
                                                         "selection_background = \"#515c7e\"\ncolor1 = \"#f7768e\"\n"));
        Theme dark(dir.path());
        // Each theme's selected row, as the window draws it.
        for (const auto &[theme, red, row] : {std::tuple{&dark, QColor("#f7768e"), dark.selection()},
                                              std::tuple{&light, QColor("#ff3030"), light.selection()}}) {
            QVERIFY(contrast(red, row) < 4.5);
            const QColor shown = theme->legible(red, row);
            QVERIFY2(contrast(shown, row) >= 4.5, qPrintable(shown.name()));
            QVERIFY2(shown.hsvSaturationF() > 0.2 && std::abs(shown.hsvHueF() - red.hsvHueF()) < 0.06, qPrintable(shown.name()));
        }
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        Translator translator(dir.filePath("language"));
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(write(dir.filePath("language"), "da\n"));
        QTRY_COMPARE(translator.language(), QString("da"));
        QCOMPARE(Translator::pluralCategory("ar", 3), QString("few"));
        QLocale::setDefault(QLocale(QLocale::English));
        QGuiApplication::setLayoutDirection(Qt::LeftToRight);
    }

    // A file goes through a hidden partial, keeps its modified time, and
    // leaves nothing behind.
    void aFileIsSentThroughAPartial() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        write(dir.filePath("report.pdf"), noise(3 << 20, 1));
        const QDateTime then = QDateTime::fromString("2026-11-02T08:15:00Z", Qt::ISODate);
        QFile source(dir.filePath("report.pdf"));
        QVERIFY(source.open(QIODevice::ReadWrite));
        source.setFileTime(then, QFileDevice::FileModificationTime);
        source.close();
        LocalSend send;
        send.plan.id = "t1";
        send.plan.sourcePath = dir.filePath("report.pdf");
        send.plan.destPath = dir.filePath("to/report.pdf");
        const TransferOutcome out = send.run();
        QCOMPARE(out.result, TransferOutcome::Done);
        QVERIFY2(out.notes.isEmpty(), qPrintable(out.notes.join(" ")));
        QCOMPARE(sha256(dir.filePath("to/report.pdf")), sha256(dir.filePath("report.pdf")));
        QCOMPARE(QFileInfo(dir.filePath("to/report.pdf")).lastModified(), then);
        QCOMPARE(QDir(dir.filePath("to")).entryList(QDir::Files | QDir::Hidden), QStringList({"report.pdf"}));
        QCOMPARE(send.checkpoints.first(), 0);
        QVERIFY(send.checkpoints.first() < send.checkpoints.last() || send.checkpoints.size() == 1);
    }

    // Stopped partway, a transfer carries on from what landed; a source
    // that changed meanwhile starts again; a cancel leaves nothing.
    void aStoppedTransferCarriesOnFromWhatLanded() {
        QTemporaryDir dir;
        write(dir.filePath("hero.mp4"), noise(160 << 20, 2));
        LocalSend send;
        send.plan.id = "t2";
        send.plan.sourcePath = dir.filePath("hero.mp4");
        send.plan.destPath = dir.filePath("copy.mp4");
        TransferOutcome out = send.run(0, true);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        QVERIFY(!out.partial.isEmpty());
        QVERIFY(out.checkpoint > 0 && out.checkpoint < (160 << 20));
        QVERIFY(QFile::exists(dir.filePath(out.partial)));
        QVERIFY(!QFile::exists(dir.filePath("copy.mp4")));
        const qint64 landed = out.checkpoint;
        out = send.run();
        QCOMPARE(out.result, TransferOutcome::Done);
        QCOMPARE(out.resumedFrom, landed);
        QCOMPARE(sha256(dir.filePath("copy.mp4")), sha256(dir.filePath("hero.mp4")));

        // A changed source: the partial is used again from the start.
        LocalSend again;
        again.plan.id = "t3";
        again.plan.sourcePath = dir.filePath("hero.mp4");
        again.plan.destPath = dir.filePath("second.mp4");
        out = again.run(0, true);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        write(dir.filePath("hero.mp4"), noise(160 << 20, 3));
        out = again.run();
        QCOMPARE(out.result, TransferOutcome::Done);
        QCOMPARE(out.resumedFrom, 0);
        QCOMPARE(sha256(dir.filePath("second.mp4")), sha256(dir.filePath("hero.mp4")));

        LocalSend cancelled;
        cancelled.plan.id = "t4";
        cancelled.plan.sourcePath = dir.filePath("hero.mp4");
        cancelled.plan.destPath = dir.filePath("third.mp4");
        out = cancelled.run(0, false);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        QCOMPARE(out.error.kind, FsError::Cancelled);
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden), QStringList({"copy.mp4", "hero.mp4", "second.mp4"}));
    }

    // A name that is taken is asked about, and each answer does what it
    // says; a cancelled Replace leaves the old file as it was.
    void aTakenNameIsNeverWrittenOverUnasked() {
        QTemporaryDir dir;
        write(dir.filePath("notes.md"), "new\n");
        QDir(dir.path()).mkpath("to");
        write(dir.filePath("to/notes.md"), "old\n");
        QFile::setPermissions(dir.filePath("to/notes.md"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QFile old(dir.filePath("to/notes.md"));
        QVERIFY(old.open(QIODevice::ReadWrite));
        old.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime);
        old.close();
        LocalSend send;
        send.plan.id = "t5";
        send.plan.sourcePath = dir.filePath("notes.md");
        send.plan.destPath = dir.filePath("to/notes.md");
        TransferOutcome out = send.run();
        QCOMPARE(out.result, TransferOutcome::Conflict);
        QCOMPARE(out.existing.size, 4);
        QCOMPARE(out.source.size, 4);

        send.plan.conflict = ConflictChoice::Skip;
        QCOMPARE(send.run().result, TransferOutcome::Skipped);
        send.plan.conflict = ConflictChoice::KeepBoth;
        out = send.run();
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QCOMPARE(out.finalPath, dir.filePath("to/notes (2).md"));
        send.plan.conflict = ConflictChoice::NewerOnly;
        out = send.run();
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " / " + out.error.detail));
        QFile replaced(dir.filePath("to/notes.md"));
        QVERIFY(replaced.open(QIODevice::ReadOnly));
        QCOMPARE(replaced.readAll(), QByteArray("new\n"));
        // Replacing keeps the replaced file's permissions.
        QCOMPARE(QFile::permissions(dir.filePath("to/notes.md")) & 0x7077, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        // The copy is now as new as the original, so Newer only skips it.
        QCOMPARE(send.run().result, TransferOutcome::Skipped);

        write(dir.filePath("big.iso"), noise(160 << 20, 4));
        write(dir.filePath("to/big.iso"), "the old one\n");
        LocalSend big;
        big.plan.id = "t6";
        big.plan.sourcePath = dir.filePath("big.iso");
        big.plan.destPath = dir.filePath("to/big.iso");
        big.plan.conflict = ConflictChoice::Replace;
        out = big.run(0, false);
        QCOMPARE(out.error.kind, FsError::Cancelled);
        QFile kept(dir.filePath("to/big.iso"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("the old one\n"));
        QCOMPARE(QDir(dir.filePath("to")).entryList(QDir::Files | QDir::Hidden), QStringList({"big.iso", "notes (2).md", "notes.md"}));
    }

    void copiesAreNumberedBeforeTheExtension() {
        QCOMPARE(numberedName("notes.md", 2), QString("notes (2).md"));
        QCOMPARE(numberedName("site.tar.gz", 3), QString("site (3).tar.gz"));
        QCOMPARE(numberedName(".bashrc", 2), QString(".bashrc (2)"));
        QCOMPARE(numberedName("Makefile", 2), QString("Makefile (2)"));
        const QString partial = partialName(QString(300, QChar(0x5199)), "abc");
        QVERIFY(partial.toUtf8().size() <= 255);
        QVERIFY(partial.endsWith(".abc.airlift-part"));
    }

    // A folder goes over file by file; two taken names make one question,
    // and Apply to all answers the other.
    void theQueueAsksOnceForABatch() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("from/site/css");
        QDir(dir.path()).mkpath("to/site");
        write(dir.filePath("from/site/index.html"), "new index\n");
        write(dir.filePath("from/site/about.html"), "new about\n");
        write(dir.filePath("from/site/css/app.css"), "body {}\n");
        write(dir.filePath("to/site/index.html"), "old index\n");
        write(dir.filePath("to/site/about.html"), "old about\n");
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"));
        int asked = 0;
        QStringList finished;
        connect(engine.get(), &TransferEngine::questionChanged, engine.get(), [&] { asked += !engine->question().isEmpty(); });
        connect(engine.get(), &TransferEngine::batchFinished, engine.get(),
                [&](const QString &text, bool failures) { finished << text + (failures ? " (failed)" : ""); });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.filePath("from"), {{"site", true}}, "", dir.filePath("to"));
        // Both are asked about before the answer comes.
        QTRY_COMPARE(engine->question().value("others").toInt(), 1);
        QCOMPARE(engine->question().value("where").toString(), QString("site"));
        QCOMPARE(engine->question().value("oldSize").toInt(), 10);
        engine->answer(int(ConflictChoice::Skip), true);
        QTRY_COMPARE(engine->rowCount(), 0);
        QCOMPARE(asked, 1);
        QCOMPARE(finished.size(), 1);
        QVERIFY2(finished.first().startsWith("Sent "), qPrintable(finished.first()));
        QFile index(dir.filePath("to/site/index.html")), about(dir.filePath("to/site/about.html"));
        QVERIFY(index.open(QIODevice::ReadOnly) && about.open(QIODevice::ReadOnly));
        QCOMPARE(index.readAll(), QByteArray("old index\n"));
        QCOMPARE(about.readAll(), QByteArray("old about\n"));
        QCOMPARE(sha256(dir.filePath("to/site/css/app.css")), sha256(dir.filePath("from/site/css/app.css")));
    }

    // Cancelling a folder while it is still being scanned stops it: no file
    // found after the cancel is sent, and it reports nothing as sent.
    void aFolderCancelledWhileScanningSendsNothingMore() {
        QTemporaryDir dir;
        for (int i = 0; i < 60; ++i) {
            QDir(dir.path()).mkpath(QString("from/site/page%1").arg(i));
            write(dir.filePath(QString("from/site/page%1/index.html").arg(i)), "hi\n");
        }
        QDir(dir.path()).mkpath("to");
        // Each folder takes a while to list, so the cancel lands mid-scan.
        struct SlowList : LocalFileSystem {
            FsError list(const QString &path, ListSink &sink, const CancelToken &token) override {
                QThread::msleep(30);
                return LocalFileSystem::list(path, sink, token);
            }
        };
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"), [] { return std::make_unique<SlowList>(); });
        QStringList finished, landed;
        connect(engine.get(), &TransferEngine::batchFinished, engine.get(), [&](const QString &text, bool) { finished << text; });
        connect(engine.get(), &TransferEngine::folderChanged, engine.get(), [&](const QString &, const QString &folder) { landed << folder; });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.filePath("from"), {{"site", true}}, "", dir.filePath("to"));
        QTRY_VERIFY(engine->data(engine->index(0), TransferEngine::FoundRole).toInt() >= 3);
        // The scan goes on finding files while this thread is busy; they
        // wait in the queue behind the cancel.
        QThread::msleep(300);
        const int foundAtCancel = engine->data(engine->index(0), TransferEngine::FoundRole).toInt();
        engine->cancel(0);
        QTRY_COMPARE(engine->rowCount(), 0);
        QTest::qWait(600);
        QCOMPARE(engine->rowCount(), 0);
        QVERIFY2(finished.isEmpty(), qPrintable(finished.join(" | ")));
        QVERIFY2(!landed.contains(dir.filePath("to")), "the cancelled folder was reported as arrived");
        int arrived = 0;
        for (int i = 0; i < 60; ++i)
            arrived += QFile::exists(dir.filePath(QString("to/site/page%1/index.html").arg(i)));
        QVERIFY2(arrived <= foundAtCancel, qPrintable(QString("%1 arrived, %2 found by the cancel").arg(arrived).arg(foundAtCancel)));
    }

    // Closing a connection stuck in a call that won't be interrupted
    // doesn't hang the window, and its file system is still freed, on its
    // own thread, once the call returns.
    void closingAStuckConnectionDoesntWaitForIt() {
        static std::atomic<bool> entered, letGo, freed;
        entered = letGo = freed = false;
        struct Stuck : LocalFileSystem {
            ~Stuck() override { freed = true; }
            FsError list(const QString &, ListSink &, const CancelToken &) override {
                entered = true;
                while (!letGo)
                    QThread::msleep(10);
                return {};
            }
        };
        QObject context;
        auto *connection = new Connection([] { return std::make_unique<Stuck>(); }, "stuck");
        connection->list(&context, "/", [](RequestId, const FileEntries &) {}, [](RequestId, const FsError &) {});
        QTRY_VERIFY(entered);
        QElapsedTimer closing;
        closing.start();
        delete connection;
        QVERIFY2(closing.elapsed() < 4000, qPrintable(QString::number(closing.elapsed())));
        QVERIFY(!freed);
        letGo = true;
        QTRY_VERIFY(freed);

        // Not stuck, it is freed before the delete returns.
        freed = false;
        connection = new Connection([] { return std::make_unique<Stuck>(); }, "quick");
        bool listed = false;
        connection->list(&context, "/", [](RequestId, const FileEntries &) {}, [&](RequestId, const FsError &) { listed = true; });
        QTRY_VERIFY(listed);
        delete connection;
        QVERIFY(freed);
    }

    // A folder of 30,000 files is queued, and cancelled, in a moment: no
    // file found or cancelled looks through the whole queue.
    void aBigFolderIsQueuedQuickly() {
        QTemporaryDir dir;
        constexpr int count = 30000;
        QDir(dir.path()).mkpath("from/photos");
        QDir(dir.path()).mkpath("to");
        for (int i = 0; i < count; ++i) {
            QFile file(dir.filePath(QString("from/photos/%1.jpg").arg(i)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        // Nothing is sent while it is queued, so only queueing is timed.
        static std::atomic<bool> letGo;
        letGo = false;
        struct Held : LocalFileSystem {
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) override {
                while (!letGo && !token.stopped())
                    QThread::msleep(10);
                return LocalFileSystem::openRead(path, offset, stream, token);
            }
        };
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"), [] { return std::make_unique<Held>(); });
        QTRY_VERIFY(engine->idle());
        QElapsedTimer took;
        took.start();
        engine->add("", dir.filePath("from"), {{"photos", true}}, "", dir.filePath("to"));
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), count + 1, 60000);
        QVERIFY2(took.elapsed() < 6000, qPrintable(QString("%1 ms").arg(took.elapsed())));
        took.restart();
        engine->cancel(0);
        QVERIFY2(took.elapsed() < 2000, qPrintable(QString("cancelled in %1 ms").arg(took.elapsed())));
        letGo = true;
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 0, 30000);
    }

    // Idle sessions left open on two servers don't keep a transfer between
    // those servers waiting while other work runs: they close to make room.
    void idleSessionsMakeRoomForAServerToServerSend() {
        QTemporaryDir dir;
        for (const char *folder : {"local", "a", "b", "c"})
            QDir(dir.path()).mkpath(folder);
        write(dir.filePath("local/one.txt"), "one\n");
        write(dir.filePath("local/two.txt"), "two\n");
        write(dir.filePath("local/held.txt"), "held\n");
        static std::atomic<bool> letGo;
        letGo = false;
        struct Held : LocalFileSystem {
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) override {
                while (path.contains("held") && !letGo && !token.stopped())
                    QThread::msleep(10);
                return LocalFileSystem::openRead(path, offset, stream, token);
            }
        };
        TransferEngine::Ends ends;
        ends.factory = [](const QString &) -> TransferSlot::Factory { return [] { return std::make_unique<Held>(); }; };
        ends.label = [](const QString &id) { return id; };
        // Each server takes one session at a time.
        ends.limit = [](const QString &) { return 1; };
        TransferEngine engine(ends, dir.filePath("state/journal.sqlite3"));
        QTRY_VERIFY(engine.idle());
        // Running until the end of the test, so sessions aren't closed for
        // want of work.
        engine.add("", dir.filePath("local"), {{"held.txt", false, 5, 0}}, "c", dir.filePath("c"));
        engine.add("", dir.filePath("local"), {{"one.txt", false, 4, 0}}, "a", dir.filePath("a"));
        engine.add("", dir.filePath("local"), {{"two.txt", false, 4, 0}}, "b", dir.filePath("b"));
        QTRY_COMPARE(engine.rowCount(), 1);
        // Both sessions are idle now, and each holds its server's one place.
        engine.add("a", dir.filePath("a"), {{"one.txt", false, 4, 0}}, "b", dir.filePath("b"));
        QTRY_COMPARE(engine.rowCount(), 1);
        QVERIFY(QFile::exists(dir.filePath("b/one.txt")));
        letGo = true;
        QTRY_COMPARE(engine.rowCount(), 0);
    }

    // A file sent on its own (an edit opened or saved) goes ahead of the
    // copies still queued, after the one already moving, and isn't work
    // that carries on after a restart.
    void aFileSentOnItsOwnGoesAheadOfQueuedCopies() {
        QTemporaryDir dir;
        for (const char *folder : {"local", "a"})
            QDir(dir.path()).mkpath(folder);
        for (const char *name : {"held.txt", "queued.txt", "edit.txt"})
            write(dir.filePath(QString("local/") + name), "x\n");
        static std::atomic<bool> letGo;
        static QMutex lock;
        static QStringList opened;
        letGo = false;
        opened.clear();
        struct Held : LocalFileSystem {
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) override {
                {
                    QMutexLocker locked(&lock);
                    opened << Paths::name(path);
                }
                while (path.contains("held") && !letGo && !token.stopped())
                    QThread::msleep(10);
                return LocalFileSystem::openRead(path, offset, stream, token);
            }
        };
        TransferEngine::Ends ends;
        ends.factory = [](const QString &) -> TransferSlot::Factory { return [] { return std::make_unique<Held>(); }; };
        ends.label = [](const QString &id) { return id; };
        // One session to the server, so one file at a time.
        ends.limit = [](const QString &) { return 1; };
        TransferEngine engine(ends, dir.filePath("state/journal.sqlite3"));
        QTRY_VERIFY(engine.idle());
        engine.add("", dir.filePath("local"), {{"held.txt", false, 2, 0}}, "a", dir.filePath("a"));
        engine.add("", dir.filePath("local"), {{"queued.txt", false, 2, 0}}, "a", dir.filePath("a"));
        QTRY_COMPARE(engine.data(engine.index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Transferring));
        bool heard = false;
        engine.send("", dir.filePath("local/edit.txt"), "a", dir.filePath("a/edit.txt"), std::nullopt,
                    [&](const TransferOutcome &outcome) {
                        QCOMPARE(outcome.result, TransferOutcome::Done);
                        heard = true;
                    });
        QCOMPARE(engine.rowCount(), 3);
        QCOMPARE(engine.data(engine.index(1), TransferEngine::NameRole).toString(), QString("edit.txt"));
        QCOMPARE(engine.data(engine.index(2), TransferEngine::NameRole).toString(), QString("queued.txt"));
        letGo = true;
        QTRY_VERIFY(heard);
        QTRY_COMPARE(engine.rowCount(), 0);
        QCOMPARE(opened, (QStringList{"held.txt", "edit.txt", "queued.txt"}));

        // Moving on its own, it leaves nothing to carry on.
        letGo = false;
        heard = false;
        engine.send("", dir.filePath("local/held.txt"), "a", dir.filePath("a/held-again.txt"), std::nullopt,
                    [&](const TransferOutcome &) { heard = true; });
        QTRY_COMPARE(engine.data(engine.index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Transferring));
        QVERIFY(!engine.active());
        letGo = true;
        QTRY_VERIFY(heard);
    }

    // How a sync tells files apart: by size, then by date allowing 2 s of
    // rounding, or a coarse listing's minute; a file newer where it would
    // go is listed but left unticked, unless that side can't keep the dates
    // it is given.
    void aSyncComparesBySizeAndDateAllowingForCoarseClocks() {
        const qint64 t = 1700000000000;
        const SyncTree from = treeOf({syncEntry("same.txt", 5, t), syncEntry("rounded.txt", 5, t + 1500),
                                      syncEntry("later.txt", 5, t + 3000), syncEntry("bigger.txt", 6, t),
                                      syncEntry("older.txt", 5, t - 3000), syncEntry("ftp.txt", 5, t + 50000),
                                      syncEntry("ftp-later.txt", 5, t + 70000), syncEntry("new.txt", 1, t),
                                      syncEntry("site", 0, t, FileEntry::Folder), syncEntry("site/index.html", 9, t)});
        const SyncTree to = treeOf({syncEntry("same.txt", 5, t), syncEntry("rounded.txt", 5, t), syncEntry("later.txt", 5, t),
                                    syncEntry("bigger.txt", 5, t + 60000), syncEntry("older.txt", 5, t),
                                    syncEntry("ftp.txt", 5, t, FileEntry::File, 60000),
                                    syncEntry("ftp-later.txt", 5, t, FileEntry::File, 60000), syncEntry("site", 0, t, FileEntry::Folder)});
        QCOMPARE(describe(compareTrees(from, to, {})),
                 QStringList({"New new.txt", "New site/index.html", "Changed bigger.txt, unticked", "Changed ftp-later.txt",
                              "Changed later.txt", "Changed older.txt, unticked"}));
        SyncOptions uploads;
        uploads.destKeepsTimes = false;
        QCOMPARE(describe(compareTrees(from, to, uploads)),
                 QStringList({"New new.txt", "New site/index.html", "Changed bigger.txt", "Changed ftp-later.txt", "Changed later.txt"}));
    }

    // Extras are counted always but listed only when deleting them is on
    // and both walks were whole; a folder goes as one item. A name that is a
    // file on one side and a folder or link on the other is listed and left
    // alone, with everything in it.
    void aSyncListsExtrasOnlyWhenDeletingAndLeavesClashesAlone() {
        const qint64 t = 1700000000000;
        SyncTree from = treeOf({syncEntry("a.txt", 1, t), syncEntry("dir", 0, t, FileEntry::Folder), syncEntry("dir/x", 1, t),
                                syncEntry("clash", 1, t)});
        from.kept.insert("link", syncEntry("link", 0, t, FileEntry::Link));
        SyncTree to = treeOf({syncEntry("a.txt", 1, t), syncEntry("dir", 0, t, FileEntry::Folder), syncEntry("dir/x", 1, t),
                              syncEntry("dir/old.txt", 1, t), syncEntry("gone", 0, t, FileEntry::Folder), syncEntry("gone/1", 1, t),
                              syncEntry("gone/2", 0, t, FileEntry::Folder), syncEntry("gone/2/3", 1, t),
                              syncEntry("link", 0, t, FileEntry::Folder), syncEntry("link/y", 1, t),
                              syncEntry("clash", 0, t, FileEntry::Folder), syncEntry("clash/z", 1, t)});
        SyncPlan plan = compareTrees(from, to, {});
        QCOMPARE(describe(plan), QStringList({"Clash clash, unticked", "Clash link, unticked"}));
        QCOMPARE(plan.extras, 5);
        QVERIFY(plan.mayDelete);
        SyncOptions deleting;
        deleting.deleteExtras = true;
        QCOMPARE(describe(compareTrees(from, to, deleting)),
                 QStringList({"Extra dir/old.txt", "Extra gone, 3 inside", "Clash clash, unticked", "Clash link, unticked"}));
        to.complete = false;
        plan = compareTrees(from, to, deleting);
        QCOMPARE(describe(plan), QStringList({"Clash clash, unticked", "Clash link, unticked"}));
        QCOMPARE(plan.extras, 5);
        QVERIFY(!plan.mayDelete);
    }

    // Ignore rules match a name anywhere, a path from the synced folder
    // when they hold a slash, and folders only when they end in one; the
    // walk never goes into an ignored folder, on either side.
    void aSyncIgnoresWhatItsRulesName() {
        const IgnoreRules defaults;
        QVERIFY(defaults.ignored(".git", true));
        QVERIFY(!defaults.ignored(".git", false));
        QVERIFY(defaults.ignored("site/node_modules", true));
        QVERIFY(defaults.ignored("photos/.DS_Store", false));
        QVERIFY(defaults.ignored(".notes.md.1a2b.airlift-part", false));
        QVERIFY(!defaults.ignored("src/app.js", false));
        const IgnoreRules custom(" build/, /dist , docs/*.pdf, *.log,, ");
        QVERIFY(custom.ignored("build", true) && custom.ignored("a/build", true) && !custom.ignored("build", false));
        QVERIFY(custom.ignored("dist", true) && custom.ignored("dist", false) && !custom.ignored("a/dist", true));
        QVERIFY(custom.ignored("docs/guide.pdf", false) && !custom.ignored("docs/old/guide.pdf", false));
        QVERIFY(custom.ignored("logs/today.log", false) && !custom.ignored("today.logs", false));
        QVERIFY(!custom.ignored(".git", true));

        QTemporaryDir dir;
        for (const char *folder : {"site/node_modules/left-pad", "site/.git", "site/src"})
            QDir(dir.path()).mkpath(folder);
        write(dir.filePath("site/node_modules/left-pad/index.js"), "x");
        write(dir.filePath("site/.DS_Store"), "x");
        write(dir.filePath("site/src/app.js"), "x");
        LocalFileSystem local;
        SyncTree tree;
        std::atomic<int> found{0};
        QVERIFY(!walkTree(local, dir.filePath("site"), defaults, tree, found, CancelToken()).failed());
        QStringList paths = tree.items.keys();
        paths.sort();
        QCOMPARE(paths, QStringList({"src", "src/app.js"}));
        QCOMPARE(found.load(), 2);
    }

    // By checksum, files of the same size and date with different contents
    // are changed, and the same contents with different dates are not.
    void aSyncComparesContentsByChecksumWhereAsked() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("from");
        QDir(dir.path()).mkpath("to");
        const qint64 t = 1700000000000;
        QVERIFY(writeAt(dir.filePath("from/edited.txt"), "aaaa", t));
        QVERIFY(writeAt(dir.filePath("to/edited.txt"), "bbbb", t));
        QVERIFY(writeAt(dir.filePath("from/touched.txt"), "same", t));
        QVERIFY(writeAt(dir.filePath("to/touched.txt"), "same", t + 60000));
        LocalFileSystem local;
        SyncTree from, to;
        std::atomic<int> count{0};
        QVERIFY(!walkTree(local, dir.filePath("from"), IgnoreRules(), from, count, CancelToken()).failed());
        QVERIFY(!walkTree(local, dir.filePath("to"), IgnoreRules(), to, count, CancelToken()).failed());
        QCOMPARE(describe(compareTrees(from, to, {})), QStringList({"Changed touched.txt, unticked"}));
        QStringList wanted = sumsWanted(from, to);
        wanted.sort();
        QCOMPARE(wanted, QStringList({"edited.txt", "touched.txt"}));
        SyncSums fromSums, toSums;
        QVERIFY(!sumsOf(local, dir.filePath("from"), wanted, fromSums, count, CancelToken()).failed());
        QVERIFY(!sumsOf(local, dir.filePath("to"), wanted, toSums, count, CancelToken()).failed());
        QCOMPARE(fromSums.value("edited.txt"), QCryptographicHash::hash("aaaa", QCryptographicHash::Md5));
        SyncOptions sums;
        sums.checksums = true;
        QCOMPARE(describe(compareTrees(from, to, sums, fromSums, toSums)), QStringList({"Changed edited.txt"}));
    }

    // The phase 7 gate: a listing that fails, at once or partway, on either
    // side and in any folder, deletes nothing, even with deleting extras on
    // and an extra ticked by hand. With every listing whole, the same sync
    // does delete, so a deletion would have been seen.
    void aFailedOrPartialListingNeverDeletes() {
        QTemporaryDir dir;
        const QString from = dir.filePath("from"), to = dir.filePath("to");
        const qint64 t = 1700000000000;
        const QStringList shared{"", "a", "a/b", "c"};
        QStringList sourceFolders, destFolders;
        for (const QString &folder : shared) {
            const QString here = folder.isEmpty() ? from : from + "/" + folder, there = folder.isEmpty() ? to : to + "/" + folder;
            QDir().mkpath(here);
            QDir().mkpath(there + "/extra-folder/inner");
            QVERIFY(writeAt(here + "/keep.txt", "same", t));
            QVERIFY(writeAt(there + "/keep.txt", "same", t));
            QVERIFY(writeAt(here + "/new.txt", "new", t));
            QVERIFY(writeAt(there + "/extra.txt", "extra", t));
            QVERIFY(writeAt(there + "/extra-folder/inner/deep.txt", "deep", t));
            sourceFolders << here;
            destFolders << there << there + "/extra-folder" << there + "/extra-folder/inner";
        }
        const auto snapshot = [&] {
            QStringList all;
            QDirIterator it(to, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
            while (it.hasNext())
                all << it.next();
            all.sort();
            return all;
        };
        const QStringList before = snapshot();
        // Five in each folder, and the folders a, a/b and c.
        QCOMPARE(before.size(), 4 * 5 + 3);
        struct Case {
            bool sourceSide;
            QString folder;
            bool partway;
        };
        QList<Case> cases;
        for (const bool partway : {false, true}) {
            for (const QString &folder : std::as_const(sourceFolders))
                cases << Case{true, folder, partway};
            for (const QString &folder : std::as_const(destFolders))
                cases << Case{false, folder, partway};
        }
        int compared = 0;
        for (const Case &failing : std::as_const(cases)) {
            const QString what = QString("%1 %2%3").arg(failing.sourceSide ? "source" : "destination", failing.folder,
                                                         failing.partway ? " partway" : "");
            FailingListing source, dest;
            (failing.sourceSide ? source : dest).folder = failing.folder;
            (failing.sourceSide ? source : dest).partway = failing.partway;
            SyncTree a, b;
            std::atomic<int> found{0};
            const FsError walkedA = walkTree(source, from, IgnoreRules(), a, found, CancelToken());
            const FsError walkedB = walkTree(dest, to, IgnoreRules(), b, found, CancelToken());
            if (!walkedA.failed() && !walkedB.failed()) {
                ++compared;
                SyncOptions deleting;
                deleting.deleteExtras = true;
                SyncPlan plan = compareTrees(a, b, deleting);
                QVERIFY2(!plan.mayDelete, qPrintable(what));
                for (const SyncItem &item : std::as_const(plan.items))
                    QVERIFY2(item.kind != SyncItem::Extra, qPrintable(what + ": " + item.path));
                SyncItem forced;
                forced.kind = SyncItem::Extra;
                forced.path = "extra.txt";
                forced.to = b.items.value("extra.txt");
                plan.items << forced;
                const SyncPrepared prepared = prepareDestination(dest, to, plan, CancelToken());
                QVERIFY2(!prepared.error.failed(), qPrintable(what + ": " + prepared.error.message));
                QCOMPARE(prepared.removed, 0);
            } else {
                // Only the top folder failing ends a walk.
                QVERIFY2(failing.folder == from || failing.folder == to, qPrintable(what));
            }
            const QStringList after = snapshot();
            for (const QString &path : before)
                QVERIFY2(after.contains(path), qPrintable(what + ": " + path + " is gone"));
        }
        QCOMPARE(compared, cases.size() - 4);

        // Whole, the same sync deletes every extra.
        LocalFileSystem local;
        SyncTree a, b;
        std::atomic<int> found{0};
        QVERIFY(!walkTree(local, from, IgnoreRules(), a, found, CancelToken()).failed());
        QVERIFY(!walkTree(local, to, IgnoreRules(), b, found, CancelToken()).failed());
        SyncOptions deleting;
        deleting.deleteExtras = true;
        const SyncPlan plan = compareTrees(a, b, deleting);
        QVERIFY(plan.mayDelete);
        QCOMPARE(plan.extras, 16);
        const SyncPrepared prepared = prepareDestination(local, to, plan, CancelToken());
        QVERIFY2(!prepared.error.failed(), qPrintable(prepared.error.message));
        QCOMPARE(prepared.removed, 16);
        QVERIFY(!QFile::exists(to + "/a/b/extra.txt"));
        QVERIFY(!QFile::exists(to + "/c/extra-folder"));
        QVERIFY(QFile::exists(to + "/a/keep.txt"));
    }

    // A sync sends what it listed and ticked, through the transfer engine:
    // new folders are made first, a changed file replaces only the version
    // listed, and an extra goes only while it is as listed.
    void aSyncSendsOnlyWhatWasListedAndTicked() {
        QTemporaryDir dir;
        const QString from = dir.filePath("from"), to = dir.filePath("to");
        const qint64 t = 1700000000000;
        QDir().mkpath(from + "/photos/2026");
        QDir().mkpath(to + "/old-photos");
        QVERIFY(writeAt(from + "/photos/2026/a.jpg", "jpeg", t));
        QVERIFY(writeAt(from + "/notes.md", "new notes", t + 60000));
        QVERIFY(writeAt(to + "/notes.md", "old notes", t));
        QVERIFY(writeAt(from + "/todo.md", "my todo", t + 60000));
        QVERIFY(writeAt(to + "/todo.md", "old todo", t));
        QVERIFY(writeAt(from + "/same.txt", "same", t));
        QVERIFY(writeAt(to + "/same.txt", "same", t));
        QVERIFY(writeAt(to + "/stale.txt", "stale", t));
        QVERIFY(writeAt(to + "/touched.txt", "touched", t));
        QVERIFY(writeAt(to + "/old-photos/b.jpg", "jpeg", t));
        LocalFileSystem local;
        SyncTree a, b;
        std::atomic<int> found{0};
        QVERIFY(!walkTree(local, from, IgnoreRules(), a, found, CancelToken()).failed());
        QVERIFY(!walkTree(local, to, IgnoreRules(), b, found, CancelToken()).failed());
        SyncOptions deleting;
        deleting.deleteExtras = true;
        SyncPlan plan = compareTrees(a, b, deleting);
        QCOMPARE(describe(plan), QStringList({"New photos", "New photos/2026", "New photos/2026/a.jpg", "Changed notes.md",
                                              "Changed todo.md", "Extra old-photos, 1 inside", "Extra stale.txt", "Extra touched.txt"}));
        for (SyncItem &item : plan.items)
            if (item.path == "old-photos")
                item.ticked = false;
        // Changed by someone else after the listing: kept.
        QVERIFY(writeAt(to + "/touched.txt", "touched again", t + 5000));
        QVERIFY(writeAt(to + "/todo.md", "their todo", t + 120000));
        const SyncPrepared prepared = prepareDestination(local, to, plan, CancelToken());
        QVERIFY2(!prepared.error.failed(), qPrintable(prepared.error.message));
        QCOMPARE(prepared.removed, 1);
        QCOMPARE(prepared.changed, QStringList{"touched.txt"});
        QVERIFY(QFileInfo(to + "/photos/2026").isDir());
        QVERIFY(!QFile::exists(to + "/stale.txt"));
        QVERIFY(QFile::exists(to + "/old-photos/b.jpg"));

        auto engine = localEngine(dir.filePath("state/journal.sqlite3"));
        QTRY_VERIFY(engine->idle());
        QList<TransferEngine::Copy> copies;
        for (const SyncItem &item : std::as_const(plan.items)) {
            if (item.folder || !item.ticked || (item.kind != SyncItem::New && item.kind != SyncItem::Changed))
                continue;
            TransferEngine::Copy copy;
            copy.path = item.path;
            copy.size = item.from.size;
            if (item.kind == SyncItem::Changed)
                copy.replacing = item.to;
            copies << copy;
        }
        engine->addCopies("", from, copies, "", to);
        QTRY_VERIFY(engine->idle());
        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(missing)");
        };
        QCOMPARE(read(to + "/photos/2026/a.jpg"), QByteArray("jpeg"));
        QCOMPARE(read(to + "/notes.md"), QByteArray("new notes"));
        // Their newer todo stays, and the row says why.
        QCOMPARE(read(to + "/todo.md"), QByteArray("their todo"));
        QCOMPARE(engine->rowCount(), 1);
        QCOMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Failed));
        QCOMPARE(engine->data(engine->index(0), TransferEngine::ErrorRole).toString(), QString("todo.md changed since Airlift last read it."));
    }

    // A sync's file that replaces another comes back after a restart asking
    // first: what it may replace isn't journaled, so it never replaces a
    // file that changed while Airlift was closed.
    void aSyncsReplacingFileAsksAfterARestart() {
        QTemporaryDir dir;
        const QString from = dir.filePath("from"), to = dir.filePath("to");
        QDir().mkpath(from);
        QDir().mkpath(to);
        QVERIFY(write(from + "/notes.md", "ours"));
        QVERIFY(write(to + "/notes.md", "old"));
        const QString journal = dir.filePath("state/journal.sqlite3");
        {
            auto engine = localEngine(journal);
            QTRY_VERIFY(engine->idle());
            TransferEngine *queue = engine.get();
            QObject::connect(queue, &QAbstractItemModel::rowsInserted, queue,
                             [queue](const QModelIndex &, int first, int) { queue->pause(first); });
            LocalFileSystem local;
            FileEntry listed;
            QVERIFY(!local.stat(to + "/notes.md", listed, CancelToken()).failed());
            TransferEngine::Copy copy;
            copy.path = "notes.md";
            copy.size = 4;
            copy.replacing = listed;
            engine->addCopies("", from, {copy}, "", to);
            QCOMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
        }
        auto engine = localEngine(journal);
        QTRY_COMPARE(engine->rowCount(), 1);
        engine->resume(0);
        QTRY_VERIFY(!engine->question().isEmpty());
        QFile old(to + "/notes.md");
        QVERIFY(old.open(QIODevice::ReadOnly));
        QCOMPARE(old.readAll(), QByteArray("old"));
    }

    // One file that can't be read doesn't hold up its folder: the folder
    // lands, the batch says what didn't arrive, and only the failed file
    // stays on the list.
    void aFailedFileLetsItsFolderFinish() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("from/site");
        QDir(dir.path()).mkpath("to");
        write(dir.filePath("from/site/a.txt"), "a\n");
        write(dir.filePath("from/site/b.txt"), "b\n");
        write(dir.filePath("from/site/locked.txt"), "no\n");
        QVERIFY(QFile::setPermissions(dir.filePath("from/site/locked.txt"), QFileDevice::Permissions()));
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"));
        QStringList finished;
        connect(engine.get(), &TransferEngine::batchFinished, engine.get(), [&](const QString &text, bool failures) {
            QVERIFY(failures);
            finished << text;
        });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.filePath("from"), {{"site", true}}, "", dir.filePath("to"));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY2(finished[0].startsWith("1 item") && finished[0].contains("didn't arrive"), qPrintable(finished[0]));
        QCOMPARE(engine->rowCount(), 1);
        QCOMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Failed));
        QVERIFY(!engine->active());
        QVERIFY(QFile::exists(dir.filePath("to/site/a.txt")) && QFile::exists(dir.filePath("to/site/b.txt")));
        engine->dismiss(0);
        QCOMPARE(engine->rowCount(), 0);
        QTest::qWait(200);
        QCOMPARE(finished.size(), 1);
    }

    // Cancelling a paused transfer while every slot is busy still removes
    // its partial, once a slot is free.
    void aCancelWhileEverySlotIsBusyStillRemovesThePartial() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        constexpr qint64 size = qint64(512) << 20;
        QVERIFY(bigFile(dir.filePath("paused.iso"), size, 16));
        for (int i = 0; i < 6; ++i)
            write(dir.filePath(QString("held%1.txt").arg(i)), "held\n");
        // The held files wait to be read until the test lets them go.
        static std::atomic<bool> letGo;
        letGo = false;
        struct Held : LocalFileSystem {
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) override {
                while (path.contains("held") && !letGo && !token.stopped())
                    QThread::msleep(10);
                return LocalFileSystem::openRead(path, offset, stream, token);
            }
        };
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"), [] { return std::make_unique<Held>(); });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.path(), {{"paused.iso", false, size, 0}}, "", dir.filePath("to"));
        QTRY_VERIFY(engine->data(engine->index(0), TransferEngine::DoneRole).toDouble() > (64 << 20));
        engine->pause(0);
        QTRY_COMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
        const auto partials = [&] { return QDir(dir.filePath("to")).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden); };
        QCOMPARE(partials().size(), 1);
        QList<TransferEngine::Item> held;
        for (int i = 0; i < 6; ++i)
            held.append({QString("held%1.txt").arg(i), false, 5, 0});
        engine->add("", dir.path(), held, "", dir.filePath("to"));
        QTRY_COMPARE(engine->summary().value("running").toInt(), 4);
        engine->cancel(0);
        QTest::qWait(300);
        letGo = true;
        QTRY_COMPARE(engine->rowCount(), 0);
        QTRY_COMPARE(partials(), QStringList());
    }

    // Cancelling a Replace partway leaves the old file as it was and no
    // partial behind; a pause keeps the partial, and carries on from it.
    void aCancelledReplaceLeavesTheOldFile() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        QVERIFY(bigFile(dir.filePath("big.iso"), qint64(768) << 20, 11));
        write(dir.filePath("to/big.iso"), "the old one\n");
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"));
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.path(), {{"big.iso", false, qint64(768) << 20, 0}}, "", dir.filePath("to"));
        QTRY_VERIFY(!engine->question().isEmpty());
        engine->answer(int(ConflictChoice::Replace), false);
        const auto landed = [&] { return engine->data(engine->index(0), TransferEngine::DoneRole).toDouble(); };
        QTRY_VERIFY(landed() > 0);
        engine->cancel(0);
        QTRY_COMPARE(engine->rowCount(), 0);
        QFile kept(dir.filePath("to/big.iso"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("the old one\n"));
        QCOMPARE(QDir(dir.filePath("to")).entryList(QDir::Files | QDir::Hidden), QStringList{"big.iso"});

        QVERIFY(QFile::remove(dir.filePath("to/big.iso")));
        engine->add("", dir.path(), {{"big.iso", false, qint64(768) << 20, 0}}, "", dir.filePath("to"));
        QTRY_VERIFY(landed() > 0);
        engine->pause(0);
        QTRY_COMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused));
        QCOMPARE(QDir(dir.filePath("to")).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden).size(), 1);
        engine->resume(0);
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 0, 30000);
        QCOMPARE(sha256(dir.filePath("to/big.iso")), sha256(dir.filePath("big.iso")));
        QCOMPARE(QDir(dir.filePath("to")).entryList(QDir::Files | QDir::Hidden), QStringList{"big.iso"});
    }

    // A dropped connection is tried again on its own; a refusal isn't, and
    // waits, saying why, until R once the cause is fixed.
    void aFailureIsRetriedOnlyWhenThatCanHelp() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        write(dir.filePath("notes.md"), "notes\n");
        auto failures = std::make_shared<std::atomic<int>>(2);
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"),
                                  [failures] { return std::make_unique<FlakyFileSystem>(failures); });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.path(), {{"notes.md", false, 6, 0}}, "", dir.filePath("to"));
        QTRY_COMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::RetryWait));
        // Full jitter: at most 2 s, then 4 s.
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 0, 10000);
        QVERIFY(failures->load() < 0);
        QCOMPARE(sha256(dir.filePath("to/notes.md")), sha256(dir.filePath("notes.md")));

        QDir(dir.path()).mkpath("locked");
        QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        QStringList finished;
        connect(engine.get(), &TransferEngine::batchFinished, engine.get(),
                [&](const QString &text, bool failures) { finished << text + (failures ? " (failed)" : ""); });
        engine->add("", dir.path(), {{"notes.md", false, 6, 0}}, "", dir.filePath("locked"));
        QTRY_COMPARE(engine->data(engine->index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Failed));
        QVERIFY(!engine->data(engine->index(0), TransferEngine::ErrorRole).toString().isEmpty());
        QCOMPARE(finished.size(), 1);
        QVERIFY2(finished.first().contains("arrive at locked") && finished.first().endsWith("(failed)"), qPrintable(finished.first()));
        QVERIFY(!engine->active());
        QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        engine->retry(0);
        QTRY_COMPARE(engine->rowCount(), 0);
        QCOMPARE(sha256(dir.filePath("locked/notes.md")), sha256(dir.filePath("notes.md")));
    }

    // Quitting keeps the queue: started again, it carries on from what
    // landed, and a paused row stays paused.
    void quittingKeepsTheQueueForNextTime() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        constexpr qint64 size = qint64(512) << 20;
        QVERIFY(bigFile(dir.filePath("paused.iso"), size, 12));
        QVERIFY(bigFile(dir.filePath("running.iso"), size, 14));
        const QString journal = dir.filePath("state/journal.sqlite3");
        auto engine = localEngine(journal);
        const auto landed = [&](int row) { return qint64(engine->data(engine->index(row), TransferEngine::DoneRole).toDouble()); };
        const auto state = [&](int row) { return engine->data(engine->index(row), TransferEngine::StateRole).toInt(); };
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.path(), {{"paused.iso", false, size, 0}}, "", dir.filePath("to"));
        QTRY_VERIFY(landed(0) > (64 << 20));
        engine->pause(0);
        QTRY_COMPARE(state(0), int(TransferEngine::Paused));
        engine->add("", dir.path(), {{"running.iso", false, size, 0}}, "", dir.filePath("to"));
        QTRY_VERIFY(landed(1) > (64 << 20));
        engine->suspendAll();
        engine.reset();
        QCOMPARE(QDir(dir.filePath("to")).entryList({"*.airlift-part"}, QDir::Files | QDir::Hidden).size(), 2);
        QCOMPARE(QFileInfo(journal).permissions() & 0x0077, QFileDevice::Permissions());

        engine = localEngine(journal);
        QList<qint64> resumedFrom;
        QList<int> states;
        connect(engine.get(), &TransferEngine::loaded, engine.get(), [&] {
            for (int row = 0; row < engine->rowCount(); ++row) {
                resumedFrom << landed(row);
                states << state(row);
            }
        });
        QTRY_COMPARE(resumedFrom.size(), 2);
        QVERIFY(resumedFrom[0] > 0 && resumedFrom[1] > 0);
        QCOMPARE(states[0], int(TransferEngine::Paused));
        QCOMPARE(states[1], int(TransferEngine::Queued));
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 1, 30000);
        QCOMPARE(sha256(dir.filePath("to/running.iso")), sha256(dir.filePath("running.iso")));
        QVERIFY(!QFile::exists(dir.filePath("to/paused.iso")));
        engine->resume(0);
        QTRY_COMPARE_WITH_TIMEOUT(engine->rowCount(), 0, 30000);
        QCOMPARE(sha256(dir.filePath("to/paused.iso")), sha256(dir.filePath("paused.iso")));
        QCOMPARE(QDir(dir.filePath("to")).entryList(QDir::Files | QDir::Hidden), QStringList({"paused.iso", "running.iso"}));
    }

    // Set up first thing in main(), as the app's is (ProcessSetup): a write
    // to a connection the other end dropped fails with EPIPE, and doesn't
    // end the process with SIGPIPE.
    void aWriteToADroppedConnectionDoesntEndAirlift() {
        int ends[2];
        QCOMPARE(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends), 0);
        ::close(ends[1]);
        errno = 0;
        QCOMPARE(::write(ends[0], "x", 1), ssize_t(-1));
        QCOMPARE(errno, EPIPE);
        ::close(ends[0]);
    }

    // A journal that can't be written is said once; the transfers still land.
    void aJournalThatCantBeWrittenSaysSoOnce() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("to");
        // A folder where the journal file should be: SQLite opens it, and
        // every write fails.
        QDir(dir.path()).mkpath("state/journal.sqlite3");
        write(dir.filePath("a.txt"), "a\n");
        write(dir.filePath("b.txt"), "b\n");
        auto engine = localEngine(dir.filePath("state/journal.sqlite3"));
        int failures = 0;
        connect(engine.get(), &TransferEngine::journalFailed, engine.get(), [&] { ++failures; });
        QTRY_VERIFY(engine->idle());
        engine->add("", dir.path(), {{"a.txt", false, 2, 0}}, "", dir.filePath("to"));
        QTRY_COMPARE(engine->rowCount(), 0);
        engine->add("", dir.path(), {{"b.txt", false, 2, 0}}, "", dir.filePath("to"));
        QTRY_COMPARE(engine->rowCount(), 0);
        QTRY_COMPARE(failures, 1);
        QTest::qWait(300);
        QCOMPARE(failures, 1);
        QVERIFY(QFile::exists(dir.filePath("to/a.txt")) && QFile::exists(dir.filePath("to/b.txt")));
    }

    // A name with a NUL in it (S3 allows one) comes back from the journal
    // whole, not cut short at the NUL.
    void theJournalKeepsANulInAName() {
        QTemporaryDir dir;
        const QString path = dir.filePath("journal.sqlite3");
        const QString key = QStringLiteral("logs/a") + QChar(0) + QStringLiteral("b.txt");
        {
            Journal journal(path);
            JournalRow row;
            row.id = "one";
            row.batch = "batch";
            row.source = "s3:bucket";
            row.sourcePath = key;
            row.destPath = "/tmp/" + key;
            journal.save(row);
            journal.flush();
        }
        Journal journal(path);
        QList<JournalRow> rows;
        bool done = false;
        journal.load([&](const QList<JournalRow> &loaded, const QHash<QString, int> &) {
            rows = loaded;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows[0].sourcePath, key);
        QCOMPARE(rows[0].destPath, "/tmp/" + key);
    }

    // The phase 3 gate: the app killed partway through carries on from
    // what landed when it starts again, and the file arrives whole.
    void aKilledTransferCarriesOnWhenStartedAgain() {
        QTemporaryDir dir;
        const QString home = dir.path();
        QDir(home).mkpath("from");
        QDir(home).mkpath("to");
        QVERIFY(bigFile(home + "/from/big.bin", qint64(1536) << 20, 13));
        const auto partial = [&] {
            const QFileInfoList found = QDir(home + "/to").entryInfoList({"*.airlift-part"}, QDir::Files | QDir::Hidden);
            return found.isEmpty() ? qint64(-1) : found.first().size();
        };
        QProcess child;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("AIRLIFT_SEND_UNTIL_KILLED", home);
        env.insert("QT_QPA_PLATFORM", "offscreen");
        child.setProcessEnvironment(env);
        child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        child.start(QCoreApplication::applicationFilePath(), {});
        QVERIFY(child.waitForReadyRead(20000));
        QCOMPARE(child.readAll().trimmed(), QByteArray("sending"));
        QTRY_VERIFY_WITH_TIMEOUT(partial() >= (256 << 20), 30000);
        child.kill();
        QVERIFY(child.waitForFinished());
        QCOMPARE(child.exitStatus(), QProcess::CrashExit);
        QVERIFY2(!QFile::exists(home + "/to/big.bin"), "It arrived before it was killed: make the file bigger.");
        const qint64 left = partial();

        auto backend = headlessBackend(home);
        TransferEngine *engine = backend->transfers();
        qint64 resumedFrom = -1;
        connect(engine, &TransferEngine::loaded, engine, [&] {
            if (engine->rowCount() == 1)
                resumedFrom = qint64(engine->data(engine->index(0), TransferEngine::DoneRole).toDouble());
        });
        QTRY_VERIFY(resumedFrom >= 0);
        QVERIFY2(resumedFrom > 0 && resumedFrom <= left, qPrintable(QString("%1 of %2").arg(resumedFrom).arg(left)));
        QTRY_VERIFY_WITH_TIMEOUT(engine->idle() && engine->rowCount() == 0, 60000);
        QCOMPARE(sha256(home + "/to/big.bin"), sha256(home + "/from/big.bin"));
        QCOMPARE(QDir(home + "/to").entryList(QDir::Files | QDir::Hidden), QStringList{"big.bin"});
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QJsonObject catalog = readCatalog(file.filePath());
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined())
                    problems << file.fileName() + ": not in en.json: " + it.key();
                else if (source.isString() && placeholders(it.value().toString()) != placeholders(it.key()))
                    problems << file.fileName() + ": other placeholders: " + it.key();
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }
};

int main(int argc, char *argv[]) {
    const ProcessSetup setup;
    QGuiApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    if (qEnvironmentVariableIsSet("AIRLIFT_SEND_UNTIL_KILLED"))
        return sendUntilKilled(qEnvironmentVariable("AIRLIFT_SEND_UNTIL_KILLED"));
    AirliftTests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests, argc, argv);
}

#include "airlift_tests.moc"
