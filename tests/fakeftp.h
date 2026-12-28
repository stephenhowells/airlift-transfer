#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

#include "httpclient.h"

// tests/fakeftp.py on a loopback port: a scripted FTP and FTPS server that
// logs every command with whether it arrived encrypted, and misbehaves on
// request. It serves `root` and stops when this object goes. A certificate
// for 127.0.0.1 is made for it unless the config names one.
class FakeFtp {
public:
    FakeFtp(QJsonObject config, const QString &script) {
        if (!config.contains("cert") && config.value("tls").toString() != QLatin1String("none")) {
            makeCertificate(m_dir.filePath("cert.pem"), m_dir.filePath("key.pem"));
            config.insert("cert", m_dir.filePath("cert.pem"));
            config.insert("key", m_dir.filePath("key.pem"));
        }
        QFile file(m_dir.filePath("config.json"));
        // Unwritten, the fake never starts and running() says so.
        if (!file.open(QIODevice::WriteOnly))
            return;
        file.write(QJsonDocument(config).toJson());
        file.close();
        m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_process.start("python3", {"-I", script, file.fileName()});
        if (m_process.waitForReadyRead(10000)) {
            const QJsonObject ports = QJsonDocument::fromJson(m_process.readLine()).object();
            m_port = ports.value("ftp").toInt();
            m_control = ports.value("control").toInt();
        }
    }
    ~FakeFtp() {
        m_process.closeWriteChannel();
        if (!m_process.waitForFinished(3000))
            m_process.kill();
        m_process.waitForFinished(1000);
    }

    // A self-signed certificate for 127.0.0.1, as a small server has.
    static void makeCertificate(const QString &cert, const QString &key) {
        QProcess openssl;
        openssl.start("openssl", {"req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-keyout", key,
                                  "-out", cert, "-days", "30", "-subj", "/CN=127.0.0.1"});
        openssl.waitForFinished();
    }
    // "AB:CD:…", as `openssl x509 -fingerprint -sha256` prints it.
    static QString fingerprint(const QString &cert) {
        QProcess openssl;
        openssl.start("openssl", {"x509", "-in", cert, "-noout", "-fingerprint", "-sha256"});
        openssl.waitForFinished();
        return QString::fromLatin1(openssl.readAllStandardOutput()).trimmed().section('=', 1);
    }

    bool running() const { return m_port > 0; }
    int port() const { return m_port; }
    QString certificate() const { return m_dir.filePath("cert.pem"); }

    QJsonDocument control(const QByteArray &method, const QByteArray &name, const QJsonDocument &body = {}) {
        HttpClient http;
        HttpRequest request{method, "http://127.0.0.1:" + QByteArray::number(m_control) + "/__fake/" + name, {},
                            body.isNull() ? QByteArray() : body.toJson()};
        if (!request.body.isEmpty())
            request.headers.append(qMakePair(QByteArray("Content-Type"), QByteArray("application/json")));
        return QJsonDocument::fromJson(http.perform(request, CancelToken()).body);
    }
    void fault(const QJsonObject &fault) { control("POST", "faults", QJsonDocument(fault)); }
    QJsonObject state() { return control("GET", "state").object(); }
    void resetLog() { control("POST", "reset-log"); }
    // The commands it was sent, in order: {conn, cmd, arg, tls, reply}.
    QList<QJsonObject> commands(const QString &cmd = {}) {
        QList<QJsonObject> found;
        for (const QJsonValue &entry : control("GET", "log").array())
            if (entry.toObject().contains("cmd") && (cmd.isEmpty() || entry["cmd"].toString() == cmd))
                found << entry.toObject();
        return found;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    int m_port = 0, m_control = 0;
};
