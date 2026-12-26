#include "localfilesystem.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

enum class Op { Open, Stat, MakeFolder, Rename, Restore, Permissions, Read, Write };

QString systemMessage(int error) {
    char buffer[256];
    // GNU strerror_r: thread-safe, and returns the text (maybe not in buffer).
    return QString::fromLocal8Bit(strerror_r(error, buffer, sizeof buffer));
}

FsError::Kind kindOf(int error) {
    switch (error) {
    case ENOENT: return FsError::NotFound;
    case EACCES:
    case EPERM:
    case EROFS: return FsError::PermissionDenied;
    case EEXIST:
    case ENOTEMPTY: return FsError::Exists;
    case ENOTDIR: return FsError::NotAFolder;
    case ENOSPC: return FsError::DiskFull;
    case EDQUOT: return FsError::Quota;
    case ENAMETOOLONG:
    case EINVAL: return FsError::NameRejected;
    case ETIMEDOUT: return FsError::Timeout;
    case ESTALE:
    case EHOSTDOWN:
    case EHOSTUNREACH:
    case ENOTCONN: return FsError::Network;
    default: return FsError::Other;
    }
}

void fill(FileEntry &entry, const struct stat &st) {
    entry.size = st.st_size;
    entry.modified = qint64(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
    entry.mode = st.st_mode & 07777;
    entry.type = S_ISDIR(st.st_mode) ? FileEntry::Folder
               : S_ISLNK(st.st_mode) ? FileEntry::Link
               : S_ISREG(st.st_mode) ? FileEntry::File
                                     : FileEntry::Special;
}

// A link's target, and whether it leads to a folder; a file's size is its
// target's, so a link to a large file says so.
void followLink(int folder, const char *name, FileEntry &entry) {
    char target[4096];
    const ssize_t length = readlinkat(folder, name, target, sizeof target - 1);
    if (length >= 0)
        entry.linkTarget = QFile::decodeName(QByteArray(target, int(length)));
    struct stat st;
    if (fstatat(folder, name, &st, 0) == 0) {
        entry.linkToFolder = S_ISDIR(st.st_mode);
        if (!entry.linkToFolder)
            entry.size = st.st_size;
    } else {
        entry.size = 0;
    }
}

} // namespace

// Names the thing and the remedy, in the words of the action that failed;
// the system's own text goes in the detail.
FsError LocalFileSystem::errnoError(int error, int action, const QString &path) {
    const Op op = Op(action);
    const QString name = FileEntry::visibleName(Paths::name(path));
    const FsError::Kind kind = kindOf(error);
    QString message;
    if (error == ENOSPC)
        message = tr("The disk is full. Free some space and try again.");
    else if (error == EDQUOT)
        message = tr("You've used all the space you're allowed on this disk. Free some and try again.");
    else if (error == EROFS)
        message = tr("%1 is on a disk that can't be changed.").arg(name);
    else if (error == ENAMETOOLONG)
        message = tr("That name is too long. Choose a shorter one.");
    else if (kind == FsError::NotFound && op == Op::Restore)
        message = tr("%1 is no longer in the trash.").arg(name);
    else if (kind == FsError::NotFound)
        message = tr("%1 isn't there any more.").arg(name);
    else if (kind == FsError::Exists && op == Op::Restore)
        message = tr("%1 can't be put back, because something new has its name.").arg(name);
    else if (kind == FsError::Exists)
        message = tr("There's already an item named %1 here. Choose another name.").arg(name);
    else if (kind == FsError::NotAFolder)
        message = tr("%1 isn't a folder.").arg(name);
    else if (error == ELOOP)
        message = tr("%1 is a link that leads back to itself.").arg(name);
    else if (kind == FsError::PermissionDenied) {
        switch (op) {
        case Op::Open: message = tr("You can't open %1. Check its permissions, or choose another folder.").arg(name); break;
        case Op::Stat: message = tr("You can't see the details of %1. Check its permissions.").arg(name); break;
        case Op::MakeFolder: message = tr("You can't make a folder here. Check this folder's permissions."); break;
        case Op::Rename: message = tr("You can't rename %1. Check this folder's permissions.").arg(name); break;
        case Op::Restore: message = tr("%1 can't be put back. Check its folder's permissions.").arg(name); break;
        case Op::Permissions: message = tr("You can't change the permissions of %1, because it isn't yours.").arg(name); break;
        case Op::Read: message = tr("You can't read %1. Check its permissions.").arg(name); break;
        case Op::Write: message = tr("You can't put files in this folder. Check its permissions."); break;
        }
    } else {
        switch (op) {
        case Op::Open: message = tr("%1 couldn't be read. Try again, or choose another folder.").arg(name); break;
        case Op::Stat: message = tr("The details of %1 couldn't be read.").arg(name); break;
        case Op::MakeFolder: message = tr("The folder couldn't be made. Try again."); break;
        case Op::Rename: message = tr("%1 couldn't be renamed. Try again.").arg(name); break;
        case Op::Restore: message = tr("%1 couldn't be put back.").arg(name); break;
        case Op::Permissions: message = tr("The permissions of %1 couldn't be changed.").arg(name); break;
        case Op::Read: message = tr("%1 couldn't be read. Try again.").arg(name); break;
        case Op::Write: message = tr("%1 couldn't be written. Try again.").arg(name); break;
        }
    }
    return FsError(kind, message, systemMessage(error) + QStringLiteral(" (") + path + QLatin1Char(')'));
}

Capabilities LocalFileSystem::capabilities() const {
    return {Capabilities::AtomicRename | Capabilities::Permissions | Capabilities::Symlinks
            | Capabilities::SetModifiedTime | Capabilities::ResumeDownload | Capabilities::ResumeUpload
            | Capabilities::Trash | Capabilities::RealFolders | Capabilities::CheapFolderRename
            | Capabilities::AtomicWrite | Capabilities::Md5};
}

FsError LocalFileSystem::checkName(const QString &name) {
    if (name.trimmed().isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
        return FsError(FsError::NameRejected, tr("Choose a name for it."));
    if (name.contains(QLatin1Char('/')) || name.contains(QChar(0)))
        return FsError(FsError::NameRejected, tr("A name can't contain a slash."));
    return {};
}

FsError LocalFileSystem::list(const QString &path, ListSink &sink, const CancelToken &token) {
    const int folder = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder < 0)
        return errnoError(errno, int(Op::Open), path);
    DIR *dir = fdopendir(folder);
    if (!dir) {
        const int error = errno;
        ::close(folder);
        return errnoError(error, int(Op::Open), path);
    }

    // Sent on in chunks of 1,000, or every 50 ms on a slow disk, so a large
    // folder starts to show early.
    FileEntries chunk;
    chunk.reserve(1000);
    QElapsedTimer sent;
    sent.start();
    int count = 0;
    errno = 0;
    while (const dirent *item = readdir(dir)) {
        const char *raw = item->d_name;
        if (raw[0] == '.' && (raw[1] == 0 || (raw[1] == '.' && raw[2] == 0)))
            continue;
        struct stat st;
        // Gone between being listed and being looked at: left out.
        if (fstatat(folder, raw, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            errno = 0;
            continue;
        }
        FileEntry entry;
        entry.name = QFile::decodeName(raw);
        fill(entry, st);
        if (entry.type == FileEntry::Link)
            followLink(folder, raw, entry);
        chunk.append(std::move(entry));
        if (++count % 256 == 0 && token.stopped()) {
            closedir(dir);
            return FsError(FsError::Cancelled, {});
        }
        if (chunk.size() >= 1000 || sent.elapsed() >= 50) {
            sink.add(chunk);
            chunk.clear();
            sent.restart();
        }
        errno = 0;
    }
    const int error = errno;
    closedir(dir);
    if (error)
        return errnoError(error, int(Op::Open), path);
    if (!chunk.isEmpty())
        sink.add(chunk);
    return {};
}

FsError LocalFileSystem::stat(const QString &path, FileEntry &entry, const CancelToken &) {
    const QByteArray encoded = QFile::encodeName(path);
    struct stat st;
    if (::lstat(encoded.constData(), &st) != 0)
        return errnoError(errno, int(Op::Stat), path);
    entry = {};
    entry.name = Paths::name(path);
    fill(entry, st);
    if (entry.type == FileEntry::Link)
        followLink(AT_FDCWD, encoded.constData(), entry);

    char buffer[4096];
    struct passwd user, *foundUser = nullptr;
    if (getpwuid_r(st.st_uid, &user, buffer, sizeof buffer, &foundUser) == 0 && foundUser)
        entry.owner = QString::fromLocal8Bit(foundUser->pw_name);
    else
        entry.owner = QString::number(st.st_uid);
    struct group group, *foundGroup = nullptr;
    if (getgrgid_r(st.st_gid, &group, buffer, sizeof buffer, &foundGroup) == 0 && foundGroup)
        entry.group = QString::fromLocal8Bit(foundGroup->gr_name);
    else
        entry.group = QString::number(st.st_gid);
    // QMimeDatabase may be used from any thread.
    entry.kind = QMimeDatabase().mimeTypeForFile(path).comment();
    return {};
}

FsError LocalFileSystem::makeFolder(const QString &path, const CancelToken &) {
    if (const FsError bad = checkName(Paths::name(path)); bad.failed())
        return bad;
    if (::mkdir(QFile::encodeName(path).constData(), 0777) != 0)
        return errnoError(errno, int(Op::MakeFolder), path);
    return {};
}

FsError LocalFileSystem::rename(const QString &from, const QString &to, const CancelToken &) {
    if (const FsError bad = checkName(Paths::name(to)); bad.failed())
        return bad;
    const QByteArray source = QFile::encodeName(from), target = QFile::encodeName(to);
    if (renameat2(AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), RENAME_NOREPLACE) == 0)
        return {};
    int error = errno;
    struct stat a, b;
    const bool targetThere = ::lstat(target.constData(), &b) == 0;
    // A disk without RENAME_NOREPLACE (some network and FUSE ones) checks
    // first instead, which leaves a moment's race the kernel would close.
    if ((error == EINVAL || error == ENOSYS) && !targetThere) {
        if (::rename(source.constData(), target.constData()) == 0)
            return {};
        error = errno;
    }
    // On a disk that ignores case, "readme" to "README" names the same file.
    if ((error == EEXIST || error == EINVAL || error == ENOSYS) && targetThere
        && ::lstat(source.constData(), &a) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino) {
        if (::rename(source.constData(), target.constData()) == 0)
            return {};
        error = errno;
    }
    if ((error == EINVAL || error == ENOSYS) && targetThere)
        error = EEXIST;
    return errnoError(error, int(Op::Rename), error == EEXIST ? to : from);
}

FsError LocalFileSystem::trash(const QStringList &paths, QStringList &trashed, const CancelToken &token) {
    for (const QString &path : paths) {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        // Once in the trash, the file's name is its path there.
        QFile file(path);
        if (!file.moveToTrash()) {
            const QString name = FileEntry::visibleName(Paths::name(path));
            return FsError(FsError::Other, tr("%1 couldn't be moved to the trash.").arg(name),
                           file.errorString() + QStringLiteral(" (") + path + QLatin1Char(')'));
        }
        trashed << file.fileName();
    }
    return {};
}

FsError LocalFileSystem::restore(const QString &trashed, const QString &original, const CancelToken &) {
    if (renameat2(AT_FDCWD, QFile::encodeName(trashed).constData(), AT_FDCWD,
                  QFile::encodeName(original).constData(), RENAME_NOREPLACE) != 0)
        return errnoError(errno, int(Op::Restore), original);
    // The trash keeps a note of where each item came from, beside "files".
    const QString trashFolder = Paths::parent(Paths::parent(trashed));
    QFile::remove(trashFolder + QStringLiteral("/info/") + Paths::name(trashed) + QStringLiteral(".trashinfo"));
    return {};
}

// Local items go to the trash instead, so this is never asked for.
FsError LocalFileSystem::remove(const QStringList &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("Items on this computer go to the trash."));
}

FsError LocalFileSystem::setPermissions(const QString &path, quint32 mode, const CancelToken &token) {
    if (token.stopped())
        return FsError(FsError::Cancelled, {});
    if (::chmod(QFile::encodeName(path).constData(), mode & 07777) != 0)
        return errnoError(errno, int(Op::Permissions), path);
    return {};
}

namespace {

class LocalReadStream : public ReadStream {
public:
    explicit LocalReadStream(int fd) : m_fd(fd) {}
    ~LocalReadStream() override { ::close(m_fd); }
    qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
        if (token.stopped()) {
            error = FsError(FsError::Cancelled, {});
            return -1;
        }
        for (;;) {
            const ssize_t got = ::read(m_fd, buffer, size_t(size));
            if (got >= 0)
                return got;
            if (errno != EINTR) {
                error = FsError(FsError::Other, LocalFileSystem::tr("A file couldn't be read. Try again."),
                                systemMessage(errno));
                return -1;
            }
        }
    }

private:
    int m_fd;
};

// Writes beneath one folder, opened once, so a folder swapped for a link
// while the file is written can't send the rest elsewhere.
class LocalWriteStream : public WriteStream {
    Q_DECLARE_TR_FUNCTIONS(LocalFileSystem)

public:
    LocalWriteStream(int folder, int fd, QString folderPath, QString written, bool direct, qint64 modified, qint64 size)
        : m_folder(folder), m_fd(fd), m_folderPath(std::move(folderPath)), m_written(std::move(written)), m_direct(direct),
          m_modified(modified), m_size(size) {}
    ~LocalWriteStream() override { abort(false); }

    FsError write(const char *data, qint64 size, const CancelToken &token) override {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        while (size > 0) {
            const ssize_t put = ::write(m_fd, data, size_t(size));
            if (put < 0) {
                if (errno == EINTR)
                    continue;
                return failure(errno);
            }
            data += put;
            size -= put;
            m_size += put;
        }
        // Starts writing back what has piled up without waiting for it, so
        // the sync at a checkpoint has little left to do.
        if (m_size - m_started >= (8 << 20)) {
            ::sync_file_range(m_fd, m_started, m_size - m_started, SYNC_FILE_RANGE_WRITE);
            m_started = m_size;
        }
        return {};
    }

    FsError flush(qint64 &landed, const CancelToken &) override {
        if (::fdatasync(m_fd) != 0)
            return failure(errno);
        landed = m_size;
        return {};
    }

    FsError commit(const QString &path, bool replace, quint32 mode, const CancelToken &token) override {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        const QByteArray name = QFile::encodeName(Paths::name(path));
        if (mode == 0) {
            // As a new file is made: 0666 less the umask, read without
            // changing it (umask() is process-wide, so never set here).
            mode = 0644;
            if (QFile status(QStringLiteral("/proc/self/status")); status.open(QIODevice::ReadOnly))
                for (const QByteArray &line : status.readAll().split('\n'))
                    if (line.startsWith("Umask:"))
                        mode = 0666 & ~line.mid(6).trimmed().toUInt(nullptr, 8);
        }
        if (::fchmod(m_fd, mode & 07777) != 0 || ::fsync(m_fd) != 0)
            return failure(errno);
        if (m_modified > 0) {
            const struct timespec times[2] = {{0, UTIME_OMIT}, {time_t(m_modified / 1000), long(m_modified % 1000) * 1000000}};
            ::futimens(m_fd, times);
        }
        if (struct stat st; !m_direct && ::fstat(m_fd, &st) == 0 && st.st_size != m_size)
            return arrivedShort(path, st.st_size, m_size);
        if (!m_direct) {
            const QByteArray partial = QFile::encodeName(m_written);
            const int rc = replace ? ::renameat(m_folder, partial.constData(), m_folder, name.constData())
                                   : ::renameat2(m_folder, partial.constData(), m_folder, name.constData(), RENAME_NOREPLACE);
            if (rc != 0) {
                const int error = errno;
                return LocalFileSystem::writeError(error, Paths::join(m_folderPath, Paths::name(path)));
            }
        }
        ::close(m_fd);
        ::close(m_folder);
        m_fd = m_folder = -1;
        return {};
    }

    void abort(bool keep) override {
        if (m_fd < 0)
            return;
        ::close(m_fd);
        if (!keep && !m_direct)
            ::unlinkat(m_folder, QFile::encodeName(m_written).constData(), 0);
        ::close(m_folder);
        m_fd = m_folder = -1;
    }

    QString partial() const override { return m_direct ? QString() : m_written; }
    QString note() const override { return {}; }

private:
    FsError failure(int error) const { return LocalFileSystem::writeError(error, Paths::join(m_folderPath, m_written)); }

    int m_folder, m_fd;
    QString m_folderPath, m_written;
    bool m_direct;
    qint64 m_modified;
    qint64 m_size;
    qint64 m_started = 0;
};

} // namespace

FsError LocalFileSystem::writeError(int error, const QString &path) {
    return errnoError(error, int(Op::Write), path);
}

FsError LocalFileSystem::openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                                  const CancelToken &token) {
    if (token.stopped())
        return FsError(FsError::Cancelled, {});
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errnoError(errno, int(Op::Read), path);
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return FsError(FsError::NotSupported, tr("%1 isn't a file, so it can't be sent.").arg(FileEntry::visibleName(Paths::name(path))));
    }
    if (offset > 0 && ::lseek(fd, offset, SEEK_SET) != offset) {
        const int error = errno;
        ::close(fd);
        return errnoError(error, int(Op::Read), path);
    }
    stream = std::make_unique<LocalReadStream>(fd);
    return {};
}

// Read through once, stopping between chunks when cancelled.
FsError LocalFileSystem::md5(const QString &path, QByteArray &md5, const CancelToken &token) {
    md5.clear();
    std::unique_ptr<ReadStream> stream;
    if (const FsError error = openRead(path, 0, stream, token); error.failed())
        return error;
    QCryptographicHash hash(QCryptographicHash::Md5);
    QByteArray buffer(1 << 20, Qt::Uninitialized);
    for (;;) {
        FsError error;
        const qint64 got = stream->read(buffer.data(), buffer.size(), error, token);
        if (got < 0)
            return error;
        if (got == 0)
            break;
        hash.addData(QByteArrayView(buffer.constData(), got));
    }
    md5 = hash.result();
    return {};
}

// The partial is made with O_EXCL beneath the destination folder and never
// through a link, so nothing already there is written into.
FsError LocalFileSystem::openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) {
    if (token.stopped())
        return FsError(FsError::Cancelled, {});
    const QString folderPath = Paths::parent(options.path);
    const int folder = ::open(QFile::encodeName(folderPath).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder < 0)
        return errnoError(errno, int(Op::Write), options.path);
    const QString written = options.direct ? Paths::name(options.path)
                          : !options.partial.isEmpty() ? options.partial
                                                       : partialName(Paths::name(options.path), options.id);
    const QByteArray name = QFile::encodeName(written);
    const bool resuming = !options.direct && !options.partial.isEmpty();
    const int flags = O_WRONLY | O_CLOEXEC | O_NOFOLLOW | (resuming ? 0 : O_CREAT | O_EXCL);
    const int fd = ::openat(folder, name.constData(), flags, 0600);
    if (fd < 0) {
        const int error = errno;
        ::close(folder);
        if (resuming && error == ENOENT)
            return FsError(FsError::SourceChanged, tr("The partial file is gone, so this starts again."));
        return errnoError(error, int(Op::Write), Paths::join(folderPath, written));
    }
    struct stat st;
    // Carrying on: only into a file of its own, cut back to the point known
    // to have landed; anything after it may have holes.
    if (resuming && (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < options.offset
                     || ::ftruncate(fd, options.offset) != 0 || ::lseek(fd, options.offset, SEEK_SET) != options.offset)) {
        ::close(fd);
        ::close(folder);
        return FsError(FsError::SourceChanged, tr("The partial file is gone, so this starts again."));
    }
    stream = std::make_unique<LocalWriteStream>(folder, fd, folderPath, written, options.direct, options.modified,
                                                resuming ? options.offset : 0);
    return {};
}
