#pragma once

#include <QFileSystemWatcher>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <optional>

#include "connection.h"
#include "filelistmodel.h"

// One file pane: the folder it shows, on the local disk or a server (its
// source), its back and forward history, the listing on its way, and the
// row the keyboard is on. A folder already seen shows at once from a small
// cache while it is listed again; the fresh listing then changes the rows
// in place. Only the latest listing counts: leaving a folder cancels its
// listing, and a late answer is dropped.
class Pane : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString path READ path NOTIFY locationChanged)
    Q_PROPERTY(QString title READ title NOTIFY locationChanged)
    // The path, a step at a time, each step {name, path}: "~", "Code", "site".
    Q_PROPERTY(QVariantList crumbs READ crumbs NOTIFY locationChanged)
    Q_PROPERTY(FileListModel *model READ model CONSTANT)
    Q_PROPERTY(int currentIndex READ currentIndex WRITE setCurrentIndex NOTIFY currentChanged)
    // A listing has taken long enough to say so.
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    // The folder has answered, or shows what it held last time; until then
    // an empty list means nothing yet, not an empty folder.
    Q_PROPERTY(bool settled READ settled NOTIFY loadingChanged)
    // Why the folder can't be shown, in plain words and the system's.
    Q_PROPERTY(bool failed READ failed NOTIFY errorChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorChanged)
    Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY errorChanged)
    Q_PROPERTY(bool canGoBack READ canGoBack NOTIFY historyChanged)
    Q_PROPERTY(bool canGoForward READ canGoForward NOTIFY historyChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(int capabilities READ capabilities NOTIFY capabilitiesChanged)
    // "" for the local disk, or the id of the server shown.
    Q_PROPERTY(QString source READ source NOTIFY locationChanged)
    Q_PROPERTY(bool remote READ remote NOTIFY locationChanged)
    // The server's name, and its protocol ("SFTP"); empty for the local disk.
    Q_PROPERTY(QString sourceName READ sourceName NOTIFY locationChanged)
    Q_PROPERTY(QString protocol READ protocol NOTIFY locationChanged)

public:
    // A place files live, as the backend knows it.
    struct Source {
        QString name, protocol;
        Connection *connection = nullptr;
    };

    // `connection` serves the local disk; `home` is the folder shown as
    // "~"; `watch` follows a local folder's changes as they happen.
    Pane(Connection *connection, const QString &home, bool watch, QObject *parent = nullptr);

    // Finds a server by id; empty once it is gone. Set by the backend.
    std::function<std::optional<Source>(const QString &id)> sources;

    QString path() const { return m_path; }
    QString title() const;
    QVariantList crumbs() const;
    FileListModel *model() { return &m_model; }
    int currentIndex() const { return m_current; }
    void setCurrentIndex(int index);
    bool loading() const { return m_loading; }
    bool settled() const { return m_settled; }
    FsError error() const { return m_error; }
    bool failed() const { return m_error.failed(); }
    QString errorMessage() const { return m_error.message; }
    QString errorDetail() const { return m_error.detail; }
    bool canGoBack() const { return !m_back.isEmpty(); }
    bool canGoForward() const { return !m_forward.isEmpty(); }
    QString filter() const { return m_model.filter(); }
    void setFilter(const QString &filter);
    int capabilities() const { return m_connection->capabilities().flags; }
    Connection *connection() const { return m_connection; }
    QString source() const { return m_source; }
    bool remote() const { return !m_source.isEmpty(); }
    QString sourceName() const { return m_sourceName; }
    QString protocol() const { return m_protocol; }
    QString home() const { return remote() ? m_connection->home() : m_home; }

    // A folder in the source shown.
    Q_INVOKABLE void open(const QString &path);
    // A folder in another source ("" for the local disk); a server with no
    // path opens at its user's home there.
    Q_INVOKABLE void openSource(const QString &source, const QString &path = {});
    // The server shown was changed or let go of: picks up its new
    // connection, or goes home to the local disk if it is gone.
    void refreshSource(const QString &source);
    // A folder opens; false for a file, which the window opens in its app.
    Q_INVOKABLE bool openRow(int row);
    Q_INVOKABLE void up();
    Q_INVOKABLE void back();
    Q_INVOKABLE void forward();
    Q_INVOKABLE void reload();
    Q_INVOKABLE void step(int delta);
    // Marks the row the keyboard is on and moves, marking as it goes.
    Q_INVOKABLE void extend(int delta);
    Q_INVOKABLE void toggleMark(int row);
    // Marks every row, or none if all are marked already.
    Q_INVOKABLE void toggleMarkAll();
    Q_INVOKABLE void clearMarks() { m_model.clearMarks(); }
    // Marks every row from the one the keyboard is on to `row` (Shift+click).
    Q_INVOKABLE void markTo(int row);
    // What an action applies to: the marked names, or else the current row's.
    Q_INVOKABLE QStringList selection() const;
    Q_INVOKABLE QString pathOf(const QString &name) const { return Paths::join(m_path, name); }
    // Puts the keyboard on this name once the listing shows it.
    void select(const QString &name);

    void setShowHidden(bool show) { m_model.setShowHidden(show); }
    void setSortOrder(SortOrder order) { m_model.setSortOrder(order); }

signals:
    void locationChanged();
    void currentChanged();
    void loadingChanged();
    void errorChanged();
    void historyChanged();
    void filterChanged();
    void capabilitiesChanged();

private:
    // Its folders are folders (not a bucket's keys), so a path can be tidied.
    bool realFolders(const QString &source) const;
    struct Location {
        QString source, path;
        bool operator==(const Location &other) const { return source == other.source && path == other.path; }
    };
    void go(const Location &location, const QString &select);
    void push();
    bool useSource(const QString &source);
    void findHome();
    void request();
    void setLoading(bool loading, bool settled);
    void setError(const FsError &error);
    void watch();

    Connection *m_local;
    Connection *m_connection;
    QMetaObject::Connection m_capabilitiesHook;
    QString m_source, m_sourceName, m_protocol;
    QString m_home;
    bool m_watching;
    QString m_path;
    // The folder whose rows the model holds, so a listing of it again
    // changes them in place.
    QString m_shownPath;
    FileListModel m_model;
    int m_current = -1;
    QString m_currentName;
    // A name to put the keyboard on when it appears.
    QString m_wanted;
    bool m_loading = false;
    bool m_settled = false;
    FsError m_error;
    QList<Location> m_back, m_forward;

    Connection::Request m_request;
    FileEntries m_incoming;
    // A slow listing shows what has arrived so far, now and then.
    QTimer m_partial;
    QTimer m_slow;
    // Recent folders' listings, newest last, by source and path.
    QList<QPair<Location, FileEntries>> m_cache;
    QFileSystemWatcher m_watcher;
    QTimer m_changed;
};
