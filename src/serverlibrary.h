#pragma once

#include <QJsonArray>
#include <QObject>
#include <QThreadPool>
#include <map>
#include <memory>

#include "connection.h"
#include "prompter.h"
#include "secretstore.h"
#include "server.h"
#include "sftpfilesystem.h"

// The servers the person keeps, and one browsing connection to each, made
// on first use. Transfers take sessions of their own, from factory().
// A changed or removed server's connection is replaced or closed, and
// sourceChanged() lets the panes showing it pick up the new one (or leave)
// before the old one goes.
class ServerLibrary : public QObject {
    Q_OBJECT

public:
    ServerLibrary(SshSettings settings, std::shared_ptr<SecretStore> secrets, QObject *parent = nullptr);
    ~ServerLibrary() override;

    const QList<Server> &servers() const { return m_servers; }
    const Server *find(const QString &id) const;
    // In the library, rather than a visitor from an sftp:// address.
    bool saved(const QString &id) const {
        return std::any_of(m_servers.begin(), m_servers.end(), [&](const Server &s) { return s.id == id; });
    }
    // The id of a server matching an sftp:// address: a saved one, or one
    // kept for this session only.
    QString visitorFor(const Server &server);
    // The browsing connection, made the first time it is asked for.
    Connection *connection(const QString &id);
    // Makes a session of the server's own, for a transfer's thread.
    Connection::Factory factory(const QString &id) const;
    bool connected(const QString &id) const;

    // Adds or replaces it (by id, which a new one gets here); its id.
    QString save(Server server);
    void remove(const QString &id);
    void disconnect(const QString &id);

    Prompter *prompter() { return &m_prompter; }
    // Off the window's thread, one at a time, in order.
    void storeSecret(const QString &account, const QString &label, const QString &secret);
    // Kept in memory until a sign-in with it works, then in the keyring.
    void holdSecret(const QString &account, const QString &label, const QString &secret);
    void forgetSecret(const QString &account);

    QJsonArray toJson() const;
    void load(const QJsonArray &servers);

signals:
    // The list, or a name in it, changed.
    void changed();
    // A connection opened or closed.
    void connectionsChanged();
    // The server's connection was replaced or closed: panes showing it must
    // ask for it again, now.
    void sourceChanged(const QString &id);
    // There is no keyring, so secrets last until Airlift quits; once.
    void keyringMissing();

private:
    void close(const QString &id);
    // Changes what is kept of a server without touching its connection.
    void remember(const QString &id, const std::function<void(Server &)> &change);

    SshSettings m_settings;
    std::shared_ptr<QueuedSecretStore> m_secrets;
    // The workers ask through it, so it outlives their connections.
    Prompter m_prompter;
    QThreadPool m_secretsThread;
    QList<Server> m_servers;
    QList<Server> m_visitors;
    std::map<QString, std::unique_ptr<Connection>> m_connections;
};
