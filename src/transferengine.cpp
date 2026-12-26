#include "transferengine.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QRandomGenerator>
#include <QUuid>
#include <cmath>

namespace {

constexpr int MaxSlots = 6;
constexpr int LocalLimit = 4;
constexpr int MaxAttempts = 6;
constexpr qint64 StallMs = 60000;
// How long a row that has just arrived shows settled before it is plain.
constexpr qint64 SettleMs = 900;

qint64 now() {
    return QDateTime::currentMSecsSinceEpoch();
}

// A whole UUID: eight hex digits collide about once in four batches of
// 50,000 files, and the journal would keep only one of the two.
QString newId() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

} // namespace

struct TransferEngine::Job {
    QString id, batch, parent;
    int kind = 0;
    QString source, sourcePath, dest, destPath;
    State state = Queued;
    TransferPlan plan;
    std::shared_ptr<TransferProgress> progress = std::make_shared<TransferProgress>();
    CancelToken token;
    TransferSlot *slot = nullptr;
    FsError error;
    QString note;
    int attempts = 0;
    qint64 size = -1;
    qint64 done = 0, lastDone = 0;
    // Smoothed over about 5 s, corrected for its start (`weight`).
    double average = 0, weight = 0;
    bool writing = false;
    QString target;
    TransferOutcome conflict;
    std::unique_ptr<QTimer> retryTimer;
    // A folder scan: still scanning, what it found, and the bytes of the
    // files it found that have already landed.
    bool scanning = false;
    int found = 0;
    qint64 foundBytes = 0, landedBytes = 0;
    // Carrying on after a quit: the files it found before, which the scan
    // finds again and mustn't queue twice.
    QSet<QString> foundBefore;
    // A file sent on its own (send()): told how it ended once it leaves
    // the list, which is a cancel until it says otherwise.
    std::function<void(const TransferOutcome &)> onDone;
    TransferOutcome result = [] {
        TransferOutcome cancelled;
        cancelled.result = TransferOutcome::Stopped;
        cancelled.error = FsError(FsError::Cancelled, {});
        return cancelled;
    }();
    double speed() const { return weight > 0 ? average / weight : 0; }
};

TransferEngine::TransferEngine(Ends ends, const QString &journalPath, QObject *parent)
    : QAbstractListModel(parent), m_ends(std::move(ends)), m_journal(journalPath), m_guard(this) {
    m_clock.start();
    m_ticker.setInterval(100);
    connect(&m_ticker, &QTimer::timeout, this, &TransferEngine::tick);
    connect(&m_journal, &Journal::failed, this, &TransferEngine::journalFailed);
    m_journal.load([this](const QList<JournalRow> &rows, const QHash<QString, int> &batches) { restore(rows, batches); });
}

TransferEngine::~TransferEngine() {
    suspendAll();
    m_slots.clear();
}

QHash<int, QByteArray> TransferEngine::roleNames() const {
    return {{NameRole, "name"},       {DetailRole, "detail"}, {StateRole, "phase"},       {ProgressRole, "progress"},
            {DoneRole, "done"},       {SizeRole, "size"},     {SpeedRole, "speed"},       {ErrorRole, "error"},
            {ErrorDetailRole, "errorDetail"}, {NoteRole, "note"}, {FolderRole, "folder"}, {FoundRole, "found"}};
}

QVariant TransferEngine::data(const QModelIndex &index, int role) const {
    const Job *j = job(index.row());
    if (!j)
        return {};
    switch (role) {
    case NameRole: return FileEntry::visibleName(Paths::name(j->target.isEmpty() ? j->destPath : j->target));
    // An edit's copy here is in a folder nobody named: the server is
    // what the row is about, as it is for the edit's saves.
    case DetailRole: return j->onDone && j->dest.isEmpty() ? endLabel(j->source, {}) : endLabel(j->dest, Paths::parent(j->destPath));
    case StateRole: return int(j->state);
    case ProgressRole:
        if (j->kind == 1)
            return j->scanning || j->foundBytes <= 0 ? -1.0 : double(j->landedBytes + j->done) / double(j->foundBytes);
        return j->size > 0 ? double(j->done) / double(j->size) : -1.0;
    case DoneRole: return double(j->kind == 1 ? j->landedBytes + j->done : j->done);
    case SizeRole: return double(j->kind == 1 ? j->foundBytes : j->size);
    case SpeedRole: return j->speed();
    case ErrorRole: return j->error.message;
    case ErrorDetailRole: return j->error.detail;
    case NoteRole: return j->note;
    case FolderRole: return j->kind == 1;
    case FoundRole: return j->found;
    }
    return {};
}

int TransferEngine::rowOf(const Job *target) const {
    for (size_t i = 0; i < m_jobs.size(); ++i)
        if (m_jobs[i].get() == target)
            return int(i);
    return -1;
}

void TransferEngine::changed(Job *j, const QList<int> &roles) {
    const int row = rowOf(j);
    if (row >= 0)
        emit dataChanged(index(row), index(row), roles);
}

QString TransferEngine::endLabel(const QString &source, const QString &folder) const {
    if (!source.isEmpty())
        return m_ends.label(source);
    return folder == QLatin1String("/") ? folder : FileEntry::visibleName(Paths::name(folder));
}

TransferEngine::Job *TransferEngine::append(std::unique_ptr<Job> j) {
    // Someone is waiting on a file sent on its own (an edit), so it goes
    // ahead of the copies still queued, after the others like it.
    auto at = m_jobs.end();
    if (j->onDone)
        at = std::find_if(m_jobs.begin(), m_jobs.end(), [](const auto &other) { return other->state == Queued && !other->onDone; });
    const int row = int(at - m_jobs.begin());
    beginInsertRows({}, row, row);
    Job *added = m_jobs.insert(at, std::move(j))->get();
    endInsertRows();
    emit countChanged();
    return added;
}

void TransferEngine::save(const Job *j) {
    // Sent on its own for someone who hears how it ends: not carried on
    // after a restart, when nobody would.
    if (j->onDone)
        return;
    JournalRow row;
    row.id = j->id;
    row.batch = j->batch;
    row.parent = j->parent;
    row.position = rowOf(j);
    row.kind = j->kind;
    row.source = j->source;
    row.sourcePath = j->sourcePath;
    row.dest = j->dest;
    row.destPath = j->destPath;
    // Anything live carries on next time; a pause or failure stays one.
    row.state = j->state == Paused ? Paused : j->state == Failed ? Failed : Queued;
    row.size = j->plan.size;
    row.modified = j->plan.modified;
    row.version = j->plan.version;
    row.partial = j->plan.partial;
    row.checkpoint = j->plan.checkpoint;
    // What it may replace isn't kept, so after a restart it asks instead.
    row.conflict = int(j->plan.expected ? ConflictChoice::Ask : j->plan.conflict);
    row.note = j->note;
    row.attempts = j->attempts;
    row.error = j->error.message;
    m_journal.save(row);
}

void TransferEngine::restore(const QList<JournalRow> &rows, const QHash<QString, int> &batches) {
    for (const JournalRow &row : rows) {
        auto j = std::make_unique<Job>();
        j->id = row.id;
        j->batch = row.batch;
        j->parent = row.parent;
        j->kind = row.kind;
        j->source = row.source;
        j->sourcePath = row.sourcePath;
        j->dest = row.dest;
        j->destPath = row.destPath;
        // Only send() expects a version, and its jobs aren't journaled.
        j->plan = {row.id,      row.sourcePath, row.destPath,   row.size, row.modified,
                   row.version, row.partial,   row.checkpoint, ConflictChoice(std::clamp(row.conflict, 0, 4)), std::nullopt};
        j->size = row.size;
        j->done = j->lastDone = row.checkpoint;
        j->note = row.note;
        j->attempts = row.attempts;
        j->state = row.state == Paused ? Paused : row.state == Failed ? Failed : Queued;
        if (j->state == Failed)
            j->error = FsError(FsError::Other, row.error);
        // A server that may ask for a password or a code comes back paused,
        // so a prompt never appears unannounced.
        if (j->state == Queued && m_ends.mayAsk && (m_ends.mayAsk(j->source) || m_ends.mayAsk(j->dest)))
            j->state = Paused;
        if (j->kind == 1)
            j->scanning = true;
        if (!m_batches.contains(j->batch)) {
            Batch batch;
            batch.id = j->batch;
            batch.dest = j->dest;
            batch.destFolder = Paths::parent(j->destPath);
            batch.conflict = ConflictChoice(std::clamp(batches.value(j->batch), 0, 4));
            m_batches.insert(batch.id, batch);
        }
        ++m_batches[j->batch].items;
        append(std::move(j));
    }
    // A scan's files that were found before the quit count towards it again.
    QHash<QString, Job *> scans;
    for (const auto &j : m_jobs)
        if (j->kind == 1)
            scans.insert(j->id, j.get());
    for (const auto &j : m_jobs)
        if (Job *scan = j->parent.isEmpty() ? nullptr : scans.value(j->parent)) {
            ++scan->found;
            scan->foundBytes += std::max<qint64>(0, j->size);
            scan->foundBefore.insert(j->sourcePath);
        }
    m_nextPosition = int(m_jobs.size());
    m_loaded = true;
    emit summaryChanged();
    emit arrivalsChanged();
    emit loaded();
    schedule();
}

void TransferEngine::add(const QString &source, const QString &sourceFolder, const QList<Item> &items, const QString &dest,
                         const QString &destFolder) {
    if (items.isEmpty())
        return;
    Batch batch;
    batch.id = newId();
    batch.dest = dest;
    batch.destFolder = destFolder;
    batch.firstName = items.first().name;
    m_journal.saveBatch(batch.id, 0);
    for (const Item &item : items) {
        auto j = std::make_unique<Job>();
        j->id = newId();
        j->batch = batch.id;
        j->kind = item.folder ? 1 : 0;
        j->source = source;
        j->sourcePath = Paths::join(sourceFolder, item.name);
        j->dest = dest;
        j->destPath = Paths::join(destFolder, item.name);
        j->plan.id = j->id;
        j->plan.sourcePath = j->sourcePath;
        j->plan.destPath = j->destPath;
        j->scanning = item.folder;
        j->size = item.folder ? -1 : item.size;
        ++batch.items;
        save(append(std::move(j)));
    }
    m_batches.insert(batch.id, batch);
    emit summaryChanged();
    schedule();
}

void TransferEngine::addCopies(const QString &source, const QString &sourceFolder, const QList<Copy> &copies, const QString &dest,
                               const QString &destFolder) {
    if (copies.isEmpty())
        return;
    Batch batch;
    batch.id = newId();
    batch.dest = dest;
    batch.destFolder = destFolder;
    batch.firstName = Paths::name(copies.first().path);
    m_journal.saveBatch(batch.id, 0);
    for (const Copy &copy : copies) {
        auto j = std::make_unique<Job>();
        j->id = newId();
        j->batch = batch.id;
        j->source = source;
        j->sourcePath = Paths::join(sourceFolder, copy.path);
        j->dest = dest;
        j->destPath = Paths::join(destFolder, copy.path);
        j->plan.id = j->id;
        j->plan.sourcePath = j->sourcePath;
        j->plan.destPath = j->destPath;
        if (copy.replacing) {
            j->plan.conflict = ConflictChoice::Replace;
            j->plan.expected = copy.replacing;
        }
        j->size = copy.size;
        ++batch.items;
        save(append(std::move(j)));
    }
    m_batches.insert(batch.id, batch);
    emit summaryChanged();
    schedule();
}

void TransferEngine::send(const QString &source, const QString &sourcePath, const QString &dest, const QString &destPath,
                          const std::optional<FileEntry> &expected, std::function<void(const TransferOutcome &)> done) {
    Batch batch;
    batch.id = newId();
    batch.dest = dest;
    batch.destFolder = Paths::parent(destPath);
    batch.firstName = Paths::name(destPath);
    batch.conflict = ConflictChoice::Replace;
    batch.quiet = true;
    batch.items = 1;
    auto j = std::make_unique<Job>();
    j->id = newId();
    j->batch = batch.id;
    j->source = source;
    j->sourcePath = sourcePath;
    j->dest = dest;
    j->destPath = destPath;
    j->plan.id = j->id;
    j->plan.sourcePath = sourcePath;
    j->plan.destPath = destPath;
    j->plan.conflict = ConflictChoice::Replace;
    j->plan.expected = expected;
    j->onDone = std::move(done);
    append(std::move(j));
    m_batches.insert(batch.id, batch);
    emit summaryChanged();
    schedule();
}

TransferSlot *TransferEngine::slotFor(const QStringList &ends) {
    const auto limit = [this](const QString &end) {
        return end.isEmpty() ? LocalLimit : m_limits.value(end, m_ends.limit ? m_ends.limit(end) : 3);
    };
    // Every session to a server counts, idle ones too, since they are open.
    const auto fits = [&](const TransferSlot *candidate) {
        for (const QString &end : ends) {
            int used = 0;
            for (const auto &slot : m_slots)
                if (slot.get() != candidate && slot->holds().contains(end))
                    ++used;
            if (used >= limit(end))
                return false;
        }
        return true;
    };
    for (const auto &slot : m_slots)
        if (!slot->busy() && slot->holds() == ends && fits(slot.get()))
            return slot.get();
    for (const auto &slot : m_slots)
        if (!slot->busy() && fits(slot.get()))
            return slot.get();
    if (int(m_slots.size()) < MaxSlots && fits(nullptr)) {
        m_slots.push_back(std::make_unique<TransferSlot>(int(m_slots.size())));
        return m_slots.back().get();
    }
    return nullptr;
}

QHash<QString, TransferSlot::Factory> TransferEngine::factories(const QStringList &ends) const {
    QHash<QString, TransferSlot::Factory> made;
    for (const QString &end : ends)
        made.insert(end, m_ends.factory ? m_ends.factory(end) : TransferSlot::Factory());
    return made;
}

void TransferEngine::schedule() {
    if (!m_loaded || m_quitting)
        return;
    // Partials of cancelled transfers go first.
    while (!m_discards.empty()) {
        TransferSlot *slot = slotFor({m_discards.front().dest});
        if (!slot)
            break;
        const Discard discard = m_discards.front();
        m_discards.erase(m_discards.begin());
        // Opened as if to carry on, then dropped: the stream removes it.
        slot->run(
            factories({discard.dest}),
            [discard](const std::function<FileSystem *(const QString &)> &endpoint) {
                if (FileSystem *fs = endpoint(discard.dest)) {
                    std::unique_ptr<WriteStream> stream;
                    fs->openWrite(discard.options, stream, CancelToken());
                }
            },
            [this] { schedule(); });
    }
    for (const auto &j : m_jobs) {
        if (j->state != Queued)
            continue;
        QStringList ends{j->source};
        if (j->dest != j->source)
            ends << j->dest;
        TransferSlot *slot = slotFor(ends);
        if (!slot) {
            // Idle sessions to these ends can hold their last places (one
            // to each server of a server-to-server send): closed, they make
            // room. Busy ones are waited for.
            bool freed = false;
            for (const auto &idle : m_slots)
                if (!idle->busy() && std::any_of(ends.begin(), ends.end(), [&](const QString &end) {
                        return !end.isEmpty() && idle->holds().contains(end);
                    })) {
                    idle->release();
                    freed = true;
                }
            if (!freed || !(slot = slotFor(ends)))
                continue;
        }
        if (j->kind == 1)
            startScan(j.get(), slot);
        else
            start(j.get(), slot);
    }
    const bool running = std::any_of(m_jobs.begin(), m_jobs.end(), [](const auto &j) { return j->slot; });
    if (running && !m_ticker.isActive()) {
        m_lastTick = m_clock.elapsed();
        m_ticker.start();
    }
    // Nothing left to send: sessions close.
    if (!running && !std::any_of(m_jobs.begin(), m_jobs.end(), [](const auto &j) { return j->state == Queued || j->state == RetryWait; }))
        for (const auto &slot : m_slots)
            slot->release();
    emit summaryChanged();
}

void TransferEngine::start(Job *j, TransferSlot *slot) {
    const Batch batch = m_batches.value(j->batch);
    if (j->plan.conflict == ConflictChoice::Ask && batch.conflict != ConflictChoice::Ask)
        j->plan.conflict = batch.conflict;
    j->token = CancelToken();
    j->progress = std::make_shared<TransferProgress>();
    j->progress->done = j->plan.checkpoint;
    j->progress->movedAt = now();
    j->done = j->lastDone = j->plan.checkpoint;
    j->average = j->weight = 0;
    j->slot = slot;
    j->writing = false;
    setState(j, Transferring);
    const QString id = j->id, source = j->source, dest = j->dest;
    const TransferPlan plan = j->plan;
    const auto progress = j->progress;
    const CancelToken token = j->token;
    auto outcome = std::make_shared<TransferOutcome>();
    QPointer<TransferEngine> self(this);
    const auto byId = [this](const QString &id) -> Job * {
        for (const auto &j : m_jobs)
            if (j->id == id)
                return j.get();
        return nullptr;
    };
    QStringList ends{source};
    if (dest != source)
        ends << dest;
    slot->run(
        factories(ends),
        [=](const std::function<FileSystem *(const QString &)> &endpoint) {
            FileSystem *from = endpoint(source), *to = endpoint(dest);
            if (!from || !to) {
                outcome->error = FsError(FsError::NotFound, TransferEngine::tr("That server is no longer in Airlift."));
                return;
            }
            const CheckpointSink sink = [self, id, byId](const QString &target, const QString &partial, qint64 landed,
                                                          qint64 size, qint64 modified, const QString &version) {
                QMetaObject::invokeMethod(
                    self.data(),
                    [=] {
                        if (!self)
                            return;
                        Job *j = byId(id);
                        if (!j)
                            return;
                        j->plan.partial = partial;
                        j->plan.checkpoint = landed;
                        j->plan.size = size;
                        j->plan.modified = modified;
                        j->plan.version = version;
                        j->size = size;
                        j->target = target;
                        // A Keep both name is where it goes from now on, so a
                        // pause, a cancel or a restart all find it there.
                        if (target != j->destPath) {
                            j->destPath = j->plan.destPath = target;
                            self->save(j);
                        } else {
                            self->m_journal.checkpoint(id, partial, landed, size, modified, version);
                        }
                        if (!j->writing) {
                            // The conflict is settled: the row appears in the
                            // destination pane now.
                            j->writing = true;
                            emit self->arrivalsChanged();
                            self->changed(j, {NameRole, SizeRole});
                        }
                    },
                    Qt::QueuedConnection);
            };
            *outcome = runTransfer(*from, *to, plan, *progress, sink, token);
        },
        [this, id, outcome, byId] {
            if (Job *j = byId(id))
                finished(j, *outcome);
        });
}

void TransferEngine::startScan(Job *j, TransferSlot *slot) {
    j->token = CancelToken();
    j->slot = slot;
    j->scanning = true;
    setState(j, Scanning);
    emit arrivalsChanged();
    const QString id = j->id, source = j->source, dest = j->dest, from = j->sourcePath, to = j->destPath;
    const CancelToken token = j->token;
    auto result = std::make_shared<QPair<FsError, ScanSkips>>();
    QPointer<TransferEngine> self(this);
    const auto byId = [this](const QString &id) -> Job * {
        for (const auto &j : m_jobs)
            if (j->id == id)
                return j.get();
        return nullptr;
    };
    QStringList ends{source};
    if (dest != source)
        ends << dest;
    slot->run(
        factories(ends),
        [=](const std::function<FileSystem *(const QString &)> &endpoint) {
            FileSystem *fromFs = endpoint(source), *toFs = endpoint(dest);
            if (!fromFs || !toFs) {
                result->first = FsError(FsError::NotFound, TransferEngine::tr("That server is no longer in Airlift."));
                return;
            }
            ScanSkips skipped;
            result->first = runScan(
                *fromFs, *toFs, from, to,
                [=](const QList<FoundFile> &files) {
                    QMetaObject::invokeMethod(
                        self.data(),
                        [=] {
                            if (self)
                                if (Job *j = byId(id))
                                    self->found(j, files);
                        },
                        Qt::QueuedConnection);
                },
                skipped, token);
            result->second = skipped;
        },
        [this, id, result, byId] {
            if (Job *j = byId(id))
                scanned(j, result->first, result->second);
        });
}

void TransferEngine::found(Job *scan, const QList<FoundFile> &files) {
    // Found before a cancel reached the scan: nothing more of it is sent.
    if (scan->token.state() == CancelToken::Cancelled)
        return;
    Batch &batch = m_batches[scan->batch];
    for (const FoundFile &file : files) {
        // Carrying on after a quit, a file found before is already queued.
        if (scan->foundBefore.remove(file.sourcePath))
            continue;
        auto j = std::make_unique<Job>();
        j->id = newId();
        j->batch = scan->batch;
        j->parent = scan->id;
        j->source = scan->source;
        j->sourcePath = file.sourcePath;
        j->dest = scan->dest;
        j->destPath = file.destPath;
        j->plan.id = j->id;
        j->plan.sourcePath = file.sourcePath;
        j->plan.destPath = file.destPath;
        j->plan.conflict = batch.conflict;
        j->size = file.size;
        ++scan->found;
        scan->foundBytes += file.size;
        ++batch.items;
        save(append(std::move(j)));
    }
    changed(scan, {FoundRole, SizeRole, ProgressRole});
    schedule();
}

void TransferEngine::scanned(Job *scan, const FsError &error, const ScanSkips &skipped) {
    scan->slot = nullptr;
    scan->scanning = false;
    QStringList notes;
    if (skipped.special > 0)
        notes << tr("Left out %Ln items: links to folders and special files aren't sent.", "", skipped.special);
    if (skipped.unusable > 0)
        notes << tr("Left out %Ln items whose names would reach outside the folder.", "", skipped.unusable);
    scan->note = notes.join(QLatin1Char(' '));
    if (scan->token.state() == CancelToken::Cancelled) {
        // Cancelled while scanning: its files went with it, and it never landed.
        m_journal.remove({scan->id});
        remove({scan});
    } else if (scan->token.state() == CancelToken::Suspended) {
        scan->scanning = true;
        setState(scan, m_quitting ? Queued : Paused);
        save(scan);
    } else if (error.failed() && error.kind != FsError::Cancelled) {
        scan->scanning = true;
        scan->error = error;
        ++m_batches[scan->batch].failed;
        setState(scan, Failed);
        save(scan);
    } else {
        setState(scan, Transferring);
        // A scan holds no row in the journal once its files are found.
        m_journal.remove({scan->id});
    }
    finished(nullptr, {});
}

void TransferEngine::setState(Job *j, State state) {
    if (j->state == state)
        return;
    j->state = state;
    changed(j, {StateRole, ErrorRole, ErrorDetailRole, NoteRole, ProgressRole});
    emit summaryChanged();
}

void TransferEngine::finished(Job *j, const TransferOutcome &out) {
    QString batchId;
    if (j) {
        batchId = j->batch;
        j->slot = nullptr;
        j->done = j->progress->done;
        const bool wasWriting = j->writing;
        j->writing = false;
        Batch &batch = m_batches[j->batch];
        switch (out.result) {
        case TransferOutcome::Done:
        case TransferOutcome::Skipped: {
            j->result = out;
            if (out.result == TransferOutcome::Done) {
                ++batch.sent;
                for (const QString &note : out.notes)
                    if (!batch.notes.contains(note))
                        batch.notes << note;
                const QString folder = Paths::parent(out.finalPath);
                m_landed << Landed{j->dest, folder, Paths::name(out.finalPath), false, j->size, now() + SettleMs};
                emit folderChanged(j->dest, folder);
            }
            for (const auto &scan : m_jobs)
                if (scan->id == j->parent)
                    scan->landedBytes += std::max<qint64>(0, j->size);
            m_journal.remove({j->id});
            remove({j});
            j = nullptr;
            break;
        }
        case TransferOutcome::Conflict:
            j->conflict = out;
            setState(j, Asking);
            break;
        case TransferOutcome::Stopped:
            if (j->token.state() == CancelToken::Cancelled) {
                m_journal.remove({j->id});
                remove({j});
                j = nullptr;
            } else {
                j->plan.partial = out.partial;
                j->plan.checkpoint = out.checkpoint;
                setState(j, m_quitting ? Queued : Paused);
                save(j);
            }
            break;
        case TransferOutcome::Failed: {
            j->plan.partial = out.partial;
            j->plan.checkpoint = out.checkpoint;
            j->error = out.error;
            const bool moved = j->done > j->plan.checkpoint || out.resumedFrom < out.checkpoint;
            const bool refused = !moved && (out.error.kind == FsError::Network || out.error.kind == FsError::TooManyConnections);
            int others = 0;
            for (const auto &slot : m_slots)
                if (slot->busy() && (slot->holds().contains(j->dest) || slot->holds().contains(j->source)))
                    ++others;
            const QString server = j->dest.isEmpty() ? j->source : j->dest;
            if (refused && others > 0 && !server.isEmpty()) {
                // The server took no more sessions: carry on with fewer.
                m_limits.insert(server, others);
                setState(j, Queued);
            } else if (out.error.retryable && j->attempts + 1 < MaxAttempts) {
                ++j->attempts;
                setState(j, RetryWait);
                // Full jitter: a random wait up to 1 s × 2ⁿ, at most a minute.
                const qint64 ceiling = std::min<qint64>(60000, 1000LL << j->attempts);
                j->retryTimer = std::make_unique<QTimer>();
                j->retryTimer->setSingleShot(true);
                const QString id = j->id;
                connect(j->retryTimer.get(), &QTimer::timeout, this, [this, id] {
                    for (const auto &job : m_jobs)
                        if (job->id == id && job->state == RetryWait) {
                            setState(job.get(), Queued);
                            schedule();
                        }
                });
                j->retryTimer->start(int(QRandomGenerator::global()->bounded(ceiling + 1)));
            } else if (j->onDone) {
                // Reported by whoever sent it, who tries again its own way.
                ++batch.failed;
                j->result = out;
                remove({j});
                j = nullptr;
                break;
            } else {
                ++batch.failed;
                setState(j, Failed);
            }
            save(j);
            break;
        }
        }
        if (wasWriting || out.result == TransferOutcome::Done)
            emit arrivalsChanged();
        if (j)
            changed(j);
    }
    // A folder is done once it is scanned and every file in it has gone or
    // failed: a failed file stays on the list as a row of its own.
    for (size_t i = 0; i < m_jobs.size();) {
        Job *scan = m_jobs[i].get();
        const bool open = scan->kind == 1 && !scan->scanning && scan->state == Transferring
                       && std::none_of(m_jobs.begin(), m_jobs.end(), [&](const auto &child) {
                              return child->parent == scan->id && child->state != Failed;
                          });
        if (!open) {
            ++i;
            continue;
        }
        const QString folder = Paths::parent(scan->destPath);
        m_landed << Landed{scan->dest, folder, Paths::name(scan->destPath), true, scan->foundBytes, now() + SettleMs};
        emit folderChanged(scan->dest, folder);
        batchId = scan->batch;
        remove({scan});
        emit arrivalsChanged();
    }
    if (!batchId.isEmpty())
        finishBatch(batchId);
    else
        for (const QString &id : m_batches.keys())
            finishBatch(id);
    ask();
    schedule();
    if (!m_landed.isEmpty() && !m_ticker.isActive()) {
        m_lastTick = m_clock.elapsed();
        m_ticker.start();
    }
}

void TransferEngine::remove(const QSet<const Job *> &jobs) {
    if (m_asking && jobs.contains(m_asking)) {
        m_asking = nullptr;
        emit questionChanged();
    }
    // Told after this pass, from the event loop: a callback that sends
    // again mustn't change the list while it is being walked.
    for (const Job *j : jobs)
        if (j->onDone)
            QMetaObject::invokeMethod(this, [done = j->onDone, result = j->result] { done(result); }, Qt::QueuedConnection);
    // Each run of neighbouring rows goes at once, from the end.
    for (int last = int(m_jobs.size()) - 1; last >= 0;) {
        if (!jobs.contains(m_jobs[size_t(last)].get())) {
            --last;
            continue;
        }
        int first = last;
        while (first > 0 && jobs.contains(m_jobs[size_t(first - 1)].get()))
            --first;
        beginRemoveRows({}, first, last);
        m_jobs.erase(m_jobs.begin() + first, m_jobs.begin() + last + 1);
        endRemoveRows();
        last = first - 1;
    }
    emit countChanged();
    emit summaryChanged();
}

void TransferEngine::finishBatch(const QString &id) {
    if (!m_batches.contains(id) || m_quitting)
        return;
    const bool live = std::any_of(m_jobs.begin(), m_jobs.end(), [&](const auto &j) { return j->batch == id && j->state != Failed; });
    if (live)
        return;
    const Batch batch = m_batches.take(id);
    if (batch.quiet)
        return;
    const bool anyLeft = std::any_of(m_jobs.begin(), m_jobs.end(), [&](const auto &j) { return j->batch == id; });
    if (!anyLeft)
        m_journal.removeBatch(id);
    // Cancelled, it has nothing to report: "Sent 3 items" would read as
    // though the whole of it went.
    if (batch.failed == 0 && batch.cancelled > 0)
        return;
    const QString to = endLabel(batch.dest, batch.destFolder);
    QString text;
    if (batch.failed > 0)
        // The strip adds "Press P to see why" while its list is closed.
        text = tr("%Ln items didn't arrive at %1.", "", batch.failed).arg(to);
    else if (batch.sent == 1 && batch.items == 1)
        text = tr("Sent %1 to %2.").arg(FileEntry::visibleName(batch.firstName), to);
    else if (batch.sent > 0)
        text = tr("Sent %Ln items to %1.", "", batch.sent).arg(to);
    else
        text = tr("Nothing to send: everything was already at %1.").arg(to);
    for (const QString &note : batch.notes)
        text += QLatin1Char(' ') + note;
    emit batchFinished(text, batch.failed > 0);
}

void TransferEngine::ask() {
    if (m_asking)
        return;
    for (const auto &j : m_jobs)
        if (j->state == Asking) {
            m_asking = j.get();
            emit questionChanged();
            return;
        }
}

QVariantMap TransferEngine::question() const {
    if (!m_asking)
        return {};
    const int others = int(std::count_if(m_jobs.begin(), m_jobs.end(), [this](const auto &j) {
        return j.get() != m_asking && j->batch == m_asking->batch && (j->state == Asking || j->state == Queued);
    }));
    const FileEntry &source = m_asking->conflict.source, &existing = m_asking->conflict.existing;
    return {{"name", FileEntry::visibleName(Paths::name(m_asking->destPath))},
            {"where", endLabel(m_asking->dest, Paths::parent(m_asking->destPath))},
            {"newSize", double(source.size)},
            {"newModified", double(source.modified)},
            {"oldSize", double(existing.size)},
            {"oldModified", double(existing.modified)},
            {"oldFolder", existing.isFolder()},
            {"others", others}};
}

void TransferEngine::answer(int choice, bool all) {
    if (!m_asking || choice < int(ConflictChoice::Replace) || choice > int(ConflictChoice::NewerOnly))
        return;
    const ConflictChoice answer = ConflictChoice(choice);
    Job *asked = m_asking;
    m_asking = nullptr;
    asked->plan.conflict = answer;
    setState(asked, Queued);
    save(asked);
    if (all) {
        m_batches[asked->batch].conflict = answer;
        m_journal.saveBatch(asked->batch, choice);
        for (const auto &j : m_jobs)
            if (j->batch == asked->batch && (j->state == Asking || (j->state == Queued && j->plan.conflict == ConflictChoice::Ask))) {
                j->plan.conflict = answer;
                setState(j.get(), Queued);
                save(j.get());
            }
    }
    emit questionChanged();
    ask();
    schedule();
}

void TransferEngine::discardPartial(const Job *j) {
    if (j->plan.partial.isEmpty() || j->kind != 0)
        return;
    // Waits for a free slot, like any transfer; schedule() runs it.
    m_discards.push_back({j->dest, WriteOptions{j->destPath, j->id, j->plan.partial, 0, 0, false, false}});
}

void TransferEngine::pause(int row) {
    Job *j = job(row);
    if (!j)
        return;
    if (j->slot)
        j->token.suspend();
    else if (j->state == Queued || j->state == RetryWait) {
        j->retryTimer.reset();
        setState(j, Paused);
        save(j);
    }
}

void TransferEngine::resume(int row) {
    Job *j = job(row);
    if (!j || (j->state != Paused && j->state != Failed))
        return;
    if (j->state == Failed)
        j->attempts = 0;
    j->error = {};
    setState(j, Queued);
    save(j);
    schedule();
}

void TransferEngine::retry(int row) {
    resume(row);
}

void TransferEngine::cancel(int row) {
    Job *j = job(row);
    if (!j)
        return;
    // Running, a job stops and finished() takes it off; waiting, it goes
    // now, all in one pass, since a folder can hold 50,000 files.
    QSet<const Job *> going;
    QStringList ids;
    const auto stop = [&](Job *k) {
        if (m_batches.contains(k->batch))
            ++m_batches[k->batch].cancelled;
        if (k->slot) {
            k->token.cancel();
            return;
        }
        discardPartial(k);
        going.insert(k);
        ids << k->id;
    };
    // A folder takes its files with it.
    if (j->kind == 1)
        for (const auto &child : m_jobs)
            if (child->parent == j->id)
                stop(child.get());
    stop(j);
    if (going.isEmpty())
        return;
    m_journal.remove(ids);
    const QString batch = j->batch;
    remove(going);
    emit arrivalsChanged();
    finishBatch(batch);
    ask();
    schedule();
}

void TransferEngine::dismiss(int row) {
    Job *j = job(row);
    if (j && j->state == Failed)
        cancel(row);
}

void TransferEngine::move(int row, int delta) {
    const int to = row + delta;
    if (!job(row) || !job(to) || delta == 0)
        return;
    beginMoveRows({}, row, row, {}, delta > 0 ? to + 1 : to);
    std::swap(m_jobs[row], m_jobs[to]);
    endMoveRows();
    save(m_jobs[row].get());
    save(m_jobs[to].get());
    emit summaryChanged();
}

void TransferEngine::suspendAll() {
    if (m_quitting)
        return;
    m_quitting = true;
    for (const auto &j : m_jobs)
        if (j->slot)
            j->token.suspend();
    QElapsedTimer waited;
    waited.start();
    const auto busy = [this] { return std::any_of(m_slots.begin(), m_slots.end(), [](const auto &s) { return s->busy(); }); };
    while (busy() && waited.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (waited.elapsed() > 2000)
            for (const auto &slot : m_slots)
                slot->interrupt();
    }
    for (const auto &j : m_jobs)
        save(j.get());
    m_journal.flush();
}

bool TransferEngine::idle() const {
    return m_loaded && std::none_of(m_jobs.begin(), m_jobs.end(), [](const auto &j) {
        return j->state == Queued || j->state == Transferring || j->state == Scanning || j->state == RetryWait
            || j->state == Asking;
    });
}

bool TransferEngine::active() const {
    // A file sent on its own doesn't carry on after a restart; whoever
    // sent it says what quitting would cost (EditSessions::sending).
    return std::any_of(m_jobs.begin(), m_jobs.end(), [](const auto &j) {
        return !j->onDone && (j->state == Queued || j->state == Transferring || j->state == Scanning || j->state == RetryWait
            || j->state == Asking);
    });
}

QList<Arrival> TransferEngine::arrivals(const QString &source, const QString &folder) const {
    QList<Arrival> arrivals;
    for (const auto &j : m_jobs) {
        if (j->dest != source)
            continue;
        if (j->kind == 0 && j->writing && Paths::parent(j->target) == folder)
            arrivals << Arrival{Paths::name(j->target), std::max<qint64>(0, j->size),
                                j->size > 0 ? double(j->done) / double(j->size) : 0.0, false, false};
        else if (j->kind == 1 && j->state != Paused && j->state != Failed && Paths::parent(j->destPath) == folder)
            arrivals << Arrival{Paths::name(j->destPath), 0,
                                j->foundBytes > 0 ? double(j->landedBytes + j->done) / double(j->foundBytes) : 0.0, true, false};
    }
    for (const Landed &landed : m_landed)
        if (landed.source == source && landed.folder == folder)
            arrivals << Arrival{landed.name, landed.size, 1.0, landed.folderRow, true};
    return arrivals;
}

void TransferEngine::tick() {
    const qint64 elapsed = m_clock.elapsed();
    const double dt = std::max<qint64>(1, elapsed - m_lastTick);
    m_lastTick = elapsed;
    const double keep = std::exp(-dt / 5000.0);
    double speed = 0;
    int first = -1, last = -1;
    for (size_t i = 0; i < m_jobs.size(); ++i) {
        Job *j = m_jobs[i].get();
        if (!j->slot || j->kind != 0)
            continue;
        j->done = j->progress->done;
        const double instant = double(j->done - j->lastDone) * 1000.0 / dt;
        j->lastDone = j->done;
        j->average = j->average * keep + instant * (1 - keep);
        j->weight = j->weight * keep + (1 - keep);
        speed += j->speed();
        first = first < 0 ? int(i) : first;
        last = int(i);
        // Nothing moved for a minute: the call is broken off, and the
        // failure retried.
        if (now() - j->progress->movedAt > StallMs) {
            j->progress->movedAt = now();
            j->slot->interrupt();
        }
    }
    // A folder's own row adds up its files.
    for (const auto &j : m_jobs)
        if (j->kind == 1) {
            qint64 live = 0;
            for (const auto &child : m_jobs)
                if (child->parent == j->id && child->slot)
                    live += child->done;
            j->done = live;
            const int row = rowOf(j.get());
            first = first < 0 ? row : std::min(first, row);
            last = std::max(last, row);
        }
    if (first >= 0)
        emit dataChanged(index(first), index(last), {ProgressRole, DoneRole, SpeedRole, SizeRole});
    m_speed = speed;
    const qint64 at = now();
    const qsizetype before = m_landed.size();
    m_landed.removeIf([at](const Landed &landed) { return landed.until <= at; });
    if (m_landed.size() != before)
        emit arrivalsChanged();
    emit progressChanged();
    emit summaryChanged();
    if (m_landed.isEmpty() && std::none_of(m_jobs.begin(), m_jobs.end(), [](const auto &j) { return j->slot; }))
        m_ticker.stop();
}

QVariantMap TransferEngine::summary() const {
    int waiting = 0, asking = 0, failed = 0, paused = 0, running = 0, files = 0;
    bool counting = false, oneDestination = true;
    qint64 left = 0, total = 0, done = 0;
    const Job *current = nullptr;
    QString destination;
    for (const auto &j : m_jobs) {
        switch (j->state) {
        case Asking: ++asking; [[fallthrough]];
        case Queued:
        case RetryWait: ++waiting; break;
        case Failed: ++failed; break;
        case Paused: ++paused; break;
        case Scanning: counting = true; break;
        case Transferring:
            if (j->kind == 0) {
                ++running;
                if (!current)
                    current = j.get();
            }
            break;
        default: break;
        }
        if (j->kind == 0 && (j->state == Queued || j->state == Transferring || j->state == RetryWait || j->state == Asking)) {
            ++files;
            const QString to = j->dest + '\n' + Paths::parent(j->destPath);
            oneDestination = oneDestination && (destination.isEmpty() || destination == to);
            destination = to;
            if (j->size >= 0) {
                total += j->size;
                done += std::min(j->done, j->size);
                if (j->state != Asking)
                    left += std::max<qint64>(0, j->size - j->done);
            }
        }
    }
    QVariantMap summary{{"waiting", waiting},
                        {"asking", asking},
                        {"failed", failed},
                        {"paused", paused},
                        {"running", running},
                        {"counting", counting},
                        {"speed", m_speed},
                        // No estimate until the speed has settled and the total is known.
                        {"eta", !counting && m_speed > 1024 ? double(left) / m_speed : -1.0}};
    if (current) {
        // One file is named; several are counted, with their progress
        // together and where they go when that is one place.
        summary.insert("files", files);
        summary.insert("name", FileEntry::visibleName(Paths::name(current->target.isEmpty() ? current->destPath : current->target)));
        if (files <= 1 || oneDestination)
            summary.insert("to", endLabel(current->dest, Paths::parent(current->destPath)));
        if (files > 1)
            summary.insert("progress", !counting && total > 0 ? double(done) / double(total) : -1.0);
        else
            summary.insert("progress", current->size > 0 ? double(current->done) / double(current->size) : -1.0);
    }
    return summary;
}
