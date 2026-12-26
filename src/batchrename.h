#pragma once

#include <QCoreApplication>
#include <QList>
#include <QPair>
#include <QStringList>

// How a batch rename changes each name, applied in this order: find and
// replace across the whole name (so ".jpeg" can become ".jpg"), then the
// case, the prefix and the suffix of the name without its extension, then
// a number after it, counted in the order the names are given.
struct RenameRules {
    enum Case { KeepCase, Lower, Upper, Title };
    QString find, replace;
    Case letterCase = KeepCase;
    QString prefix, suffix;
    // The first number, or -1 for none. Numbers share the width of the
    // largest, so they sort: "Trip 08", "Trip 09", "Trip 10".
    int numberFrom = -1;
};

struct RenameItem {
    QString name;
    // A folder's name has no extension: "v1.2" stays whole.
    bool folder = false;
};

// One row of the before-and-after list. `problem` says why this name can't
// be used; any problem blocks the whole batch.
struct RenameRow {
    QString from, to;
    QString problem;
    bool changed() const { return from != to; }
};

class BatchRename {
    Q_DECLARE_TR_FUNCTIONS(BatchRename)

public:
    // The new name of each item, checked against the others' new names and
    // against `others`, everything else in the folder.
    static QList<RenameRow> plan(const QList<RenameItem> &items, const RenameRules &rules, const QStringList &others);
    // The renames to run, one at a time, for moves whose new names may be
    // other moves' old ones: a move waits until its new name is free, and a
    // ring of them (a to b, b to a) frees one name through a hidden
    // temporary one, named with `tag`. No step ever needs to replace.
    static QList<QPair<QString, QString>> steps(const QList<QPair<QString, QString>> &moves, const QString &tag);
    // A rename step's temporary name, so a count can leave it out.
    static bool temporary(const QString &name);
};
