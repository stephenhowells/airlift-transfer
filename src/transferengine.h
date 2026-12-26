#pragma once

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <memory>

#include "filelistmodel.h"
#include "journal.h"
#include "transfer.h"

// The transfer queue, on the GUI thread: schedules each file onto a
// TransferSlot within each server's limit, retries what a retry can help
// with, asks once about a taken name, keeps the journal, and polls progress
// (plan, section 4). It is also the list the transfer panel shows.
class TransferEngine : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    // Something is queued, running or waiting to carry on (send()'s files
    // aren't: they don't carry on after a restart).
    Q_PROPERTY(bool active READ active NOTIFY summaryChanged)
    // For the strip: what is moving, how fast, and what is left.
    Q_PROPERTY(QVariantMap summary READ summary NOTIFY summaryChanged)
    // The conflict being asked about; empty when none.
    Q_PROPERTY(QVariantMap question READ question NOTIFY questionChanged)

public:
    enum State { Queued, Transferring, Asking, Paused, RetryWait, Failed, Done, Skipped, Scanning };
    Q_ENUM(State)
    enum Role {
        NameRole = Qt::UserRole + 1,
        DetailRole,
        StateRole,
        ProgressRole,
        DoneRole,
        SizeRole,
        SpeedRole,
        ErrorRole,
        ErrorDetailRole,
        NoteRole,
        FolderRole,
        FoundRole,
    };

    // What the engine needs to know of each end, by source id ("" for this
    // computer): how to open a session, its name, how many sessions
    // transfers may have, and whether signing in may ask for something.
    struct Ends {
        // Called on the GUI thread; what it returns runs on a slot's.
        std::function<TransferSlot::Factory(const QString &)> factory;
        std::function<QString(const QString &)> label;
        std::function<int(const QString &)> limit;
        std::function<bool(const QString &)> mayAsk;
    };
    struct Item {
        QString name;
        bool folder = false;
        qint64 size = -1, modified = 0;
    };

    TransferEngine(Ends ends, const QString &journalPath, QObject *parent = nullptr);
    ~TransferEngine() override;

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_jobs.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Sends `items` from a folder on one end into a folder on another.
    void add(const QString &source, const QString &sourceFolder, const QList<Item> &items, const QString &dest,
             const QString &destFolder);
    // One file of a sync, by its path below the synced folders. A file
    // that replaces another replaces only that one (`replacing`, as listed):
    // anything else there by then fails with FsError::Conflict. Without it,
    // a file already there is asked about, as any taken name is.
    struct Copy {
        QString path;
        qint64 size = -1;
        std::optional<FileEntry> replacing;
    };
    // Sends files below `sourceFolder` to the same places below `destFolder`,
    // whose folders are there already, as one batch.
    void addCopies(const QString &source, const QString &sourceFolder, const QList<Copy> &copies, const QString &dest,
                   const QString &destFolder);
    // Sends one file on its own, as edit on save does (a large file opened,
    // each save): it replaces what is at `destPath` without asking, but
    // only while that is still `expected`, when given (FsError::Conflict
    // otherwise). It shows in the strip and is retried like any transfer,
    // on a slot of its own, so browsing isn't held up; someone is waiting
    // on it, so it goes ahead of the copies still queued. It is kept out of
    // the journal, of batch messages and of `active`. `done` hears once,
    // when it has left the list: landed, failed for good, or cancelled.
    void send(const QString &source, const QString &sourcePath, const QString &dest, const QString &destPath,
              const std::optional<FileEntry> &expected, std::function<void(const TransferOutcome &)> done);
    // The rows arriving in a folder, for the panes showing it.
    QList<Arrival> arrivals(const QString &source, const QString &folder) const;
    bool active() const;
    QVariantMap summary() const;
    QVariantMap question() const;

    Q_INVOKABLE void pause(int row);
    Q_INVOKABLE void resume(int row);
    Q_INVOKABLE void cancel(int row);
    Q_INVOKABLE void retry(int row);
    // Moves a row up (-1) or down (1) the queue.
    Q_INVOKABLE void move(int row, int delta);
    // Takes a failed row off the list.
    Q_INVOKABLE void dismiss(int row);
    Q_INVOKABLE void answer(int choice, bool all);

    // Quitting: stops every transfer, keeping its partial and checkpoint to
    // carry on next time, and waits (a few seconds at most) for the journal.
    void suspendAll();
    // Loaded from the journal, and nothing left to do (for tests and a
    // headless run).
    bool idle() const;

signals:
    void countChanged();
    void summaryChanged();
    void questionChanged();
    // A folder's arriving rows came or went; progress moved (each tick).
    void arrivalsChanged();
    void progressChanged();
    // A file landed in a folder, so panes showing it list it again.
    void folderChanged(const QString &source, const QString &folder);
    // A batch is over: one line to say so, for a desktop notification.
    void batchFinished(const QString &text, bool failures);
    // The journal can't be written: transfers go on, but won't carry on
    // after a restart. Once only.
    void journalFailed();
    void loaded();

private:
    struct Job;
    struct Batch {
        QString id, dest, destFolder;
        ConflictChoice conflict = ConflictChoice::Ask;
        int sent = 0, failed = 0, items = 0, cancelled = 0;
        QString firstName;
        // Reports through its own callback, not a message (send()).
        bool quiet = false;
        // Each note a finished item had, once: a finished item leaves the
        // list, so its notes are said in the batch's message.
        QStringList notes;
    };

    Job *job(int row) const { return row >= 0 && row < int(m_jobs.size()) ? m_jobs[size_t(row)].get() : nullptr; }
    int rowOf(const Job *job) const;
    void restore(const QList<JournalRow> &rows, const QHash<QString, int> &batches);
    Job *append(std::unique_ptr<Job> job);
    void save(const Job *job);
    void schedule();
    TransferSlot *slotFor(const QStringList &ends);
    QHash<QString, TransferSlot::Factory> factories(const QStringList &ends) const;
    void start(Job *job, TransferSlot *slot);
    void startScan(Job *job, TransferSlot *slot);
    void finished(Job *job, const TransferOutcome &outcome);
    void scanned(Job *job, const FsError &error, const ScanSkips &skipped);
    void found(Job *job, const QList<FoundFile> &files);
    void setState(Job *job, State state);
    void remove(const QSet<const Job *> &jobs);
    // Queues the removal of a cancelled transfer's partial (or S3 upload).
    void discardPartial(const Job *job);
    void ask();
    void tick();
    void changed(Job *job, const QList<int> &roles = {});
    void finishBatch(const QString &batch);
    QString endLabel(const QString &source, const QString &folder) const;

    Ends m_ends;
    Journal m_journal;
    std::vector<std::unique_ptr<Job>> m_jobs;
    QHash<QString, Batch> m_batches;
    std::vector<std::unique_ptr<TransferSlot>> m_slots;
    struct Discard {
        QString dest;
        WriteOptions options;
    };
    std::vector<Discard> m_discards;
    // Each server's limit, lowered when it refused another session.
    QHash<QString, int> m_limits;
    QPointer<QObject> m_guard;
    QTimer m_ticker;
    QElapsedTimer m_clock;
    qint64 m_lastTick = 0;
    double m_speed = 0;
    Job *m_asking = nullptr;
    int m_nextPosition = 0;
    bool m_loaded = false;
    bool m_quitting = false;
    // Rows just arrived, shown settled for a moment before they are plain.
    struct Landed {
        QString source, folder, name;
        bool folderRow = false;
        qint64 size = 0, until = 0;
    };
    QList<Landed> m_landed;
};
