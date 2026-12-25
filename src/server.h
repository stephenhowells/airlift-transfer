#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QJsonObject>
#include <QStringList>

// A server in the library, as the new-server form saves it. It holds no
// secret: a password lives in the keyring, filed under passwordAccount().
struct Server {
    Q_DECLARE_TR_FUNCTIONS(Server)

public:
    enum Protocol { Sftp, S3, R2, Ftp };
    // FTP's encryption: AUTH TLS on the usual port, required (the default);
    // TLS from the first byte, on port 990; or none, only when chosen.
    enum FtpTls { ExplicitTls, ImplicitTls, NoTls };
    enum SignIn {
        // The SSH agent and the usual keys, as `ssh` tries them, then a
        // password if the server asks for one.
        Automatic,
        KeyFile,
        Password,
    };

    QString id;
    Protocol protocol = Sftp;
    QString name;
    // A heading the sidebar groups it under; empty for none.
    QString folder;
    // An address, or (SFTP) a Host alias from ~/.ssh/config.
    QString host;
    // 0 for the usual: ~/.ssh/config's or 22; FTP's 21, or 990 implicit.
    int port = 0;
    // Empty for ~/.ssh/config's, or this computer's user name; FTP's
    // anonymous.
    QString user;
    SignIn signIn = Automatic;
    QString keyFile;
    // Where to start; empty for the user's home on the server.
    QString path;
    // Sessions transfers may open at once, besides browsing; servers limit
    // them, and fewer are used if one is refused.
    int transfers = 3;

    // FTP. The password lives in the keyring, under passwordAccount().
    FtpTls tls = ExplicitTls;
    // A certificate no authority vouches for, trusted when it was shown:
    // its public key as curl pins it ("sha256//<base64>"), and the
    // certificate's SHA-256 fingerprint, as the form shows it.
    QString pin;
    QString pinFingerprint;

    // S3 and R2. The secret access key and any session token live in the
    // keyring, under secretAccount() and tokenAccount().
    QString accessKey;
    // S3's region; R2's is always "auto".
    QString region;
    // Optional: the bucket to open, for a key that may not list them.
    QString bucket;
    // An S3-compatible service's address; empty for Amazon S3.
    QString endpoint;
    // /bucket/key rather than bucket.host/key, which many compatible
    // services need.
    bool pathStyle = false;
    // R2: the account ID, and the jurisdiction ("", "eu", "us", "fedramp").
    QString account;
    QString jurisdiction;
    // A web address the bucket is published at, for Copy Link.
    QString publicUrl;
    // Each bucket's region, once a wrong-region answer told it.
    QHash<QString, QString> regions;

    bool storage() const { return protocol == S3 || protocol == R2; }
    // Plain FTP, which sends the password and every file as they are.
    bool encrypted() const { return protocol != Ftp || tls != NoTls; }
    // The port connected to when none is set.
    int defaultPort() const { return protocol != Ftp ? 22 : tls == ImplicitTls ? 990 : 21; }
    QString label() const;
    // The protocol as the pane's footer names it.
    QString protocolName() const;
    QString passwordAccount() const { return QStringLiteral("server:") + id + QStringLiteral(":password"); }
    QString secretAccount() const { return QStringLiteral("server:") + id + QStringLiteral(":secret"); }
    QString tokenAccount() const { return QStringLiteral("server:") + id + QStringLiteral(":token"); }
    // sftp://user@host:port (ftp:// or ftps://), with no password, ever.
    QString address(const QString &path = {}) const;
    // Where S3 requests go: R2's built from the account and jurisdiction,
    // a compatible service's as typed, or empty for Amazon S3.
    QString endpointUrl() const;
    // The region requests are signed for.
    QString signingRegion() const;

    QJsonObject toJson() const;
    static Server fromJson(const QJsonObject &object);
    // What the form gives, before it is saved: a reason it can't be, or empty.
    QString problem() const;
};

// An R2 account ID, or the whole endpoint pasted in its place
// (https://<account>[.<jurisdiction>].r2.cloudflarestorage.com[/bucket]),
// taken apart. False when it is neither.
bool takeApartR2(const QString &typed, QString &account, QString &jurisdiction, QString &bucket);

// The Host aliases in an ssh config file and the files it includes, for the
// new-server form to offer. Read here rather than by libssh, which runs
// `Match exec` commands as it parses; patterns (*, ?, !) are left out.
QStringList sshConfigHosts(const QString &file);

// A key file's passphrase in the keyring.
inline QString passphraseAccount(const QString &keyFile) {
    return QStringLiteral("key:") + keyFile + QStringLiteral(":passphrase");
}
