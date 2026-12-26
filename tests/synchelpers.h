#pragma once

#include <QDateTime>
#include <QFile>
#include <QUuid>

#include "localfilesystem.h"
#include "sync.h"
#include "transfer.h"

// Writes `contents` with its modified time `msecs` after the epoch.
inline bool writeAt(const QString &path, const QByteArray &contents, qint64 msecs) {
    QFile file(path);
    // Flushed first, or closing it writes and moves the time on again.
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size() && file.flush()
        && file.setFileTime(QDateTime::fromMSecsSinceEpoch(msecs), QFileDevice::FileModificationTime);
}

// A plan as lines: "Changed notes.md, unticked", "Extra photos, 3 inside".
inline QStringList describe(const SyncPlan &plan) {
    static const char *kinds[] = {"New", "Changed", "Extra", "Clash"};
    QStringList lines;
    for (const SyncItem &item : plan.items) {
        QString line = QString("%1 %2").arg(kinds[item.kind], item.path);
        if (item.inside > 0)
            line += QString(", %1 inside").arg(item.inside);
        if (!item.ticked)
            line += ", unticked";
        lines << line;
    }
    return lines;
}

// One sync from a folder on this computer to a folder on `remote`, deleting
// extras, all on the calling thread (a connection's): what it listed, what
// failed, and what a second comparison right after still finds, which is
// nothing when dates, sizes and deletions came through the round trip.
struct SyncRound {
    QStringList first, second, failures;
    SyncPrepared prepared;
    FsError error;
};

inline SyncRound syncRound(FileSystem &remote, const QString &here, const QString &there) {
    SyncRound round;
    LocalFileSystem local;
    SyncOptions options;
    options.deleteExtras = true;
    options.destKeepsTimes = remote.capabilities().has(Capabilities::SetModifiedTime);
    const auto compare = [&](SyncPlan &plan) {
        SyncTree from, to;
        std::atomic<int> found{0};
        if ((round.error = walkTree(local, here, IgnoreRules(), from, found, CancelToken())).failed()
            || (round.error = walkTree(remote, there, IgnoreRules(), to, found, CancelToken())).failed())
            return false;
        plan = compareTrees(from, to, options);
        return true;
    };
    SyncPlan plan;
    if (!compare(plan))
        return round;
    round.first = describe(plan);
    round.prepared = prepareDestination(remote, there, plan, CancelToken());
    for (const SyncItem &item : std::as_const(plan.items)) {
        if (item.folder || !item.ticked || (item.kind != SyncItem::New && item.kind != SyncItem::Changed))
            continue;
        TransferPlan send;
        send.id = QUuid::createUuid().toString(QUuid::Id128);
        send.sourcePath = Paths::join(here, item.path);
        send.destPath = Paths::join(there, item.path);
        if (item.kind == SyncItem::Changed) {
            send.conflict = ConflictChoice::Replace;
            send.expected = item.to;
        }
        TransferProgress progress;
        const TransferOutcome out = runTransfer(
            local, remote, send, progress, [](const QString &, const QString &, qint64, qint64, qint64, const QString &) {}, CancelToken());
        if (out.result != TransferOutcome::Done)
            round.failures << item.path + ": " + out.error.message + " " + out.error.detail;
    }
    SyncPlan again;
    if (compare(again))
        round.second = describe(again);
    return round;
}
