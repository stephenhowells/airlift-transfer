#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

#include "httpclient.h"

// tests/fakes3.py on a loopback port: a fake S3 (or R2) that checks every
// request's signature on its own, with a control API to seed objects, queue
// faults and read what it was sent. It stops when this object goes.
class FakeS3 {
public:
    explicit FakeS3(const QJsonObject &config, const QString &script) {
        QFile file(m_dir.filePath("config.json"));
        // Unwritten, the fake never starts and running() says so.
        if (!file.open(QIODevice::WriteOnly))
            return;
        file.write(QJsonDocument(config).toJson());
        file.close();
        m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_process.start("python3", {"-I", script, file.fileName()});
        if (m_process.waitForReadyRead(10000))
            m_port = m_process.readLine().trimmed().toInt();
    }
    ~FakeS3() {
        m_process.closeWriteChannel();
        if (!m_process.waitForFinished(3000))
            m_process.kill();
        m_process.waitForFinished(1000);
    }

    bool running() const { return m_port > 0; }
    QString endpoint() const { return QStringLiteral("http://127.0.0.1:%1").arg(m_port); }

    QJsonDocument control(const QByteArray &method, const QByteArray &name, const QJsonDocument &body = {}) {
        HttpClient http;
        HttpRequest request{method, endpoint().toUtf8() + "/__fake/" + name, {}, body.isNull() ? QByteArray() : body.toJson()};
        if (!request.body.isEmpty())
            request.headers.append(qMakePair(QByteArray("Content-Type"), QByteArray("application/json")));
        return QJsonDocument::fromJson(http.perform(request, CancelToken()).body);
    }
    void fault(const QJsonObject &fault) { control("POST", "faults", QJsonDocument(fault)); }
    // `extra` adds seed options, such as {"encryption": "aws:kms"}.
    void put(const QString &bucket, const QString &key, const QByteArray &data, QJsonObject extra = {}) {
        extra.insert("bucket", bucket);
        extra.insert("key", key);
        extra.insert("data", QString::fromLatin1(data.toBase64()));
        control("POST", "objects", QJsonDocument(extra));
    }
    QJsonObject state() { return control("GET", "state").object(); }
    // {key: object} for one bucket.
    QHash<QString, QJsonObject> objects(const QString &bucket) {
        QHash<QString, QJsonObject> result;
        for (const QJsonValue &object : state().value("objects").toObject().value(bucket).toArray())
            result.insert(object["key"].toString(), object.toObject());
        return result;
    }
    QJsonArray uploads() { return state().value("uploads").toArray(); }
    QJsonArray log() { return control("GET", "log").array(); }
    void resetLog() { control("POST", "reset-log"); }
    // The log's requests for one operation.
    QList<QJsonObject> requests(const QString &op) {
        QList<QJsonObject> found;
        for (const QJsonValue &entry : log())
            if (entry["op"].toString() == op)
                found << entry.toObject();
        return found;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    int m_port = 0;
};
