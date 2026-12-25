#pragma once

#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <functional>

#include "connection.h"
#include "pane.h"

// The app's state and every action, exposed to QML as `backend`: the two
// panes, the places in the sidebar, the settings, and the file actions,
// with Z to undo the last rename or trash for a few seconds. Every action
// reports how it went through notice() or answered(), never silently.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(Pane *left READ left CONSTANT)
    Q_PROPERTY(Pane *right READ right CONSTANT)
    // Each {name, path, icon}.
    Q_PROPERTY(QVariantList places READ places NOTIFY placesChanged)
    Q_PROPERTY(bool showHidden READ showHidden WRITE setShowHidden NOTIFY showHiddenChanged)
    Q_PROPERTY(int sortField READ sortField NOTIFY sortChanged)
    Q_PROPERTY(bool sortDescending READ sortDescending NOTIFY sortChanged)
    // The share of the two panes' width the left one takes.
    Q_PROPERTY(double divider READ divider WRITE setDivider NOTIFY dividerChanged)
    Q_PROPERTY(bool undoable READ undoable NOTIFY undoableChanged)

public:
    // Where settings and state are kept, and the folder shown as "~"; the
    // tests pass their own.
    struct Folders {
        QString config, state, home;
    };
    explicit Backend(Folders folders = {}, QObject *parent = nullptr);
    ~Backend() override;

    Pane *left() { return m_left; }
    Pane *right() { return m_right; }
    Pane *pane(int side) { return side == 1 ? m_right : m_left; }
    QVariantList places() const;
    bool showHidden() const { return m_showHidden; }
    void setShowHidden(bool show);
    int sortField() const { return m_sort.field; }
    bool sortDescending() const { return m_sort.descending; }
    double divider() const { return m_divider; }
    void setDivider(double divider);
    bool undoable() const { return m_undo.has_value(); }

    // Opens a file in the desktop's app for it; tests put a fake here.
    std::function<bool(const QUrl &)> opener;

    Q_INVOKABLE void pin(int side);
    Q_INVOKABLE void unpin(const QString &path);
    Q_INVOKABLE bool isPinned(const QString &path) const;
    // The places, then recent folders, for Go to (Ctrl+P): each {title, detail, glyph, value}.
    Q_INVOKABLE QVariantList goToItems() const;
    Q_INVOKABLE void setSortField(int field);
    Q_INVOKABLE void setSortDescending(bool descending);

    // Each answers with answered(request, error), error empty when it worked.
    Q_INVOKABLE int rename(int side, const QString &name, const QString &newName);
    Q_INVOKABLE int makeFolder(int side, const QString &name);
    // A folder typed in (Ctrl+L): "~", "~/Code", a path from the folder
    // shown, or a file:// address. A file opens its folder with it selected.
    Q_INVOKABLE int goToPath(int side, const QString &typed);
    // Moves the names to the trash, offering Z to put them back.
    Q_INVOKABLE void trash(int side, const QStringList &names);
    Q_INVOKABLE void undo();
    // The file:// links, or the paths, of what is selected, to the clipboard.
    Q_INVOKABLE void copyLink(int side);
    Q_INVOKABLE void copyPath(int side);
    Q_INVOKABLE void copyText(const QString &text);
    Q_INVOKABLE void openFile(int side, const QString &name);
    // Answers with infoReady(request, info): {name, kind, size, modified,
    // mode, owner, group, linkTarget, path, folder}, or {error, detail}.
    Q_INVOKABLE int info(int side, const QString &name);
    // A name as it can safely be shown (FileEntry::visibleName).
    Q_INVOKABLE QString visibleName(const QString &name) const { return FileEntry::visibleName(name); }
    // "~/Code/site" for a folder in the home folder.
    Q_INVOKABLE QString displayPath(const QString &path) const;

    // What a launch was given (paths or file:// addresses), from `directory`.
    void openArguments(const QStringList &arguments, const QString &directory);

signals:
    void placesChanged();
    void showHiddenChanged();
    void sortChanged();
    void dividerChanged();
    void undoableChanged();
    // A line at the foot of the window; `detail` is the raw message behind
    // Show details, if any.
    void notice(const QString &text, bool error, const QString &detail);
    void undoOffered(const QString &text);
    void answered(int request, const QString &error);
    void infoReady(int request, const QVariantMap &info);
    // A launch asked to show this folder, in the pane with the keyboard.
    void openRequested(const QString &path);

private:
    struct Place {
        QString name, path;
    };
    struct Undo {
        enum Kind { Rename, Trash } kind;
        // Where each item is now, and where it was.
        QList<QPair<QString, QString>> moves;
        QString folder;
    };

    QString expand(const QString &typed, const QString &base) const;
    int refuse(const FsError &error);
    void offerUndo(Undo undo, const QString &text);
    void loadConfig();
    void saveConfig();
    void saveState();
    bool writePrivate(const QString &path, const QJsonObject &object) const;

    Folders m_folders;
    Connection m_local;
    Pane *m_left = nullptr;
    Pane *m_right = nullptr;
    QList<Place> m_places;
    QStringList m_recent;
    bool m_showHidden = false;
    SortOrder m_sort;
    double m_divider = 0.5;
    std::optional<Undo> m_undo;
    QTimer m_undoExpiry;
    QTimer m_stateSave;
};
