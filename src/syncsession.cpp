#include "syncsession.h"

#include <QPointer>
#include <QtConcurrent/QtConcurrentRun>

namespace {

struct Walked {
    FsError error;
    SyncTree tree;
};

struct Summed {
    FsError error;
    SyncSums sums;
};

bool sent(const SyncItem &item) {
    return item.ticked && (item.kind == SyncItem::New || item.kind == SyncItem::Changed);
}

} // namespace

SyncSession::SyncSession(Hooks hooks, QObject *parent)
    : QAbstractListModel(parent), m_hooks(std::move(hooks)), m_ignore(IgnoreRules::defaults()) {
    // Polled, as transfers are: a count from the walking threads.
    m_ticker.setInterval(100);
    connect(&m_ticker, &QTimer::timeout, this, &SyncSession::foundChanged);
}

QHash<int, QByteArray> SyncSession::roleNames() const {
    return {{KindRole, "kind"},       {PathRole, "path"},         {SizeRole, "size"},    {DetailRole, "detail"},
            {TickedRole, "ticked"}, {TickableRole, "tickable"}, {FolderRole, "folder"}};
}

QVariant SyncSession::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= int(m_plan.items.size()))
        return {};
    const SyncItem &item = m_plan.items[index.row()];
    switch (role) {
    case KindRole: return int(item.kind);
    case PathRole: return FileEntry::visibleName(item.path);
    case SizeRole: {
        const FileEntry &entry = item.kind == SyncItem::Extra ? item.to : item.from;
        return item.folder || item.kind == SyncItem::Clash ? -1.0 : double(entry.size);
    }
    case DetailRole:
        switch (item.kind) {
        case SyncItem::Changed: return item.newerThere ? tr("Newer in %1").arg(toName()) : QString();
        case SyncItem::Extra:
            if (!item.folder)
                return QString();
            return item.inside > 0 ? tr("%Ln items inside", "", item.inside) : tr("An empty folder");
        case SyncItem::Clash:
            if (item.from.type == FileEntry::Link || item.from.type == FileEntry::Special)
                return tr("A link or special file in %1").arg(fromName());
            if (item.to.type == FileEntry::Link || item.to.type == FileEntry::Special)
                return tr("A link or special file in %1").arg(toName());
            return item.to.type == FileEntry::Folder ? tr("A folder in %1").arg(toName()) : tr("A file in %1").arg(toName());
        case SyncItem::New: return QString();
        }
        return QString();
    case TickedRole: return item.ticked;
    case TickableRole: return item.kind != SyncItem::Clash;
    case FolderRole: return item.folder;
    }
    return {};
}

void SyncSession::open(const QString &fromSource, const QString &fromPath, const QString &toSource, const QString &toPath) {
    stop();
    m_sides[0] = Side();
    m_sides[0].source = fromSource;
    m_sides[0].path = fromPath;
    m_sides[1] = Side();
    m_sides[1].source = toSource;
    m_sides[1].path = toPath;
    m_reversed = false;
    // Each sync starts with deleting off, as the brief asks.
    m_options = SyncOptions();
    m_error = FsError();
    beginResetModel();
    m_plan = SyncPlan();
    endResetModel();
    emit planChanged();
    emit ticksChanged();
    walk();
}

// A folder's name, with its parent's when both folders share it
// ("Backup/website"), or where it is when they share that too.
QString SyncSession::nameOf(const Side &side, const Side &other) const {
    if (side.path.isEmpty())
        return {};
    const QString name = Paths::name(side.path);
    if (name != Paths::name(other.path))
        return FileEntry::visibleName(name);
    const QString parent = Paths::name(Paths::parent(side.path));
    if (side.path != QLatin1String("/") && parent != Paths::name(Paths::parent(other.path)))
        return FileEntry::visibleName(Paths::join(parent == QLatin1String("/") ? QString() : parent, name));
    return side.source.isEmpty() ? tr("%1 on this computer").arg(FileEntry::visibleName(name))
                                 : tr("%1 on %2").arg(FileEntry::visibleName(name), m_hooks.label(side.source));
}

QString SyncSession::fromName() const {
    return nameOf(from(), to());
}

QString SyncSession::toName() const {
    return nameOf(to(), from());
}

QString SyncSession::toWhere() const {
    return to().source.isEmpty() ? QString() : m_hooks.label(to().source);
}

Capabilities SyncSession::capabilitiesOf(const Side &side) const {
    Connection *connection = m_hooks.connection(side.source);
    return connection ? connection->capabilities() : Capabilities();
}

bool SyncSession::checksumsAvailable() const {
    return capabilitiesOf(m_sides[0]).has(Capabilities::Md5) && capabilitiesOf(m_sides[1]).has(Capabilities::Md5);
}

bool SyncSession::trash() const {
    return capabilitiesOf(to()).has(Capabilities::Trash);
}

int SyncSession::sends() const {
    return int(std::count_if(m_plan.items.begin(), m_plan.items.end(), sent));
}

int SyncSession::deletions() const {
    int count = 0;
    for (const SyncItem &item : m_plan.items)
        if (item.kind == SyncItem::Extra && item.ticked)
            count += 1 + item.inside;
    return count;
}

QString SyncSession::warning() const {
    if (m_phase != Ready || m_plan.mayDelete)
        return {};
    if (!from().tree.complete)
        return tr("%1 in %2 couldn't be listed, so this sync deletes nothing.")
            .arg(FileEntry::visibleName(from().tree.failedFolder), fromName());
    if (!to().tree.complete)
        return tr("%1 in %2 couldn't be listed, so this sync deletes nothing.")
            .arg(FileEntry::visibleName(to().tree.failedFolder), toName());
    return {};
}

QString SyncSession::warningDetail() const {
    for (const Side *side : {&from(), &to()})
        if (!side->tree.complete) {
            const FsError &failure = side->tree.failure;
            return failure.detail.isEmpty() ? failure.message : failure.message + QLatin1Char('\n') + failure.detail;
        }
    return {};
}

void SyncSession::setPhase(Phase phase) {
    if (phase == m_phase)
        return;
    m_phase = phase;
    emit phaseChanged();
    emit planChanged();
}

void SyncSession::setDeleteExtras(bool on) {
    if (on == m_options.deleteExtras)
        return;
    m_options.deleteExtras = on;
    emit planChanged();
    if (m_sides[0].walked && m_sides[1].walked)
        compare();
}

void SyncSession::setChecksums(bool on) {
    if (on == m_options.checksums)
        return;
    m_options.checksums = on;
    emit planChanged();
    if (!m_sides[0].walked || !m_sides[1].walked)
        return;
    if (on && checksumsAvailable() && (!m_sides[0].summed || !m_sides[1].summed))
        sum();
    else
        compare();
}

void SyncSession::setIgnore(const QString &text) {
    const QString rules = text.trimmed();
    if (rules == m_ignore)
        return;
    m_ignore = rules;
    emit ignoreChanged();
    if (m_phase != Closed)
        walk();
}

void SyncSession::swap() {
    if (m_phase == Closed)
        return;
    m_reversed = !m_reversed;
    emit planChanged();
    if (m_sides[0].walked && m_sides[1].walked)
        compare();
}

void SyncSession::retry() {
    if (m_phase != Closed)
        walk();
}

void SyncSession::stop() {
    ++m_generation;
    for (Side &side : m_sides)
        side.token.cancel();
    m_ticker.stop();
}

void SyncSession::close() {
    stop();
    for (Side &side : m_sides) {
        side.tree = SyncTree();
        side.sums.clear();
        side.walked = side.summed = false;
    }
    beginResetModel();
    m_plan = SyncPlan();
    endResetModel();
    setPhase(Closed);
}

void SyncSession::fail(const FsError &error) {
    stop();
    m_error = error;
    setPhase(Failed);
}

void SyncSession::walk() {
    stop();
    const int generation = m_generation;
    for (Side &side : m_sides) {
        side.tree = SyncTree();
        side.sums.clear();
        side.walked = side.summed = false;
    }
    m_error = FsError();
    m_found = std::make_shared<std::atomic<int>>(0);
    emit foundChanged();
    m_ticker.start();
    setPhase(Comparing);
    const IgnoreRules rules(m_ignore);
    for (int i = 0; i < 2; ++i) {
        Connection *connection = m_hooks.connection(m_sides[i].source);
        if (!connection) {
            fail(FsError(FsError::Network, tr("%1 isn't connected. Open it again, then sync.").arg(m_hooks.label(m_sides[i].source))));
            return;
        }
        const QString root = m_sides[i].path;
        const auto found = m_found;
        m_sides[i].token = connection
                               ->run<Walked>(
                                   this,
                                   [root, rules, found](FileSystem &fs, const CancelToken &token, RequestId) {
                                       Walked walked;
                                       walked.error = walkTree(fs, root, rules, walked.tree, *found, token);
                                       return walked;
                                   },
                                   [this, i, generation](RequestId, const Walked &walked) {
                                       if (generation != m_generation)
                                           return;
                                       if (walked.error.failed()) {
                                           if (walked.error.kind != FsError::Cancelled)
                                               fail(walked.error);
                                           return;
                                       }
                                       m_sides[i].tree = walked.tree;
                                       m_sides[i].walked = true;
                                       if (!m_sides[0].walked || !m_sides[1].walked)
                                           return;
                                       if (m_options.checksums && checksumsAvailable())
                                           sum();
                                       else
                                           compare();
                                   })
                               .token;
    }
}

// The MD5 of each file the same size on both sides, from both; the same
// for either direction, so asked for once.
void SyncSession::sum() {
    stop();
    const int generation = m_generation;
    setPhase(Comparing);
    m_ticker.start();
    const QStringList wanted = sumsWanted(m_sides[0].tree, m_sides[1].tree);
    m_found = std::make_shared<std::atomic<int>>(0);
    for (int i = 0; i < 2; ++i) {
        Connection *connection = m_hooks.connection(m_sides[i].source);
        if (!connection) {
            fail(FsError(FsError::Network, tr("%1 isn't connected. Open it again, then sync.").arg(m_hooks.label(m_sides[i].source))));
            return;
        }
        const QString root = m_sides[i].path;
        const auto done = m_found;
        m_sides[i].token = connection
                               ->run<Summed>(
                                   this,
                                   [root, wanted, done](FileSystem &fs, const CancelToken &token, RequestId) {
                                       Summed summed;
                                       summed.error = sumsOf(fs, root, wanted, summed.sums, *done, token);
                                       return summed;
                                   },
                                   [this, i, generation](RequestId, const Summed &summed) {
                                       if (generation != m_generation || summed.error.failed())
                                           return;
                                       m_sides[i].sums = summed.sums;
                                       m_sides[i].summed = true;
                                       if (m_sides[0].summed && m_sides[1].summed)
                                           compare();
                                   })
                               .token;
    }
}

void SyncSession::compare() {
    // Checksums still being worked out for a comparison no longer wanted stop.
    stop();
    const int generation = m_generation;
    setPhase(Comparing);
    const Side &a = from(), &b = to();
    SyncOptions options = m_options;
    options.checksums = m_options.checksums && checksumsAvailable();
    options.destKeepsTimes = capabilitiesOf(b).has(Capabilities::SetModifiedTime);
    QtConcurrent::run([fromTree = a.tree, toTree = b.tree, options, fromSums = a.sums, toSums = b.sums] {
        return compareTrees(fromTree, toTree, options, fromSums, toSums);
    }).then(this, [this, generation](const SyncPlan &plan) {
        if (generation != m_generation)
            return;
        m_ticker.stop();
        beginResetModel();
        m_plan = plan;
        endResetModel();
        setPhase(Ready);
        emit planChanged();
        emit ticksChanged();
    });
}

void SyncSession::toggle(int row) {
    if (row < 0 || row >= int(m_plan.items.size()) || m_plan.items[row].kind == SyncItem::Clash)
        return;
    SyncItem &item = m_plan.items[row];
    item.ticked = !item.ticked;
    const bool ticked = item.ticked;
    if (item.kind == SyncItem::New) {
        // A new folder takes what is in it along; what is in it needs it.
        const QString inside = item.path + QLatin1Char('/');
        for (SyncItem &other : m_plan.items) {
            if (other.kind != SyncItem::New)
                continue;
            if (item.folder && other.path.startsWith(inside))
                other.ticked = ticked;
            else if (ticked && other.folder && item.path.startsWith(other.path + QLatin1Char('/')))
                other.ticked = true;
        }
    }
    emit dataChanged(index(0), index(int(m_plan.items.size()) - 1), {TickedRole});
    emit ticksChanged();
}

void SyncSession::tickAll(bool ticked) {
    for (SyncItem &item : m_plan.items)
        if (item.kind != SyncItem::Clash)
            item.ticked = ticked;
    if (!m_plan.items.isEmpty())
        emit dataChanged(index(0), index(int(m_plan.items.size()) - 1), {TickedRole});
    emit ticksChanged();
}

void SyncSession::start() {
    if (m_phase != Ready || (sends() == 0 && deletions() == 0))
        return;
    const Side source = from(), dest = to();
    Connection *connection = m_hooks.connection(dest.source);
    if (!connection)
        return;
    QList<TransferEngine::Copy> copies;
    for (const SyncItem &item : std::as_const(m_plan.items)) {
        if (!sent(item) || item.folder)
            continue;
        TransferEngine::Copy copy;
        copy.path = item.path;
        copy.size = item.from.size;
        // A changed file replaces only what was listed.
        if (item.kind == SyncItem::Changed)
            copy.replacing = item.to;
        copies << copy;
    }
    const SyncPlan plan = m_plan;
    const bool trash = this->trash();
    const QString name = toName();
    const QString root = dest.path;
    connection->run<SyncPrepared>(
        this, [root, plan](FileSystem &fs, const CancelToken &token, RequestId) { return prepareDestination(fs, root, plan, token); },
        [this, copies, source, dest, trash, name](RequestId, const SyncPrepared &prepared) {
            m_hooks.changed(dest.source, dest.path);
            QStringList said;
            if (prepared.removed > 0)
                said << (trash ? tr("Moved %Ln items in %1 to the trash.", "", prepared.removed).arg(name)
                               : tr("Deleted %Ln items from %1.", "", prepared.removed).arg(name));
            if (!prepared.changed.isEmpty())
                said << tr("%Ln items changed after Airlift listed them, so they were kept.", "", int(prepared.changed.size()));
            if (prepared.error.failed())
                said << prepared.error.message;
            if (!said.isEmpty()) {
                QStringList detail;
                for (const QString &path : prepared.changed)
                    detail << FileEntry::visibleName(path);
                if (!prepared.error.detail.isEmpty())
                    detail << prepared.error.detail;
                emit notice(said.join(QLatin1Char(' ')), prepared.error.failed() || !prepared.changed.isEmpty(), detail.join(QLatin1Char('\n')));
            }
            m_hooks.send(source.source, source.path, copies, dest.source, dest.path);
        });
    close();
}
