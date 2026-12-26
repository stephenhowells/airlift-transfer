#pragma once

#include <QCoreApplication>
#include <QMutex>
#include <functional>

#include "filesystem.h"
#include "httpclient.h"
#include "prompter.h"
#include "secretstore.h"
#include "server.h"
#include "sigv4.h"

// Amazon S3, S3-compatible services and Cloudflare R2 (a preset of this,
// with its own rules), over HTTPS through libcurl and our own SigV4 signer.
//
// Paths are /bucket/key. Folders are shared prefixes: a key's segments are
// names, and two names that S3 allows but a path can't hold get Airlift's
// marker, NUL, which no other file system's names contain:
// - an empty segment ("a//b", or a key starting with "/") is named "\0";
// - a prefix whose name an object also has ("docs" and "docs/x") is named
//   "docs\0", so both can be listed, chosen and acted on.
// FileEntry::visibleName shows the first as ␀ and drops the second's mark.
class S3FileSystem : public FileSystem {
    Q_DECLARE_TR_FUNCTIONS(S3FileSystem)

public:
    // Told, on the worker's thread, what the window should keep: a bucket's
    // real region, or the bucket chosen for a key that can't list them.
    struct Hooks {
        std::function<void(const QString &bucket, const QString &region)> regionFound;
        std::function<void(const QString &bucket)> bucketChosen;
    };

    S3FileSystem(Server server, Prompter *prompter, SecretStore *secrets, Hooks hooks = {});
    ~S3FileSystem() override;

    Capabilities capabilities() const override;
    FsError list(const QString &path, ListSink &sink, const CancelToken &token) override;
    FsError stat(const QString &path, FileEntry &entry, const CancelToken &token) override;
    FsError makeFolder(const QString &path, const CancelToken &token) override;
    FsError rename(const QString &from, const QString &to, const CancelToken &token) override;
    FsError trash(const QStringList &paths, QStringList &trashed, const CancelToken &token) override;
    FsError restore(const QString &trashed, const QString &original, const CancelToken &token) override;
    FsError remove(const QStringList &paths, const CancelToken &token) override;
    FsError setPermissions(const QString &path, quint32 mode, const CancelToken &token) override;
    FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream, const CancelToken &token) override;
    FsError openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) override;
    FsError link(const QString &path, qint64 seconds, QString &url, const CancelToken &token) override;
    FsError md5(const QString &path, QByteArray &md5, const CancelToken &token) override;
    FsError count(const QString &path, qint64 &items, const CancelToken &token) override;
    FsError connect(const CancelToken &token) override;
    QString home() const override { return m_home; }
    bool connected() const override { return m_connected; }
    void interrupt() override;

    // The parts a file of `size` bytes is sent in: 16 MiB, or more to stay
    // within 10,000 parts, in whole MiB; every part but the last the same.
    static qint64 partSize(qint64 size);
    // Files larger than this go up in parts.
    static constexpr qint64 MultipartAbove = qint64(64) << 20;

private:
    friend class S3WriteStream;
    friend class S3ReadStream;
    struct Where {
        QString bucket;
        QByteArray key;
        // Below the bucket: a folder there is the prefix key + "/", even
        // when the key is empty ("/b/\0" is the prefix "/").
        bool inside = false;
        QByteArray prefix() const { return inside ? key + '/' : QByteArray(); }
    };
    struct Call {
        QByteArray method;
        QString bucket;
        QByteArray key;
        SigV4::Pairs query;
        SigV4::Pairs headers;
        QByteArray body;
    };
    enum class Op { List, Read, Write, Delete, Copy, MakeFolder, SignIn };

    Where where(const QString &path) const;
    // Where a bucket's key is: "https://host[:port]", the host header, and
    // the path to sign and send.
    void address(const QString &bucket, const QByteArray &key, QByteArray &origin, QByteArray &hostPort, QByteArray &path) const;
    // The request, signed for the bucket's region.
    HttpRequest prepare(const Call &call) const;
    // Sends it; a wrong-region answer is followed once.
    HttpResponse send(HttpClient &client, const Call &call, const CancelToken &token);
    FsError failure(const HttpResponse &response, Op op, const QString &path) const;
    // The object's MD5 from its HEAD, or empty when its ETag isn't one.
    QByteArray md5Of(const QString &bucket, const HttpResponse &head) const;
    FsError ensureConnected(const CancelToken &token);
    QString regionOf(const QString &bucket) const;
    // Every key under a prefix, for deleting, renaming and counting.
    struct Key {
        QByteArray name;
        qint64 size = 0;
        QByteArray etag;
    };
    FsError keysUnder(const QString &bucket, const QByteArray &prefix, QList<Key> &keys, const CancelToken &token);
    FsError copyObject(const QString &bucket, const QByteArray &from, const QByteArray &to, qint64 size, const CancelToken &token);
    // With `unchanged`, each only while its ETag is still the one listed.
    FsError deleteKeys(const QString &bucket, const QList<Key> &keys, bool unchanged, const CancelToken &token);
    FsError changedWhileMoving(const QString &key) const;
    // R2 takes one write a second to a key: waits out the rest of it.
    void spaceWrite(const QString &bucket, const QByteArray &key);

    Server m_server;
    Prompter *m_prompter;
    SecretStore *m_secrets;
    Hooks m_hooks;
    SigV4::Credentials m_credentials;
    HttpClient m_http;
    // Uploads' own clients, so interrupt() reaches them too.
    QMutex m_clientsLock;
    QList<HttpClient *> m_clients;
    QString m_home;
    bool m_connected = false;
    // Buckets this key may open though it can't list them.
    QStringList m_known;
};
