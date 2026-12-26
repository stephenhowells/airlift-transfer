#include "serverlibrary.h"

#include <QPointer>
#include <QUuid>

#include "ftpfilesystem.h"
#include "s3filesystem.h"

ServerLibrary::ServerLibrary(SshSettings settings, std::shared_ptr<SecretStore> secrets, QObject *parent)
    : QObject(parent), m_settings(std::move(settings)), m_secrets(std::make_shared<QueuedSecretStore>(secrets)) {
    m_secretsThread.setMaxThreadCount(1);
    if (auto *keyring = dynamic_cast<KeyringSecretStore *>(secrets.get()))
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
            if (server.protocol == wanted.protocol && (server.protocol != Server::Ftp || server.tls == wanted.tls)
                && server.host == wanted.host && (wanted.user.isEmpty() || server.user == wanted.user)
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
    // What a session learns (a bucket's region, the bucket a scoped key was
    // given, a certificate trusted) is kept on the window's thread, without
    // a reconnect.
    QPointer<ServerLibrary> self = const_cast<ServerLibrary *>(this);
    const auto keep = [self, id = copy.id](std::function<void(Server &)> change) {
        QMetaObject::invokeMethod(self.data(), [self, id, change] {
            if (self)
                self->remember(id, change);
        }, Qt::QueuedConnection);
    };
    if (copy.protocol == Server::Ftp) {
        FtpFileSystem::Hooks hooks;
        hooks.certificateTrusted = [keep](const QString &pin, const QString &fingerprint) {
            keep([pin, fingerprint](Server &server) {
                server.pin = pin;
                server.pinFingerprint = fingerprint;
            });
        };
        return [copy, prompter, secrets, hooks] { return std::make_unique<FtpFileSystem>(copy, prompter, secrets, hooks); };
    }
    if (copy.storage()) {
        S3FileSystem::Hooks hooks;
        hooks.regionFound = [keep](const QString &bucket, const QString &region) {
            keep([bucket, region](Server &server) { server.regions.insert(bucket, region); });
        };
        hooks.bucketChosen = [keep](const QString &bucket) {
            keep([bucket](Server &server) {
                if (server.bucket.isEmpty())
                    server.bucket = bucket;
            });
        };
        return [copy, prompter, secrets, hooks] { return std::make_unique<S3FileSystem>(copy, prompter, secrets, hooks); };
    }
    return [copy, settings, prompter, secrets] { return std::make_unique<SftpFileSystem>(copy, settings, prompter, secrets); };
}

void ServerLibrary::remember(const QString &id, const std::function<void(Server &)> &change) {
    for (QList<Server> *list : {&m_servers, &m_visitors})
        for (Server &server : *list)
            if (server.id == id) {
                change(server);
                emit changed();
                return;
            }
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
    if (server->storage()) {
        forgetSecret(server->secretAccount());
        forgetSecret(server->tokenAccount());
    }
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
    std::shared_ptr<QueuedSecretStore> secrets = m_secrets;
    const int ticket = secrets->queue(account, secret);
    m_secretsThread.start([secrets, account, label, secret, ticket] {
        secrets->store(account, label, secret);
        secrets->settled(account, ticket);
    });
}

void ServerLibrary::holdSecret(const QString &account, const QString &label, const QString &secret) {
    m_secrets->hold(account, label, secret);
}

void ServerLibrary::forgetSecret(const QString &account) {
    std::shared_ptr<QueuedSecretStore> secrets = m_secrets;
    const int ticket = secrets->queue(account, std::nullopt);
    m_secretsThread.start([secrets, account, ticket] {
        secrets->remove(account);
        secrets->settled(account, ticket);
    });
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
        if (!server.id.isEmpty() && (server.storage() || !server.host.isEmpty()))
            m_servers << server;
    }
    emit changed();
}
