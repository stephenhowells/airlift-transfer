#include "server.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QUrl>

QString Server::address(const QString &at) const {
    QUrl url;
    url.setScheme(QStringLiteral("sftp"));
    url.setHost(host);
    if (!user.isEmpty())
        url.setUserName(user);
    if (port > 0 && port != 22)
        url.setPort(port);
    url.setPath(at.isEmpty() ? QStringLiteral("/") : at);
    return QString::fromUtf8(url.toEncoded());
}

QJsonObject Server::toJson() const {
    static const char *signIns[] = {"automatic", "keyFile", "password"};
    QJsonObject object{{"id", id}, {"name", name}, {"protocol", "sftp"}, {"host", host}, {"signIn", signIns[signIn]}};
    if (!folder.isEmpty())
        object.insert("folder", folder);
    if (port > 0)
        object.insert("port", port);
    if (!user.isEmpty())
        object.insert("user", user);
    if (!keyFile.isEmpty())
        object.insert("keyFile", keyFile);
    if (!path.isEmpty())
        object.insert("path", path);
    if (transfers != 3)
        object.insert("transfers", transfers);
    return object;
}

Server Server::fromJson(const QJsonObject &object) {
    Server server;
    server.id = object.value("id").toString();
    server.name = object.value("name").toString();
    server.folder = object.value("folder").toString();
    server.host = object.value("host").toString();
    server.port = std::clamp(object.value("port").toInt(), 0, 65535);
    server.user = object.value("user").toString();
    const QString signIn = object.value("signIn").toString();
    server.signIn = signIn == QLatin1String("keyFile") ? KeyFile : signIn == QLatin1String("password") ? Password : Automatic;
    server.keyFile = object.value("keyFile").toString();
    server.path = object.value("path").toString();
    server.transfers = std::clamp(object.value("transfers").toInt(3), 1, 10);
    return server;
}

QString Server::problem() const {
    if (host.trimmed().isEmpty())
        return tr("Type the server's address, or a host from your SSH config.");
    if (host.contains(QRegularExpression(QStringLiteral("[\\s/@]"))))
        return tr("Type just the address, such as example.com, without a user name or path.");
    if (signIn == KeyFile && keyFile.trimmed().isEmpty())
        return tr("Choose the key file to sign in with.");
    if (!path.isEmpty() && !path.startsWith('/'))
        return tr("Type the folder to start in as a full path, starting with /.");
    return {};
}

namespace {

void readHosts(const QString &file, QStringList &hosts, int depth) {
    QFile config(file);
    if (depth > 8 || !config.open(QIODevice::ReadOnly | QIODevice::Text))
        return;
    const QString sshDir = QFileInfo(file).absolutePath();
    while (!config.atEnd()) {
        const QString line = QString::fromUtf8(config.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        // "Keyword value", or "Keyword=value".
        static const QRegularExpression split(QStringLiteral("^(\\S+?)\\s*(?:=|\\s)\\s*(.*)$"));
        const auto match = split.match(line);
        if (!match.hasMatch())
            continue;
        const QString keyword = match.captured(1).toLower();
        const QStringList values = match.captured(2).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (keyword == QLatin1String("host")) {
            for (QString value : values) {
                value.remove('"');
                if (!value.contains(QRegularExpression(QStringLiteral("[*?!]"))) && !hosts.contains(value))
                    hosts << value;
            }
        } else if (keyword == QLatin1String("include")) {
            for (QString pattern : values) {
                if (pattern.startsWith(QLatin1String("~/")))
                    pattern = QDir::homePath() + pattern.mid(1);
                else if (!pattern.startsWith('/'))
                    pattern = sshDir + '/' + pattern;
                const QFileInfo info(pattern);
                const QDir folder(info.absolutePath());
                for (const QString &name : folder.entryList({info.fileName()}, QDir::Files, QDir::Name))
                    readHosts(folder.filePath(name), hosts, depth + 1);
            }
        }
    }
}

} // namespace

QStringList sshConfigHosts(const QString &file) {
    QStringList hosts;
    readHosts(file, hosts, 0);
    return hosts;
}
