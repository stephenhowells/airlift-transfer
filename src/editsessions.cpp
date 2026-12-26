#include "editsessions.h"

#include <QCryptographicHash>
#include <cerrno>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QThreadPool>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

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
    // Too large for the browsing connection: nothing downloaded yet.
    bool large = false;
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
    // One still downloading holds nothing edited.
    for (const auto &[id, session] : m_sessions)
        if (!session->folder.isEmpty() && (session->local.isEmpty() || (session->clean && !session->busy)))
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
        // Already being edited: open the copy again, even while a save of
        // it is on its way. One still downloading has no copy to open yet.
        if (!session->local.isEmpty() && !m_hooks.open(session->local))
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
    const QString folder = m_folder + QLatin1Char('/') + QUuid::createUuid().toString(QUuid::Id128).left(12);
    session->folder = folder;
    m_sessions.emplace(id, std::move(session));
    const QString local = folder + QLatin1Char('/') + Paths::name(path);
    const QString base = m_folder;
    const qint64 largeAt = m_largeAt;
    connection->run<Fetched>(
        this,
        [path, base, folder, local, largeAt](FileSystem &fs, const CancelToken &token, RequestId) {
            Fetched fetched;
            if (!makePrivate(QFileInfo(base).path()) || !makePrivate(base) || !makePrivate(folder)) {
                fetched.error = LocalFileSystem::writeError(EACCES, folder);
                return fetched;
            }
            if ((fetched.error = fs.stat(path, fetched.entry, token)).failed())
                return fetched;
            // A large one goes through the transfer engine instead.
            if ((fetched.large = fetched.entry.size >= largeAt))
                return fetched;
            LocalFileSystem disk;
            const TransferOutcome outcome = copy(fs, disk, path, local, token);
            if (outcome.result != TransferOutcome::Done) {
                fetched.error = outcome.error.failed() ? outcome.error : FsError(FsError::Cancelled, {});
                return fetched;
            }
            fetched.hash = hashOf(local);
            return fetched;
        },
        [this, id, source, path, folder, local](RequestId, const Fetched &fetched) {
            if (fetched.error.failed())
                return failed(id, folder, fetched.error);
            if (!fetched.large)
                return opened(id, folder, local, fetched.entry, fetched.hash);
            const FileEntry entry = fetched.entry;
            QPointer<EditSessions> self(this);
            m_hooks.send(source, path, QString(), local, std::nullopt, [self, id, folder, local, entry](const TransferOutcome &outcome) {
                if (!self)
                    return;
                if (outcome.result != TransferOutcome::Done)
                    return self->failed(id, folder, outcome.error.failed() ? outcome.error : FsError(FsError::Cancelled, {}));
                QtConcurrent::run(hashOf, local).then(self.data(), [self, id, folder, local, entry](const QByteArray &hash) {
                    self->opened(id, folder, local, entry, hash);
                });
            });
        });
}

void EditSessions::opened(int id, const QString &folder, const QString &local, const FileEntry &entry, const QByteArray &hash) {
    Session *session = find(id);
    if (!session)
        return;
    session->busy = false;
    session->folder = folder;
    session->local = local;
    session->size = entry.size;
    session->modified = entry.modified;
    session->version = entry.version;
    session->hash = hash;
    m_watcher.addPath(folder);
    m_watcher.addPath(local);
    if (!m_hooks.open(local))
        emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.")
                        .arg(FileEntry::visibleName(Paths::name(session->path))),
                    true, {});
}

void EditSessions::failed(int id, const QString &folder, const FsError &error) {
    if (error.kind != FsError::Cancelled)
        emit notice(error.message, true, error.detail);
    drop(id);
    // Off the window's thread: a partial download may be in it.
    QThreadPool::globalInstance()->start([folder] { QDir(folder).removeRecursively(); });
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
    setBusy(session, true);
    const int id = session->id;
    // Hashed off the window's thread: a save that changes nothing (or an
    // editor's swap file touching the folder) sends nothing.
    QPointer<EditSessions> self(this);
    QtConcurrent::run(hashOf, session->local).then(this, [self, id, replace](const QByteArray &hash) {
        Session *session = self ? self->find(id) : nullptr;
        if (!session)
            return;
        if (hash.isEmpty() || hash == session->hash) {
            // Empty: caught between an editor's steps, so look again shortly.
            session->again |= hash.isEmpty();
            self->sent(id, hash, {});
            return;
        }
        FileEntry expected;
        expected.size = session->size;
        expected.modified = session->modified;
        expected.version = session->version;
        self->m_hooks.send(QString(), session->local, session->source, session->path,
                           replace ? std::nullopt : std::optional<FileEntry>(expected),
                           [self, id, hash](const TransferOutcome &outcome) {
                               if (self)
                                   self->sent(id, hash, outcome);
                           });
    });
}

// How a save went; an empty outcome (Failed, no error) is one with
// nothing to send.
void EditSessions::sent(int id, const QByteArray &hash, const TransferOutcome &outcome) {
    Session *session = find(id);
    if (!session)
        return;
    setBusy(session, false);
    const QString name = FileEntry::visibleName(Paths::name(session->path));
    if (outcome.result == TransferOutcome::Done) {
        session->clean = true;
        session->hash = hash;
        session->size = outcome.arrived.size;
        session->modified = outcome.arrived.modified;
        session->version = outcome.arrived.version;
        emit notice(tr("Saved %1 to %2.").arg(name, m_hooks.label(session->source)), false, {});
    } else if (outcome.error.kind == FsError::Conflict) {
        session->clean = false;
        emit changedOnServer(id, name, m_hooks.label(session->source));
    } else if (outcome.error.failed()) {
        session->clean = false;
        if (outcome.error.kind != FsError::Cancelled)
            emit notice(outcome.error.message + QLatin1Char(' ')
                            + tr("Your changes stay in the copy you're editing. Save again to try once more."),
                        true, outcome.error.detail);
    }
    // Saves made while this one was sent go a pause after it.
    if (std::exchange(session->again, false))
        session->pause.start(m_pause);
}

void EditSessions::setBusy(Session *session, bool busy) {
    const bool was = sending();
    session->busy = busy;
    if (sending() != was)
        emit sendingChanged();
}

bool EditSessions::sending() const {
    // A download in progress has no copy yet, and nothing to lose.
    return std::any_of(m_sessions.begin(), m_sessions.end(),
                       [](const auto &entry) { return entry.second->busy && !entry.second->local.isEmpty(); });
}

void EditSessions::drop(int id) {
    m_sessions.erase(id);
}
