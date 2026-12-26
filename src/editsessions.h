#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QTimer>
#include <functional>
#include <map>
#include <memory>

#include "connection.h"
#include "transfer.h"

// Edit on save (E): a server's file is downloaded into a private folder
// and opened in the desktop's editor; each save, including one that
// replaces the file rather than writing into it, is sent back a moment
// after the last write, through the transfer engine, so browsing that
// server isn't held up while it goes. If the server's copy changed since
// Airlift last read or wrote it, Airlift asks before writing over it.
// Uploads of one file never overlap and come at least `pause` apart,
// which also keeps R2's one write a second to a key.
class EditSessions : public QObject {
    Q_OBJECT
    // A save is on its way to its server: quitting now would stop it.
    Q_PROPERTY(bool sending READ sending NOTIFY sendingChanged)
    // Where the copies are kept, for the quit question.
    Q_PROPERTY(QString folder READ folder CONSTANT)

public:
    using Done = std::function<void(const TransferOutcome &)>;
    struct Hooks {
        // The browsing connection a source's requests go to; null once gone.
        std::function<Connection *(const QString &source)> connection;
        std::function<QString(const QString &source)> label;
        // Opens the private copy in the desktop's editor.
        std::function<bool(const QString &path)> open;
        // Sends the copy at `local` to `path` on `source`, replacing only
        // `expected` when given (TransferEngine::send).
        std::function<void(const QString &local, const QString &source, const QString &path,
                           const std::optional<FileEntry> &expected, Done done)>
            send;
    };

    // Copies go in `folder`/<session>, each folder the user's alone.
    EditSessions(Hooks hooks, const QString &folder, QObject *parent = nullptr);
    // Removes the copies whose every save reached the server; a copy
    // with changes the server hasn't got is kept.
    ~EditSessions() override;

    // Downloads the file and opens it, or opens the copy already edited.
    void edit(const QString &source, const QString &path);
    // The answer to changedOnServer: write over the server's copy.
    Q_INVOKABLE void replace(int id);
    // How long after the last write a save is sent (the tests shorten it).
    void setPause(int ms) { m_pause = ms; }
    // Where a session's copy is, for the tests.
    QString copyOf(const QString &source, const QString &path) const;
    bool sending() const;
    QString folder() const { return m_folder; }

signals:
    void sendingChanged();
    void notice(const QString &text, bool error, const QString &detail);
    // The file changed on `where` since it was opened: replace it?
    void changedOnServer(int id, const QString &name, const QString &where);

private:
    struct Session {
        int id = 0;
        QString source, path, folder, local;
        // The server's copy as last read or written, to tell whether
        // anyone else changed it since.
        qint64 size = -1, modified = 0;
        QString version;
        // What the copy held when last read or sent: a save that changes
        // nothing (or an editor's swap file) sends nothing.
        QByteArray hash;
        bool busy = false, again = false;
        // Everything saved is on the server.
        bool clean = true;
        QTimer pause;
    };
    Session *find(int id) const;
    void touched(const QString &path);
    void send(Session *session, bool replace);
    void sent(int id, const QByteArray &hash, const TransferOutcome &outcome);
    void setBusy(Session *session, bool busy);
    void drop(int id);

    Hooks m_hooks;
    QString m_folder;
    int m_pause = 1000;
    int m_next = 1;
    std::map<int, std::unique_ptr<Session>> m_sessions;
    QFileSystemWatcher m_watcher;
};
