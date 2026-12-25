#include "serverlibrary.h"

#include <QUuid>

ServerLibrary::ServerLibrary(SshSettings settings, std::shared_ptr<SecretStore> secrets, QObject *parent)
    : QObject(parent), m_settings(std::move(settings)), m_secrets(std::move(secrets)) {
    m_secretsThread.setMaxThreadCount(1);
    if (auto *keyring = dynamic_cast<KeyringSecretStore *>(m_secrets.get()))
        keyring->unavailable = [this] { QMetaObject::invokeMethod(this, &ServerLibrary::keyringMissing, Qt::QueuedConnection); };
}

ServerLibrary::~ServerLibrary() {
    // Connections first: a worker waiting on a question stops when its
    // request is cancelled, then the threads end.
    m_connections.clear();
    m_secretsThread.waitForDone();
}

const Server *ServerLibrary::find(const QString &id) const {
    for (const QList<Server> *list : {&m_servers, &m_visitors})
        for (const Server &server : *list)
            if (server.id == id)
                return &server;
    return nullptr;
}

QString ServerLibrary::visitorFor(const Server &wanted) {
    for (const QList<Server> *list : {&m_servers, &m_visitors})
        for (const Server &server : *list)
            if (server.host == wanted.host && (wanted.user.isEmpty() || server.user == wanted.user)
                && (wanted.port == 0 || server.port == wanted.port))
                return server.id;
    Server visitor = wanted;
    visitor.id = QStringLiteral("visitor-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_visitors << visitor;
    return visitor.id;
}

Connection::Factory ServerLibrary::factory(const QString &id) const {
    const Server *server = find(id);
    if (!server)
        return {};
    const Server copy = *server;
    const SshSettings settings = m_settings;
    Prompter *prompter = const_cast<Prompter *>(&m_prompter);
    SecretStore *secrets = m_secrets.get();
    return [copy, settings, prompter, secrets] { return std::make_unique<SftpFileSystem>(copy, settings, prompter, secrets); };
}

Connection *ServerLibrary::connection(const QString &id) {
    if (auto found = m_connections.find(id); found != m_connections.end())
        return found->second.get();
    Connection::Factory make = factory(id);
    if (!make)
        return nullptr;
    auto connection = std::make_unique<Connection>(std::move(make), QStringLiteral("airlift-") + id.left(8));
    QObject::connect(connection.get(), &Connection::stateChanged, this, &ServerLibrary::connectionsChanged);
    Connection *made = connection.get();
    m_connections.emplace(id, std::move(connection));
    return made;
}

bool ServerLibrary::connected(const QString &id) const {
    const auto found = m_connections.find(id);
    return found != m_connections.end() && found->second->connected();
}

QString ServerLibrary::save(Server server) {
    server.host = server.host.trimmed();
    server.name = server.name.trimmed();
    server.folder = server.folder.trimmed();
    server.user = server.user.trimmed();
    if (server.id.isEmpty())
        server.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto existing = std::find_if(m_servers.begin(), m_servers.end(), [&](const Server &s) { return s.id == server.id; });
    if (existing == m_servers.end()) {
        m_servers << server;
    } else {
        *existing = server;
        // A new address or way to sign in takes a new connection.
        close(server.id);
    }
    emit changed();
    return server.id;
}

void ServerLibrary::remove(const QString &id) {
    const Server *server = find(id);
    if (!server)
        return;
    forgetSecret(server->passwordAccount());
    m_servers.removeIf([&](const Server &s) { return s.id == id; });
    m_visitors.removeIf([&](const Server &s) { return s.id == id; });
    close(id);
    emit changed();
}

void ServerLibrary::disconnect(const QString &id) {
    close(id);
}

// Panes let go of the connection before it is freed. Freeing it cancels
// and interrupts what it is doing, and waits for its thread.
void ServerLibrary::close(const QString &id) {
    auto found = m_connections.find(id);
    if (found == m_connections.end()) {
        emit sourceChanged(id);
        return;
    }
    std::unique_ptr<Connection> old = std::move(found->second);
    m_connections.erase(found);
    emit sourceChanged(id);
    old.reset();
    emit connectionsChanged();
}

void ServerLibrary::storeSecret(const QString &account, const QString &label, const QString &secret) {
    std::shared_ptr<SecretStore> secrets = m_secrets;
    m_secretsThread.start([secrets, account, label, secret] { secrets->store(account, label, secret); });
}

void ServerLibrary::forgetSecret(const QString &account) {
    std::shared_ptr<SecretStore> secrets = m_secrets;
    m_secretsThread.start([secrets, account] { secrets->remove(account); });
}

QJsonArray ServerLibrary::toJson() const {
    QJsonArray servers;
    for (const Server &server : m_servers)
        servers << server.toJson();
    return servers;
}

void ServerLibrary::load(const QJsonArray &servers) {
    m_servers.clear();
    for (const QJsonValue &value : servers) {
        const Server server = Server::fromJson(value.toObject());
        if (!server.id.isEmpty() && !server.host.isEmpty())
            m_servers << server;
    }
    emit changed();
}
