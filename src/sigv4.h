#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QPair>
#include <QString>

// AWS Signature Version 4, written here rather than through curl's
// CURLOPT_AWS_SIGV4, which signs headers only: Airlift also needs
// presigned links, and one signer does both. Checked against AWS's
// published examples (tests, s3_tests.cpp).
namespace SigV4 {

struct Credentials {
    QString accessKey, secretKey;
    // Temporary credentials carry one; empty otherwise.
    QString sessionToken;
};

using Pairs = QList<QPair<QByteArray, QByteArray>>;

// One request as it will be sent. The path and query are as they read,
// not yet percent-encoded: the signer and the URL encode them the same way.
struct Request {
    QByteArray method;
    // "/bucket/key" or "/key", never normalised: S3 keys may hold "//",
    // "." and "..", and each is its own object.
    QByteArray path;
    Pairs query;
    // Every header listed here is signed; host must be one of them.
    Pairs headers;
    // The body's SHA-256 in hex, or UNSIGNED-PAYLOAD.
    QByteArray payloadHash;
};

// AWS's UriEncode: every byte but A-Z a-z 0-9 - . _ ~ as %XX, and '/' too
// unless it separates a path.
QByteArray uriEncode(const QByteArray &bytes, bool encodeSlash);
// The query as the canonical request and the URL both write it.
QByteArray canonicalQuery(const Pairs &query);
QByteArray canonicalRequest(const Request &request);
QByteArray stringToSign(const Request &request, const QByteArray &region, const QDateTime &when);
QByteArray signature(const Credentials &credentials, const QByteArray &region, const QDateTime &when,
                     const QByteArray &stringToSign);

// Adds x-amz-date, x-amz-content-sha256 and any session token to the
// request's headers, then the Authorization header.
void sign(Request &request, const Credentials &credentials, const QByteArray &region, const QDateTime &when);
// The query that presigns the request for `expires` seconds (at most a
// week), X-Amz-Signature last: append it to the URL after '?'.
QByteArray presign(const Request &request, const Credentials &credentials, const QByteArray &region, const QDateTime &when,
                   qint64 expires);

QByteArray sha256Hex(const QByteArray &bytes);
inline constexpr char UnsignedPayload[] = "UNSIGNED-PAYLOAD";

} // namespace SigV4
