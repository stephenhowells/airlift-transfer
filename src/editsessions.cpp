#include "editsessions.h"

#include <QCryptographicHash>
#include <cerrno>
#include <QDir>
#include <QFile>
#include <QUuid>

#include "localfilesystem.h"
#include "transfer.h"

namespace {

// What a copy holds, or an empty hash if it can't be read (an editor
// between removing it and putting the new one in place).
QByteArray hashOf(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file))
        return {};
    return hash.result();
}

// A folder only this user can open: the copies may be private files.
bool makePrivate(const QString &path) {
    if (!QDir().mkpath(path))
        return false;
    return QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

TransferOutcome copy(FileSystem &from, FileSystem &to, const QString &source, const QString &dest, const CancelToken &token) {
    TransferPlan plan;
    plan.id = QUuid::createUuid().toString(QUuid::Id128);
    plan.sourcePath = source;
    plan.destPath = dest;
    plan.conflict = ConflictChoice::Replace;
    TransferProgress progress;
    return runTransfer(from, to, plan, progress, [](const QString &, const QString &, qint64, qint64, qint64, const QString &) {},
                       token);
}

struct Fetched {
    FsError error;
    FileEntry entry;
    QByteArray hash;
};

struct Sent {
    enum Kind { Unchanged, Unreadable, Changed, Done, Failed };
    Kind kind = Failed;
    FsError error;
    FileEntry entry;
    QByteArray hash;
};

} // namespace

EditSessions::EditSessions(Hooks hooks, const QString &folder, QObject *parent)
    : QObject(parent), m_hooks(std::move(hooks)), m_folder(folder) {
    // A save that replaces the file shows as a change to its folder, and
    // ends the watch on the file it replaced.
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &EditSessions::touched);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &EditSessions::touched);
}

EditSessions::~EditSessions() {
    for (const auto &[id, session] : m_sessions)
        if (session->clean && !session->busy && !session->folder.isEmpty())
            QDir(session->folder).removeRecursively();
}

QString EditSessions::copyOf(const QString &source, const QString &path) const {
    for (const auto &[id, session] : m_sessions)
        if (session->source == source && session->path == path)
            return session->local;
    return {};
}

EditSessions::Session *EditSessions::find(int id) const {
    const auto it = m_sessions.find(id);
    return it == m_sessions.end() ? nullptr : it->second.get();
}

void EditSessions::edit(const QString &source, const QString &path) {
    for (const auto &[id, session] : m_sessions) {
        if (session->source != source || session->path != path)
            continue;
        // Already being edited, or on its way: open the copy again.
        if (!session->local.isEmpty() && !session->busy && !m_hooks.open(session->local))
            emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.")
                            .arg(FileEntry::visibleName(Paths::name(path))),
                        true, {});
        return;
    }
    Connection *connection = m_hooks.connection(source);
    if (!connection)
        return;
    auto session = std::make_unique<Session>();
    session->id = m_next++;
    session->source = source;
    session->path = path;
    session->busy = true;
    session->pause.setSingleShot(true);
    const int id = session->id;
    connect(&session->pause, &QTimer::timeout, this, [this, id] {
        if (Session *s = find(id))
            send(s, false);
    });
    m_sessions.emplace(id, std::move(session));
    const QString folder = m_folder + QLatin1Char('/') + QUuid::createUuid().toString(QUuid::Id128).left(12);
    const QString local = folder + QLatin1Char('/') + Paths::name(path);
    const QString base = m_folder;
    connection->run<Fetched>(
        this,
        [path, base, folder, local](FileSystem &fs, const CancelToken &token, RequestId) {
            Fetched fetched;
            if (!makePrivate(QFileInfo(base).path()) || !makePrivate(base) || !makePrivate(folder)) {
                fetched.error = LocalFileSystem::writeError(EACCES, folder);
                return fetched;
            }
            if ((fetched.error = fs.stat(path, fetched.entry, token)).failed())
                return fetched;
            LocalFileSystem disk;
            const TransferOutcome outcome = copy(fs, disk, path, local, token);
            if (outcome.result != TransferOutcome::Done) {
                fetched.error = outcome.error.failed() ? outcome.error : FsError(FsError::Cancelled, {});
                QDir(folder).removeRecursively();
                return fetched;
            }
            fetched.hash = hashOf(local);
            return fetched;
        },
        [this, id, folder, local](RequestId, const Fetched &fetched) {
            Session *session = find(id);
            if (!session)
                return;
            session->busy = false;
            if (fetched.error.failed()) {
                if (fetched.error.kind != FsError::Cancelled)
                    emit notice(fetched.error.message, true, fetched.error.detail);
                drop(id);
                return;
            }
            session->folder = folder;
            session->local = local;
            session->size = fetched.entry.size;
            session->modified = fetched.entry.modified;
            session->version = fetched.entry.version;
            session->hash = fetched.hash;
            m_watcher.addPath(folder);
            m_watcher.addPath(local);
            if (!m_hooks.open(local))
                emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.")
                                .arg(FileEntry::visibleName(Paths::name(session->path))),
                            true, {});
        });
}

void EditSessions::touched(const QString &path) {
    for (const auto &[id, session] : m_sessions) {
        if (path != session->folder && path != session->local)
            continue;
        // The file a save put in place is a new one to watch. The watcher
        // may still list the name while its watch is on the file replaced,
        // so the watch is always made again.
        m_watcher.removePath(session->local);
        if (QFileInfo::exists(session->local))
            m_watcher.addPath(session->local);
        session->pause.start(m_pause);
        return;
    }
}

void EditSessions::replace(int id) {
    if (Session *session = find(id))
        send(session, true);
}

void EditSessions::send(Session *session, bool replace) {
    if (session->busy) {
        session->again = true;
        return;
    }
    Connection *connection = m_hooks.connection(session->source);
    if (!connection)
        return;
    session->busy = true;
    const int id = session->id;
    const QString local = session->local, path = session->path, version = session->version;
    const QByteArray hash = session->hash;
    const qint64 size = session->size, modified = session->modified;
    connection->run<Sent>(
        this,
        [local, path, version, hash, size, modified, replace](FileSystem &fs, const CancelToken &token, RequestId) {
            Sent sent;
            sent.hash = hashOf(local);
            if (sent.hash.isEmpty()) {
                sent.kind = Sent::Unreadable;
                return sent;
            }
            if (sent.hash == hash) {
                sent.kind = Sent::Unchanged;
                return sent;
            }
            if (!replace) {
                FileEntry now;
                const FsError looked = fs.stat(path, now, token);
                // Gone from the server is a change too: sending would bring it back.
                if (looked.failed() && looked.kind != FsError::NotFound) {
                    sent.error = looked;
                    return sent;
                }
                if (looked.failed() || now.size != size || now.modified != modified
                    || (!version.isEmpty() && !now.version.isEmpty() && now.version != version)) {
                    sent.kind = Sent::Changed;
                    return sent;
                }
            }
            LocalFileSystem disk;
            const TransferOutcome outcome = copy(disk, fs, local, path, token);
            if (outcome.result != TransferOutcome::Done) {
                sent.error = outcome.error.failed() ? outcome.error : FsError(FsError::Cancelled, {});
                return sent;
            }
            if ((sent.error = fs.stat(path, sent.entry, token)).failed())
                return sent;
            sent.kind = Sent::Done;
            return sent;
        },
        [this, id](RequestId, const Sent &sent) {
            Session *session = find(id);
            if (!session)
                return;
            session->busy = false;
            const QString name = FileEntry::visibleName(Paths::name(session->path));
            switch (sent.kind) {
            case Sent::Unchanged:
                break;
            case Sent::Unreadable:
                // Caught between an editor's steps: look again shortly.
                session->again = true;
                break;
            case Sent::Changed:
                session->clean = false;
                emit changedOnServer(id, name, m_hooks.label(session->source));
                break;
            case Sent::Done:
                session->clean = true;
                session->hash = sent.hash;
                session->size = sent.entry.size;
                session->modified = sent.entry.modified;
                session->version = sent.entry.version;
                emit notice(tr("Saved %1 to %2.").arg(name, m_hooks.label(session->source)), false, {});
                break;
            case Sent::Failed:
                session->clean = false;
                if (sent.error.kind != FsError::Cancelled)
                    emit notice(sent.error.message + QLatin1Char(' ') + tr("Your changes stay in the copy you're editing. Save again to try once more."),
                                true, sent.error.detail);
                break;
            }
            // Saves made while this one was sent go a pause after it.
            if (std::exchange(session->again, false))
                session->pause.start(m_pause);
        });
}

void EditSessions::drop(int id) {
    m_sessions.erase(id);
}
