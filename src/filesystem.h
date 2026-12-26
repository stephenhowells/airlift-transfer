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
    bool stopped() const { return state() != Running; }
    State state() const {
        const int own = m_state->load();
        return State(own != Running || !m_parent ? own : m_parent->load());
    }
    // A token that stops when this one does, but whose cancel() leaves this
    // one running: for work that outlives the request it serves.
    CancelToken child() const {
        CancelToken token;
        token.m_parent = m_state;
        return token;
    }

private:
    std::shared_ptr<std::atomic<int>> m_state;
    std::shared_ptr<std::atomic<int>> m_parent;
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
        // No checksum to compare, so a file read from here (SFTP against
        // OpenSSH, FTP, S3 unless its read stream was `checksummed`) or
        // written here (SFTP, FTP; S3 checks each part's SHA-256) is
        // checked by its size alone.
        SizeOnlyReads = 1 << 13,
        SizeOnlyWrites = 1 << 14,
        // Can say a file's MD5 (md5()), worked out or kept by the server,
        // for sync to compare contents rather than dates.
        Md5 = 1 << 15,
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

// A file's bytes, read in order from where it was opened.
class ReadStream {
public:
    virtual ~ReadStream() = default;
    // Up to `size` bytes into `buffer`; 0 at the end, -1 with `error` set.
    virtual qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) = 0;
    // Once read to the end: whether the bytes matched a checksum the
    // server keeps (a mismatch fails the last read instead).
    virtual bool checksummed() const { return false; }
};

// How a file is written: into a hidden partial file beside `path`, renamed
// into place by commit(), or straight into `path` where the folder allows
// no partial (`direct`, or a server that refuses one).
struct WriteOptions {
    QString path;
    // Names the partial file, so a transfer finds its own again.
    QString id;
    // Carrying on: the partial a previous attempt left, and how much of it
    // was known to be written. The rest is cut off and written again.
    QString partial;
    qint64 offset = 0;
    // Milliseconds since the epoch, set on the finished file; 0 for none.
    qint64 modified = 0;
    bool direct = false;
    // Only for a direct write: whether to write over what is at `path`.
    bool replace = false;
    // The whole file's size, when known: S3 decides from it whether to
    // send it in parts, and how large.
    qint64 size = -1;
};

// A file being written. Dropped without commit(), it removes its partial;
// abort(true) keeps it to carry on from next time.
class WriteStream {
public:
    virtual ~WriteStream() = default;
    virtual FsError write(const char *data, qint64 size, const CancelToken &token) = 0;
    // Says how much of what was written has landed (on a local disk,
    // synced): the point to carry on from. Most wait for all of it; one
    // sending parts in parallel says what has landed without waiting.
    virtual FsError flush(qint64 &landed, const CancelToken &token) = 0;
    // Puts the file at `path` (replacing what is there only with
    // `replace`), with the modified time and `mode` (07777, 0 for the
    // usual). Fails with Exists, keeping the partial, if `path` is taken.
    virtual FsError commit(const QString &path, bool replace, quint32 mode, const CancelToken &token) = 0;
    virtual void abort(bool keep) = 0;
    // The partial file's name in its folder; empty when written directly.
    virtual QString partial() const = 0;
    // Anything the transfer's details should say about how it was written.
    virtual QString note() const = 0;
};

// A file that landed with `got` bytes of the `expected` sent: a writer
// checks before putting it in place, so a short one never replaces a file.
FsError arrivedShort(const QString &path, qint64 got, qint64 expected);

// The hidden partial a transfer writes beside `name`, short enough for any
// file system's 255-byte limit.
inline QString partialName(const QString &name, const QString &id) {
    const QString suffix = QLatin1Char('.') + id + QStringLiteral(".airlift-part");
    QString kept = name;
    while (!kept.isEmpty() && (QLatin1Char('.') + kept + suffix).toUtf8().size() > 255)
        kept.chop(kept.size() > 1 && kept.at(kept.size() - 1).isLowSurrogate() ? 2 : 1);
    return QLatin1Char('.') + kept + suffix;
}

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
    // Deletes for good, a folder with everything in it, never following a
    // link; stops at the first that fails. Only without the Trash capability.
    virtual FsError remove(const QStringList &paths, const CancelToken &token) = 0;
    // Permission bits (07777). Only with the Permissions capability.
    virtual FsError setPermissions(const QString &path, quint32 mode, const CancelToken &token) = 0;
    // A file to read from `offset`, following a link to it.
    virtual FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) = 0;
    virtual FsError openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) = 0;
    // The file's MD5, or empty when this one has none to give (an S3
    // object sent in parts). Only with the Md5 capability.
    virtual FsError md5(const QString &path, QByteArray &md5, const CancelToken &token) {
        Q_UNUSED(path) Q_UNUSED(token)
        md5.clear();
        return FsError(FsError::NotSupported, {});
    }
    // An address to share the item at: a public one, or one presigned for
    // `seconds`. Only with the PublicLink or PresignedLink capability.
    virtual FsError link(const QString &path, qint64 seconds, QString &url, const CancelToken &token) {
        Q_UNUSED(path) Q_UNUSED(seconds) Q_UNUSED(url) Q_UNUSED(token)
        return FsError(FsError::NotSupported, {});
    }
    // How many items a folder holds at every level, for a rename that has
    // to copy each one (without CheapFolderRename).
    virtual FsError count(const QString &path, qint64 &items, const CancelToken &token) {
        Q_UNUSED(path) Q_UNUSED(items) Q_UNUSED(token)
        return FsError(FsError::NotSupported, {});
    }

    // Signs in if it has to, asking what it must through a Prompter. The
    // other methods call it themselves; the window calls it to learn home().
    virtual FsError connect(const CancelToken &token) = 0;
    // Where a server starts, its user's home there; empty for the local disk.
    virtual QString home() const = 0;
    virtual bool connected() const = 0;
    // The one method any thread may call: breaks off a blocking call that
    // ignores its token, by shutting the socket under it. The call then
    // fails, and the next request connects again.
    virtual void interrupt() = 0;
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
// Whether a name from a server can be one item in a folder: never empty,
// "." or "..", and never with a slash or NUL that would reach another one.
inline bool usable(const QString &name) {
    return !name.isEmpty() && name != QLatin1String(".") && name != QLatin1String("..") && !name.contains(QLatin1Char('/'))
        && !name.contains(QChar(0));
}
// Whether a path takes no "." or ".." step, which on a disk or server with
// real folders would lead somewhere other than where it reads.
inline bool confined(const QString &path) {
    for (const QStringView part : QStringView(path).split(QLatin1Char('/')))
        if (part == QLatin1String(".") || part == QLatin1String(".."))
            return false;
    return true;
}
inline QString join(const QString &folder, const QString &name) {
    return folder.endsWith(QLatin1Char('/')) ? folder + name : folder + QLatin1Char('/') + name;
}
} // namespace Paths
