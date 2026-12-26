#pragma once

#include <QHash>
#include <QRegularExpression>
#include <atomic>

#include "filesystem.h"

// Sync (S) in parts that run on a file system's own thread, and a
// comparison that runs anywhere: each side's folder is walked in full,
// the two trees are compared, and the destination is readied (folders
// made, extras deleted) before the files go through the transfer engine.
// Nothing here deletes unless both walks listed every folder to its end.

// Which names a sync leaves alone, on both sides: patterns separated by
// commas, as in a .gitignore. A pattern ending in "/" matches folders only;
// one with a "/" elsewhere matches a path from the synced folder, any
// other a name at any depth. "*", "?" and "[…]" match within a name.
// Airlift's own partial files are always left alone.
class IgnoreRules {
public:
    explicit IgnoreRules(const QString &text = defaults());
    static QString defaults();
    // `path` is from the synced folder ("src/app.js").
    bool ignored(const QString &path, bool folder) const;

private:
    struct Rule {
        QRegularExpression pattern;
        bool folderOnly = false;
        bool wholePath = false;
    };
    QList<Rule> m_rules;
};

// One side of a sync: every file and folder below its root, by its path
// from there ("src/app.js").
struct SyncTree {
    QHash<QString, FileEntry> items;
    // Listed, but never synced: links, special files. The other side's
    // item of the same name is never sent over it or deleted for it.
    QHash<QString, FileEntry> kept;
    // Every folder was listed to its end. Otherwise nothing is deleted.
    bool complete = true;
    // The first folder that couldn't be listed, and why.
    QString failedFolder;
    FsError failure;
};

// Lists everything below `root`, leaving out what `rules` ignore and never
// following a link. A folder that can't be listed (or stops partway) leaves
// the tree incomplete and the walk goes on; the root failing, or
// cancelling, ends it with that error. `found` counts items for progress.
FsError walkTree(FileSystem &fs, const QString &root, const IgnoreRules &rules, SyncTree &tree, std::atomic<int> &found,
                 const CancelToken &token);

struct SyncItem {
    // New: only where it comes from. Changed: on both, different. Extra:
    // only where it would go. Clash: a file on one side where the other
    // has a folder or a link, which a sync can't settle.
    enum Kind { New, Changed, Extra, Clash };
    Kind kind = New;
    QString path;
    bool folder = false;
    FileEntry from, to;
    // Sent (or, for an extra, deleted) unless unticked. A clash never is.
    bool ticked = true;
    // Newer where it would go, so ticked only by hand.
    bool newerThere = false;
    // The items in an extra folder, which go with it.
    int inside = 0;
};

struct SyncOptions {
    bool deleteExtras = false;
    // Compare contents where both sides know a file's MD5.
    bool checksums = false;
    // The destination keeps the modified time a file is sent with. One that
    // doesn't (S3's listing shows the upload time) shows every file it got
    // as newer, so a newer file there of the same size is taken as the same.
    bool destKeepsTimes = true;
};

// MD5s by path, for one side.
using SyncSums = QHash<QString, QByteArray>;

struct SyncPlan {
    // New, then Changed, Extra and Clash, each in name order.
    QList<SyncItem> items;
    // Both walks listed every folder: extras may be deleted.
    bool mayDelete = false;
    // How many items are only where it would go, counting what is inside an
    // extra folder. They are listed (a folder once) only when deleting extras
    // is on and allowed.
    int extras = 0;
};

// Two files are the same when their sizes match and, by checksum where both
// sides have one, their contents do; otherwise when their modified times are
// within 2 s, or within what a coarse listing could tell (an FTP listing's
// minutes), of each other.
SyncPlan compareTrees(const SyncTree &from, const SyncTree &to, const SyncOptions &options, const SyncSums &fromSums = {},
                      const SyncSums &toSums = {});

// The files worth a checksum: the same size on both sides.
QStringList sumsWanted(const SyncTree &a, const SyncTree &b);
// Asks `fs` for each MD5 it has (FileSystem::md5); a file it can't give
// one for is left out, and compared by date.
FsError sumsOf(FileSystem &fs, const QString &root, const QStringList &paths, SyncSums &sums, std::atomic<int> &done,
               const CancelToken &token);

struct SyncPrepared {
    FsError error;
    // Items deleted, counting what was inside each folder.
    int removed = 0;
    // Extras left because they changed since they were listed.
    QStringList changed;
};
// Readies the destination for the plan's ticked items: makes the folders
// the new files need, parents first, then deletes each ticked extra still
// as it was listed (to the trash where there is one). Deletes nothing
// unless the plan's walks were both complete (`mayDelete`).
SyncPrepared prepareDestination(FileSystem &dest, const QString &root, const SyncPlan &plan, const CancelToken &token);
