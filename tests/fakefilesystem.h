#pragma once

#include <QHash>
#include <QMutex>
#include <QThread>

#include "filesystem.h"

// A file system held in memory, for tests of what the window does with
// answers that come late, slowly, in pieces, or not at all. Folders are set
// up before use; its delay is per path, in ms, spent in chunks so a
// cancelled listing stops partway.
class FakeFileSystem : public FileSystem {
public:
    struct State {
        QMutex lock;
        QHash<QString, FileEntries> folders;
        QHash<QString, int> delayMs;
        QHash<QString, FsError> errors;
        // How many listings stopped because they were cancelled.
        int cancelled = 0;
        int listed = 0;
    };
    explicit FakeFileSystem(std::shared_ptr<State> state) : m_state(std::move(state)) {}

    Capabilities capabilities() const override { return {Capabilities::RealFolders}; }

    FsError list(const QString &path, ListSink &sink, const CancelToken &token) override {
        FileEntries entries;
        int delay = 0;
        FsError error;
        {
            QMutexLocker locker(&m_state->lock);
            entries = m_state->folders.value(path);
            delay = m_state->delayMs.value(path);
            error = m_state->errors.value(path);
        }
        for (int waited = 0; waited < delay; waited += 10) {
            if (token.stopped()) {
                QMutexLocker locker(&m_state->lock);
                ++m_state->cancelled;
                return FsError(FsError::Cancelled, {});
            }
            QThread::msleep(10);
        }
        if (error.failed())
            return error;
        // Half now and half after, to be seen arriving in two pieces.
        const qsizetype half = entries.size() / 2;
        sink.add(entries.mid(0, half));
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        sink.add(entries.mid(half));
        QMutexLocker locker(&m_state->lock);
        ++m_state->listed;
        return {};
    }
    FsError stat(const QString &, FileEntry &, const CancelToken &) override { return unsupported(); }
    FsError makeFolder(const QString &, const CancelToken &) override { return unsupported(); }
    FsError rename(const QString &, const QString &, const CancelToken &) override { return unsupported(); }
    FsError trash(const QStringList &, QStringList &, const CancelToken &) override { return unsupported(); }
    FsError restore(const QString &, const QString &, const CancelToken &) override { return unsupported(); }
    FsError remove(const QStringList &, const CancelToken &) override { return unsupported(); }
    FsError setPermissions(const QString &, quint32, const CancelToken &) override { return unsupported(); }
    FsError openRead(const QString &, qint64, std::unique_ptr<ReadStream> &, const CancelToken &) override { return unsupported(); }
    FsError openWrite(const WriteOptions &, std::unique_ptr<WriteStream> &, const CancelToken &) override { return unsupported(); }
    FsError connect(const CancelToken &) override { return {}; }
    QString home() const override { return {}; }
    bool connected() const override { return true; }
    void interrupt() override {}

private:
    static FsError unsupported() { return FsError(FsError::NotSupported, QStringLiteral("Not in the fake.")); }
    std::shared_ptr<State> m_state;
};

inline FileEntry fakeEntry(const QString &name, FileEntry::Type type = FileEntry::File, qint64 size = 0, qint64 modified = 0) {
    FileEntry entry;
    entry.name = name;
    entry.type = type;
    entry.size = size;
    entry.modified = modified;
    return entry;
}
