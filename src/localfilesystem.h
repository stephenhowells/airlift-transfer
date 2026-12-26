#pragma once

#include <QCoreApplication>

#include "filesystem.h"

// The local disk. It keeps no state, so any thread may make one; the
// window's runs on its own Connection's thread like any server's.
class LocalFileSystem : public FileSystem {
    Q_DECLARE_TR_FUNCTIONS(LocalFileSystem)

public:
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
    FsError md5(const QString &path, QByteArray &md5, const CancelToken &token) override;
    FsError openWrite(const WriteOptions &options, std::unique_ptr<WriteStream> &stream, const CancelToken &token) override;
    FsError connect(const CancelToken &) override { return {}; }
    QString home() const override { return {}; }
    bool connected() const override { return true; }
    void interrupt() override {}

    // A name no folder can hold: empty, "." or "..", or with a slash or NUL.
    static FsError checkName(const QString &name);
    // Why writing `path` failed, in the words for writing.
    static FsError writeError(int error, const QString &path);

private:
    // `op` is what was being done, which picks the words.
    static FsError errnoError(int error, int op, const QString &path);
};
