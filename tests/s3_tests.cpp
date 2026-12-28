#include <QCryptographicHash>
#include <QtTest>
#include <future>

#include "connection.h"
#include "fakes3.h"
#include "synchelpers.h"
#include "localfilesystem.h"
#include "processsetup.h"
#include "prompter.h"
#include "s3filesystem.h"
#include "secretstore.h"
#include "sigv4.h"
#include "transfer.h"
#include "transferengine.h"

namespace {

// AWS's example credentials and moment, from the SigV4 pages of the S3
// developer guide (sig-v4-header-based-auth, sigv4-query-string-auth).
const SigV4::Credentials Example{QStringLiteral("AKIAIOSFODNN7EXAMPLE"), QStringLiteral("wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"), {}};
const QDateTime ExampleTime = QDateTime(QDate(2013, 5, 24), QTime(0, 0), QTimeZone::UTC);
const QByteArray EmptyHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

const QString Key = QStringLiteral("AKIAFAKEFAKEFAKE0001"), Secret = QStringLiteral("fake/secret+key=one");
const QString ScopedKey = QStringLiteral("AKIAFAKEFAKESCOPED01"), ScopedSecret = QStringLiteral("scoped-secret");
const QString R2Token = QStringLiteral("r2-api-token-value");

struct CollectingSink : ListSink {
    FileEntries entries;
    void add(const FileEntries &chunk) override { entries += chunk; }
};

QByteArray noise(qint64 size, quint32 seed) {
    QByteArray bytes(size, Qt::Uninitialized);
    quint32 x = seed * 2654435761u + 1;
    for (qint64 i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        bytes[i] = char(x);
    }
    return bytes;
}

QByteArray sha256(const QByteArray &bytes) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(bytes);
}

QByteArray authorizationOf(const SigV4::Request &request) {
    for (const auto &[name, value] : request.headers)
        if (name == "Authorization")
            return value;
    return {};
}

} // namespace

// S3 and R2 through a fake server that checks every signature on its own
// (tests/fakes3.py), and the signer against AWS's published examples.
class S3Tests : public QObject {
    Q_OBJECT

    QString script() const { return QFINDTESTDATA("tests/fakes3.py"); }

    // Two keys: one for the whole account, one that may only open "media"
    // (an R2 token scoped to a bucket, an IAM key without ListAllMyBuckets).
    // R2's secret is the SHA-256 of its API token.
    QJsonObject config(const QString &flavor) const {
        const bool r2 = flavor == QLatin1String("r2");
        const QString secret = r2 ? QString::fromLatin1(sha256(R2Token.toUtf8())) : Secret;
        QJsonObject buckets{{"media", QJsonObject{}}};
        if (!r2)
            buckets.insert("eu-photos", QJsonObject{{"region", "eu-west-1"}});
        return {{"flavor", flavor},
                {"pageSize", 5},
                {"sameKeyWriteInterval", r2 ? 1.0 : 0.0},
                {"credentials", QJsonArray{QJsonObject{{"accessKey", Key}, {"secretKey", secret}},
                                           QJsonObject{{"accessKey", ScopedKey}, {"secretKey", ScopedSecret}, {"buckets", QJsonArray{"media"}}, {"listBuckets", false}},
                                           QJsonObject{{"accessKey", "AKIAFAKESESSION00001"}, {"secretKey", Secret}, {"sessionToken", "session-token-7Hq"}}}},
                {"buckets", buckets}};
    }
    Server server(const FakeS3 &fake, Server::Protocol protocol = Server::S3, const QString &key = Key) const {
        Server s;
        s.id = "s3test";
        s.protocol = protocol;
        s.accessKey = key;
        s.endpoint = fake.endpoint();
        s.pathStyle = true;
        if (protocol == Server::R2)
            s.account = "0123456789abcdef0123456789abcdef";
        return s;
    }
    // A session on the test's own thread, its secret already in the keyring.
    std::unique_ptr<S3FileSystem> open(const Server &s, const QString &secret, S3FileSystem::Hooks hooks = {}) {
        m_secrets.store(s.secretAccount(), "test", secret);
        return std::make_unique<S3FileSystem>(s, nullptr, &m_secrets, std::move(hooks));
    }
    QStringList names(FileSystem &fs, const QString &path, FsError *error = nullptr) {
        CollectingSink sink;
        const FsError failed = fs.list(path, sink, CancelToken());
        if (error)
            *error = failed;
        QStringList result;
        for (const FileEntry &entry : std::as_const(sink.entries))
            result << entry.name;
        result.sort();
        return result;
    }
    QByteArray fetch(FileSystem &fs, const QString &path) {
        std::unique_ptr<ReadStream> stream;
        if (const FsError error = fs.openRead(path, 0, stream, CancelToken()); error.failed())
            return "(failed) " + error.message.toUtf8();
        QByteArray all;
        QByteArray buffer(1 << 20, Qt::Uninitialized);
        for (FsError error;;) {
            const qint64 n = stream->read(buffer.data(), buffer.size(), error, CancelToken());
            if (n < 0)
                return "(failed) " + error.message.toUtf8();
            if (n == 0)
                return all;
            all.append(buffer.constData(), n);
        }
    }

    // One file from `from` to `to` on this thread. `stopAt` suspends (or
    // cancels) at the first checkpoint past it; the plan keeps what to
    // carry on from.
    struct Send {
        TransferPlan plan;
        qint64 stopAt = -1;
        bool suspend = true;
    };
    TransferOutcome send(FileSystem &from, FileSystem &to, Send &job) {
        TransferProgress progress;
        CancelToken token;
        const TransferPlan plan = job.plan;
        const auto sink = [&](const QString &, const QString &partial, qint64 landed, qint64 size, qint64 modified,
                                const QString &version) {
            job.plan.partial = partial;
            job.plan.checkpoint = landed;
            job.plan.size = size;
            job.plan.modified = modified;
            job.plan.version = version;
            if (job.stopAt >= 0 && landed > job.stopAt)
                job.suspend ? token.suspend() : token.cancel();
        };
        return runTransfer(from, to, plan, progress, sink, token);
    }
    Send upload(const QString &local, const QString &remote) const {
        Send job;
        job.plan.id = "t1";
        job.plan.sourcePath = local;
        job.plan.destPath = remote;
        return job;
    }

    // Answers the worker's questions in order, and keeps what was asked.
    struct Asker {
        Prompter prompter;
        QList<QVariantMap> asked;
        QStringList answers;
        Asker() {
            QObject::connect(&prompter, &Prompter::currentChanged, &prompter, [this] {
                const QVariantMap question = prompter.current();
                if (question.isEmpty())
                    return;
                asked << question;
                const bool any = !answers.isEmpty();
                prompter.answer(question.value("id").toInt(), any, any ? QStringList{answers.takeFirst()} : QStringList());
            });
        }
    };
    // Runs `work` on a connection's thread, where it may ask, and waits.
    FsError call(Connection &connection, std::function<FsError(FileSystem &, const CancelToken &)> work) {
        std::optional<FsError> result;
        QObject context;
        connection.run<FsError>(
            &context, [work](FileSystem &fs, const CancelToken &token, RequestId) { return work(fs, token); },
            [&](RequestId, const FsError &error) { result = error; });
        (void)QTest::qWaitFor([&] { return result.has_value(); }, 20000);
        return result.value_or(FsError(FsError::Timeout, "The test gave up waiting."));
    }

    MemorySecretStore m_secrets;
    QTemporaryDir m_dir;

private slots:
    // The four header examples: what is signed, and each signature.
    void signerMatchesAwsHeaderExamples() {
        struct Case {
            QByteArray method, path;
            SigV4::Pairs query, headers;
            QByteArray payload, stringToSign, signature;
        };
        const QList<Case> cases{
            {"GET", "/test.txt", {}, {{"Host", "examplebucket.s3.amazonaws.com"}, {"Range", "bytes=0-9"}}, EmptyHash,
             "7344ae5b7ee6c3e7e6b0fe0640412a37625d1fbfff95c48bbb2dc43964946972",
             "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"},
            {"PUT", "/test$file.text", {},
             {{"Date", "Fri, 24 May 2013 00:00:00 GMT"}, {"Host", "examplebucket.s3.amazonaws.com"},
              {"x-amz-storage-class", "REDUCED_REDUNDANCY"}},
             "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072",
             "9e0e90d9c76de8fa5b200d8c849cd5b8dc7a3be3951ddb7f6a76b4158342019d",
             "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd"},
            {"GET", "/", {{"lifecycle", ""}}, {{"Host", "examplebucket.s3.amazonaws.com"}}, EmptyHash,
             "9766c798316ff2757b517bc739a67f6213b4ab36dd5da2f94eaebf79c77395ca",
             "fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543"},
            {"GET", "/", {{"prefix", "J"}, {"max-keys", "2"}}, {{"Host", "examplebucket.s3.amazonaws.com"}}, EmptyHash,
             "df57d21db20da04d7fa30298dd4488ba3a2b47ca3a489c74750e0f1e7df1b9b7",
             "34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7"},
        };
        for (const Case &example : cases) {
            SigV4::Request request{example.method, example.path, example.query, example.headers, example.payload};
            SigV4::sign(request, Example, "us-east-1", ExampleTime);
            const QByteArray authorization = authorizationOf(request);
            QVERIFY2(authorization.endsWith("Signature=" + example.signature), authorization.constData());
            QVERIFY(authorization.startsWith("AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request,"));
            // The string to sign, before the Authorization header joined.
            request.headers.removeLast();
            QCOMPARE(SigV4::stringToSign(request, "us-east-1", ExampleTime).split('\n').last(),
                     example.stringToSign);
        }
    }

    // The presigned GET example, down to the URL.
    void signerMatchesAwsPresignedExample() {
        const SigV4::Request request{"GET", "/test.txt", {}, {{"Host", "examplebucket.s3.amazonaws.com"}}, {}};
        const QByteArray query = SigV4::presign(request, Example, "us-east-1", ExampleTime, 86400);
        QCOMPARE(QByteArray("https://examplebucket.s3.amazonaws.com/test.txt?") + query,
                 QByteArray("https://examplebucket.s3.amazonaws.com/test.txt?X-Amz-Algorithm=AWS4-HMAC-SHA256"
                            "&X-Amz-Credential=AKIAIOSFODNN7EXAMPLE%2F20130524%2Fus-east-1%2Fs3%2Faws4_request"
                            "&X-Amz-Date=20130524T000000Z&X-Amz-Expires=86400&X-Amz-SignedHeaders=host"
                            "&X-Amz-Signature=aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404"));
    }

    // Keys are signed as they are: never normalised, '/' kept, the rest of
    // the bytes encoded, space as %20.
    void signerEncodesKeysAsS3Does() {
        QCOMPARE(SigV4::uriEncode("/a b/ü/~x_-.y/+=&?", false), QByteArray("/a%20b/%C3%BC/~x_-.y/%2B%3D%26%3F"));
        QCOMPARE(SigV4::uriEncode("a/b", true), QByteArray("a%2Fb"));
        const SigV4::Request odd{"GET", "/media//./../x", {}, {{"host", "h"}}, EmptyHash};
        QCOMPARE(SigV4::canonicalRequest(odd).split('\n').at(1), QByteArray("/media//./../x"));
    }

    // Without a bucket: the account's buckets. One in another region is
    // followed there once, and its region kept for next time.
    void listsBucketsAndFollowsTheirRegion() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        fake.put("eu-photos", "beach.jpg", "sand");
        QStringList found;
        auto fs = open(server(fake), Secret, {[&](const QString &bucket, const QString &region) { found << bucket + '=' + region; }, {}});
        QCOMPARE(names(*fs, "/"), QStringList({"eu-photos", "media"}));
        QCOMPARE(fs->home(), QString("/"));
        QCOMPARE(names(*fs, "/eu-photos"), QStringList{"beach.jpg"});
        QCOMPARE(found, QStringList{"eu-photos=eu-west-1"});
        fake.resetLog();
        QCOMPARE(fetch(*fs, "/eu-photos/beach.jpg"), QByteArray("sand"));
        for (const QJsonValue &entry : fake.log()) {
            QCOMPARE(entry["status"].toInt() / 100, 2);
            QCOMPARE(entry["region"].toString(), QString("eu-west-1"));
        }
    }

    // Keys S3 allows that a path can't hold: an empty segment, a leading
    // "/", a name that is both an object and a prefix. Empty-folder markers
    // are hidden, listings run to the end, and odd bytes survive the trip.
    void showsEveryKeyAsAName() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        const QStringList keys{"docs", "docs/x.txt", "a//b.txt", "/lead.txt", "café menu/résumé v1.txt", "+=&!'()*.txt", "empty/"};
        for (const QString &key : keys)
            fake.put("media", key, key == "empty/" ? QByteArray() : key.toUtf8());
        for (int i = 0; i < 12; ++i)
            fake.put("media", QString("many/%1.txt").arg(i, 2, 10, QChar('0')), "x");
        auto fs = open(server(fake), Secret);
        const QString nul(QChar(0));
        QCOMPARE(names(*fs, "/media"), QStringList({nul, "+=&!'()*.txt", "a", "café menu", "docs", "docs" + nul, "empty", "many"}));
        QCOMPARE(names(*fs, "/media/a"), QStringList{nul});
        QCOMPARE(names(*fs, "/media/a/" + nul), QStringList{"b.txt"});
        QCOMPARE(names(*fs, "/media/" + nul), QStringList{"lead.txt"});
        QCOMPARE(names(*fs, "/media/docs" + nul), QStringList{"x.txt"});
        QCOMPARE(names(*fs, "/media/empty"), QStringList());
        fake.resetLog();
        QCOMPARE(names(*fs, "/media/many").size(), 12);
        QCOMPARE(fake.requests("ListObjectsV2").size(), 3);
        FileEntry entry;
        QVERIFY(!fs->stat("/media/docs", entry, CancelToken()).failed());
        QCOMPARE(entry.type, FileEntry::File);
        QVERIFY(!fs->stat("/media/docs" + nul, entry, CancelToken()).failed());
        QCOMPARE(entry.type, FileEntry::Folder);

        QCOMPARE(fetch(*fs, "/media/a/" + nul + "/b.txt"), QByteArray("a//b.txt"));
        QCOMPARE(fetch(*fs, "/media/" + nul + "/lead.txt"), QByteArray("/lead.txt"));
        QCOMPARE(fetch(*fs, "/media/café menu/résumé v1.txt"), QString("café menu/résumé v1.txt").toUtf8());
        QCOMPARE(fetch(*fs, "/media/+=&!'()*.txt"), QByteArray("+=&!'()*.txt"));
        QCOMPARE(fetch(*fs, "/media/docs"), QByteArray("docs"));

        writeFile(m_dir.filePath("odd.txt"), "odd");
        LocalFileSystem local;
        Send job = upload(m_dir.filePath("odd.txt"), "/media/a/" + nul + "/new +=ü.txt");
        QCOMPARE(send(local, *fs, job).result, TransferOutcome::Done);
        const QJsonObject sent = fake.objects("media").value("a//new +=ü.txt");
        QCOMPARE(sent["size"].toInt(), 3);
        QCOMPARE(sent["contentType"].toString(), QString("text/plain"));
    }

    // Folders, deleting, renaming (copy then delete) and counting.
    void changesFoldersAndFiles() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        for (int i = 0; i < 7; ++i)
            fake.put("media", QString("old/%1.txt").arg(i), "x");
        fake.put("media", "old/deep/z.txt", "z");
        fake.put("media", "one.txt", "1");
        auto fs = open(server(fake), Secret);

        QVERIFY(!fs->makeFolder("/media/new", CancelToken()).failed());
        QVERIFY(fake.objects("media").contains("new/"));
        QCOMPARE(fs->makeFolder("/media/new", CancelToken()).kind, FsError::Exists);
        qint64 items = 0;
        QVERIFY(!fs->count("/media/old", items, CancelToken()).failed());
        QCOMPARE(items, 8);

        QVERIFY(!fs->rename("/media/old", "/media/moved", CancelToken()).failed());
        QHash<QString, QJsonObject> objects = fake.objects("media");
        QVERIFY(objects.contains("moved/deep/z.txt"));
        QVERIFY(objects.contains("moved/6.txt"));
        QVERIFY(!objects.contains("old/0.txt"));
        QCOMPARE(fs->rename("/media/one.txt", "/media/moved", CancelToken()).kind, FsError::Exists);
        QVERIFY(!fs->rename("/media/one.txt", "/media/two.txt", CancelToken()).failed());
        QCOMPARE(fetch(*fs, "/media/two.txt"), QByteArray("1"));

        QVERIFY(!fs->remove({"/media/moved", "/media/two.txt", "/media/new"}, CancelToken()).failed());
        QCOMPARE(fake.objects("media").size(), 0);
    }

    // A copy can fail inside a 200: the rename stops and nothing is lost.
    void aCopyThatFailsInsideA200IsAFailure() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        fake.put("media", "a.txt", "a");
        auto fs = open(server(fake), Secret);
        fake.fault({{"op", "CopyObject"}, {"action", "error-in-200"}});
        const FsError error = fs->rename("/media/a.txt", "/media/b.txt", CancelToken());
        QCOMPARE(error.kind, FsError::ServerError);
        QCOMPARE(fake.objects("media").keys(), QStringList{"a.txt"});
        QVERIFY(!fs->rename("/media/a.txt", "/media/b.txt", CancelToken()).failed());
        QCOMPARE(fake.objects("media").keys(), QStringList{"b.txt"});
    }

    // Above 64 MiB: equal 16 MiB parts (R2 refuses unequal ones), several
    // in flight at once, the file's type and time kept, and back down
    // again byte for byte.
    void sendsLargeFilesInEqualPartsAtOnce() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        const qint64 size = (qint64(70) << 20) + 123;
        const QByteArray bytes = noise(size, 7);
        writeFile(m_dir.filePath("big.bin"), bytes);
        const QDateTime modified(QDate(2024, 3, 9), QTime(10, 11, 12, 345), QTimeZone::UTC);
        QFile file(m_dir.filePath("big.bin"));
        QVERIFY(file.open(QIODevice::ReadWrite) && file.setFileTime(modified, QFileDevice::FileModificationTime));
        file.close();
        LocalFileSystem local;
        auto fs = open(server(fake, Server::R2), QString::fromLatin1(sha256(R2Token.toUtf8())));
        // Each part takes half a second: one at a time would take 2.5.
        fake.fault({{"op", "UploadPart"}, {"action", "slow"}, {"delay", 0.5}, {"times", -1}});
        Send job = upload(m_dir.filePath("big.bin"), "/media/big.bin");
        QElapsedTimer clock;
        clock.start();
        const TransferOutcome out = send(local, *fs, job);
        QCOMPARE(out.result, TransferOutcome::Done);
        QVERIFY2(clock.elapsed() < 2000, qPrintable(QString::number(clock.elapsed())));
        // Each part's SHA-256 is signed and checked, so no size-only note.
        QVERIFY2(out.notes.isEmpty(), qPrintable(out.notes.join(" ")));
        QList<qint64> parts;
        for (const QJsonObject &entry : fake.requests("UploadPart"))
            parts << entry["partNumber"].toInt();
        std::sort(parts.begin(), parts.end());
        QCOMPARE(parts, QList<qint64>({1, 2, 3, 4, 5}));
        const QJsonObject object = fake.objects("media").value("big.bin");
        QCOMPARE(object["sha256"].toString().toLatin1(), sha256(bytes));
        QVERIFY(object["etag"].toString().endsWith("-5\""));
        QCOMPARE(object["metadata"].toObject()["mtime"].toString(), QString("1709979072.345000000"));
        QCOMPARE(object["contentType"].toString(), QString("application/octet-stream"));
        QVERIFY(fake.uploads().isEmpty());

        Send down;
        down.plan.id = "t2";
        down.plan.sourcePath = "/media/big.bin";
        down.plan.destPath = m_dir.filePath("back.bin");
        const TransferOutcome back = send(*fs, local, down);
        QCOMPARE(back.result, TransferOutcome::Done);
        QCOMPARE(sha256(readFile(m_dir.filePath("back.bin"))), sha256(bytes));
        // A download's bytes aren't hashed, only counted, and the details say so.
        QVERIFY2(back.notes.join(" ").contains("Checked by size only"), qPrintable(back.notes.join(" ")));
    }

    // Suspended partway, an upload carries on with the parts already
    // there; cancelled, it is aborted on the server.
    void carriesOnAnUploadAndAbortsACancelledOne() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        const qint64 size = qint64(130) << 20;
        const QByteArray bytes = noise(size, 3);
        writeFile(m_dir.filePath("big.bin"), bytes);
        LocalFileSystem local;
        auto fs = open(server(fake), Secret);

        // Parts 3 to 6 are slow: the seventh waits for room, and the
        // checkpoint after it finds the first parts landed, the rest not.
        const QJsonObject slow{{"op", "UploadPart"}, {"action", "slow"}, {"delay", 2.0}, {"after", 2}, {"times", 4}};
        fake.fault(slow);
        Send job = upload(m_dir.filePath("big.bin"), "/media/big.bin");
        job.stopAt = 16 << 20;
        QCOMPARE(send(local, *fs, job).result, TransferOutcome::Stopped);
        QVERIFY(!job.plan.partial.isEmpty());
        QVERIFY2(job.plan.checkpoint >= (32 << 20) && job.plan.checkpoint % (16 << 20) == 0, qPrintable(QString::number(job.plan.checkpoint)));
        QCOMPARE(fake.uploads().size(), 1);
        QCOMPARE(fake.uploads().first()["uploadId"].toString(), job.plan.partial);

        // Parts cut off by the suspend are logged once their delay ends:
        // only requests that arrived after carrying on count.
        const double resumedAt = QDateTime::currentMSecsSinceEpoch() / 1000.0;
        job.stopAt = -1;
        const TransferOutcome out = send(local, *fs, job);
        QCOMPARE(out.result, TransferOutcome::Done);
        QVERIFY(out.resumedFrom >= (32 << 20));
        const auto since = [&](const QString &op) {
            const QList<QJsonObject> requests = fake.requests(op);
            return qint64(std::count_if(requests.cbegin(), requests.cend(),
                                        [&](const QJsonObject &entry) { return entry["time"].toDouble() >= resumedAt; }));
        };
        QCOMPARE(since("UploadPart"), 9 - out.resumedFrom / (16 << 20));
        QCOMPARE(since("CreateMultipartUpload"), qint64(0));
        QCOMPARE(fake.objects("media").value("big.bin")["sha256"].toString().toLatin1(), sha256(bytes));
        QVERIFY(fake.uploads().isEmpty());

        fake.fault(slow);
        Send cancelled = upload(m_dir.filePath("big.bin"), "/media/other.bin");
        cancelled.stopAt = 16 << 20;
        cancelled.suspend = false;
        QCOMPARE(send(local, *fs, cancelled).result, TransferOutcome::Stopped);
        QVERIFY(fake.uploads().isEmpty());
        QVERIFY(!fake.objects("media").contains("other.bin"));
    }

    // Complete can fail inside a 200: the parts stay, and the next try
    // sends only the short last one before completing.
    void aCompleteThatFailsInsideA200CarriesOn() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        const QByteArray bytes = noise((qint64(70) << 20) + 5, 11);
        writeFile(m_dir.filePath("big.bin"), bytes);
        LocalFileSystem local;
        auto fs = open(server(fake), Secret);
        fake.fault({{"op", "CompleteMultipartUpload"}, {"action", "error-in-200"}});
        Send job = upload(m_dir.filePath("big.bin"), "/media/big.bin");
        TransferOutcome out = send(local, *fs, job);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY(out.error.retryable);
        QVERIFY(!fake.objects("media").contains("big.bin"));
        QCOMPARE(job.plan.checkpoint, qint64(64) << 20);
        fake.resetLog();
        out = send(local, *fs, job);
        QCOMPARE(out.result, TransferOutcome::Done);
        QCOMPARE(fake.requests("UploadPart").size(), 1);
        QCOMPARE(fake.objects("media").value("big.bin")["sha256"].toString().toLatin1(), sha256(bytes));
    }

    // A download whose connection drops mid-body carries on from what
    // landed, still pinned to the same object.
    void aDroppedDownloadCarriesOn() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        const QByteArray bytes = noise(20 << 20, 5);
        fake.put("media", "big.bin", bytes);
        LocalFileSystem local;
        auto fs = open(server(fake, Server::R2), QString::fromLatin1(sha256(R2Token.toUtf8())));
        fake.fault({{"op", "GetObject"}, {"action", "drop-mid-body"}, {"after", 1}});
        Send job;
        job.plan.id = "t3";
        job.plan.sourcePath = "/media/big.bin";
        job.plan.destPath = m_dir.filePath("down.bin");
        TransferOutcome out = send(*fs, local, job);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QVERIFY(out.error.retryable);
        QCOMPARE(job.plan.checkpoint, qint64(8) << 20);
        out = send(*fs, local, job);
        QCOMPARE(out.result, TransferOutcome::Done);
        QCOMPARE(out.resumedFrom, qint64(8) << 20);
        QCOMPARE(sha256(readFile(m_dir.filePath("down.bin"))), sha256(bytes));
        // The first 8 MiB came in an earlier attempt and weren't hashed, so
        // the MD5 ETag can't be compared: checked by size, and it says so.
        QVERIFY2(out.notes.join(" ").contains("Checked by size only"), qPrintable(out.notes.join(" ")));

        // Replaced meanwhile by an object of the same size and time, it
        // starts again rather than splicing the new one onto the old.
        const QJsonObject sameTime{{"metadata", QJsonObject{{"mtime", "1709979072.345000000"}}}};
        fake.put("media", "big.bin", bytes, sameTime);
        fake.fault({{"op", "GetObject"}, {"action", "drop-mid-body"}, {"after", 1}});
        job.plan = {};
        job.plan.id = "t4";
        job.plan.sourcePath = "/media/big.bin";
        job.plan.destPath = m_dir.filePath("again.bin");
        out = send(*fs, local, job);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(job.plan.checkpoint, qint64(8) << 20);
        const QByteArray newer = noise(20 << 20, 6);
        fake.put("media", "big.bin", newer, sameTime);
        out = send(*fs, local, job);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QCOMPARE(out.resumedFrom, qint64(0));
        QCOMPARE(sha256(readFile(m_dir.filePath("again.bin"))), sha256(newer));
    }

    // A file written in one piece has its MD5 as its ETag, on R2 and on
    // any other S3 service: a download from the start is compared with it,
    // and a damaged one fails and leaves nothing behind. An SSE-KMS
    // object's ETag isn't an MD5: it is checked by size, and says so.
    void aDownloadIsComparedWithAnMd5ETag() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        const QByteArray bytes = noise(10 << 20, 9);
        fake.put("media", "photo.raw", bytes);
        fake.put("media", "locked.raw", bytes, {{"encryption", "aws:kms"}});
        QTemporaryDir dir;
        LocalFileSystem local;
        auto r2 = open(server(fake, Server::R2), QString::fromLatin1(sha256(R2Token.toUtf8())));
        Send job;
        job.plan.id = "m1";
        job.plan.sourcePath = "/media/photo.raw";
        job.plan.destPath = dir.filePath("photo.raw");
        TransferOutcome out = send(*r2, local, job);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QVERIFY2(out.notes.isEmpty(), qPrintable(out.notes.join(" ")));
        QCOMPARE(sha256(readFile(dir.filePath("photo.raw"))), sha256(bytes));

        // One bit flipped in the second of two ranges.
        fake.fault({{"op", "GetObject"}, {"action", "corrupt"}, {"after", 1}});
        job.plan.id = "m2";
        job.plan.destPath = dir.filePath("damaged.raw");
        out = send(*r2, local, job);
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(out.error.kind, FsError::Integrity);
        QVERIFY(!out.error.retryable);
        QVERIFY2(out.error.message.startsWith("photo.raw arrived damaged"), qPrintable(out.error.message));
        QVERIFY2(out.error.detail.contains(QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Md5).toHex())),
                 qPrintable(out.error.detail));
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden), QStringList{"photo.raw"});

        job.plan.id = "m3";
        job.plan.sourcePath = "/media/locked.raw";
        job.plan.destPath = dir.filePath("locked.raw");
        out = send(*r2, local, job);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QVERIFY2(out.notes.join(" ").contains("Checked by size only"), qPrintable(out.notes.join(" ")));

        // Like MinIO with --no-compat, which keeps a PUT's MD5 as its ETag
        // only when asked to with Content-MD5.
        QJsonObject noCompat = config("aws");
        noCompat.insert("noCompat", true);
        FakeS3 other(noCompat, script());
        other.put("media", "photo.raw", bytes);
        auto elsewhere = open(server(other), Secret);
        job.plan.id = "m4";
        job.plan.sourcePath = "/media/photo.raw";
        job.plan.destPath = dir.filePath("elsewhere.raw");
        out = send(*elsewhere, local, job);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message));
        QVERIFY2(out.notes.isEmpty(), qPrintable(out.notes.join(" ")));
        other.fault({{"op", "GetObject"}, {"action", "corrupt"}});
        job.plan.id = "m5";
        job.plan.destPath = dir.filePath("elsewhere-damaged.raw");
        out = send(*elsewhere, local, job);
        QCOMPARE(out.error.kind, FsError::Integrity);
        QVERIFY(!QFile::exists(dir.filePath("elsewhere-damaged.raw")));

        // A file Airlift put there comes back checked.
        Send up = upload(dir.filePath("photo.raw"), "/media/sent.raw");
        QCOMPARE(send(local, *elsewhere, up).result, TransferOutcome::Done);
        job.plan.id = "m6";
        job.plan.sourcePath = "/media/sent.raw";
        job.plan.destPath = dir.filePath("sent.raw");
        out = send(*elsewhere, local, job);
        QVERIFY2(out.result == TransferOutcome::Done, qPrintable(out.error.message + " " + out.error.detail));
        QVERIFY2(out.notes.isEmpty(), qPrintable(out.notes.join(" ")));
    }

    // An upload whose server stops answering is broken off by interrupt(),
    // as the stall watchdog does, not left waiting.
    void interruptBreaksOffAStalledUpload() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        writeFile(m_dir.filePath("big.bin"), noise(qint64(40) << 20, 5));
        LocalFileSystem local;
        auto fs = open(server(fake), Secret);
        fake.fault({{"op", "PutObject"}, {"action", "slow"}, {"delay", 30.0}});
        Send job = upload(m_dir.filePath("big.bin"), "/media/big.bin");
        QElapsedTimer took;
        took.start();
        std::future<TransferOutcome> sent = std::async(std::launch::async, [&] { return send(local, *fs, job); });
        QCOMPARE(sent.wait_for(std::chrono::milliseconds(1500)), std::future_status::timeout);
        fs->interrupt();
        QCOMPARE(sent.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        QVERIFY(took.elapsed() < 10000);
        const TransferOutcome out = sent.get();
        QCOMPARE(out.result, TransferOutcome::Failed);
        QCOMPARE(out.error.kind, FsError::Network);
    }

    // A sync to a bucket sends what's new and changed (a changed file only
    // over the version listed, matched by ETag though a listing's date is
    // the upload time), deletes what is only there, a folder with all of
    // it, and leaves nothing for a second comparison to find: the upload
    // times there are newer, and taken as the same. By checksum it agrees.
    void aSyncToABucketLeavesNothingToDo() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        const QString here = m_dir.filePath("site");
        const qint64 t = QDateTime::currentMSecsSinceEpoch() - 3600000;
        QDir().mkpath(here + "/images");
        QVERIFY(writeAt(here + "/index.html", "<h1>new</h1>", t + 60000));
        QVERIFY(writeAt(here + "/images/logo.png", "png", t));
        QVERIFY(writeAt(here + "/same.txt", "same", t));
        fake.put("media", "www/index.html", "<h1>older</h1>");
        fake.put("media", "www/same.txt", "same");
        fake.put("media", "www/stale.txt", "stale");
        fake.put("media", "www/old/drafts/a.md", "draft");
        fake.put("media", "www/old/b.md", "b");
        auto fs = open(server(fake), Secret);
        const SyncRound round = syncRound(*fs, here, "/media/www");
        QVERIFY2(!round.error.failed(), qPrintable(round.error.message));
        QCOMPARE(round.first, QStringList({"New images", "New images/logo.png", "Changed index.html", "Extra old, 3 inside",
                                           "Extra stale.txt"}));
        QVERIFY2(!round.prepared.error.failed(), qPrintable(round.prepared.error.message + " " + round.prepared.error.detail));
        QVERIFY2(round.prepared.changed.isEmpty(), qPrintable(round.prepared.changed.join(' ')));
        QCOMPARE(round.prepared.removed, 5);
        QVERIFY2(round.failures.isEmpty(), qPrintable(round.failures.join('\n')));
        QVERIFY2(round.second.isEmpty(), qPrintable(round.second.join('\n')));
        QStringList keys = fake.objects("media").keys();
        keys.sort();
        QCOMPARE(keys, QStringList({"www/images/", "www/images/logo.png", "www/index.html", "www/same.txt"}));

        // The same by checksum: every file's MD5 matches.
        LocalFileSystem local;
        SyncTree from, to;
        std::atomic<int> count{0};
        QVERIFY(!walkTree(local, here, IgnoreRules(), from, count, CancelToken()).failed());
        QVERIFY(!walkTree(*fs, "/media/www", IgnoreRules(), to, count, CancelToken()).failed());
        const QStringList wanted = sumsWanted(from, to);
        QCOMPARE(wanted.size(), 3);
        SyncSums fromSums, toSums;
        QVERIFY(!sumsOf(local, here, wanted, fromSums, count, CancelToken()).failed());
        QVERIFY(!sumsOf(*fs, "/media/www", wanted, toSums, count, CancelToken()).failed());
        QCOMPARE(toSums.size(), 3);
        QCOMPARE(toSums, fromSums);
        SyncOptions sums;
        sums.checksums = true;
        sums.destKeepsTimes = false;
        QVERIFY(compareTrees(from, to, sums, fromSums, toSums).items.isEmpty());
    }

    // Paused between reading a chunk and writing it, with parts still in
    // flight and before the first checkpoint, an upload keeps its id:
    // carrying on (or cancelling, which aborts by that id) can't leave the
    // upload on the server.
    void aPauseBeforeTheFirstCheckpointKeepsTheUpload() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        // Sent in parts (over 64 MiB); the first checkpoint comes at 64 MiB.
        const qint64 size = qint64(96) << 20;
        writeFile(m_dir.filePath("big.bin"), noise(size, 6));
        // Reads like this computer, but pauses the transfer just after the
        // read that passes 32 MiB, as a pause landing then would.
        struct Pausing : LocalFileSystem {
            CancelToken *pause = nullptr;
            FsError openRead(const QString &path, qint64 offset, std::unique_ptr<ReadStream> &stream,
                             const CancelToken &token) override {
                std::unique_ptr<ReadStream> inner;
                if (const FsError error = LocalFileSystem::openRead(path, offset, inner, token); error.failed())
                    return error;
                struct Stream : ReadStream {
                    std::unique_ptr<ReadStream> inner;
                    CancelToken *pause;
                    qint64 seen = 0;
                    qint64 read(char *buffer, qint64 size, FsError &error, const CancelToken &token) override {
                        const qint64 got = inner->read(buffer, size, error, token);
                        if (got > 0 && seen < (32 << 20) && (seen += got) >= (32 << 20))
                            pause->suspend();
                        return got;
                    }
                };
                auto wrapped = std::make_unique<Stream>();
                wrapped->inner = std::move(inner);
                wrapped->pause = pause;
                stream = std::move(wrapped);
                return {};
            }
        };
        CancelToken token;
        Pausing source;
        source.pause = &token;
        auto fs = open(server(fake), Secret);
        // The two parts sent so far are still on their way when it pauses.
        fake.fault({{"op", "UploadPart"}, {"action", "slow"}, {"delay", 2.0}, {"times", 2}});
        Send job = upload(m_dir.filePath("big.bin"), "/media/big.bin");
        TransferProgress progress;
        const TransferOutcome out = runTransfer(source, *fs, job.plan, progress, [](auto &&...) {}, token);
        QCOMPARE(out.result, TransferOutcome::Stopped);
        QCOMPARE(fake.uploads().size(), 1);
        QCOMPARE(out.partial, fake.uploads().first()["uploadId"].toString());

        // Carried on from there, it lands, and no upload is left behind.
        LocalFileSystem local;
        job.plan.partial = out.partial;
        job.plan.checkpoint = out.checkpoint;
        QCOMPARE(send(local, *fs, job).result, TransferOutcome::Done);
        QTRY_VERIFY(fake.uploads().isEmpty());
        QCOMPARE(fake.objects("media").value("big.bin")["size"].toInteger(), size);
    }

    // Keep both, paused and then cancelled, aborts the upload under its new
    // name: the server holds no unfinished upload afterwards.
    void cancellingAKeepBothUploadAbortsIt() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        const qint64 size = qint64(130) << 20;
        writeFile(m_dir.filePath("big.bin"), noise(size, 4));
        fake.put("media", "big.bin", "the old one\n");
        const Server s = server(fake);
        m_secrets.store(s.secretAccount(), "test", Secret);
        MemorySecretStore *secrets = &m_secrets;
        TransferEngine::Ends ends;
        ends.factory = [s, secrets](const QString &id) -> TransferSlot::Factory {
            if (id.isEmpty())
                return [] { return std::make_unique<LocalFileSystem>(); };
            return [s, secrets] { return std::make_unique<S3FileSystem>(s, nullptr, secrets); };
        };
        ends.label = [](const QString &) { return QString("S3"); };
        ends.mayAsk = [](const QString &) { return false; };
        TransferEngine engine(ends, m_dir.filePath("journal.db"));
        QTRY_VERIFY(engine.idle());
        // Slow parts, so the pause lands with some parts sent.
        fake.fault({{"op", "UploadPart"}, {"action", "slow"}, {"delay", 1.0}, {"after", 2}, {"times", 6}});
        engine.add({}, m_dir.path(), {{"big.bin", false, size, 0}}, "s3", "/media");
        QTRY_VERIFY(!engine.question().isEmpty());
        engine.answer(int(ConflictChoice::KeepBoth), false);
        QTRY_VERIFY_WITH_TIMEOUT(engine.data(engine.index(0), TransferEngine::DoneRole).toDouble() >= (32 << 20), 20000);
        engine.pause(0);
        QTRY_COMPARE_WITH_TIMEOUT(engine.data(engine.index(0), TransferEngine::StateRole).toInt(), int(TransferEngine::Paused), 20000);
        QCOMPARE(fake.uploads().size(), 1);
        QCOMPARE(fake.uploads().first()["key"].toString(), QString("big (2).bin"));
        engine.cancel(0);
        QCOMPARE(engine.rowCount(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(fake.uploads().isEmpty(), 10000);
        QCOMPARE(fake.objects("media").keys(), QStringList{"big.bin"});
    }

    // An original changed while it is renamed (between the copy and the
    // delete) is never deleted: it stays, and the error says so.
    void aRenameNeverDeletesAChangedOriginal() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        fake.put("media", "notes.txt", "first\n");
        fake.put("media", "site/a.txt", "a1\n");
        auto fs = open(server(fake), Secret);
        for (const auto &[op, from, to, changed] :
             {std::tuple{"DeleteObject", "/media/notes.txt", "/media/kept.txt", "notes.txt"},
              std::tuple{"DeleteObjects", "/media/site/", "/media/moved/", "site/a.txt"}}) {
            // The delete waits; meanwhile someone writes the original.
            fake.fault({{"op", op}, {"action", "slow"}, {"delay", 1.5}});
            const QString a = from, b = to;
            std::future<FsError> renamed = std::async(std::launch::async, [&fs, a, b] { return fs->rename(a, b, CancelToken()); });
            QTest::qWait(700);
            fake.put("media", changed, "second, longer\n");
            const FsError error = renamed.get();
            QCOMPARE(error.kind, FsError::Conflict);
            QVERIFY2(error.message.contains("changed while Airlift was moving it"), qPrintable(error.message));
            QCOMPARE(fake.objects("media").value(changed)["size"].toInt(), 15);
        }
        QCOMPARE(fake.objects("media").value("kept.txt")["size"].toInt(), 6);
        QCOMPARE(fake.objects("media").value("moved/a.txt")["size"].toInt(), 3);
    }

    // A busy or failing server is tried again by the queue until it answers.
    void theQueueRetriesABusyServer() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        writeFile(m_dir.filePath("note.txt"), "hello");
        const Server s = server(fake);
        m_secrets.store(s.secretAccount(), "test", Secret);
        MemorySecretStore *secrets = &m_secrets;
        TransferEngine::Ends ends;
        ends.factory = [s, secrets](const QString &id) -> TransferSlot::Factory {
            if (id.isEmpty())
                return [] { return std::make_unique<LocalFileSystem>(); };
            return [s, secrets] { return std::make_unique<S3FileSystem>(s, nullptr, secrets); };
        };
        ends.label = [](const QString &) { return QString("S3"); };
        ends.limit = [](const QString &) { return 2; };
        ends.mayAsk = [](const QString &) { return false; };
        TransferEngine engine(ends, m_dir.filePath("journal.db"));
        QSignalSpy finished(&engine, &TransferEngine::batchFinished);
        QTRY_VERIFY(engine.idle());
        fake.fault({{"op", "PutObject"}, {"status", 503}});
        fake.fault({{"op", "PutObject"}, {"status", 500}});
        engine.add({}, m_dir.path(), {{"note.txt", false, 5, 0}}, "s3", "/media");
        QVERIFY(finished.wait(20000));
        QCOMPARE(finished.first().at(1).toBool(), false);
        QCOMPARE(engine.rowCount(), 0);
        QList<int> statuses;
        for (const QJsonObject &entry : fake.requests("PutObject"))
            statuses << entry["status"].toInt();
        QCOMPARE(statuses, QList<int>({503, 500, 200}));
        QCOMPARE(fake.objects("media").value("note.txt")["size"].toInt(), 5);
    }

    // A token that may open only one bucket asks which, opens it, and the
    // window is told so it can keep the answer.
    void aBucketScopedTokenAsksForItsBucket() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        fake.put("media", "a.txt", "a");
        Asker asker;
        asker.answers << "media";
        const Server s = server(fake, Server::R2, ScopedKey);
        m_secrets.store(s.secretAccount(), "test", ScopedSecret);
        auto chosen = std::make_shared<QStringList>();
        Prompter *prompter = &asker.prompter;
        MemorySecretStore *secrets = &m_secrets;
        Connection connection(
            [=] { return std::make_unique<S3FileSystem>(s, prompter, secrets, S3FileSystem::Hooks{{}, [chosen](const QString &b) { *chosen << b; }}); },
            "r2-test");
        QCOMPARE(call(connection, [](FileSystem &fs, const CancelToken &token) { return fs.connect(token); }).kind, FsError::None);
        QCOMPARE(asker.asked.size(), 1);
        QCOMPARE(asker.asked.first()["message"].toString(), QString("This token can't list buckets. Which bucket should Airlift open?"));
        QCOMPARE(*chosen, QStringList{"media"});
        QTRY_COMPARE(connection.home(), QString("/media"));
        auto listed = std::make_shared<QStringList>();
        QVERIFY(!call(connection, [this, listed](FileSystem &fs, const CancelToken &) {
                     *listed = names(fs, "/media");
                     return FsError();
                 }).failed());
        QCOMPARE(*listed, QStringList{"a.txt"});
        auto other = std::make_shared<FsError>();
        call(connection, [this, other](FileSystem &fs, const CancelToken &) {
            names(fs, "/elsewhere", other.get());
            return FsError();
        });
        QCOMPARE(other->kind, FsError::PermissionDenied);
    }

    // R2's secret is the SHA-256 of the API token: pasting the token itself
    // is a common slip, and the error says so.
    void r2HintsAtTheTokenInPlaceOfTheSecret() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        auto fs = open(server(fake, Server::R2), R2Token);
        const FsError error = fs->connect(CancelToken());
        QCOMPARE(error.kind, FsError::AuthFailed);
        QVERIFY2(error.message.contains("SHA-256"), qPrintable(error.message));
    }

    // R2 takes one write a second to a key; Airlift spaces them.
    void r2WritesToOneKeyAreSpaced() {
        FakeS3 fake(config("r2"), script());
        QVERIFY(fake.running());
        writeFile(m_dir.filePath("a.txt"), "first");
        LocalFileSystem local;
        auto fs = open(server(fake, Server::R2), QString::fromLatin1(sha256(R2Token.toUtf8())));
        Send first = upload(m_dir.filePath("a.txt"), "/media/same.txt");
        QCOMPARE(send(local, *fs, first).result, TransferOutcome::Done);
        writeFile(m_dir.filePath("a.txt"), "second");
        Send again = upload(m_dir.filePath("a.txt"), "/media/same.txt");
        again.plan.conflict = ConflictChoice::Replace;
        QCOMPARE(send(local, *fs, again).result, TransferOutcome::Done);
        const QList<QJsonObject> puts = fake.requests("PutObject");
        QCOMPARE(puts.size(), 2);
        QCOMPARE(puts[1]["status"].toInt(), 200);
        QVERIFY(puts[1]["time"].toDouble() - puts[0]["time"].toDouble() >= 1.0);
        QCOMPARE(fake.objects("media").value("same.txt")["size"].toInt(), 6);
    }

    // Copy link: a presigned URL the server accepts on its own, or the
    // bucket's public address when it has one.
    void linksArePresignedOrPublic() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        fake.put("media", "a b.txt", "shared");
        Server s = server(fake);
        auto fs = open(s, Secret);
        QString url;
        QVERIFY(!fs->link("/media/a b.txt", 3600, url, CancelToken()).failed());
        QVERIFY2(url.contains("X-Amz-Expires=3600") && url.contains("/media/a%20b.txt?"), qPrintable(url));
        HttpClient http;
        const HttpResponse response = http.perform({"GET", url.toUtf8(), {}, {}}, CancelToken());
        QCOMPARE(response.status, 200);
        QCOMPARE(response.body, QByteArray("shared"));
        QCOMPARE(fake.requests("GetObject").last()["auth"].toString(), QString("presigned"));

        s.publicUrl = "https://pub.example.com/";
        auto pub = open(s, Secret);
        QVERIFY(!pub->link("/media/a b.txt", 3600, url, CancelToken()).failed());
        QCOMPARE(url, QString("https://pub.example.com/a%20b.txt"));
    }

    // A session token signs in with its key; neither it nor the secret nor
    // a signature shows up in an error, its details or the log.
    void secretsNeverShowInErrorsOrLogs() {
        FakeS3 fake(config("aws"), script());
        QVERIFY(fake.running());
        Server s = server(fake, Server::S3, "AKIAFAKESESSION00001");
        m_secrets.store(s.tokenAccount(), "test", "session-token-7Hq");
        QVERIFY(!open(s, Secret)->connect(CancelToken()).failed());

        static QStringList logged;
        logged.clear();
        const QtMessageHandler previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &m) { logged << m; });
        QString everything;
        for (const auto &[token, secret] : {qMakePair(QString("session-token-WRONG"), Secret), qMakePair(QString("session-token-7Hq"), QString("wrong-secret-Zz"))}) {
            m_secrets.store(s.tokenAccount(), "test", token);
            const FsError error = open(s, secret)->connect(CancelToken());
            QCOMPARE(error.kind, FsError::AuthFailed);
            everything += error.message + error.detail;
        }
        qInstallMessageHandler(previous);
        everything += logged.join('\n');
        for (const char *hidden : {"session-token", "wrong-secret", Secret.toUtf8().constData(), "Signature=", "X-Amz-Signature", "Credential="})
            QVERIFY2(!everything.contains(QLatin1String(hidden)), qPrintable(everything));
    }
};

int main(int argc, char *argv[]) {
    const ProcessSetup setup;
    QCoreApplication app(argc, argv);
    S3Tests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests, argc, argv);
}
#include "s3_tests.moc"
