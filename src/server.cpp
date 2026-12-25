#include "server.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QUrl>

QString Server::address(const QString &at) const {
    QUrl url;
    // ftps:// is implicit TLS, as curl and other clients read it; explicit
    // TLS has no scheme of its own, and an ftp:// address opens with it.
    url.setScheme(protocol != Ftp ? QStringLiteral("sftp") : tls == ImplicitTls ? QStringLiteral("ftps") : QStringLiteral("ftp"));
    url.setHost(host);
    if (!user.isEmpty())
        url.setUserName(user);
    if (port > 0 && port != defaultPort())
        url.setPort(port);
    url.setPath(at.isEmpty() ? QStringLiteral("/") : at);
    return QString::fromUtf8(url.toEncoded());
}

QString Server::label() const {
    if (!name.isEmpty())
        return name;
    if (!storage())
        return host;
    if (!bucket.isEmpty())
        return bucket;
    if (protocol == R2)
        return QStringLiteral("R2");
    return endpoint.isEmpty() ? QStringLiteral("Amazon S3") : QUrl(endpointUrl()).host();
}

QString Server::protocolName() const {
    switch (protocol) {
    case S3: return QStringLiteral("S3");
    case R2: return QStringLiteral("R2");
    case Ftp: return tls == NoTls ? QStringLiteral("FTP") : QStringLiteral("FTPS");
    default: return QStringLiteral("SFTP");
    }
}

QString Server::endpointUrl() const {
    // An R2 endpoint is the account's; one set in the file (tests, or a
    // proxy in front) is used as it is.
    if (protocol == R2 && endpoint.isEmpty()) {
        const QString place = jurisdiction.isEmpty() ? QString() : QLatin1Char('.') + jurisdiction;
        return QStringLiteral("https://%1%2.r2.cloudflarestorage.com").arg(account.toLower(), place);
    }
    if (endpoint.isEmpty())
        return {};
    // An address typed without a scheme is a secure one.
    return endpoint.contains(QLatin1String("://")) ? endpoint : QStringLiteral("https://") + endpoint;
}

QString Server::signingRegion() const {
    if (protocol == R2)
        return QStringLiteral("auto");
    return region.isEmpty() ? QStringLiteral("us-east-1") : region;
}

bool takeApartR2(const QString &typed, QString &account, QString &jurisdiction, QString &bucket) {
    static const QRegularExpression id(QStringLiteral("^[0-9a-fA-F]{32}$"));
    const QString text = typed.trimmed();
    if (id.match(text).hasMatch()) {
        account = text.toLower();
        return true;
    }
    const QUrl url = QUrl::fromUserInput(text);
    static const QRegularExpression host(QStringLiteral("^([0-9a-f]{32})(?:\\.(eu|us|fedramp))?\\.r2\\.cloudflarestorage\\.com$"));
    const auto match = host.match(url.host().toLower());
    if (!url.isValid() || !match.hasMatch())
        return false;
    account = match.captured(1);
    jurisdiction = match.captured(2);
    const QString path = url.path().section(QLatin1Char('/'), 1, 1);
    if (!path.isEmpty())
        bucket = path;
    return true;
}

QJsonObject Server::toJson() const {
    static const char *signIns[] = {"automatic", "keyFile", "password"};
    static const char *protocols[] = {"sftp", "s3", "r2", "ftp"};
    static const char *tlsModes[] = {"explicit", "implicit", "none"};
    QJsonObject object{{"id", id}, {"name", name}, {"protocol", protocols[protocol]}};
    if (!folder.isEmpty())
        object.insert("folder", folder);
    if (storage()) {
        const QList<QPair<const char *, QString>> fields{{"accessKey", accessKey}, {"region", region},   {"bucket", bucket},
                                                         {"endpoint", endpoint},   {"account", account}, {"jurisdiction", jurisdiction},
                                                         {"publicUrl", publicUrl}, {"path", path}};
        for (const auto &[key, value] : fields)
            if (!value.isEmpty())
                object.insert(QLatin1String(key), value);
        if (pathStyle)
            object.insert("pathStyle", true);
        if (!regions.isEmpty()) {
            QJsonObject known;
            for (auto it = regions.begin(); it != regions.end(); ++it)
                known.insert(it.key(), it.value());
            object.insert("regions", known);
        }
        if (transfers != 6)
            object.insert("transfers", transfers);
        return object;
    }
    object.insert("host", host);
    if (protocol == Ftp) {
        object.insert("tls", tlsModes[tls]);
        if (!pin.isEmpty()) {
            object.insert("pin", pin);
            object.insert("pinFingerprint", pinFingerprint);
        }
    } else {
        object.insert("signIn", signIns[signIn]);
    }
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
    const QString protocol = object.value("protocol").toString();
    server.protocol = protocol == QLatin1String("s3")    ? S3
                    : protocol == QLatin1String("r2")  ? R2
                    : protocol == QLatin1String("ftp") ? Ftp
                                                       : Sftp;
    const QString tls = object.value("tls").toString();
    server.tls = tls == QLatin1String("implicit") ? ImplicitTls : tls == QLatin1String("none") ? NoTls : ExplicitTls;
    server.pin = object.value("pin").toString();
    server.pinFingerprint = object.value("pinFingerprint").toString();
    server.accessKey = object.value("accessKey").toString();
    server.region = object.value("region").toString();
    server.bucket = object.value("bucket").toString();
    server.endpoint = object.value("endpoint").toString();
    server.pathStyle = object.value("pathStyle").toBool();
    server.account = object.value("account").toString();
    server.jurisdiction = object.value("jurisdiction").toString();
    server.publicUrl = object.value("publicUrl").toString();
    const QJsonObject regions = object.value("regions").toObject();
    for (auto it = regions.begin(); it != regions.end(); ++it)
        server.regions.insert(it.key(), it.value().toString());
    // S3 and R2 parts go up in parallel, so they get more by default.
    server.transfers = std::clamp(object.value("transfers").toInt(server.storage() ? 6 : 3), 1, 10);
    return server;
}

QString Server::problem() const {
    if (protocol == R2 && account.isEmpty())
        return tr("Type the account ID, from the R2 page of the Cloudflare dashboard.");
    if (protocol == R2 && !QStringList{QString(), "eu", "us", "fedramp"}.contains(jurisdiction))
        return tr("Choose the jurisdiction the bucket was made in.");
    if (storage() && accessKey.trimmed().isEmpty())
        return tr("Type the access key ID.");
    if (storage() && bucket.contains(QLatin1Char('/')))
        return tr("Type just the bucket's name, without a folder.");
    if (protocol == S3 && !endpoint.isEmpty() && !QUrl(endpointUrl()).isValid())
        return tr("Type the service's address, such as https://s3.example.com.");
    if (!publicUrl.isEmpty() && !publicUrl.startsWith(QLatin1String("http")))
        return tr("Type the public address in full, starting with https://.");
    if (storage())
        return {};
    if (host.trimmed().isEmpty())
        return protocol == Ftp ? tr("Type the server's address.") : tr("Type the server's address, or a host from your SSH config.");
    if (host.contains(QRegularExpression(QStringLiteral("[\\s/@]"))))
        return tr("Type just the address, such as example.com, without a user name or path.");
    if (protocol == Ftp && (user + host + path).contains(QRegularExpression(QStringLiteral("[\\r\\n\\x{0}]"))))
        return tr("Line breaks can't be sent to an FTP server. Remove them.");
    if (protocol == Sftp && signIn == KeyFile && keyFile.trimmed().isEmpty())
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
