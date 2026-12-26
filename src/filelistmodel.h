#pragma once

#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QSet>
#include <optional>

#include "fileentry.h"

struct SortOrder {
    enum Field { Name, Size, Modified };
    Field field = Name;
    bool descending = false;
    bool operator==(const SortOrder &other) const { return field == other.field && descending == other.descending; }
};

// A row on its way into the folder a pane shows: it is listed at once, in
// its sorted place, and fills as the bytes land (brief, section 4).
struct Arrival {
    QString name;
    qint64 size = 0;
    double progress = 0;
    bool folder = false;
    // Landed and checked: the row settles to full strength.
    bool done = false;
};

// The rows of one pane: a folder's entries, folders first, in natural order
// ("file2" before "file10"), less hidden files and those the filter leaves
// out. Sorting and diffing run on the thread pool, since a folder may hold
// 50,000 entries. A refresh of the same folder changes rows in place
// (removed, inserted, updated), so the view keeps its scroll position and
// the selection; marks are kept by name.
class FileListModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    // Everything in the folder, hidden and filtered-out entries included.
    Q_PROPERTY(int total READ total NOTIFY countChanged)
    Q_PROPERTY(int hiddenCount READ hiddenCount NOTIFY countChanged)
    Q_PROPERTY(int markedCount READ markedCount NOTIFY marksChanged)
    // True until the latest listing, sort or filter has been applied.
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    enum Role {
        NameRole = Qt::UserRole + 1,
        DisplayNameRole,
        SizeRole,
        ModifiedRole,
        FolderRole,
        IconRole,
        MarkedRole,
        ArrivingRole,
        ProgressRole,
        ArrivedRole,
    };

    explicit FileListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_rows.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int total() const { return int(m_all.size()); }
    int hiddenCount() const { return m_hiddenCount; }
    int markedCount() const { return int(m_marked.size()); }
    const FileEntry &at(int row) const { return m_rows.at(row); }
    // The whole folder as last applied, sorted.
    const FileEntries &entries() const { return m_all; }
    // The row showing this name, or -1.
    Q_INVOKABLE int find(const QString &name) const;
    Q_INVOKABLE QString nameAt(int row) const { return row >= 0 && row < m_rows.size() ? m_rows[row].name : QString(); }
    Q_INVOKABLE bool isFolder(int row) const { return row >= 0 && row < m_rows.size() && m_rows[row].isFolder(); }
    Q_INVOKABLE double sizeAt(int row) const { return row >= 0 && row < m_rows.size() ? double(m_rows[row].size) : 0; }
    // Permission bits (07777), for the permissions dialog.
    Q_INVOKABLE int modeAt(int row) const { return row >= 0 && row < m_rows.size() ? int(m_rows[row].mode) : 0; }

    // A new listing. `refresh` says it is the folder already shown, so rows
    // change in place; otherwise the model is reset.
    void setEntries(FileEntries entries, bool refresh);
    // The rows arriving here. A new or finished one changes the rows (a
    // refresh never drops one still arriving); progress only repaints.
    void setArrivals(const QList<Arrival> &arrivals);
    void clear();
    SortOrder sortOrder() const { return m_order; }
    void setSortOrder(SortOrder order);
    QString filter() const { return m_filter; }
    void setFilter(const QString &filter);
    void setShowHidden(bool show);
    bool busy() const { return m_busy; }

    bool isMarked(int row) const { return row >= 0 && row < m_rows.size() && m_marked.contains(m_rows[row].name); }
    void setMarked(int row, bool marked);
    void markAll();
    void clearMarks();
    QStringList markedNames() const;

    // Sorted, folders first; runs anywhere (the tests call it directly).
    static FileEntries sorted(FileEntries entries, SortOrder order);

signals:
    void countChanged();
    void marksChanged();
    void busyChanged();
    // A listing, sort or filter has been applied; `reset` when the rows
    // were replaced rather than changed in place.
    void applied(bool reset);

private:
    struct Change {
        bool reset = true;
        FileEntries all, rows;
        int hiddenCount = 0;
        // In the old rows' numbering, last first; then insertions in the new
        // rows' numbering, first first; then rows whose details changed.
        QVector<QPair<int, int>> removals, insertions;
        QVector<int> changed;
    };
    static Change compute(FileEntries entries, bool sort, SortOrder order, const QString &filter, bool showHidden,
                          std::optional<FileEntries> old);
    static bool shown(const FileEntry &entry, const QString &filter, bool showHidden);
    void launch(FileEntries entries, bool sort, bool refresh);
    void apply(const Change &change);
    void pruneMarks();

    // The listing as the file system gave it, before arrivals join it.
    FileEntries withArrivals(FileEntries entries) const;
    FileEntries m_listing;
    bool m_listed = false;
    QHash<QString, Arrival> m_arrivals;
    FileEntries m_all, m_rows;
    int m_hiddenCount = 0;
    SortOrder m_order;
    QString m_filter;
    bool m_showHidden = false;
    QSet<QString> m_marked;

    // The listing waiting to be applied, kept so a filter or sort change
    // meanwhile starts it again with the new settings rather than losing it.
    struct Pending {
        FileEntries entries;
        bool sort = true;
        bool refresh = false;
    };
    std::optional<Pending> m_pending;
    QFutureWatcher<Change> m_watcher;
    int m_generation = 0;
    bool m_busy = false;
    void setBusy(bool busy) {
        if (busy != m_busy) {
            m_busy = busy;
            emit busyChanged();
        }
    }
};
