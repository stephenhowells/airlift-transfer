#pragma once

#include <QCoreApplication>
#include <QJsonObject>
#include <QStringList>

// A server in the library, as the new-server form saves it. It holds no
// secret: a password lives in the keyring, filed under passwordAccount().
struct Server {
    Q_DECLARE_TR_FUNCTIONS(Server)

public:
    enum SignIn {
        // The SSH agent and the usual keys, as `ssh` tries them, then a
        // password if the server asks for one.
        Automatic,
        KeyFile,
        Password,
    };

    QString id;
    QString name;
    // A heading the sidebar groups it under; empty for none.
    QString folder;
    // An address, or a Host alias from ~/.ssh/config.
    QString host;
    // 0 for ~/.ssh/config's, or 22.
    int port = 0;
    // Empty for ~/.ssh/config's, or this computer's user name.
    QString user;
    SignIn signIn = Automatic;
    QString keyFile;
    // Where to start; empty for the user's home on the server.
    QString path;
    // Sessions transfers may open at once, besides browsing; servers limit
    // them, and fewer are used if one is refused.
    int transfers = 3;

    QString label() const { return name.isEmpty() ? host : name; }
    QString passwordAccount() const { return QStringLiteral("server:") + id + QStringLiteral(":password"); }
    // sftp://user@host:port, with no password, ever.
    QString address(const QString &path = {}) const;

    QJsonObject toJson() const;
    static Server fromJson(const QJsonObject &object);
    // What the form gives, before it is saved: a reason it can't be, or empty.
    QString problem() const;
};

// The Host aliases in an ssh config file and the files it includes, for the
// new-server form to offer. Read here rather than by libssh, which runs
// `Match exec` commands as it parses; patterns (*, ?, !) are left out.
QStringList sshConfigHosts(const QString &file);

// A key file's passphrase in the keyring.
inline QString passphraseAccount(const QString &keyFile) {
    return QStringLiteral("key:") + keyFile + QStringLiteral(":passphrase");
}
