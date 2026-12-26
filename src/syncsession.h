#pragma once

#include <QAbstractListModel>
#include <QTimer>
#include <functional>
#include <memory>

#include "connection.h"
#include "sync.h"
#include "transferengine.h"

// The sync dialog's state (S): both folders walked on their panes'
// connections, compared on the thread pool, and every change listed, each
// with a tick. Swapping the direction or turning an option on or off
// compares again without listing again (checksums are asked for once);
// new ignore rules list again. Starting readies the destination (folders,
// deletions) on its connection, then hands the files to the transfer engine.
class SyncSession : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int phase READ phase NOTIFY phaseChanged)
    // The two folders' names, from and to, and where each is ("" here).
    Q_PROPERTY(QString fromName READ fromName NOTIFY planChanged)
    Q_PROPERTY(QString toName READ toName NOTIFY planChanged)
    Q_PROPERTY(QString toWhere READ toWhere NOTIFY planChanged)
    Q_PROPERTY(bool deleteExtras READ deleteExtras WRITE setDeleteExtras NOTIFY planChanged)
    Q_PROPERTY(bool checksums READ checksums WRITE setChecksums NOTIFY planChanged)
    // Both sides can say a file's MD5.
    Q_PROPERTY(bool checksumsAvailable READ checksumsAvailable NOTIFY planChanged)
    Q_PROPERTY(QString ignore READ ignore WRITE setIgnore NOTIFY ignoreChanged)
    // Items found so far, while comparing.
    Q_PROPERTY(int found READ found NOTIFY foundChanged)
    // Ticked files to send, and items to delete (what is in a folder too).
    Q_PROPERTY(int sends READ sends NOTIFY ticksChanged)
    Q_PROPERTY(int deletions READ deletions NOTIFY ticksChanged)
    // Extras where it would go, listed or not.
    Q_PROPERTY(int extras READ extras NOTIFY planChanged)
    // Both walks were whole, so extras may be deleted.
    Q_PROPERTY(bool mayDelete READ mayDelete NOTIFY planChanged)
    // Deleting there moves to the trash (this computer).
    Q_PROPERTY(bool trash READ trash NOTIFY planChanged)
    // A folder that couldn't be listed, which turns deleting off.
    Q_PROPERTY(QString warning READ warning NOTIFY planChanged)
    Q_PROPERTY(QString warningDetail READ warningDetail NOTIFY planChanged)
    // Why comparing failed.
    Q_PROPERTY(QString error READ error NOTIFY phaseChanged)
    Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY phaseChanged)

public:
    enum Phase { Closed, Comparing, Ready, Failed };
    Q_ENUM(Phase)
    enum Role { KindRole = Qt::UserRole + 1, PathRole, SizeRole, DetailRole, TickedRole, TickableRole, FolderRole };

    struct Hooks {
        // The browsing connection a source's requests go to; null once gone.
        std::function<Connection *(const QString &source)> connection;
        // A server's name, for the messages.
        std::function<QString(const QString &source)> label;
        // TransferEngine::addCopies.
        std::function<void(const QString &source, const QString &sourceFolder, const QList<TransferEngine::Copy> &copies,
                           const QString &dest, const QString &destFolder)>
            send;
        // Something below `folder` on `source` was made or deleted.
        std::function<void(const QString &source, const QString &folder)> changed;
    };

    explicit SyncSession(Hooks hooks, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_plan.items.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Compares `fromPath` on `fromSource` with `toPath` on `toSource`.
    void open(const QString &fromSource, const QString &fromPath, const QString &toSource, const QString &toPath);
    Q_INVOKABLE void swap();
    Q_INVOKABLE void toggle(int row);
    Q_INVOKABLE void tickAll(bool ticked);
    // Readies the destination and sends the ticked files; the dialog asks
    // about deletions first.
    Q_INVOKABLE void start();
    Q_INVOKABLE void retry();
    // The dialog closed: anything still being listed stops.
    Q_INVOKABLE void close();

    int phase() const { return m_phase; }
    QString fromName() const;
    QString toName() const;
    QString toWhere() const;
    bool deleteExtras() const { return m_options.deleteExtras; }
    void setDeleteExtras(bool on);
    bool checksums() const { return m_options.checksums; }
    void setChecksums(bool on);
    bool checksumsAvailable() const;
    QString ignore() const { return m_ignore; }
    void setIgnore(const QString &text);
    int found() const { return m_found ? m_found->load() : 0; }
    int sends() const;
    int deletions() const;
    int extras() const { return m_plan.extras; }
    bool mayDelete() const { return m_plan.mayDelete; }
    bool trash() const;
    QString warning() const;
    QString warningDetail() const;
    QString error() const { return m_error.message; }
    QString errorDetail() const { return m_error.detail; }

signals:
    void phaseChanged();
    void planChanged();
    void ticksChanged();
    void foundChanged();
    void ignoreChanged();
    void notice(const QString &text, bool error, const QString &detail);

private:
    struct Side {
        QString source, path;
        SyncTree tree;
        SyncSums sums;
        bool walked = false, summed = false;
        CancelToken token;
    };
    const Side &from() const { return m_sides[m_reversed ? 1 : 0]; }
    const Side &to() const { return m_sides[m_reversed ? 0 : 1]; }
    Capabilities capabilitiesOf(const Side &side) const;
    QString nameOf(const Side &side, const Side &other) const;
    void setPhase(Phase phase);
    void walk();
    void sum();
    void compare();
    void fail(const FsError &error);
    void stop();

    Hooks m_hooks;
    Side m_sides[2];
    bool m_reversed = false;
    SyncOptions m_options;
    QString m_ignore;
    SyncPlan m_plan;
    Phase m_phase = Closed;
    FsError m_error;
    // Each compare's answers carry this; an older one's are dropped.
    int m_generation = 0;
    std::shared_ptr<std::atomic<int>> m_found;
    QTimer m_ticker;
};
