#include "sync.h"

#include <QCollator>
#include <QCoreApplication>
#include <QSet>
#include <algorithm>
#include <numeric>

namespace {

struct Sync {
    Q_DECLARE_TR_FUNCTIONS(Sync)
};

struct Collector : ListSink {
    FileEntries entries;
    void add(const FileEntries &chunk) override { entries += chunk; }
};

QString parentOf(const QString &path) {
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? QString() : path.left(slash);
}

QString childOf(const QString &folder, const QString &name) {
    return folder.isEmpty() ? name : folder + QLatin1Char('/') + name;
}

QString where(const QString &root, const QString &path) {
    return path.isEmpty() ? root : Paths::join(root, path);
}

// What a listing showed is still there: the same version where the server
// keeps one (a listing's date can differ from a stat's on S3), otherwise
// the same size and date.
bool unchanged(const FileEntry &listed, const FileEntry &now) {
    if (listed.type != now.type)
        return false;
    if (listed.type == FileEntry::Folder)
        return true;
    if (!listed.version.isEmpty() && !now.version.isEmpty())
        return listed.version == now.version && listed.size == now.size;
    return listed.size == now.size && listed.modified == now.modified;
}

} // namespace

IgnoreRules::IgnoreRules(const QString &text) {
    for (const QString &part : text.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        QString pattern = part.trimmed();
        Rule rule;
        if (pattern.endsWith(QLatin1Char('/'))) {
            rule.folderOnly = true;
            pattern.chop(1);
        }
        if (pattern.startsWith(QLatin1Char('/'))) {
            rule.wholePath = true;
            pattern.remove(0, 1);
        }
        if (pattern.isEmpty())
            continue;
        rule.wholePath |= pattern.contains(QLatin1Char('/'));
        rule.pattern = QRegularExpression(QRegularExpression::wildcardToRegularExpression(pattern));
        if (rule.pattern.isValid())
            m_rules << rule;
    }
}

QString IgnoreRules::defaults() {
    return QStringLiteral(".git/, node_modules/, .DS_Store");
}

bool IgnoreRules::ignored(const QString &path, bool folder) const {
    const QString name = Paths::name(path);
    // Airlift's own work in progress: a partial file, a rename halfway.
    if (name.endsWith(QLatin1String(".airlift-part")) || name.endsWith(QLatin1String(".airlift-rename")))
        return true;
    for (const Rule &rule : m_rules)
        if ((folder || !rule.folderOnly) && rule.pattern.match(rule.wholePath ? path : name).hasMatch())
            return true;
    return false;
}

FsError walkTree(FileSystem &fs, const QString &root, const IgnoreRules &rules, SyncTree &tree, std::atomic<int> &found,
                 const CancelToken &token) {
    QStringList folders{QString()};
    while (!folders.isEmpty()) {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        const QString folder = folders.takeFirst();
        Collector listing;
        if (const FsError listed = fs.list(where(root, folder), listing, token); listed.failed()) {
            if (token.stopped() || listed.kind == FsError::Cancelled)
                return FsError(FsError::Cancelled, {});
            if (folder.isEmpty())
                return listed;
            // What it did list still counts as there; only deleting stops.
            if (tree.complete) {
                tree.complete = false;
                tree.failedFolder = folder;
                tree.failure = listed;
            }
        }
        for (const FileEntry &entry : std::as_const(listing.entries)) {
            // A server's names are untrusted: "../x" would reach outside.
            if (!Paths::usable(entry.name))
                continue;
            const QString path = childOf(folder, entry.name);
            if (rules.ignored(path, entry.isFolder()))
                continue;
            if (entry.type == FileEntry::Folder) {
                tree.items.insert(path, entry);
                folders << path;
            } else if (entry.type == FileEntry::File) {
                tree.items.insert(path, entry);
            } else {
                // Never followed: a link could lead out of the synced folder.
                tree.kept.insert(path, entry);
            }
            ++found;
        }
    }
    return {};
}

SyncPlan compareTrees(const SyncTree &from, const SyncTree &to, const SyncOptions &options, const SyncSums &fromSums,
                      const SyncSums &toSums) {
    SyncPlan plan;
    plan.mayDelete = from.complete && to.complete;
    // Clashes: nothing below one is sent or deleted.
    QSet<QString> blocked;
    const auto under = [&](const QString &path) {
        for (QString parent = parentOf(path); !parent.isEmpty(); parent = parentOf(parent))
            if (blocked.contains(parent))
                return true;
        return false;
    };
    const auto clash = [&](const QString &path, const FileEntry &a, const FileEntry &b) {
        SyncItem item;
        item.kind = SyncItem::Clash;
        item.path = path;
        item.folder = a.isFolder();
        item.from = a;
        item.to = b;
        item.ticked = false;
        plan.items << item;
        blocked << path;
    };

    QStringList kept = from.kept.keys();
    std::sort(kept.begin(), kept.end());
    for (const QString &path : std::as_const(kept)) {
        if (to.items.contains(path) && !under(path))
            clash(path, from.kept.value(path), to.items.value(path));
        else
            blocked << path;
    }

    QStringList paths = from.items.keys();
    // A folder sorts before what is in it.
    std::sort(paths.begin(), paths.end());
    for (const QString &path : std::as_const(paths)) {
        if (under(path))
            continue;
        const FileEntry &a = from.items.value(path);
        if (const auto there = to.kept.find(path); there != to.kept.end()) {
            clash(path, a, *there);
            continue;
        }
        SyncItem item;
        item.path = path;
        item.folder = a.type == FileEntry::Folder;
        item.from = a;
        const auto found = to.items.find(path);
        if (found == to.items.end()) {
            plan.items << item;
            continue;
        }
        const FileEntry &b = *found;
        item.to = b;
        if ((a.type == FileEntry::Folder) != (b.type == FileEntry::Folder)) {
            clash(path, a, b);
            continue;
        }
        if (item.folder)
            continue;
        const qint64 slack = std::max({qint64(2000), a.modifiedWithin, b.modifiedWithin});
        const bool known = a.modified > 0 && b.modified > 0;
        const bool hereNewer = known && a.modified - b.modified > slack;
        const bool thereNewer = options.destKeepsTimes && known && b.modified - a.modified > slack;
        const QByteArray sumHere = fromSums.value(path), sumThere = toSums.value(path);
        bool changed = false;
        if (a.size != b.size)
            changed = true;
        else if (options.checksums && !sumHere.isEmpty() && !sumThere.isEmpty())
            changed = sumHere != sumThere;
        else
            changed = hereNewer || thereNewer;
        if (!changed)
            continue;
        item.kind = SyncItem::Changed;
        item.newerThere = thereNewer;
        item.ticked = !thereNewer;
        plan.items << item;
    }

    QStringList extras = to.items.keys();
    std::sort(extras.begin(), extras.end());
    QStringList tops;
    QHash<QString, int> inside;
    for (const QString &path : std::as_const(extras)) {
        if (from.items.contains(path) || from.kept.contains(path) || under(path))
            continue;
        ++plan.extras;
        // The highest folder missing where it comes from takes it along.
        QString top = path;
        for (QString parent = parentOf(path); !parent.isEmpty() && !from.items.contains(parent); parent = parentOf(parent))
            top = parent;
        if (top == path)
            tops << path;
        else
            ++inside[top];
    }
    if (options.deleteExtras && plan.mayDelete)
        for (const QString &path : std::as_const(tops)) {
            SyncItem item;
            item.kind = SyncItem::Extra;
            item.path = path;
            item.to = to.items.value(path);
            item.folder = item.to.type == FileEntry::Folder;
            item.inside = inside.value(path);
            plan.items << item;
        }

    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::stable_sort(plan.items.begin(), plan.items.end(), [&](const SyncItem &a, const SyncItem &b) {
        if (a.kind != b.kind)
            return a.kind < b.kind;
        return collator.compare(a.path, b.path) < 0;
    });
    return plan;
}

QStringList sumsWanted(const SyncTree &a, const SyncTree &b) {
    QStringList paths;
    for (auto it = a.items.begin(); it != a.items.end(); ++it) {
        if (it->type != FileEntry::File)
            continue;
        const auto other = b.items.find(it.key());
        if (other != b.items.end() && other->type == FileEntry::File && other->size == it->size)
            paths << it.key();
    }
    return paths;
}

FsError sumsOf(FileSystem &fs, const QString &root, const QStringList &paths, SyncSums &sums, std::atomic<int> &done,
               const CancelToken &token) {
    for (const QString &path : paths) {
        if (token.stopped())
            return FsError(FsError::Cancelled, {});
        QByteArray md5;
        const FsError error = fs.md5(where(root, path), md5, token);
        if (error.kind == FsError::Cancelled || token.stopped())
            return FsError(FsError::Cancelled, {});
        if (!error.failed() && !md5.isEmpty())
            sums.insert(path, md5);
        ++done;
    }
    return {};
}

SyncPrepared prepareDestination(FileSystem &dest, const QString &root, const SyncPlan &plan, const CancelToken &token) {
    SyncPrepared prepared;
    // Each new folder, and those the new files go in that aren't there yet.
    // Where folders are only shared prefixes (S3), a file makes its own;
    // only a new folder, which may be empty, is made.
    const bool real = dest.capabilities().has(Capabilities::RealFolders);
    QSet<QString> needed;
    for (const SyncItem &item : plan.items) {
        if (item.kind != SyncItem::New || !item.ticked)
            continue;
        if (item.folder)
            needed << item.path;
        for (QString parent = parentOf(item.path); real && !parent.isEmpty(); parent = parentOf(parent))
            needed << parent;
    }
    QStringList folders(needed.begin(), needed.end());
    std::sort(folders.begin(), folders.end());
    for (const QString &folder : std::as_const(folders)) {
        const QString path = where(root, folder);
        if (FsError made = dest.makeFolder(path, token); made.kind == FsError::Exists) {
            FileEntry entry;
            if (const FsError looked = dest.stat(path, entry, token); looked.failed()) {
                prepared.error = looked;
                return prepared;
            }
            if (entry.type != FileEntry::Folder) {
                prepared.error = FsError(FsError::Exists, Sync::tr("There's a file named %1 here, so a folder can't go in its place.")
                                                              .arg(FileEntry::visibleName(Paths::name(path))));
                return prepared;
            }
        } else if (made.failed()) {
            prepared.error = made;
            return prepared;
        }
    }
    if (!plan.mayDelete)
        return prepared;
    QStringList going;
    // Each extra counts with what is inside it, as the plan's summary does.
    QList<int> counts;
    for (const SyncItem &item : plan.items) {
        if (item.kind != SyncItem::Extra || !item.ticked)
            continue;
        const QString path = where(root, item.path);
        FileEntry now;
        if (const FsError looked = dest.stat(path, now, token); looked.kind == FsError::NotFound) {
            continue;
        } else if (looked.failed()) {
            prepared.error = looked;
            return prepared;
        }
        if (unchanged(item.to, now)) {
            going << path;
            counts << 1 + item.inside;
        } else
            prepared.changed << item.path;
    }
    if (going.isEmpty())
        return prepared;
    if (dest.capabilities().has(Capabilities::Trash)) {
        QStringList trashed;
        prepared.error = dest.trash(going, trashed, token);
        // The trash goes in order and stops at the first failure.
        prepared.removed = std::accumulate(counts.begin(), counts.begin() + trashed.size(), 0);
    } else {
        prepared.error = dest.remove(going, token);
        prepared.removed = prepared.error.failed() ? 0 : std::accumulate(counts.begin(), counts.end(), 0);
    }
    return prepared;
}
