#pragma once

#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <functional>

#include "batchrename.h"
#include "connection.h"
#include "editsessions.h"
#include "syncsession.h"
#include "filepicker.h"
#include "pane.h"
#include "preview.h"
#include "serverlibrary.h"
#include "transferengine.h"

// The app's state and every action, exposed to QML as `backend`: the two
// panes, the places and servers in the sidebar, the settings, and the file
// actions, each on the connection of the pane it is for, with Z to undo
// the last rename or trash for a few seconds. Every action reports how it
// went through notice() or answered(), never silently.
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
    // Each {id, name, folder, detail, connected}.
    Q_PROPERTY(QVariantList servers READ servers NOTIFY serversChanged)
    // The places, then the servers by folder: each {kind: "place" or
    // "server", section, name, icon, path or id, connected}.
    Q_PROPERTY(QVariantList sidebarItems READ sidebarItems NOTIFY sidebarChanged)
    // Asks while a server signs in: host keys, passwords, codes.
    Q_PROPERTY(Prompter *prompter READ prompter CONSTANT)
    // The transfer queue, its strip and its list.
    Q_PROPERTY(TransferEngine *transfers READ transfers CONSTANT)
    // Files on servers being edited (E), sent back on each save.
    Q_PROPERTY(EditSessions *edits READ edits CONSTANT)
    // The sync dialog's comparison and list (S).
    Q_PROPERTY(SyncSession *sync READ sync CONSTANT)

public:
    // Where settings and state are kept, and the folder shown as "~"; the
    // tests pass their own.
    struct Folders {
        QString config, state, home, cache;
    };
    // Where SSH looks for keys and known hosts, and where secrets go; the
    // tests pass a folder of their own and a store in memory.
    struct Ssh {
        SshSettings settings;
        std::shared_ptr<SecretStore> secrets;
    };
    explicit Backend(Folders folders = {}, Ssh ssh = {}, QObject *parent = nullptr);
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
    QVariantList servers() const;
    QVariantList sidebarItems() const;
    Prompter *prompter() { return m_servers.prompter(); }
    ServerLibrary *serverLibrary() { return &m_servers; }
    TransferEngine *transfers() { return m_transfers.get(); }
    EditSessions *edits() { return m_edits.get(); }
    SyncSession *sync() { return m_sync.get(); }
    // Sends these items in a pane to the folder the other pane shows (T).
    Q_INVOKABLE void transfer(int side, const QStringList &names);
    // Files dropped on a pane from another app, or the other pane: each
    // file:// address is sent into the folder the pane shows.
    Q_INVOKABLE void dropUrls(int side, const QList<QUrl> &urls);
    // What a drag out of a local pane carries: the selection's file://
    // addresses, encoded for text/uri-list. Empty on a server.
    Q_INVOKABLE QStringList dragUrls(int side);
    // One desktop notification, for a batch that finished unwatched.
    Q_INVOKABLE void notifyDesktop(const QString &text);
    // Stops transfers, keeping them to carry on next time, and quits.
    Q_INVOKABLE void quit();

    // Opens a file in the desktop's app for it; tests put a fake here.
    std::function<bool(const QUrl &)> opener;
    // Opens a file in the desktop's editor (Omarchy's, else the app for
    // its type); tests put a fake here.
    std::function<bool(const QString &)> editor;
    // E: the selected file in the editor. A server's is downloaded to a
    // private copy, and each save is sent back.
    Q_INVOKABLE void edit(int side);

    Q_INVOKABLE void pin(int side);
    Q_INVOKABLE void unpin(const QString &path);
    Q_INVOKABLE bool isPinned(const QString &path) const;
    // The places, then recent folders, for Go to (Ctrl+P): each {title, detail, glyph, value}.
    Q_INVOKABLE QVariantList goToItems() const;
    Q_INVOKABLE void setSortField(int field);
    Q_INVOKABLE void setSortDescending(bool descending);

    // A local folder, from the sidebar or Go to, in the pane on `side`.
    Q_INVOKABLE void openPlace(int side, const QString &path);
    // What Go to picked: a place's path, or "server:<id>".
    Q_INVOKABLE void goTo(int side, const QString &value);
    Q_INVOKABLE void openServer(int side, const QString &id, const QString &path = {});
    // The Host aliases in ~/.ssh/config, for the new-server form.
    Q_INVOKABLE QStringList sshHosts() const;
    // The form's fields for a server, to edit it.
    Q_INVOKABLE QVariantMap serverForm(const QString &id) const;
    // Saves the form (a new server if it has no id): {id} when saved, or
    // {problem} saying what to fix. A password typed goes to the keyring.
    Q_INVOKABLE QVariantMap saveServer(const QVariantMap &form);
    Q_INVOKABLE void removeServer(const QString &id);
    Q_INVOKABLE void disconnectServer(const QString &id);
    // The desktop's file chooser; answers with keyFileChosen(path).
    Q_INVOKABLE void chooseKeyFile();
    // Tests put a fake here before choosing.
    void setFilePicker(std::unique_ptr<FilePicker> picker);

    // Each answers with answered(request, error), error empty when it worked.
    Q_INVOKABLE int rename(int side, const QString &name, const QString &newName);
    // F2 with several items selected: the before-and-after list for these
    // rules ({find, replace, letterCase, prefix, suffix, numberFrom}), each
    // row {from, to, changed, problem}, in the order the pane shows them.
    Q_INVOKABLE QVariantList planRenames(int side, const QStringList &names, const QVariantMap &rules);
    // Renames them as planned, with Z to undo, unless any row has a problem.
    Q_INVOKABLE void batchRename(int side, const QStringList &names, const QVariantMap &rules);
    // Compares the folder in `side`'s pane with the other pane's, for the
    // sync dialog; false (and a notice) when the two can't be synced.
    Q_INVOKABLE bool openSync(int side);
    Q_INVOKABLE int makeFolder(int side, const QString &name);
    // A folder typed in (Ctrl+L): "~", "~/Code", a path from the folder
    // shown, or a file:// address. A file opens its folder with it selected.
    // `local`: a path from this computer (a second launch), whatever the
    // pane shows.
    Q_INVOKABLE int goToPath(int side, const QString &typed, bool local = false);
    // Moves the names to the trash, offering Z to put them back.
    Q_INVOKABLE void trash(int side, const QStringList &names);
    // Deletes the names for good, where there is no trash (a server).
    Q_INVOKABLE void remove(int side, const QStringList &names);
    // Answers with answered(request, error).
    Q_INVOKABLE int setPermissions(int side, const QString &name, int mode);
    Q_INVOKABLE void undo();
    // The file:// links, or the paths, of what is selected, to the clipboard.
    // A server's sftp:// address, a file:// one here, or a bucket's link:
    // its public address, or (asked first, with linkLifetimeWanted) a
    // presigned one that lasts `seconds`.
    Q_INVOKABLE void copyLink(int side, int seconds = 0);
    // How many items are in a folder, answered with counted(): a bucket's
    // folder is renamed by copying each of them.
    Q_INVOKABLE int countItems(int side, const QString &name);
    Q_INVOKABLE void copyPath(int side);
    Q_INVOKABLE void copyText(const QString &text);
    Q_INVOKABLE void openFile(int side, const QString &name);
    // What Space shows of a file, answered with previewReady(request,
    // preview): {kind: "image", "text", "none" or "failed", name, type,
    // source (an image://preview address), text, cut, message, detail}.
    // Asking again, or endPreview(), stops the one before.
    Q_INVOKABLE int preview(int side, const QString &name);
    Q_INVOKABLE void endPreview();
    // The pictures previews show, for the QML engine, which then owns them.
    PreviewImages *takePreviewImages() { return std::exchange(m_ownedImages, nullptr); }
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
    void previewReady(int request, const QVariantMap &preview);
    void counted(int request, qint64 items, const QString &error);
    // The link will be presigned: how long should it last?
    void linkLifetimeWanted(int side);
    // A launch asked to show this folder, in the pane with the keyboard.
    void openRequested(const QString &path);
    // A launch asked to show a folder on a server (an sftp:// address).
    void serverOpenRequested(const QString &id, const QString &path);
    void serversChanged();
    void sidebarChanged();
    // As ~/… when it is in the home folder.
    void keyFileChosen(const QString &path);

private:
    static QString exactSize(qint64 size);
    struct Place {
        QString name, path;
    };
    struct Undo {
        enum Kind { Rename, Trash } kind;
        // Where each item is now, and where it was.
        QList<QPair<QString, QString>> moves;
        QString folder;
        // "" for the local disk, or the server renamed on.
        QString source;
    };

    QList<RenameRow> renamePlan(int side, const QStringList &names, const QVariantMap &rules);
    QString expand(const QString &typed, const QString &base, const QString &home) const;
    // The connection a source's requests go to; null for a server now gone.
    Connection *connectionFor(const QString &source);
    void reloadFolder(const QString &source, const QString &folder);
    int refuse(const FsError &error);
    void offerUndo(Undo undo, const QString &text);
    void loadConfig();
    void saveConfig();
    void saveState();
    bool writePrivate(const QString &path, const QJsonObject &object) const;

    Folders m_folders;
    QString m_sshConfig;
    Connection m_local;
    ServerLibrary m_servers;
    // After the servers, so it goes first: its sessions use their prompter
    // and keyring.
    std::unique_ptr<TransferEngine> m_transfers;
    std::unique_ptr<EditSessions> m_edits;
    std::unique_ptr<SyncSession> m_sync;
    QString m_syncIgnore;
    std::unique_ptr<FilePicker> m_picker;
    Pane *m_left = nullptr;
    Pane *m_right = nullptr;
    QList<Place> m_places;
    QStringList m_recent;
    bool m_showHidden = false;
    SortOrder m_sort;
    double m_divider = 0.5;
    std::optional<Undo> m_undo;
    QTimer m_undoExpiry;
    // Owned here until the engine takes it; the engine may then go first.
    QPointer<PreviewImages> m_images;
    PreviewImages *m_ownedImages = nullptr;
    Connection::Request m_preview;
    QTimer m_stateSave;
};
