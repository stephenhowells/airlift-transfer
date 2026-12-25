#pragma once

#include <QCoreApplication>
#include <QSet>
#include <atomic>
#include <curl/curl.h>
#include <functional>

#include "filesystem.h"
#include "prompter.h"
#include "secretstore.h"
#include "server.h"

// FTP and FTPS through libcurl: explicit TLS (AUTH TLS, required) by
// default, implicit TLS, or plain FTP when the server says so. curl never
// falls back from TLS on its own (CURLUSESSL_ALL), so a server that refuses
// it never receives the password.
//
// Every command names its path in full (curl's NOCWD method), so nothing
// depends on a working folder. Each request is a curl easy handle on one
// multi handle, whose connection cache keeps the signed-in control
// connection between requests, and opens a second one when a read and a
// write to the same server overlap.
//
// A certificate no authority vouches for is shown and asked about, before
// any password is sent: a probe reads it with verification off and a pin
// that can't match, which curl checks right after the handshake, so the
// probe sends nothing. Trusted, its public key is pinned for that server.
class FtpFileSystem : public FileSystem {
    Q_DECLARE_TR_FUNCTIONS(FtpFileSystem)

public:
    // Told, on the worker's thread, what the window should keep.
    struct Hooks {
        std::function<void(const QString &pin, const QString &fingerprint)> certificateTrusted;
    };

    FtpFileSystem(Server server, Prompter *prompter, SecretStore *secrets, Hooks hooks = {});
    ~FtpFileSystem() override;

    Capabilities capabilities() const override { return m_capabilities; }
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
    FsError connect(const CancelToken &token) override;
    QString home() const override { return m_home; }
    bool connected() const override { return m_connected; }
    void interrupt() override;

    // A command is a line of text, so a name holding CR, LF or NUL could
    // end it early and smuggle in another: such a path is never sent.
    static bool sendable(const QString &path);

private:
    friend class FtpReadStream;
    friend class FtpWriteStream;
    struct Request;
    enum class Op { List, Read, Write, Delete, Rename, MakeFolder, Permissions, SignIn };

    // A request for `path` (a folder's ends in '/') with the server's
    // address, encryption and pin set, and the credentials unless `signIn`
    // is false.
    std::unique_ptr<Request> request(const QString &path, bool folder = false, bool signIn = true) const;
    // Runs it until curl is done with it, or `until` says to stop early.
    CURLcode drive(Request &request, const CancelToken &token, const std::function<bool()> &until = {});
    // Commands on the control connection, in order, failing at the first
    // refused unless a '*' before it lets it fail. `replies` gets each final
    // reply line, in order, and `lines` all of the last one's.
    FsError quote(const QStringList &commands, Op op, const QString &path, const CancelToken &token,
                  QList<QByteArray> *replies = nullptr, QList<QByteArray> *lines = nullptr);
    // Why it failed, from curl's code and the server's reply (by default
    // its last).
    FsError failure(const Request &request, CURLcode code, Op op, const QString &path, QByteArray reply = {}) const;
    FsError ensureConnected(const CancelToken &token);
    FsError signIn(const CancelToken &token);
    // Reads the certificate without signing in, and asks whether to trust
    // it; pins it when trusted.
    FsError trustCertificate(const CancelToken &token);
    // Whether an authority vouches for the certificate, learnt without
    // signing in; also finds a server that refuses TLS.
    FsError probe(bool &trusted, const CancelToken &token);
    FsError listEntries(const QString &path, FileEntries &entries, ListSink *sink, const CancelToken &token);
    FsError removeTree(const QString &folder, const CancelToken &token);
    QString who() const;

    Server m_server;
    Prompter *m_prompter;
    SecretStore *m_secrets;
    Hooks m_hooks;
    CURLM *m_multi = nullptr;
    QString m_password;
    QString m_home;
    bool m_connected = false;
    // Counts interrupt() calls: a drive() breaks off when it changes while
    // it runs, and one that came while nothing ran is ignored.
    std::atomic<int> m_interrupts{0};
    Capabilities m_capabilities;
    // Folders that can't be listed, though a file's size there can be
    // learnt: upload-only, where a partial could be neither renamed nor
    // removed, so files are written directly.
    QSet<QString> m_dropBoxes;
    bool m_mlst = false, m_mfmt = false, m_rest = false, m_windows = false;
};
