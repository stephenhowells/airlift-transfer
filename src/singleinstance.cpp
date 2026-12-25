#include "singleinstance.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QStandardPaths>

#include <unistd.h>

SingleInstance::SingleInstance(const QString &socket, QObject *parent)
    : QObject(parent), m_socket(socket.isEmpty() ? defaultSocket() : socket) {
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *client = m_server.nextPendingConnection()) {
            connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
            connect(client, &QLocalSocket::readyRead, this, [this, client] {
                if (!client->canReadLine())
                    return;
                const QJsonObject message = QJsonDocument::fromJson(client->readLine()).object();
                QStringList arguments;
                for (const QJsonValue &value : message.value("arguments").toArray())
                    arguments << value.toString();
                client->write("ok\n");
                client->flush();
                emit launched(arguments, message.value("directory").toString());
            });
        }
    });
}

// The runtime folder is the user's alone; without one, a name of the
// user's own in /tmp, reachable by them only.
QString SingleInstance::defaultSocket() {
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (!runtime.isEmpty())
        return runtime + "/airlift-transfer.socket";
    return QDir::tempPath() + QStringLiteral("/airlift-transfer-%1.socket").arg(getuid());
}

bool SingleInstance::handOver(const QStringList &arguments, const QString &directory) {
    QLocalSocket socket;
    socket.connectToServer(m_socket);
    if (!socket.waitForConnected(500))
        return false;
    const QJsonObject message{{"arguments", QJsonArray::fromStringList(arguments)}, {"directory", directory}};
    socket.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
    socket.flush();
    // Taken once the first answers; an Airlift that is stuck doesn't count.
    return socket.waitForReadyRead(2000) && socket.readLine().startsWith("ok");
}

bool SingleInstance::listen() {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    if (m_server.listen(m_socket))
        return true;
    // A socket left by an Airlift that crashed: nothing answered handOver().
    QLocalServer::removeServer(m_socket);
    return m_server.listen(m_socket);
}
