#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QThread>
#include <atomic>
#include <functional>

struct sqlite3;

// One unfinished transfer as the journal keeps it: enough to carry on
// after a quit, crash, sleep or lost network. No secret goes in any column.
struct JournalRow {
    QString id, batch;
    int position = 0;
    // 0 a file, 1 a folder still being scanned.
    int kind = 0;
    // The folder scan that found it, if any.
    QString parent;
    QString source, sourcePath, dest, destPath;
    // TransferEngine::State: only Queued, Paused and Failed are kept.
    int state = 0;
    qint64 size = -1, modified = 0;
    // The source's version (S3's ETag), when its server has one.
    QString version;
    QString partial;
    qint64 checkpoint = 0;
    int conflict = 0;
    QString note;
    int attempts = 0;
    QString error;
};

// SQLite in WAL mode at ~/.local/state/airlift-transfer/journal.sqlite3
// (0600), on a thread of its own so the window never waits on the disk.
// Writes are queued in order; flush() waits for them.
class Journal : public QObject {
    Q_OBJECT

public:
    explicit Journal(const QString &path, QObject *parent = nullptr);
    ~Journal() override;

    // Every row, in queue order, and each batch's Apply to all answer.
    void load(std::function<void(const QList<JournalRow> &, const QHash<QString, int> &)> done);
    void save(const JournalRow &row);
    void checkpoint(const QString &id, const QString &partial, qint64 checkpoint, qint64 size, qint64 modified,
                    const QString &version);
    void remove(const QStringList &ids);
    void saveBatch(const QString &id, int conflict);
    void removeBatch(const QString &id);
    void flush();

signals:
    // A write didn't reach the disk (or the journal couldn't be opened):
    // unfinished transfers won't come back after a restart. Once only.
    void failed();

private:
    void post(std::function<void(sqlite3 *)> work);
    void write(std::function<bool(sqlite3 *)> work);

    QThread m_thread;
    QObject *m_worker = nullptr;
    sqlite3 *m_db = nullptr;
    std::atomic<bool> m_failed{false};
};
