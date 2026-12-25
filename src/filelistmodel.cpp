#include "filelistmodel.h"

#include <QCollator>
#include <QDateTime>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <numeric>

FileListModel::FileListModel(QObject *parent) : QAbstractListModel(parent) {
    connect(&m_watcher, &QFutureWatcher<Change>::finished, this, [this] {
        // A result started before the latest change is superseded.
        if (m_watcher.future().isValid() && m_watcher.property("generation").toInt() == m_generation) {
            m_pending.reset();
            apply(m_watcher.result());
            setBusy(false);
        }
    });
}

QHash<int, QByteArray> FileListModel::roleNames() const {
    return {{NameRole, "name"},       {DisplayNameRole, "displayName"}, {SizeRole, "size"},
            {ModifiedRole, "modified"}, {FolderRole, "folder"},         {IconRole, "icon"},
            {MarkedRole, "marked"},   {ArrivingRole, "arriving"},       {ProgressRole, "progress"},
            {ArrivedRole, "arrived"}};
}

QVariant FileListModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= m_rows.size())
        return {};
    const FileEntry &entry = m_rows.at(index.row());
    switch (role) {
    case NameRole: return entry.name;
    case DisplayNameRole: return FileEntry::visibleName(entry.name);
    case SizeRole: return double(entry.size);
    case ModifiedRole: return double(entry.modified);
    case FolderRole: return entry.isFolder();
    case IconRole:
        return entry.type == FileEntry::Link ? (entry.linkToFolder ? QStringLiteral("folderLink") : QStringLiteral("fileLink"))
             : entry.isFolder() ? QStringLiteral("folder")
                                : QStringLiteral("file");
    case MarkedRole: return m_marked.contains(entry.name);
    case ArrivingRole: return m_arrivals.contains(entry.name) && !m_arrivals.value(entry.name).done;
    case ProgressRole: return m_arrivals.value(entry.name).progress;
    case ArrivedRole: return m_arrivals.value(entry.name).done;
    }
    return {};
}

int FileListModel::find(const QString &name) const {
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows[i].name == name)
            return i;
    return -1;
}

FileEntries FileListModel::sorted(FileEntries entries, SortOrder order) {
    // Each call makes its own collator: they may not be shared between
    // threads. The C locale collates by code point, capitals first, which
    // no one wants in a file list, so it collates as English instead.
    QLocale locale;
    if (locale.language() == QLocale::C)
        locale = QLocale(QLocale::English);
    QCollator collator(locale);
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::vector<QCollatorSortKey> keys;
    keys.reserve(entries.size());
    for (const FileEntry &entry : std::as_const(entries))
        keys.push_back(collator.sortKey(entry.name));

    std::vector<int> order_(entries.size());
    std::iota(order_.begin(), order_.end(), 0);
    const auto byName = [&](int a, int b) {
        const int c = keys[a].compare(keys[b]);
        // Names the collator calls equal ("a" and "A") still sort the same way every time.
        return c != 0 ? c < 0 : entries[a].name < entries[b].name;
    };
    std::sort(order_.begin(), order_.end(), [&](int a, int b) {
        const FileEntry &x = entries[a], &y = entries[b];
        // Folders first, whichever way the rest goes.
        if (x.isFolder() != y.isFolder())
            return x.isFolder();
        bool less = false, equal = true;
        if (order.field == SortOrder::Size && !x.isFolder() && x.size != y.size) {
            less = x.size < y.size;
            equal = false;
        } else if (order.field == SortOrder::Modified && x.modified != y.modified) {
            less = x.modified < y.modified;
            equal = false;
        }
        // Only a sort by name reverses names; otherwise ties, such as
        // folders by size, stay in name order.
        if (equal)
            return order.descending && order.field == SortOrder::Name ? byName(b, a) : byName(a, b);
        return order.descending ? !less : less;
    });

    FileEntries result;
    result.reserve(entries.size());
    for (int i : order_)
        result.append(std::move(entries[i]));
    return result;
}

bool FileListModel::shown(const FileEntry &entry, const QString &filter, bool showHidden) {
    return (showHidden || !entry.hidden()) && (filter.isEmpty() || entry.name.contains(filter, Qt::CaseInsensitive));
}

FileListModel::Change FileListModel::compute(FileEntries entries, bool sort, SortOrder order, const QString &filter,
                                             bool showHidden, std::optional<FileEntries> old) {
    Change change;
    change.all = sort ? sorted(std::move(entries), order) : std::move(entries);
    change.rows.reserve(change.all.size());
    for (const FileEntry &entry : std::as_const(change.all)) {
        if (entry.hidden())
            ++change.hiddenCount;
        if (shown(entry, filter, showHidden))
            change.rows.append(entry);
    }
    if (!old)
        return change;

    // Rows that stay keep their order relative to each other, as long as
    // what they sort by is unchanged; any other row is removed, and put
    // back where it now belongs.
    const FileEntries &before = *old;
    const FileEntries &after = change.rows;
    QHash<QString, int> index;
    index.reserve(after.size());
    for (int i = 0; i < after.size(); ++i)
        index.insert(after[i].name, i);
    const auto samePlace = [&](const FileEntry &a, const FileEntry &b) {
        return a.isFolder() == b.isFolder() && (order.field != SortOrder::Size || a.size == b.size)
            && (order.field != SortOrder::Modified || a.modified == b.modified);
    };
    QVector<int> kept; // new index of each old row that stays, in old order
    QVector<bool> stays(before.size(), false);
    for (int i = 0; i < before.size(); ++i) {
        const int j = index.value(before[i].name, -1);
        if (j >= 0 && samePlace(before[i], after[j]) && (kept.isEmpty() || j > kept.last())) {
            stays[i] = true;
            kept.append(j);
        }
    }
    for (int i = int(before.size()) - 1; i >= 0; --i) {
        if (stays[i])
            continue;
        int first = i;
        while (first > 0 && !stays[first - 1])
            --first;
        change.removals.append({first, i});
        i = first;
    }
    int k = 0;
    for (int j = 0; j < after.size(); ++j) {
        if (k < kept.size() && kept[k] == j) {
            ++k;
            continue;
        }
        int last = j;
        while (last + 1 < after.size() && !(k < kept.size() && kept[k] == last + 1))
            ++last;
        change.insertions.append({j, last});
        j = last;
    }
    // Details of the rows that stayed, compared old against new.
    k = 0;
    for (int i = 0; i < before.size(); ++i) {
        if (!stays[i])
            continue;
        const int j = kept[k++];
        if (!before[i].sameAs(after[j]))
            change.changed.append(j);
    }
    // A change to most of the folder is cheaper, and no worse to look at,
    // as one reset.
    const qsizetype moved = before.size() - kept.size() + after.size() - kept.size();
    change.reset = moved > 64 && moved * 5 > std::max(before.size(), after.size());
    return change;
}

void FileListModel::launch(FileEntries entries, bool sort, bool refresh) {
    m_pending = Pending{entries, sort, refresh};
    const int generation = ++m_generation;
    std::optional<FileEntries> old;
    if (refresh)
        old = m_rows;
    m_watcher.setProperty("generation", generation);
    setBusy(true);
    m_watcher.setFuture(QtConcurrent::run(&FileListModel::compute, std::move(entries), sort, m_order, m_filter,
                                          m_showHidden, std::move(old)));
}

void FileListModel::setEntries(FileEntries entries, bool refresh) {
    m_listing = entries;
    m_listed = true;
    launch(withArrivals(std::move(entries)), true, refresh && !m_all.isEmpty());
}

// The listing with each arrival in it: a new name is added, and the hidden
// partial it is being written through is left out.
FileEntries FileListModel::withArrivals(FileEntries entries) const {
    if (m_arrivals.isEmpty())
        return entries;
    QSet<QString> missing(m_arrivals.keyBegin(), m_arrivals.keyEnd());
    entries.removeIf([&](const FileEntry &entry) {
        missing.remove(entry.name);
        if (!entry.name.endsWith(QLatin1String(".airlift-part")))
            return false;
        for (auto it = m_arrivals.cbegin(); it != m_arrivals.cend(); ++it)
            if (entry.name.startsWith(QLatin1Char('.') + it.key().left(32)))
                return true;
        return false;
    });
    for (const QString &name : std::as_const(missing)) {
        const Arrival &arrival = m_arrivals[name];
        FileEntry entry;
        entry.name = name;
        entry.size = arrival.size;
        entry.type = arrival.folder ? FileEntry::Folder : FileEntry::File;
        entry.modified = QDateTime::currentMSecsSinceEpoch();
        entries << entry;
    }
    return entries;
}

void FileListModel::setArrivals(const QList<Arrival> &arrivals) {
    QHash<QString, Arrival> next;
    for (const Arrival &arrival : arrivals)
        next.insert(arrival.name, arrival);
    const QSet<QString> before(m_arrivals.keyBegin(), m_arrivals.keyEnd()), after(next.keyBegin(), next.keyEnd());
    QSet<QString> touched = before;
    touched.unite(after);
    m_arrivals = next;
    if (before != after && m_listed)
        launch(withArrivals(m_listing), true, !m_all.isEmpty());
    for (const QString &name : std::as_const(touched)) {
        const int row = find(name);
        if (row >= 0)
            emit dataChanged(index(row), index(row), {ArrivingRole, ProgressRole, ArrivedRole});
    }
}

void FileListModel::clear() {
    ++m_generation;
    m_pending.reset();
    m_listing.clear();
    m_listed = false;
    setBusy(false);
    beginResetModel();
    m_all.clear();
    m_rows.clear();
    m_hiddenCount = 0;
    endResetModel();
    m_marked.clear();
    emit countChanged();
    emit marksChanged();
}

void FileListModel::setSortOrder(SortOrder order) {
    if (order == m_order)
        return;
    m_order = order;
    if (m_pending)
        launch(m_pending->entries, true, m_pending->refresh);
    else
        launch(m_all, true, false);
}

void FileListModel::setFilter(const QString &filter) {
    if (filter == m_filter)
        return;
    m_filter = filter;
    // A listing on its way picks the filter up; otherwise the sorted rows
    // are filtered again here, a quick pass even for 50,000.
    if (m_pending) {
        launch(m_pending->entries, m_pending->sort, m_pending->refresh);
        return;
    }
    Change change = compute(m_all, false, m_order, m_filter, m_showHidden, std::nullopt);
    apply(change);
}

void FileListModel::setShowHidden(bool show) {
    if (show == m_showHidden)
        return;
    m_showHidden = show;
    if (m_pending) {
        launch(m_pending->entries, m_pending->sort, m_pending->refresh);
        return;
    }
    // In place, so the rows already shown stay where they are.
    if (!m_all.isEmpty())
        apply(compute(m_all, false, m_order, m_filter, m_showHidden, m_rows));
}

void FileListModel::apply(const Change &change) {
    const bool counted = m_all.size() != change.all.size() || m_hiddenCount != change.hiddenCount;
    if (change.reset) {
        beginResetModel();
        m_all = change.all;
        m_rows = change.rows;
        m_hiddenCount = change.hiddenCount;
        endResetModel();
    } else {
        m_all = change.all;
        m_hiddenCount = change.hiddenCount;
        for (const auto &[first, last] : change.removals) {
            beginRemoveRows({}, first, last);
            m_rows.remove(first, last - first + 1);
            endRemoveRows();
        }
        for (const auto &[first, last] : change.insertions) {
            beginInsertRows({}, first, last);
            m_rows.insert(first, last - first + 1, FileEntry());
            for (int j = first; j <= last; ++j)
                m_rows[j] = change.rows[j];
            endInsertRows();
        }
        for (int j : change.changed) {
            m_rows[j] = change.rows[j];
            emit dataChanged(index(j), index(j));
        }
        Q_ASSERT(m_rows.size() == change.rows.size());
    }
    pruneMarks();
    if (counted || change.reset || !change.removals.isEmpty() || !change.insertions.isEmpty())
        emit countChanged();
    emit applied(change.reset);
}

void FileListModel::pruneMarks() {
    if (m_marked.isEmpty())
        return;
    QSet<QString> present;
    for (const FileEntry &entry : std::as_const(m_rows))
        if (m_marked.contains(entry.name))
            present.insert(entry.name);
    if (present.size() != m_marked.size()) {
        m_marked = present;
        emit marksChanged();
        if (!m_rows.isEmpty())
            emit dataChanged(index(0), index(int(m_rows.size()) - 1), {MarkedRole});
    }
}

void FileListModel::setMarked(int row, bool marked) {
    if (row < 0 || row >= m_rows.size() || m_marked.contains(m_rows[row].name) == marked)
        return;
    if (marked)
        m_marked.insert(m_rows[row].name);
    else
        m_marked.remove(m_rows[row].name);
    emit dataChanged(index(row), index(row), {MarkedRole});
    emit marksChanged();
}

void FileListModel::markAll() {
    for (const FileEntry &entry : std::as_const(m_rows))
        m_marked.insert(entry.name);
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1), {MarkedRole});
    emit marksChanged();
}

void FileListModel::clearMarks() {
    if (m_marked.isEmpty())
        return;
    m_marked.clear();
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1), {MarkedRole});
    emit marksChanged();
}

QStringList FileListModel::markedNames() const {
    QStringList names;
    for (const FileEntry &entry : std::as_const(m_rows))
        if (m_marked.contains(entry.name))
            names << entry.name;
    return names;
}
