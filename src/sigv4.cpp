#include "sigv4.h"

#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <algorithm>

namespace SigV4 {

namespace {

QByteArray amzDate(const QDateTime &when) {
    return when.toUTC().toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'")).toLatin1();
}

QByteArray day(const QDateTime &when) {
    return when.toUTC().toString(QStringLiteral("yyyyMMdd")).toLatin1();
}

QByteArray scope(const QByteArray &region, const QDateTime &when) {
    return day(when) + '/' + region + "/s3/aws4_request";
}

QByteArray hmac(const QByteArray &key, const QByteArray &message) {
    return QMessageAuthenticationCode::hash(message, key, QCryptographicHash::Sha256);
}

// Header values are signed trimmed, with runs of spaces as one.
QByteArray tidy(const QByteArray &value) {
    return value.simplified();
}

// Lowercased names, sorted; a name given twice is signed once, its values
// joined with commas, as HTTP joins them.
Pairs canonicalHeaders(const Pairs &headers) {
    Pairs sorted;
    for (const auto &[name, value] : headers) {
        const QByteArray lower = name.toLower();
        auto same = std::find_if(sorted.begin(), sorted.end(), [&](const auto &pair) { return pair.first == lower; });
        if (same != sorted.end())
            same->second += ',' + tidy(value);
        else
            sorted.append({lower, tidy(value)});
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return sorted;
}

QByteArray signedHeaders(const Pairs &canonical) {
    QByteArrayList names;
    for (const auto &pair : canonical)
        names << pair.first;
    return names.join(';');
}

void add(Pairs &pairs, const QByteArray &name, const QByteArray &value) {
    pairs.append(qMakePair(name, value));
}

} // namespace

QByteArray sha256Hex(const QByteArray &bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

QByteArray uriEncode(const QByteArray &bytes, bool encodeSlash) {
    static const char hex[] = "0123456789ABCDEF";
    QByteArray encoded;
    encoded.reserve(bytes.size() * 3 / 2);
    for (const char c : bytes) {
        const auto u = static_cast<unsigned char>(c);
        if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '-' || u == '.' || u == '_'
            || u == '~' || (u == '/' && !encodeSlash)) {
            encoded += c;
        } else {
            encoded += '%';
            encoded += hex[u >> 4];
            encoded += hex[u & 15];
        }
    }
    return encoded;
}

QByteArray canonicalQuery(const Pairs &query) {
    Pairs encoded;
    for (const auto &[name, value] : query)
        encoded.append({uriEncode(name, true), uriEncode(value, true)});
    std::sort(encoded.begin(), encoded.end());
    QByteArrayList parts;
    for (const auto &[name, value] : encoded)
        parts << name + '=' + value;
    return parts.join('&');
}

QByteArray canonicalRequest(const Request &request) {
    const Pairs headers = canonicalHeaders(request.headers);
    QByteArray lines;
    for (const auto &[name, value] : headers)
        lines += name + ':' + value + '\n';
    return request.method + '\n' + uriEncode(request.path.isEmpty() ? QByteArray("/") : request.path, false) + '\n'
         + canonicalQuery(request.query) + '\n' + lines + '\n' + signedHeaders(headers) + '\n' + request.payloadHash;
}

QByteArray stringToSign(const Request &request, const QByteArray &region, const QDateTime &when) {
    return "AWS4-HMAC-SHA256\n" + amzDate(when) + '\n' + scope(region, when) + '\n' + sha256Hex(canonicalRequest(request));
}

QByteArray signature(const Credentials &credentials, const QByteArray &region, const QDateTime &when,
                     const QByteArray &toSign) {
    QByteArray key = hmac("AWS4" + credentials.secretKey.toUtf8(), day(when));
    key = hmac(key, region);
    key = hmac(key, "s3");
    key = hmac(key, "aws4_request");
    return hmac(key, toSign).toHex();
}

void sign(Request &request, const Credentials &credentials, const QByteArray &region, const QDateTime &when) {
    add(request.headers, "x-amz-date", amzDate(when));
    add(request.headers, "x-amz-content-sha256", request.payloadHash);
    if (!credentials.sessionToken.isEmpty())
        add(request.headers, "x-amz-security-token", credentials.sessionToken.toUtf8());
    const QByteArray names = signedHeaders(canonicalHeaders(request.headers));
    const QByteArray proof = signature(credentials, region, when, stringToSign(request, region, when));
    add(request.headers, "Authorization", "AWS4-HMAC-SHA256 Credential=" + credentials.accessKey.toUtf8() + '/'
                                                 + scope(region, when) + ",SignedHeaders=" + names + ",Signature=" + proof);
}

QByteArray presign(const Request &request, const Credentials &credentials, const QByteArray &region, const QDateTime &when,
                   qint64 expires) {
    Request signing = request;
    signing.payloadHash = UnsignedPayload;
    add(signing.query, "X-Amz-Algorithm", "AWS4-HMAC-SHA256");
    add(signing.query, "X-Amz-Credential", credentials.accessKey.toUtf8() + '/' + scope(region, when));
    add(signing.query, "X-Amz-Date", amzDate(when));
    add(signing.query, "X-Amz-Expires", QByteArray::number(std::clamp<qint64>(expires, 1, 604800)));
    if (!credentials.sessionToken.isEmpty())
        add(signing.query, "X-Amz-Security-Token", credentials.sessionToken.toUtf8());
    add(signing.query, "X-Amz-SignedHeaders", signedHeaders(canonicalHeaders(signing.headers)));
    const QByteArray proof = signature(credentials, region, when, stringToSign(signing, region, when));
    return canonicalQuery(signing.query) + "&X-Amz-Signature=" + proof;
}

} // namespace SigV4
