#pragma once

#include <QStringList>
#include <atomic>
#include <memory>

#include "fileentry.h"
#include "fserror.h"

// Each request is cancelled through one of these, never through a queued
// signal: a worker busy listing or transferring isn't running its event
// loop, so a signal would arrive after the work. Copies share one state.
class CancelToken {
public:
    enum State { Running, Cancelled, Suspended };
    CancelToken() : m_state(std::make_shared<std::atomic<int>>(Running)) {}
    void cancel() const { m_state->store(Cancelled); }
    // Stop, keeping what is needed to carry on next time (quitting).
    void suspend() const { m_state->store(Suspended); }
    bool stopped() const { return m_state->load() != Running; }
    State state() const { return State(m_state->load()); }

private:
    std::shared_ptr<std::atomic<int>> m_state;
};

// What a file system can do, so the window hides or explains an action from
// these rather than from which protocol it is showing.
struct Capabilities {
    enum Flag {
        AtomicRename = 1 << 0,
        Permissions = 1 << 1,
        Symlinks = 1 << 2,
        SetModifiedTime = 1 << 3,
        ResumeDownload = 1 << 4,
        ResumeUpload = 1 << 5,
        ServerSideCopy = 1 << 6,
        PublicLink = 1 << 7,
        PresignedLink = 1 << 8,
        // Deleted items can be put back (the local trash).
        Trash = 1 << 9,
        // Folders exist in their own right, rather than as shared prefixes.
        RealFolders = 1 << 10,
        // Renaming a folder is one quick step, not a copy of everything in it.
        CheapFolderRename = 1 << 11,
        AtomicWrite = 1 << 12,
    };
    int flags = 0;
    bool has(Flag flag) const { return flags & flag; }
};

// Takes a listing a chunk at a time, so a large folder or a listing of
// many pages starts to show before it is complete.
class ListSink {
public:
    virtual ~ListSink() = default;
    virtual void add(const FileEntries &entries) = 0;
};

// One place files live: the local disk, or a server. Every method blocks,
// and runs only on the thread of the Connection that owns it, so a
// protocol's state never needs a lock. Paths are absolute, with '/'.
class FileSystem {
public:
    virtual ~FileSystem() = default;
    virtual Capabilities capabilities() const = 0;
    virtual FsError list(const QString &path, ListSink &sink, const CancelToken &token) = 0;
    // One item in full, owner, group and kind included.
    virtual FsError stat(const QString &path, FileEntry &entry, const CancelToken &token) = 0;
    virtual FsError makeFolder(const QString &path, const CancelToken &token) = 0;
    // Never replaces an item already at `to`.
    virtual FsError rename(const QString &from, const QString &to, const CancelToken &token) = 0;
    // Moves each path to the trash, filling `trashed` with where each went,
    // for undo; stops at the first that fails. Only with the Trash capability.
    virtual FsError trash(const QStringList &paths, QStringList &trashed, const CancelToken &token) = 0;
    // Puts back what trash() moved.
    virtual FsError restore(const QString &trashed, const QString &original, const CancelToken &token) = 0;
};

// Paths as every file system here writes them: absolute, '/' between
// names, no trailing '/' except the root.
namespace Paths {
inline QString parent(const QString &path) {
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return slash <= 0 ? QStringLiteral("/") : path.left(slash);
}
inline QString name(const QString &path) {
    return path == QLatin1String("/") ? path : path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}
inline QString join(const QString &folder, const QString &name) {
    return folder.endsWith(QLatin1Char('/')) ? folder + name : folder + QLatin1Char('/') + name;
}
} // namespace Paths
