#pragma once

#include <QCoreApplication>
#include <QMutex>
#include <QObject>
#include <QThread>
#include <atomic>
#include <functional>
#include <map>
#include <optional>

#include "filesystem.h"

// What to do when the destination already has an item of that name.
enum class ConflictChoice { Ask, Replace, Skip, KeepBoth, NewerOnly };

// One file to send, as the journal keeps it between attempts.
struct TransferPlan {
    QString id;
    QString sourcePath;
    // Where it goes; a Keep both answer picks another name beside it.
    QString destPath;
    // The source as it was when the partial was started: carrying on is
    // only safe while it is unchanged.
    qint64 size = -1;
    qint64 modified = 0;
    QString version;
    QString partial;
    qint64 checkpoint = 0;
    ConflictChoice conflict = ConflictChoice::Ask;
    // Replace only this version of what is at destPath (its type, size,
    // and its ETag where the server has one, otherwise its modified time),
    // as edit on save or a sync last saw it; anything else there, or
    // nothing, fails with FsError::Conflict.
    std::optional<FileEntry> expected;
};

// Read by the GUI's timer while the worker writes them.
struct TransferProgress {
    std::atomic<qint64> done{0};
    std::atomic<qint64> total{-1};
    // The milliseconds clock when bytes last moved, for stall detection.
    std::atomic<qint64> movedAt{0};
};

struct TransferOutcome {
    enum Result { Done, Skipped, Conflict, Failed, Stopped };
    Result result = Failed;
    FsError error;
    // Both sides of a conflict, for the question.
    FileEntry source, existing;
    QString finalPath;
    // What the batch's message should add about how it went, one
    // sentence or two each, so a batch can say each only once.
    QStringList notes;
    // The bytes read matched the source's own checksum.
    bool checksummed = false;
    // What to carry on from next time, when it stopped or failed partway.
    QString partial;
    qint64 checkpoint = 0;
    qint64 size = -1, modified = 0;
    qint64 resumedFrom = 0;
    // The finished partial couldn't be renamed into place.
    bool renameRefused = false;
    // The file as it landed, read back once it was in place.
    FileEntry arrived;
};

// Told, on the worker's thread, once writing starts and each time more of
// the file is known to have landed: where it is going (a Keep both answer
// may have picked another name), the partial's name and how much is safe.
using CheckpointSink = std::function<void(const QString &target, const QString &partial, qint64 landed, qint64 size,
                                           qint64 modified, const QString &version)>;

// Sends one file from `source` to `dest` on the calling thread: decides on
// a conflict or reports one, carries on from the plan's checkpoint when the
// source is unchanged, writes through a partial, commits it, and checks
// the byte count. A cancelled token removes the partial; a suspended one
// keeps it.
TransferOutcome runTransfer(FileSystem &source, FileSystem &dest, const TransferPlan &plan, TransferProgress &progress,
                            const CheckpointSink &checkpoint, const CancelToken &token);

// A file a folder scan found, to be sent as its own transfer.
struct FoundFile {
    QString sourcePath, destPath;
    qint64 size = 0, modified = 0;
};

// Makes `destFolder` (keeping one already there) and every folder under
// `sourceFolder` beneath it, handing over the files as it finds them, so
// they start before the scan ends. Links to folders are left out, so a
// loop can't go on for ever, and so are names that would reach outside
// the folder; `skipped` counts each.
struct ScanSkips {
    int special = 0;
    int unusable = 0;
};
FsError runScan(FileSystem &source, FileSystem &dest, const QString &sourceFolder, const QString &destFolder,
                const std::function<void(const QList<FoundFile> &)> &found, ScanSkips &skipped, const CancelToken &token);

// "notes (2).md" for the nth copy of "notes.md"; "archive (2).tar.gz".
QString numberedName(const QString &name, int n);

// A thread that transfers, with sessions of its own to each end, made on
// it and freed on it: browsing keeps its own connection, so it stays quick
// during a large upload. Sessions are kept between jobs to the same ends.
class TransferSlot : public QObject {
    Q_OBJECT

public:
    // Makes a session on the slot's thread, from copies made beforehand on
    // the GUI thread, so nothing the GUI owns is read from here.
    using Factory = std::function<std::unique_ptr<FileSystem>()>;
    using Work = std::function<void(const std::function<FileSystem *(const QString &)> &endpoint)>;

    explicit TransferSlot(int index, QObject *parent = nullptr);
    ~TransferSlot() override;

    // Runs `work` on the thread with sessions to each end in `factories`
    // (kept from the last job, or made; others closed first), then `done`
    // here.
    void run(const QHash<QString, Factory> &factories, Work work, std::function<void()> done);
    bool busy() const { return m_busy; }
    // The ends its sessions are open to, as of the last job.
    const QStringList &holds() const { return m_holds; }
    // From the GUI thread: breaks off a blocking call (a stall).
    void interrupt();
    // Closes its sessions, once idle.
    void release();

private:
    struct Worker : QObject {
        std::map<QString, std::unique_ptr<FileSystem>> sessions;
    };

    QThread m_thread;
    Worker *m_worker = nullptr;
    bool m_busy = false;
    QStringList m_holds;
    // Guards the sessions' addresses for interrupt(), which runs on the
    // GUI thread while the worker may be making or freeing one.
    QMutex m_sessionsLock;
};
