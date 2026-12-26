#include "s3filesystem.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QMimeDatabase>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QUrl>
#include <QXmlStreamReader>
#include <map>

namespace {

// The marker for names S3 allows but a path can't hold (s3filesystem.h).
constexpr QChar Mark = QChar(0);
// Downloads ask for this much at a time.
constexpr qint64 ReadChunk = qint64(8) << 20;
// CopyObject takes at most this much; larger objects are copied in parts.
constexpr qint64 CopyLimit = qint64(5) << 30;
// Parts a stream keeps in flight.
constexpr int PartsInFlight = 4;

// A parsed XML answer, small enough to hold whole (a page of a listing).
struct Node {
    QString name, text;
    QList<Node> children;
    const Node *child(QStringView wanted) const {
        for (const Node &node : children)
            if (node.name == wanted)
                return &node;
        return nullptr;
    }
    QString value(QStringView wanted) const {
        const Node *node = child(wanted);
        return node ? node->text : QString();
    }
};

bool parseXml(const QByteArray &body, Node &root) {
    QXmlStreamReader xml(body);
    QList<Node> stack;
    while (!xml.atEnd()) {
        switch (xml.readNext()) {
        case QXmlStreamReader::StartElement:
            stack.append(Node{xml.name().toString(), {}, {}});
            break;
        case QXmlStreamReader::Characters:
            if (!stack.isEmpty())
                stack.last().text += xml.text();
            break;
        case QXmlStreamReader::EndElement: {
            Node done = stack.takeLast();
            if (stack.isEmpty()) {
                root = std::move(done);
                return !xml.hasError();
            }
            stack.last().children.append(std::move(done));
            break;
        }
        default: break;
        }
    }
    return false;
}

// encoding-type=url answers, as S3 writes them: form-encoded, space as '+'.
QByteArray urlDecoded(const QString &text) {
    QByteArray bytes = text.toUtf8();
    bytes.replace('+', ' ');
    return QByteArray::fromPercentEncoding(bytes);
}

QString xmlEscaped(const QByteArray &key) {
    return QString::fromUtf8(key).toHtmlEscaped();
}

// A key segment as a name in a listing, and back.
QString nameOf(const QByteArray &segment) {
    return segment.isEmpty() ? QString(Mark) : QString::fromUtf8(segment);
}
QByteArray segmentOf(QString name) {
    if (name.endsWith(Mark))
        name.chop(1);
    return name.toUtf8();
}

qint64 isoTime(const QString &text) {
    return QDateTime::fromString(text, Qt::ISODateWithMs).toMSecsSinceEpoch();
}

// rclone's x-amz-meta-mtime: seconds since the epoch, with nanoseconds.
QByteArray rcloneTime(qint64 ms) {
    return QByteArray::number(ms / 1000) + '.' + QByteArray::number((ms % 1000) * 1000000).rightJustified(9, '0');
}
qint64 fromRcloneTime(const QByteArray &text) {
    bool ok = false;
    const double seconds = text.toDouble(&ok);
    return ok ? qint64(seconds * 1000.0 + 0.5) : 0;
}

QByteArray md5Base64(const QByteArray &bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Md5).toBase64();
}

// A bucket name that can go in front of the host name, with TLS intact.
FileEntry entryOf(const QString &name, qint64 size, qint64 modified, FileEntry::Type type) {
    FileEntry entry;
    entry.name = name;
    entry.size = size;
    entry.modified = modified;
    entry.type = type;
    return entry;
}

bool hostSafe(const QString &bucket) {
    static const QRegularExpression safe(QStringLiteral("^[a-z0-9][a-z0-9-]{1,61}[a-z0-9]$"));
    return safe.match(bucket).hasMatch();
}

} // namespace

S3FileSystem::S3FileSystem(Server server, Prompter *prompter, SecretStore *secrets, Hooks hooks)
    : m_server(std::move(server)), m_prompter(prompter), m_secrets(secrets), m_hooks(std::move(hooks)) {}

S3FileSystem::~S3FileSystem() = default;

Capabilities S3FileSystem::capabilities() const {
    Capabilities capabilities;
    capabilities.flags = Capabilities::ResumeDownload | Capabilities::ResumeUpload | Capabilities::ServerSideCopy
                       | Capabilities::PresignedLink | Capabilities::AtomicWrite
                       | Capabilities::SizeOnlyReads | Capabilities::Md5;
    if (!m_server.publicUrl.isEmpty())
        capabilities.flags |= Capabilities::PublicLink;
    return capabilities;
}

void S3FileSystem::interrupt() {
    m_http.interrupt();
    QMutexLocker locker(&m_clientsLock);
    for (HttpClient *client : std::as_const(m_clients))
        client->interrupt();
}

qint64 S3FileSystem::partSize(qint64 size) {
    constexpr qint64 MiB = 1 << 20;
    const qint64 needed = size > 0 ? (size + 9999) / 10000 : 0;
    return std::max<qint64>(16 * MiB, (needed + MiB - 1) / MiB * MiB);
}

S3FileSystem::Where S3FileSystem::where(const QString &path) const {
    Where at;
    const QStringList names = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (names.isEmpty())
        return at;
    at.bucket = names.first();
    QByteArrayList segments;
    for (qsizetype i = 1; i < names.size(); ++i)
        segments << segmentOf(names[i]);
    at.key = segments.join('/');
    at.inside = names.size() > 1;
    return at;
}

QString S3FileSystem::regionOf(const QString &bucket) const {
    return m_server.regions.value(bucket, m_server.signingRegion());
}

void S3FileSystem::address(const QString &bucket, const QByteArray &key, QByteArray &origin, QByteArray &hostPort,
                           QByteArray &path) const {
    const QString region = regionOf(bucket);
    QString scheme = QStringLiteral("https"), host;
    int port = -1;
    bool pathStyle = m_server.pathStyle || m_server.protocol == Server::R2;
    if (const QString endpoint = m_server.endpointUrl(); endpoint.isEmpty()) {
        host = QStringLiteral("s3.%1.amazonaws.com").arg(region);
    } else {
        const QUrl url(endpoint);
        scheme = url.scheme();
        host = url.host();
        port = url.port();
    }
    if (!bucket.isEmpty() && !hostSafe(bucket))
        pathStyle = true;
    if (bucket.isEmpty())
        path = "/";
    else if (pathStyle)
        path = '/' + bucket.toUtf8() + (key.isEmpty() ? QByteArray() : '/' + key);
    else
        path = '/' + key;
    if (!bucket.isEmpty() && !pathStyle)
        host = bucket + QLatin1Char('.') + host;
    const bool usual = port < 0 || (scheme == QLatin1String("https") && port == 443) || (scheme == QLatin1String("http") && port == 80);
    hostPort = (usual ? host : host + QLatin1Char(':') + QString::number(port)).toUtf8();
    origin = scheme.toUtf8() + "://" + hostPort;
}

HttpRequest S3FileSystem::prepare(const Call &call) const {
    QByteArray origin, hostPort, path;
    address(call.bucket, call.key, origin, hostPort, path);
    SigV4::Request request{call.method, path, call.query, call.headers, SigV4::sha256Hex(call.body)};
    request.headers.prepend({"Host", hostPort});
    SigV4::sign(request, m_credentials, regionOf(call.bucket).toUtf8(), QDateTime::currentDateTimeUtc());
    QByteArray url = origin + SigV4::uriEncode(path, false);
    if (!call.query.isEmpty())
        url += '?' + SigV4::canonicalQuery(call.query);
    return HttpRequest{call.method, url, request.headers, call.body};
}

HttpResponse S3FileSystem::send(HttpClient &client, const Call &call, const CancelToken &token) {
    HttpResponse response = client.perform(prepare(call), token);
    // A bucket in another region than asked: its region is in a header or
    // the error, and the request goes again, signed for it.
    if (!call.bucket.isEmpty() && (response.status == 301 || response.status == 400)) {
        QString region = QString::fromUtf8(response.headers.value("x-amz-bucket-region"));
        Node error;
        if (region.isEmpty() && parseXml(response.body, error))
            region = error.value(u"Region");
        if (!region.isEmpty() && region != regionOf(call.bucket)) {
            m_server.regions.insert(call.bucket, region);
            if (m_hooks.regionFound)
                m_hooks.regionFound(call.bucket, region);
            response = client.perform(prepare(call), token);
        }
    }
    return response;
}

FsError S3FileSystem::failure(const HttpResponse &response, Op op, const QString &path) const {
    if (response.transport.failed())
        return response.transport;
    Node error;
    parseXml(response.body, error);
    const QString code = error.value(u"Code"), message = error.value(u"Message");
    // The server's own words, behind Show details: never its StringToSign
    // or CanonicalRequest, which can hold a session token.
    const QString detail = QStringLiteral("HTTP %1 %2: %3").arg(response.status).arg(code, message).trimmed();
    const QString name = FileEntry::visibleName(path == QLatin1String("/") ? m_server.label() : Paths::name(path));
    const int status = response.status;
    if (code == QLatin1String("SignatureDoesNotMatch")) {
        if (m_server.protocol == Server::R2)
            return FsError(FsError::AuthFailed,
                           tr("R2 didn't accept the secret access key. If you made the token through Cloudflare's API, "
                              "the secret is the SHA-256 of the token's value, not the token itself."),
                           detail);
        return FsError(FsError::AuthFailed, tr("The secret access key doesn't match the access key ID. Check both in the server's settings."),
                       detail);
    }
    if (code == QLatin1String("InvalidAccessKeyId"))
        return FsError(FsError::AuthFailed, tr("%1 doesn't know this access key ID. Check it in the server's settings.").arg(m_server.label()),
                       detail);
    if (code == QLatin1String("RequestTimeTooSkewed"))
        return FsError(FsError::AuthFailed, tr("This computer's clock is more than 15 minutes out. Set it to update automatically."), detail);
    if (code == QLatin1String("InvalidToken") || code == QLatin1String("ExpiredToken"))
        return FsError(FsError::AuthFailed, tr("The session token has expired or isn't valid. Type a new one in the server's settings."), detail);
    if (code == QLatin1String("NoSuchBucket"))
        return FsError(FsError::NotFound, tr("There's no bucket named %1, or it's in another account.").arg(where(path).bucket), detail);
    if (code == QLatin1String("NoSuchUpload")) {
        FsError gone(FsError::SourceChanged, tr("The server dropped the unfinished upload, so it will be sent again."), detail);
        gone.retryable = true;
        return gone;
    }
    if (status == 412 || code == QLatin1String("ConditionalRequestConflict"))
        return FsError(FsError::Exists, tr("%1 is already there.").arg(name), detail);
    if (status == 404)
        return FsError(FsError::NotFound, tr("%1 isn't there any more.").arg(name), detail);
    if (status == 403) {
        switch (op) {
        case Op::List: return FsError(FsError::PermissionDenied, tr("This key can't list %1.").arg(name), detail);
        case Op::Read: return FsError(FsError::PermissionDenied, tr("This key can't read %1.").arg(name), detail);
        case Op::Delete: return FsError(FsError::PermissionDenied, tr("This key can't delete %1.").arg(name), detail);
        case Op::SignIn: return FsError(FsError::PermissionDenied, tr("This key can't open %1.").arg(name), detail);
        default: return FsError(FsError::PermissionDenied, tr("This key can't write to %1.").arg(name), detail);
        }
    }
    if (status == 429 || status == 503 || code == QLatin1String("SlowDown"))
        return FsError(FsError::Throttled, tr("%1 is busy. Airlift will try again shortly.").arg(m_server.label()), detail);
    if (status == 400 && code == QLatin1String("RequestTimeout"))
        return FsError(FsError::Timeout, tr("%1 waited too long for the rest of the request. Airlift will try again.").arg(m_server.label()), detail);
    if (status >= 500 || code == QLatin1String("InternalError"))
        return FsError(FsError::ServerError, tr("%1 had a problem of its own. Airlift will try again.").arg(m_server.label()), detail);
    if (code == QLatin1String("EntityTooLarge"))
        return FsError(FsError::Quota, tr("%1 is larger than %2 accepts.").arg(name, m_server.label()), detail);
    return FsError(FsError::Protocol, message.isEmpty() ? tr("%1 refused the request.").arg(m_server.label()) : message, detail);
}

FsError S3FileSystem::ensureConnected(const CancelToken &token) {
    return m_connected ? FsError() : connect(token);
}

FsError S3FileSystem::connect(const CancelToken &token) {
    if (m_connected)
        return {};
    std::optional<QString> secret = m_secrets ? m_secrets->lookup(m_server.secretAccount()) : std::nullopt;
    const std::optional<QString> session = m_secrets ? m_secrets->lookup(m_server.tokenAccount()) : std::nullopt;
    bool typed = false, remember = false;
    QString why;
    for (int tries = 0;; ++tries) {
        if (!secret) {
            if (!m_prompter || tries > 3)
                return FsError(FsError::AuthFailed, why.isEmpty() ? tr("Type the secret access key in the server's settings.") : why);
            Prompter::Question question;
            question.title = tr("Sign in to %1").arg(m_server.label());
            question.message = why.isEmpty() ? tr("Type the secret access key for %1.").arg(m_server.accessKey) : why;
            question.fields = {{tr("Secret access key"), true}};
            question.offerRemember = true;
            const Prompter::Answer answer = m_prompter->ask(question, token);
            if (!answer.accepted || answer.values.isEmpty())
                return FsError(FsError::Cancelled, {});
            secret = answer.values.first();
            remember = answer.remember;
            typed = true;
        }
        m_credentials = {m_server.accessKey.trimmed(), *secret, session.value_or(QString())};

        // A bucket given: open it. None: list them, or ask which.
        QString bucket = m_server.bucket;
        HttpResponse response;
        if (bucket.isEmpty()) {
            response = send(m_http, {"GET", {}, {}, {}, {}, {}}, token);
            Node refusal;
            if (response.status == 403 && parseXml(response.body, refusal) && refusal.value(u"Code") == QLatin1String("AccessDenied")) {
                // An object-level R2 token, or an S3 key without
                // s3:ListAllMyBuckets: the usual case, not a failed login.
                if (!m_prompter)
                    return FsError(FsError::PermissionDenied, tr("This token can't list buckets. Type the bucket's name in the server's settings."));
                Prompter::Question question;
                question.title = tr("Which bucket?");
                question.message = tr("This token can't list buckets. Which bucket should Airlift open?");
                question.fields = {{tr("Bucket"), false}};
                question.action = tr("Open");
                const Prompter::Answer answer = m_prompter->ask(question, token);
                if (!answer.accepted || answer.values.value(0).trimmed().isEmpty())
                    return FsError(FsError::Cancelled, {});
                bucket = answer.values.first().trimmed();
            }
        }
        if (!bucket.isEmpty())
            response = send(m_http, {"GET", bucket, {}, {{"list-type", "2"}, {"max-keys", "1"}}, {}, {}}, token);
        if (response.status == 200) {
            m_connected = true;
            m_home = bucket.isEmpty() ? QStringLiteral("/") : QLatin1Char('/') + bucket;
            if (!bucket.isEmpty() && bucket != m_server.bucket) {
                m_known << bucket;
                if (m_hooks.bucketChosen)
                    m_hooks.bucketChosen(bucket);
            }
            if (typed && remember && m_secrets)
                m_secrets->store(m_server.secretAccount(), tr("Airlift: %1").arg(m_server.label()), *secret);
            return {};
        }
        const FsError error = failure(response, Op::SignIn, bucket.isEmpty() ? QStringLiteral("/") : QLatin1Char('/') + bucket);
        // A refused secret is asked for again; anything else is the answer.
        if (error.kind != FsError::AuthFailed || !m_prompter)
            return error;
        why = error.message;
        secret.reset();
    }
}

FsError S3FileSystem::list(const QString &path, ListSink &sink, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(path);
    if (at.bucket.isEmpty()) {
        const HttpResponse response = send(m_http, {"GET", {}, {}, {}, {}, {}}, token);
        FileEntries buckets;
        if (response.status == 200) {
            Node root;
            parseXml(response.body, root);
            if (const Node *list = root.child(u"Buckets"))
                for (const Node &bucket : list->children)
                    buckets.append(entryOf(bucket.value(u"Name"), 0, isoTime(bucket.value(u"CreationDate")), FileEntry::Folder));
        } else if (response.status == 403 && (!m_known.isEmpty() || !m_server.bucket.isEmpty())) {
            // A key that can't list buckets still shows the ones it can open.
            QStringList names = m_known;
            if (!m_server.bucket.isEmpty() && !names.contains(m_server.bucket))
                names.prepend(m_server.bucket);
            for (const QString &name : names)
                buckets.append(entryOf(name, 0, 0, FileEntry::Folder));
        } else {
            return failure(response, Op::List, path);
        }
        sink.add(buckets);
        return {};
    }

    const QByteArray prefix = at.prefix();
    QSet<QString> files;
    QByteArray continuation;
    do {
        SigV4::Pairs query{{"list-type", "2"}, {"delimiter", "/"}, {"encoding-type", "url"}};
        if (!prefix.isEmpty())
            query.append({"prefix", prefix});
        if (!continuation.isEmpty())
            query.append({"continuation-token", continuation});
        const HttpResponse response = send(m_http, {"GET", at.bucket, {}, query, {}, {}}, token);
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        if (response.status != 200)
            return failure(response, Op::List, path);
        Node root;
        if (!parseXml(response.body, root))
            return FsError(FsError::Protocol, tr("%1 sent a listing Airlift couldn't read.").arg(m_server.label()));
        const bool encoded = root.value(u"EncodingType") == QLatin1String("url");
        const auto decode = [encoded](const QString &text) { return encoded ? urlDecoded(text) : text.toUtf8(); };
        FileEntries entries;
        for (const Node &node : root.children) {
            if (node.name == QLatin1String("Contents")) {
                const QByteArray rest = decode(node.value(u"Key")).mid(prefix.size());
                const qint64 size = node.value(u"Size").toLongLong();
                // A zero-byte "folder/" object only marks an empty folder.
                if (rest.isEmpty() && size == 0)
                    continue;
                FileEntry entry = entryOf(nameOf(rest), size, isoTime(node.value(u"LastModified")), FileEntry::File);
                // As HEAD gives it, so what a listing saw can be checked
                // against what is there later (a sync's replace and delete).
                entry.version = node.value(u"ETag");
                files.insert(entry.name);
                entries.append(entry);
            } else if (node.name == QLatin1String("CommonPrefixes")) {
                QByteArray rest = decode(node.value(u"Prefix")).mid(prefix.size());
                rest.chop(1);
                QString name = nameOf(rest);
                // An object has the name too: it sorts first, so it's known.
                if (files.contains(name))
                    name += Mark;
                entries.append(entryOf(name, 0, 0, FileEntry::Folder));
            }
        }
        if (!entries.isEmpty())
            sink.add(entries);
        continuation = root.value(u"IsTruncated") == QLatin1String("true") ? root.value(u"NextContinuationToken").toUtf8() : QByteArray();
    } while (!continuation.isEmpty());
    return {};
}

FsError S3FileSystem::stat(const QString &path, FileEntry &entry, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(path);
    entry = entryOf(Paths::name(path), 0, 0, FileEntry::Folder);
    if (at.bucket.isEmpty())
        return {};
    if (at.inside && !path.endsWith(Mark)) {
        const HttpResponse head = send(m_http, {"HEAD", at.bucket, at.key, {}, {}, {}}, token);
        if (head.status == 200) {
            entry.type = FileEntry::File;
            entry.size = head.headers.value("content-length").toLongLong();
            const QByteArray mtime = head.headers.value("x-amz-meta-mtime");
            entry.modified = !mtime.isEmpty() ? fromRcloneTime(mtime)
                                              : QDateTime::fromString(QString::fromLatin1(head.headers.value("last-modified")), Qt::RFC2822Date)
                                                    .toMSecsSinceEpoch();
            entry.kind = QString::fromUtf8(head.headers.value("content-type"));
            entry.version = QString::fromLatin1(head.headers.value("etag"));
            return {};
        }
        if (head.status != 404)
            return failure(head, Op::Read, path);
    }
    // A bucket, or a prefix with anything under it.
    SigV4::Pairs query{{"list-type", "2"}, {"max-keys", "1"}};
    if (at.inside)
        query.append({"prefix", at.prefix()});
    const HttpResponse response = send(m_http, {"GET", at.bucket, {}, query, {}, {}}, token);
    if (response.status != 200)
        return failure(response, Op::List, path);
    Node root;
    parseXml(response.body, root);
    if (at.inside && root.value(u"KeyCount").toInt() == 0)
        return FsError(FsError::NotFound, tr("%1 isn't there any more.").arg(FileEntry::visibleName(Paths::name(path))));
    return {};
}

FsError S3FileSystem::makeFolder(const QString &path, const CancelToken &token) {
    const Where at = where(path);
    if (!at.inside)
        return FsError(FsError::NotSupported, tr("Airlift doesn't make buckets. Make one in your provider's console, then open it here."));
    FileEntry existing;
    const FsError looked = stat(path, existing, token);
    if (!looked.failed())
        return FsError(FsError::Exists, tr("There's already an item named %1 here.").arg(FileEntry::visibleName(Paths::name(path))));
    if (looked.kind != FsError::NotFound)
        return looked;
    // An empty folder exists only as a zero-byte "name/" object.
    spaceWrite(at.bucket, at.prefix());
    const HttpResponse response = send(m_http, {"PUT", at.bucket, at.prefix(), {}, {{"If-None-Match", "*"}}, {}}, token);
    return response.status == 200 ? FsError() : failure(response, Op::MakeFolder, path);
}

FsError S3FileSystem::keysUnder(const QString &bucket, const QByteArray &prefix, QList<Key> &keys, const CancelToken &token) {
    QByteArray continuation;
    do {
        SigV4::Pairs query{{"list-type", "2"}, {"encoding-type", "url"}, {"prefix", prefix}};
        if (!continuation.isEmpty())
            query.append({"continuation-token", continuation});
        const HttpResponse response = send(m_http, {"GET", bucket, {}, query, {}, {}}, token);
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        if (response.status != 200)
            return failure(response, Op::List, QLatin1Char('/') + bucket);
        Node root;
        parseXml(response.body, root);
        const bool encoded = root.value(u"EncodingType") == QLatin1String("url");
        for (const Node &node : root.children)
            if (node.name == QLatin1String("Contents"))
                keys.append({encoded ? urlDecoded(node.value(u"Key")) : node.value(u"Key").toUtf8(), node.value(u"Size").toLongLong(),
                             node.value(u"ETag").toUtf8()});
        continuation = root.value(u"IsTruncated") == QLatin1String("true") ? root.value(u"NextContinuationToken").toUtf8() : QByteArray();
    } while (!continuation.isEmpty());
    return {};
}

FsError S3FileSystem::count(const QString &path, qint64 &items, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(path);
    QList<Key> keys;
    const FsError error = keysUnder(at.bucket, at.prefix(), keys, token);
    items = keys.size();
    return error;
}

FsError S3FileSystem::deleteKeys(const QString &bucket, const QList<Key> &keys, bool unchanged, const CancelToken &token) {
    for (qsizetype start = 0; start < keys.size(); start += 1000) {
        QString body = QStringLiteral("<Delete xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Quiet>true</Quiet>");
        for (qsizetype i = start; i < std::min<qsizetype>(keys.size(), start + 1000); ++i) {
            const QString etag = unchanged && !keys[i].etag.isEmpty()
                                   ? QStringLiteral("<ETag>%1</ETag>").arg(QString::fromUtf8(keys[i].etag).toHtmlEscaped())
                                   : QString();
            body += QStringLiteral("<Object><Key>%1</Key>%2</Object>").arg(xmlEscaped(keys[i].name), etag);
        }
        body += QStringLiteral("</Delete>");
        const QByteArray xml = body.toUtf8();
        const HttpResponse response = send(m_http,
                                           {"POST", bucket, {}, {{"delete", ""}},
                                            {{"Content-Type", "application/xml"}, {"Content-MD5", md5Base64(xml)}}, xml},
                                           token);
        if (response.status != 200)
            return failure(response, Op::Delete, QLatin1Char('/') + bucket);
        Node root;
        parseXml(response.body, root);
        if (root.name == QLatin1String("Error"))
            return failure(HttpResponse{500, {}, response.body, {}}, Op::Delete, QLatin1Char('/') + bucket);
        // Quiet: only what couldn't be deleted comes back.
        if (const Node *refused = root.child(u"Error")) {
            if (refused->value(u"Code") == QLatin1String("PreconditionFailed"))
                return changedWhileMoving(refused->value(u"Key"));
            HttpResponse one{403, {}, {}, {}};
            one.body = "<Error><Code>" + refused->value(u"Code").toUtf8() + "</Code><Message>" + refused->value(u"Message").toUtf8()
                     + "</Message></Error>";
            if (refused->value(u"Code") != QLatin1String("AccessDenied"))
                one.status = 500;
            return failure(one, Op::Delete, QLatin1Char('/') + bucket + QLatin1Char('/') + refused->value(u"Key"));
        }
    }
    return {};
}

FsError S3FileSystem::remove(const QStringList &paths, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    for (const QString &path : paths) {
        const Where at = where(path);
        if (!at.inside)
            return FsError(FsError::NotSupported,
                           tr("Airlift doesn't delete buckets. Delete %1 in your provider's console.").arg(FileEntry::visibleName(at.bucket)));
        FileEntry entry;
        if (const FsError error = stat(path, entry, token); error.failed())
            return error;
        if (entry.type == FileEntry::File) {
            const HttpResponse response = send(m_http, {"DELETE", at.bucket, at.key, {}, {}, {}}, token);
            if (response.status != 204 && response.status != 200)
                return failure(response, Op::Delete, path);
            continue;
        }
        QList<Key> keys;
        if (const FsError error = keysUnder(at.bucket, at.prefix(), keys, token); error.failed())
            return error;
        if (const FsError error = deleteKeys(at.bucket, keys, false, token); error.failed())
            return error;
    }
    return {};
}

FsError S3FileSystem::trash(const QStringList &, QStringList &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("S3 has no trash."));
}

FsError S3FileSystem::restore(const QString &, const QString &, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("S3 has no trash."));
}

FsError S3FileSystem::setPermissions(const QString &, quint32, const CancelToken &) {
    return FsError(FsError::NotSupported, tr("S3 has no permissions on files."));
}

void S3FileSystem::spaceWrite(const QString &bucket, const QByteArray &key) {
    if (m_server.protocol != Server::R2)
        return;
    // Shared by every session in the process: transfers to one key may run
    // on several threads.
    static QMutex lock;
    static QHash<QByteArray, qint64> last;
    const QByteArray id = bucket.toUtf8() + '/' + key;
    for (;;) {
        qint64 wait = 0;
        {
            QMutexLocker locker(&lock);
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            wait = last.value(id) + 1050 - now;
            if (wait <= 0) {
                last.insert(id, now);
                return;
            }
        }
        QThread::msleep(quint64(wait));
    }
}

FsError S3FileSystem::copyObject(const QString &bucket, const QByteArray &from, const QByteArray &to, qint64 size,
                                 const CancelToken &token) {
    const QByteArray source = '/' + SigV4::uriEncode(bucket.toUtf8() + '/' + from, false);
    const QString path = QLatin1Char('/') + bucket + QLatin1Char('/') + QString::fromUtf8(to);
    // An error can come inside a 200: the body says which.
    const auto answered = [&](const HttpResponse &response, QStringView expected) -> FsError {
        if (response.status != 200)
            return failure(response, Op::Copy, path);
        Node root;
        if (!parseXml(response.body, root) || root.name != expected) {
            HttpResponse inside = response;
            inside.status = root.name == QLatin1String("Error") ? 500 : 502;
            return failure(inside, Op::Copy, path);
        }
        return {};
    };
    if (size <= CopyLimit) {
        spaceWrite(bucket, to);
        HttpResponse copied = send(m_http, {"PUT", bucket, to, {}, {{"x-amz-copy-source", source}, {"If-None-Match", "*"}}, {}}, token);
        // S3 itself refuses to copy over an object (since October 2025);
        // a service that doesn't know the header says so, and the name was
        // checked just before.
        if (copied.status == 501)
            copied = send(m_http, {"PUT", bucket, to, {}, {{"x-amz-copy-source", source}}, {}}, token);
        return answered(copied, u"CopyObjectResult");
    }
    // Over 5 GiB: in parts, each copied on the server.
    const HttpResponse head = send(m_http, {"HEAD", bucket, from, {}, {}, {}}, token);
    if (head.status != 200)
        return failure(head, Op::Read, path);
    SigV4::Pairs headers;
    for (auto it = head.headers.begin(); it != head.headers.end(); ++it)
        if (it.key() == "content-type" || it.key().startsWith("x-amz-meta-"))
            headers.append({it.key(), it.value()});
    HttpResponse created = send(m_http, {"POST", bucket, to, {{"uploads", ""}}, headers, {}}, token);
    Node root;
    if (created.status != 200 || !parseXml(created.body, root) || root.value(u"UploadId").isEmpty())
        return failure(created, Op::Copy, path);
    const QByteArray upload = root.value(u"UploadId").toUtf8();
    const qint64 part = partSize(size);
    QString parts;
    FsError error;
    for (int n = 1; qint64(n - 1) * part < size && !error.failed(); ++n) {
        const qint64 first = qint64(n - 1) * part, last = std::min(size, first + part) - 1;
        const HttpResponse copied =
            send(m_http,
                 {"PUT", bucket, to, {{"partNumber", QByteArray::number(n)}, {"uploadId", upload}},
                  {{"x-amz-copy-source", source}, {"x-amz-copy-source-range", "bytes=" + QByteArray::number(first) + '-' + QByteArray::number(last)}},
                  {}},
                 token);
        Node result;
        error = answered(copied, u"CopyPartResult");
        if (!error.failed() && parseXml(copied.body, result))
            parts += QStringLiteral("<Part><PartNumber>%1</PartNumber><ETag>%2</ETag></Part>").arg(n).arg(result.value(u"ETag").toHtmlEscaped());
    }
    if (!error.failed()) {
        const QByteArray body = ("<CompleteMultipartUpload>" + parts + "</CompleteMultipartUpload>").toUtf8();
        spaceWrite(bucket, to);
        error = answered(send(m_http, {"POST", bucket, to, {{"uploadId", upload}}, {{"Content-Type", "application/xml"}, {"If-None-Match", "*"}}, body},
                              token),
                         u"CompleteMultipartUploadResult");
    }
    if (error.failed())
        send(m_http, {"DELETE", bucket, to, {{"uploadId", upload}}, {}, {}}, CancelToken());
    return error;
}

FsError S3FileSystem::rename(const QString &from, const QString &to, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where a = where(from), b = where(to);
    if (!a.inside || !b.inside)
        return FsError(FsError::NotSupported, tr("Airlift doesn't rename buckets."));
    if (a.bucket != b.bucket)
        return FsError(FsError::NotSupported, tr("Items can only be renamed within their bucket."));
    if (to.contains(Mark) && !Paths::name(to).endsWith(Mark))
        return FsError(FsError::NameRejected, tr("Choose a name with something in it."));
    FileEntry existing, entry;
    const FsError taken = stat(to, existing, token);
    if (!taken.failed())
        return FsError(FsError::Exists, tr("There's already an item named %1 here.").arg(FileEntry::visibleName(Paths::name(to))));
    if (taken.kind != FsError::NotFound)
        return taken;
    if (const FsError error = stat(from, entry, token); error.failed())
        return error;
    // S3 can't rename: each object is copied, and the originals deleted
    // only once every copy is there.
    // An original is deleted only while it is the one copied: one changed
    // meanwhile stays, and the new name holds the earlier version.
    if (entry.type == FileEntry::File) {
        if (const FsError error = copyObject(a.bucket, a.key, b.key, entry.size, token); error.failed())
            return error;
        SigV4::Pairs unchanged;
        if (!entry.version.isEmpty())
            unchanged.append({"If-Match", entry.version.toUtf8()});
        HttpResponse response = send(m_http, {"DELETE", a.bucket, a.key, {}, unchanged, {}}, token);
        // A service that doesn't know the header says so.
        if (response.status == 501 && !unchanged.isEmpty())
            response = send(m_http, {"DELETE", a.bucket, a.key, {}, {}, {}}, token);
        if (response.status == 412)
            return changedWhileMoving(QString::fromUtf8(a.key));
        return response.status == 204 || response.status == 200 ? FsError() : failure(response, Op::Delete, from);
    }
    QList<Key> keys;
    if (const FsError error = keysUnder(a.bucket, a.prefix(), keys, token); error.failed())
        return error;
    for (const Key &key : std::as_const(keys))
        if (const FsError error = copyObject(a.bucket, key.name, b.prefix() + key.name.mid(a.prefix().size()), key.size, token);
            error.failed())
            return error;
    return deleteKeys(a.bucket, keys, true, token);
}

FsError S3FileSystem::changedWhileMoving(const QString &key) const {
    return FsError(FsError::Conflict, tr("%1 changed while Airlift was moving it, so it was left where it was; the new name "
                                         "has the version from before.")
                                          .arg(FileEntry::visibleName(Paths::name(key))));
}

FsError S3FileSystem::link(const QString &path, qint64 seconds, QString &url, const CancelToken &token) {
    const Where at = where(path);
    if (!at.inside || path.endsWith(Mark))
        return FsError(FsError::NotSupported, tr("Links are to files: choose one inside the bucket."));
    if (!m_server.publicUrl.isEmpty()) {
        QString base = m_server.publicUrl.trimmed();
        while (base.endsWith(QLatin1Char('/')))
            base.chop(1);
        url = base + QLatin1Char('/') + QString::fromLatin1(SigV4::uriEncode(at.key, false));
        return {};
    }
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    QByteArray origin, hostPort, signedPath;
    address(at.bucket, at.key, origin, hostPort, signedPath);
    const SigV4::Request request{"GET", signedPath, {}, {{"Host", hostPort}}, {}};
    const QByteArray query = SigV4::presign(request, m_credentials, regionOf(at.bucket).toUtf8(), QDateTime::currentDateTimeUtc(), seconds);
    url = QString::fromLatin1(origin + SigV4::uriEncode(signedPath, false) + '?' + query);
    return {};
}

// Reads a range at a time, each pinned to the object's ETag, so a file
// replaced mid-download is noticed rather than spliced. Given the
// object's MD5, a read from the start hashes what arrives and fails at
// the end if it differs.
class S3ReadStream : public ReadStream {
public:
    S3ReadStream(S3FileSystem *fs, S3FileSystem::Where at, QString path, qint64 offset, qint64 size, QByteArray etag,
                 QByteArray md5)
        : m_fs(fs), m_at(std::move(at)), m_path(std::move(path)), m_next(offset), m_size(size), m_etag(std::move(etag)),
          m_md5(offset == 0 ? std::move(md5) : QByteArray()) {}

    qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
        if (m_at_ >= m_buffer.size()) {
            if (m_next >= m_size)
                return finish(error);
            const qint64 last = std::min(m_size, m_next + ReadChunk) - 1;
            SigV4::Pairs headers{{"Range", "bytes=" + QByteArray::number(m_next) + '-' + QByteArray::number(last)}};
            if (!m_etag.isEmpty())
                headers.append({"If-Match", m_etag});
            HttpResponse response = m_fs->send(m_fs->m_http, {"GET", m_at.bucket, m_at.key, {}, headers, {}}, token);
            if (response.status == 412) {
                error = FsError(FsError::SourceChanged,
                                S3FileSystem::tr("%1 changed on the server while it was being fetched, so it will be fetched again.")
                                    .arg(FileEntry::visibleName(Paths::name(m_path))));
                error.retryable = true;
                return -1;
            }
            if (response.status != 206 && response.status != 200) {
                error = m_fs->failure(response, S3FileSystem::Op::Read, m_path);
                return -1;
            }
            // A dropped connection can end a body early with no error.
            if (response.body.size() != last - m_next + 1) {
                error = FsError(FsError::Network, S3FileSystem::tr("The connection dropped partway through %1.")
                                                      .arg(FileEntry::visibleName(Paths::name(m_path))));
                return -1;
            }
            m_buffer = std::move(response.body);
            if (!m_md5.isEmpty())
                m_hash.addData(m_buffer);
            m_at_ = 0;
            m_next = last + 1;
        }
        const qint64 n = std::min(size, m_buffer.size() - m_at_);
        memcpy(buffer, m_buffer.constData() + m_at_, size_t(n));
        m_at_ += n;
        return n;
    }
    bool checksummed() const override { return m_checksummed; }

private:
    qint64 finish(FsError &error) {
        if (m_md5.isEmpty() || m_checksummed)
            return 0;
        const QByteArray got = m_hash.result();
        if (got != m_md5) {
            error = FsError(FsError::Integrity, S3FileSystem::tr("%1 arrived damaged: it doesn't match the checksum %2 keeps. Send it again.")
                                                    .arg(FileEntry::visibleName(Paths::name(m_path)), m_fs->m_server.label()),
                            QStringLiteral("MD5 %1, expected %2 (the object's ETag). A service that doesn't make its "
                                           "ETags from MD5s fails every download this way.")
                                .arg(QString::fromLatin1(got.toHex()), QString::fromLatin1(m_md5.toHex())));
            return -1;
        }
        m_checksummed = true;
        return 0;
    }

    S3FileSystem *m_fs;
    S3FileSystem::Where m_at;
    QString m_path;
    qint64 m_next, m_size;
    QByteArray m_etag, m_buffer;
    qint64 m_at_ = 0;
    const QByteArray m_md5;
    QCryptographicHash m_hash{QCryptographicHash::Md5};
    bool m_checksummed = false;
};

// The object's MD5, where its ETag is one: for an object written in one
// piece (a multipart ETag ends in "-n") and not encrypted with SSE-KMS or
// SSE-C, as Amazon S3, R2 and MinIO all make them. A service that makes
// its own (MinIO started with --no-compat) fails good downloads; the
// details say that may be why.
QByteArray S3FileSystem::md5Of(const QString &bucket, const HttpResponse &head) const {
    // Directory buckets (S3 Express One Zone) don't keep MD5s.
    if (bucket.endsWith(QLatin1String("--x-s3")))
        return {};
    if (head.headers.value("x-amz-server-side-encryption").startsWith("aws:kms")
        || head.headers.contains("x-amz-server-side-encryption-customer-algorithm"))
        return {};
    QByteArray etag = head.headers.value("etag").trimmed();
    if (etag.size() >= 2 && etag.startsWith('"') && etag.endsWith('"'))
        etag = etag.mid(1, etag.size() - 2);
    static const QRegularExpression md5(QStringLiteral("^[0-9a-fA-F]{32}$"));
    if (!md5.match(QString::fromLatin1(etag)).hasMatch())
        return {};
    return QByteArray::fromHex(etag);
}

// Kept by S3 as the ETag where it is one (md5Of): a listing's ETag
// can't say whether the object is encrypted with KMS, so this asks.
FsError S3FileSystem::md5(const QString &path, QByteArray &md5, const CancelToken &token) {
    md5.clear();
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(path);
    const HttpResponse head = send(m_http, {"HEAD", at.bucket, at.key, {}, {}, {}}, token);
    if (head.status != 200)
        return failure(head, Op::Read, path);
    md5 = md5Of(at.bucket, head);
    return {};
}

FsError S3FileSystem::openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(path);
    const HttpResponse head = send(m_http, {"HEAD", at.bucket, at.key, {}, {}, {}}, token);
    if (head.status != 200)
        return failure(head, Op::Read, path);
    const qint64 size = head.headers.value("content-length").toLongLong();
    if (offset > size)
        return FsError(FsError::SourceChanged, tr("%1 is smaller than when it was started.").arg(FileEntry::visibleName(Paths::name(path))));
    stream = std::make_unique<S3ReadStream>(this, at, path, offset, size, head.headers.value("etag"), md5Of(at.bucket, head));
    return {};
}

// One object being written: kept in memory and sent at commit when small,
// otherwise sent in equal parts, several at once, as they fill. The parts
// that have landed, in order from the first, are the point to carry on
// from: the upload's id is the "partial" the journal keeps.
class S3WriteStream : public WriteStream {
public:
    S3WriteStream(S3FileSystem *fs, QString path, const WriteOptions &options)
        : m_fs(fs), m_path(std::move(path)), m_at(fs->where(m_path)), m_options(options),
          m_partSize(S3FileSystem::partSize(options.size)), m_multipart(options.size < 0 || options.size > S3FileSystem::MultipartAbove) {
        const QString type = QMimeDatabase().mimeTypeForFile(Paths::name(m_path), QMimeDatabase::MatchExtension).name();
        m_headers.append({"Content-Type", type.toUtf8()});
        if (options.modified > 0)
            m_headers.append({"x-amz-meta-mtime", rcloneTime(options.modified)});
        QMutexLocker locker(&m_fs->m_clientsLock);
        m_fs->m_clients.append(&m_http);
    }
    ~S3WriteStream() override {
        if (!m_done)
            abort(false);
        QMutexLocker locker(&m_fs->m_clientsLock);
        m_fs->m_clients.removeOne(&m_http);
    }

    // Carrying on: the parts already there, from ListParts.
    void resume(const QByteArray &upload, const QMap<int, QByteArray> &etags) {
        m_upload = upload;
        m_etags = etags;
        for (auto it = etags.begin(); it != etags.end(); ++it)
            m_sizes.insert(it.key(), m_partSize);
        m_nextPart = int(etags.size()) + 1;
    }

    FsError write(const char *data, qint64 size, const CancelToken &token) override {
        if (m_error.failed())
            return m_error;
        m_buffer.append(data, size);
        // Parts in flight move only while curl is driven.
        while (collect(token, false)) {
        }
        if (m_error.failed())
            return m_error;
        // A small file that grew past the limit goes up in parts after all.
        if (!m_multipart && m_buffer.size() > S3FileSystem::MultipartAbove)
            m_multipart = true;
        while (m_multipart && m_buffer.size() >= m_partSize) {
            if (const FsError error = sendPart(m_buffer.left(m_partSize), token); error.failed())
                return error;
            m_buffer.remove(0, m_partSize);
        }
        return {};
    }

    // What has landed so far, without waiting on parts in flight: a
    // checkpoint every few seconds mustn't drain the parallel parts.
    FsError flush(qint64 &landed, const CancelToken &token) override {
        while (collect(token, false)) {
        }
        // Full parts only: a short last part is sent again when carrying on.
        int contiguous = 0;
        while (m_etags.contains(contiguous + 1) && m_sizes.value(contiguous + 1) == m_partSize)
            ++contiguous;
        landed = qint64(contiguous) * m_partSize;
        return m_error;
    }

    FsError commit(const QString &path, bool replace, quint32, const CancelToken &token) override {
        const S3FileSystem::Where at = m_fs->where(path);
        SigV4::Pairs conditional = m_headers;
        if (!replace)
            conditional.append(qMakePair(QByteArray("If-None-Match"), QByteArray("*")));
        if (!m_multipart) {
            // Asked for, the MD5 becomes the ETag even where a service would
            // make its own (MinIO with --no-compat), so downloads can check it.
            conditional.append(qMakePair(QByteArray("Content-MD5"), md5Base64(m_buffer)));
            m_fs->spaceWrite(at.bucket, at.key);
            const HttpResponse response = m_fs->send(m_http, {"PUT", at.bucket, at.key, {}, conditional, m_buffer}, token);
            if (response.status != 200)
                return m_fs->failure(response, S3FileSystem::Op::Write, path);
            m_done = true;
            return {};
        }
        // An upload belongs to its key: it can't finish under another name.
        if (path != m_path)
            return FsError(FsError::Conflict, S3FileSystem::tr("Another %1 appeared on the server while this was being sent, so it was left "
                                                                "alone. Send it again to keep both.")
                                                  .arg(FileEntry::visibleName(Paths::name(m_path))));
        if (!m_buffer.isEmpty() || m_etags.isEmpty()) {
            if (const FsError error = sendPart(m_buffer, token); error.failed())
                return error;
            m_buffer.clear();
        }
        while (m_http.inFlight() > 0)
            collect(token);
        if (m_error.failed())
            return m_error;
        QString parts;
        for (auto it = m_etags.begin(); it != m_etags.end(); ++it)
            parts += QStringLiteral("<Part><PartNumber>%1</PartNumber><ETag>%2</ETag></Part>").arg(it.key()).arg(QString::fromUtf8(it.value()).toHtmlEscaped());
        const QByteArray body =
            ("<CompleteMultipartUpload xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">" + parts + "</CompleteMultipartUpload>").toUtf8();
        SigV4::Pairs headers{{"Content-Type", "application/xml"}};
        if (!replace)
            headers.append(qMakePair(QByteArray("If-None-Match"), QByteArray("*")));
        m_fs->spaceWrite(at.bucket, at.key);
        const HttpResponse response = m_fs->send(m_http, {"POST", at.bucket, at.key, {{"uploadId", m_upload}}, headers, body}, token);
        Node root;
        if (response.status == 200 && parseXml(response.body, root) && root.name == QLatin1String("CompleteMultipartUploadResult")) {
            m_done = true;
            return {};
        }
        // Errors arrive inside a 200 too: the body is what counts.
        HttpResponse failed = response;
        if (failed.status == 200)
            failed.status = root.name == QLatin1String("Error") ? 500 : 502;
        return m_fs->failure(failed, S3FileSystem::Op::Write, path);
    }

    void abort(bool keep) override {
        m_http.cancelAll();
        m_done = true;
        if (!keep && !m_upload.isEmpty())
            m_fs->send(m_http, {"DELETE", m_at.bucket, m_at.key, {{"uploadId", m_upload}}, {}, {}}, CancelToken());
    }

    QString partial() const override { return QString::fromUtf8(m_upload); }
    QString note() const override { return {}; }

private:
    FsError sendPart(const QByteArray &bytes, const CancelToken &token) {
        if (m_upload.isEmpty()) {
            const HttpResponse created = m_fs->send(m_http, {"POST", m_at.bucket, m_at.key, {{"uploads", ""}}, m_headers, {}}, token);
            Node root;
            if (created.status != 200 || !parseXml(created.body, root) || root.value(u"UploadId").isEmpty())
                return m_error = m_fs->failure(created, S3FileSystem::Op::Write, m_path);
            m_upload = root.value(u"UploadId").toUtf8();
        }
        while (m_http.inFlight() >= PartsInFlight && !m_error.failed())
            collect(token);
        if (m_error.failed())
            return m_error;
        const int part = m_nextPart++;
        const int number = m_http.start(m_fs->prepare(
            {"PUT", m_at.bucket, m_at.key, {{"partNumber", QByteArray::number(part)}, {"uploadId", m_upload}}, {}, bytes}));
        m_sending.insert(number, part);
        m_sizes.insert(part, bytes.size());
        return {};
    }

    // Takes the answer of one part, waiting for it unless not `wait`;
    // false when none had ended.
    bool collect(const CancelToken &token, bool wait = true) {
        HttpResponse response;
        const int number = m_http.waitAny(response, token, wait);
        if (number < 0)
            return false;
        const int part = m_sending.take(number);
        if (response.status == 200 && !response.headers.value("etag").isEmpty()) {
            m_etags.insert(part, response.headers.value("etag"));
        } else if (!m_error.failed()) {
            m_error = token.stopped() ? FsError(FsError::Cancelled, {}) : m_fs->failure(response, S3FileSystem::Op::Write, m_path);
            m_http.cancelAll();
            m_sending.clear();
        }
        return true;
    }

    S3FileSystem *m_fs;
    QString m_path;
    S3FileSystem::Where m_at;
    WriteOptions m_options;
    SigV4::Pairs m_headers;
    // Its own connections, so parts in flight never wait on browsing.
    HttpClient m_http;
    qint64 m_partSize;
    bool m_multipart;
    QByteArray m_buffer;
    QByteArray m_upload;
    QMap<int, QByteArray> m_etags;
    QHash<int, qint64> m_sizes;
    QHash<int, int> m_sending;
    int m_nextPart = 1;
    FsError m_error;
    bool m_done = false;
};

FsError S3FileSystem::openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) {
    if (const FsError error = ensureConnected(token); error.failed())
        return error;
    const Where at = where(options.path);
    if (!at.inside || Paths::name(options.path).contains(Mark))
        return FsError(FsError::NameRejected, tr("A file needs a name with something in it."));
    auto writer = std::make_unique<S3WriteStream>(this, options.path, options);
    const QByteArray upload = options.partial.toUtf8();
    if (!upload.isEmpty() && options.offset > 0) {
        // Carrying on: every part up to the checkpoint must be there, the
        // size it was sent at.
        const qint64 part = partSize(options.size);
        const int needed = int(options.offset / part);
        QMap<int, QByteArray> etags;
        QByteArray marker;
        bool whole = options.offset % part == 0;
        do {
            SigV4::Pairs query{{"uploadId", upload}};
            if (!marker.isEmpty())
                query.append({"part-number-marker", marker});
            const HttpResponse response = send(m_http, {"GET", at.bucket, at.key, query, {}, {}}, token);
            if (response.status != 200) {
                const FsError error = failure(response, Op::Write, options.path);
                if (error.kind != FsError::NotFound && error.kind != FsError::SourceChanged)
                    return error;
                whole = false;
                break;
            }
            Node root;
            parseXml(response.body, root);
            for (const Node &node : root.children) {
                const int n = node.value(u"PartNumber").toInt();
                if (node.name == QLatin1String("Part") && n <= needed && node.value(u"Size").toLongLong() == part)
                    etags.insert(n, node.value(u"ETag").toUtf8());
            }
            marker = root.value(u"IsTruncated") == QLatin1String("true") ? root.value(u"NextPartNumberMarker").toUtf8() : QByteArray();
        } while (!marker.isEmpty());
        if (whole && etags.size() == needed) {
            writer->resume(upload, etags);
            stream = std::move(writer);
            return {};
        }
        send(m_http, {"DELETE", at.bucket, at.key, {{"uploadId", upload}}, {}, {}}, token);
        FsError gone(FsError::SourceChanged, tr("The unfinished upload of %1 is incomplete, so it starts again.")
                                                 .arg(FileEntry::visibleName(Paths::name(options.path))));
        gone.retryable = true;
        return gone;
    }
    if (!upload.isEmpty()) {
        // Starting over, or dropping it: the old upload goes first.
        const HttpResponse response = send(m_http, {"DELETE", at.bucket, at.key, {{"uploadId", upload}}, {}, {}}, token);
        if (response.status != 204 && response.status != 200 && response.status != 404)
            return failure(response, Op::Delete, options.path);
    }
    stream = std::move(writer);
    return {};
}
