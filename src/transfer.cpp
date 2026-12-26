#include "transfer.h"

#include <QDateTime>
#include <QElapsedTimer>

namespace {

constexpr qint64 BufferSize = 1 << 20;
// How often what has landed is made safe to carry on from (plan, section 4):
// every 2 s, and at most 64 MiB apart, as a sync per 8 MiB would cost a
// fast download a third of its speed.
constexpr qint64 CheckpointBytes = 64 << 20;
constexpr qint64 CheckpointMs = 2000;

struct Collector : ListSink {
    FileEntries entries;
    void add(const FileEntries &chunk) override { entries += chunk; }
};

// What a transfer says, translated in one context.
struct Transfer {
    Q_DECLARE_TR_FUNCTIONS(Transfer)
};

// A server's name such as ".." would put the file outside the folder.
FsError outside(const QString &path) {
    return FsError(FsError::NotSupported, Transfer::tr("%1 can't be sent here: its name would reach outside the folder.")
                                              .arg(FileEntry::visibleName(Paths::name(path))));
}

// The first name beside `path` that nothing has, for Keep both.
FsError freeName(FileSystem &dest, QString &path, const CancelToken &token) {
    const QString folder = Paths::parent(path), name = Paths::name(path);
    for (int n = 2; n < 1000; ++n) {
        const QString candidate = Paths::join(folder, numberedName(name, n));
        FileEntry entry;
        const FsError error = dest.stat(candidate, entry, token);
        if (error.kind == FsError::NotFound) {
            path = candidate;
            return {};
        }
        if (error.failed())
            return error;
    }
    return FsError(FsError::Exists, Transfer::tr("There are too many copies of %1 here already.").arg(FileEntry::visibleName(name)));
}

// One go at the file, writing through a partial unless `direct`.
TransferOutcome attempt(FileSystem &source, FileSystem &dest, const TransferPlan &plan, TransferProgress &progress,
                        const CheckpointSink &checkpoint, const CancelToken &token, bool direct) {
    TransferOutcome out;
    out.partial = plan.partial;
    out.checkpoint = plan.checkpoint;
    const auto failed = [&](const FsError &error) {
        out.result = token.stopped() ? TransferOutcome::Stopped : TransferOutcome::Failed;
        out.error = token.stopped() ? FsError(FsError::Cancelled, {}) : error;
        return out;
    };

    if (dest.capabilities().has(Capabilities::RealFolders) && !Paths::confined(plan.destPath))
        return failed(outside(plan.destPath));
    FileEntry src;
    if (const FsError error = source.stat(plan.sourcePath, src, token); error.failed())
        return failed(error);
    if (src.isFolder() || src.type == FileEntry::Special)
        return failed(FsError(FsError::NotSupported,
                              Transfer::tr("%1 isn't a file, so it can't be sent.").arg(FileEntry::visibleName(src.name))));
    // A link's own size says nothing of its target's on every server.
    const qint64 expected = src.type == FileEntry::File ? src.size : -1;
    out.source = src;
    out.size = src.size;
    out.modified = src.modified;
    const bool unchanged = plan.size == src.size && plan.modified == src.modified && plan.version == src.version;
    QString partial = plan.partial;
    // A changed source starts again, in the same partial if it is still there.
    qint64 offset = unchanged && !partial.isEmpty() ? plan.checkpoint : 0;

    QString target = plan.destPath;
    bool replace = false, renamed = false;
    quint32 mode = 0;
    FileEntry existing;
    const FsError looked = dest.stat(target, existing, token);
    if (looked.failed() && looked.kind != FsError::NotFound)
        return failed(looked);
    // Checked just before writing, on the session that writes, so a change
    // made meanwhile is never written over unasked.
    // A version (S3's ETag) names the contents exactly, where a listing's
    // date may differ from a stat's (the upload time beside the kept
    // modified time); otherwise the date must match.
    if (const auto &expected = plan.expected) {
        const bool versioned = !expected->version.isEmpty() && !existing.version.isEmpty();
        const bool same = !looked.failed() && existing.type == expected->type && existing.size == expected->size
                       && (versioned ? existing.version == expected->version : existing.modified == expected->modified);
        if (!same)
            return failed(FsError(FsError::Conflict, Transfer::tr("%1 changed since Airlift last read it.")
                                                         .arg(FileEntry::visibleName(Paths::name(target)))));
    }
    if (!looked.failed()) {
        switch (plan.conflict) {
        case ConflictChoice::Ask:
            out.result = TransferOutcome::Conflict;
            out.existing = existing;
            return out;
        case ConflictChoice::Skip:
            out.result = TransferOutcome::Skipped;
            return out;
        case ConflictChoice::NewerOnly:
            if (src.modified <= existing.modified) {
                out.result = TransferOutcome::Skipped;
                return out;
            }
            [[fallthrough]];
        case ConflictChoice::Replace:
            if (existing.isFolder())
                return failed(FsError(FsError::Exists, Transfer::tr("%1 is a folder here, so a file can't replace it.")
                                                           .arg(FileEntry::visibleName(existing.name))));
            replace = true;
            mode = existing.mode;
            break;
        case ConflictChoice::KeepBoth:
            if (const FsError error = freeName(dest, target, token); error.failed())
                return failed(error);
            break;
        }
    }

    WriteOptions options{target, plan.id, direct ? QString() : partial, direct ? 0 : offset, src.modified, direct, replace, expected};
    if (direct)
        offset = 0;
    // The source opens first: a direct write starts by cutting the file it
    // replaces, which a source that can't be read must never cause.
    std::unique_ptr<ReadStream> reader;
    if (const FsError opened = source.openRead(plan.sourcePath, offset, reader, token); opened.failed())
        return failed(opened);
    std::unique_ptr<WriteStream> writer;
    FsError error = dest.openWrite(options, writer, token);
    if (error.kind == FsError::SourceChanged && !options.partial.isEmpty()) {
        options.partial.clear();
        options.offset = 0;
        if (offset != 0) {
            offset = 0;
            reader.reset();
            if (const FsError opened = source.openRead(plan.sourcePath, 0, reader, token); opened.failed())
                return failed(opened);
        }
        error = dest.openWrite(options, writer, token);
    }
    if (error.failed())
        return failed(error);
    out.resumedFrom = offset;
    // Kept at once, so a crash before the first checkpoint still finds it.
    out.partial = writer->partial();
    out.checkpoint = offset;
    checkpoint(target, out.partial, offset, src.size, src.modified, src.version);

    const auto stop = [&](const FsError &error) {
        qint64 landed = 0;
        if (token.state() == CancelToken::Cancelled) {
            writer->abort(false);
            out.partial.clear();
            out.checkpoint = 0;
        } else if (token.state() == CancelToken::Suspended || error.retryable) {
            // What landed is kept, to carry on from next time. The partial
            // is kept even when the last of it didn't land: it may have got
            // its name since the last checkpoint (an S3 upload, created with
            // its first part), and without it the upload would be left on
            // the server with nothing to carry it on or remove it.
            if (!writer->flush(landed, CancelToken()).failed())
                out.checkpoint = landed;
            out.partial = writer->partial();
            checkpoint(target, out.partial, out.checkpoint, src.size, src.modified, src.version);
            writer->abort(true);
        } else {
            writer->abort(false);
            out.partial.clear();
            out.checkpoint = 0;
        }
        return failed(error);
    };

    progress.total = expected;
    progress.done = offset;
    QByteArray buffer(BufferSize, Qt::Uninitialized);
    qint64 sent = offset, sinceCheckpoint = 0;
    QElapsedTimer clock;
    clock.start();
    for (;;) {
        FsError readError;
        const qint64 got = reader->read(buffer.data(), BufferSize, readError, token);
        if (got < 0)
            return stop(readError);
        if (got == 0)
            break;
        if (const FsError wrote = writer->write(buffer.constData(), got, token); wrote.failed())
            return stop(wrote);
        sent += got;
        sinceCheckpoint += got;
        progress.done = sent;
        progress.movedAt = QDateTime::currentMSecsSinceEpoch();
        if (sinceCheckpoint >= CheckpointBytes || clock.elapsed() >= CheckpointMs) {
            qint64 landed = 0;
            if (const FsError flushed = writer->flush(landed, token); flushed.failed())
                return stop(flushed);
            // Some partials only get their name once the first bytes land.
            out.partial = writer->partial();
            out.checkpoint = landed;
            checkpoint(target, out.partial, landed, src.size, src.modified, src.version);
            sinceCheckpoint = 0;
            clock.restart();
        }
    }
    out.checksummed = reader->checksummed();
    reader.reset();
    if (expected >= 0 && sent != expected) {
        writer->abort(false);
        out.partial.clear();
        out.checkpoint = 0;
        FsError changed(FsError::SourceChanged, Transfer::tr("%1 changed while it was being sent, so it will be sent again.")
                                                    .arg(FileEntry::visibleName(src.name)));
        changed.retryable = true;
        return failed(changed);
    }

    // A name taken meanwhile gets the next free one: never written over.
    for (int n = 2;; ++n) {
        error = writer->commit(target, replace, mode, token);
        if (error.kind != FsError::Exists || replace || n > 999)
            break;
        target = Paths::join(Paths::parent(plan.destPath), numberedName(Paths::name(plan.destPath), n));
        renamed = plan.conflict != ConflictChoice::KeepBoth;
    }
    if (error.failed()) {
        out.result = TransferOutcome::Failed;
        out.error = error;
        // Written directly, a file that was there would be cut first and
        // lost if the copy then failed: only a new one goes in that way.
        if (error.kind != FsError::PermissionDenied || direct || replace)
            return stop(error);
        writer->abort(false);
        out.partial.clear();
        out.renameRefused = true;
        return out;
    }

    FileEntry arrived;
    if (const FsError checked = dest.stat(target, arrived, token); checked.failed())
        return failed(checked);
    out.finalPath = target;
    out.arrived = arrived;
    out.partial.clear();
    out.checkpoint = sent;
    if (!writer->note().isEmpty())
        out.notes << writer->note();
    if (renamed)
        out.notes << Transfer::tr("Named %1, because an item named %2 appeared meanwhile.")
                         .arg(FileEntry::visibleName(Paths::name(target)), FileEntry::visibleName(Paths::name(plan.destPath)));
    // Only a regular file's size can be checked: a link may point elsewhere.
    if (arrived.type == FileEntry::File && arrived.size != sent) {
        out.result = TransferOutcome::Failed;
        out.error = arrivedShort(target, arrived.size, sent);
        return out;
    }
    out.result = TransferOutcome::Done;
    return out;
}

} // namespace

FsError arrivedShort(const QString &path, qint64 got, qint64 expected) {
    return FsError(FsError::Integrity, Transfer::tr("%1 arrived with %2 bytes instead of %3. Send it again.")
                                           .arg(FileEntry::visibleName(Paths::name(path)))
                                           .arg(got)
                                           .arg(expected));
}

QString numberedName(const QString &name, int n) {
    static const QStringList doubled{QStringLiteral(".tar.gz"), QStringLiteral(".tar.bz2"), QStringLiteral(".tar.xz"),
                                     QStringLiteral(".tar.zst")};
    qsizetype dot = -1;
    for (const QString &ending : doubled)
        if (name.endsWith(ending, Qt::CaseInsensitive) && name.size() > ending.size())
            dot = name.size() - ending.size();
    if (dot < 0) {
        dot = name.lastIndexOf(QLatin1Char('.'));
        // A leading dot names a hidden file; it isn't an extension.
        if (dot <= 0)
            dot = name.size();
    }
    return name.left(dot) + QStringLiteral(" (%1)").arg(n) + name.mid(dot);
}

TransferOutcome runTransfer(FileSystem &source, FileSystem &dest, const TransferPlan &plan, TransferProgress &progress,
                            const CheckpointSink &checkpoint, const CancelToken &token) {
    TransferOutcome out = attempt(source, dest, plan, progress, checkpoint, token, false);
    // A folder that takes a file but won't let a partial be renamed in
    // (an upload-only drop folder) gets the file written straight in.
    if (out.renameRefused) {
        TransferPlan direct = plan;
        direct.partial.clear();
        direct.checkpoint = 0;
        out = attempt(source, dest, direct, progress, checkpoint, token, true);
        if (out.result == TransferOutcome::Done)
            out.notes = QStringList{Transfer::tr("Written directly: the server wouldn't rename the finished file into place.")};
    }
    // Say so where the size was the only check, so a missing checksum
    // isn't mistaken for one that passed.
    if (out.result == TransferOutcome::Done
        && ((source.capabilities().has(Capabilities::SizeOnlyReads) && !out.checksummed)
            || dest.capabilities().has(Capabilities::SizeOnlyWrites)))
        out.notes << Transfer::tr("Checked by size only, not by checksum.");
    return out;
}

FsError runScan(FileSystem &source, FileSystem &dest, const QString &sourceFolder, const QString &destFolder,
                const std::function<void(const QList<FoundFile> &)> &found, ScanSkips &skipped, const CancelToken &token) {
    if (dest.capabilities().has(Capabilities::RealFolders) && !Paths::confined(destFolder))
        return outside(destFolder);
    QList<QPair<QString, QString>> folders{{sourceFolder, destFolder}};
    while (!folders.isEmpty()) {
        const auto [from, to] = folders.takeFirst();
        if (FsError made = dest.makeFolder(to, token); made.kind == FsError::Exists) {
            FileEntry entry;
            if (FsError looked = dest.stat(to, entry, token); looked.failed())
                return looked;
            // A link is never followed: it could lead out of the chosen folder.
            if (entry.type == FileEntry::Link)
                return FsError(FsError::Exists, Transfer::tr("There's a link named %1 here. Airlift doesn't send into a folder "
                                                             "through a link; remove it, or choose another place.")
                                                    .arg(FileEntry::visibleName(Paths::name(to))));
            if (entry.type != FileEntry::Folder)
                return FsError(FsError::Exists, Transfer::tr("There's a file named %1 here, so a folder can't go in its place.")
                                                    .arg(FileEntry::visibleName(Paths::name(to))));
        } else if (made.failed()) {
            return made;
        }
        Collector listing;
        if (const FsError listed = source.list(from, listing, token); listed.failed())
            return listed;
        QList<FoundFile> files;
        for (const FileEntry &entry : std::as_const(listing.entries)) {
            // A server's names are untrusted: "../x" would land outside.
            if (!Paths::usable(entry.name)) {
                ++skipped.unusable;
                continue;
            }
            const QString path = Paths::join(from, entry.name), target = Paths::join(to, entry.name);
            if (entry.type == FileEntry::Folder)
                folders << qMakePair(path, target);
            else if (entry.type == FileEntry::File || (entry.type == FileEntry::Link && !entry.linkToFolder))
                files << FoundFile{path, target, entry.size, entry.modified};
            else
                ++skipped.special;
        }
        if (!files.isEmpty())
            found(files);
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
    }
    return {};
}

TransferSlot::TransferSlot(int index, QObject *parent) : QObject(parent) {
    m_thread.setObjectName(QStringLiteral("airlift-transfer-%1").arg(index));
    m_worker = new Worker;
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.start();
}

TransferSlot::~TransferSlot() {
    interrupt();
    m_thread.quit();
    m_thread.wait();
}

void TransferSlot::run(const QHash<QString, Factory> &factories, Work work, std::function<void()> done) {
    m_busy = true;
    const QStringList endpoints = factories.keys();
    m_holds = endpoints;
    QMetaObject::invokeMethod(
        m_worker,
        [this, endpoints, factories, work = std::move(work), done = std::move(done)]() mutable {
            // Sessions to ends this job doesn't use close first, so a server
            // never has more open than its limit.
            for (auto it = m_worker->sessions.begin(); it != m_worker->sessions.end();) {
                if (endpoints.contains(it->first)) {
                    ++it;
                } else {
                    std::unique_ptr<FileSystem> closing;
                    QMutexLocker locker(&m_sessionsLock);
                    closing = std::move(it->second);
                    it = m_worker->sessions.erase(it);
                    locker.unlock();
                }
            }
            const auto endpoint = [this, &factories](const QString &source) -> FileSystem * {
                auto found = m_worker->sessions.find(source);
                if (found == m_worker->sessions.end()) {
                    const Factory make = factories.value(source);
                    std::unique_ptr<FileSystem> made = make ? make() : nullptr;
                    if (!made)
                        return nullptr;
                    QMutexLocker locker(&m_sessionsLock);
                    found = m_worker->sessions.emplace(source, std::move(made)).first;
                }
                return found->second.get();
            };
            work(endpoint);
            QMetaObject::invokeMethod(
                this,
                [this, done = std::move(done)] {
                    m_busy = false;
                    done();
                },
                Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
}

void TransferSlot::interrupt() {
    QMutexLocker locker(&m_sessionsLock);
    if (m_worker)
        for (auto &[source, session] : m_worker->sessions)
            session->interrupt();
}

void TransferSlot::release() {
    if (m_busy)
        return;
    m_holds.clear();
    QMetaObject::invokeMethod(
        m_worker,
        [this] {
            std::map<QString, std::unique_ptr<FileSystem>> closing;
            QMutexLocker locker(&m_sessionsLock);
            closing.swap(m_worker->sessions);
        },
        Qt::QueuedConnection);
}
