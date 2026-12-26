#include "batchrename.h"

#include <QHash>
#include <QSet>

#include "localfilesystem.h"

namespace {

// "Report.final.PDF" is "Report.final" and ".PDF"; ".bashrc" and folders
// have no extension. A name a rule emptied before its extension
// ("IMG_.jpg" less "IMG_") still has one: `dotfile` says what it began as.
QPair<QString, QString> split(const QString &name, bool folder, bool dotfile) {
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    if (folder || dot < 0 || (dot == 0 && dotfile))
        return {name, QString()};
    return {name.left(dot), name.mid(dot)};
}

QString titled(const QString &text) {
    QString out = text.toLower();
    bool start = true;
    for (QChar &c : out) {
        if (start && c.isLetter())
            c = c.toUpper();
        start = c.isSpace() || c == QLatin1Char('-') || c == QLatin1Char('_') || c == QLatin1Char('.');
    }
    return out;
}

} // namespace

QList<RenameRow> BatchRename::plan(const QList<RenameItem> &items, const RenameRules &rules, const QStringList &others) {
    const int last = rules.numberFrom < 0 ? 0 : rules.numberFrom + int(items.size()) - 1;
    const int width = int(QString::number(last).size());
    QList<RenameRow> rows;
    rows.reserve(items.size());
    for (int i = 0; i < items.size(); ++i) {
        const RenameItem &item = items[i];
        QString name = item.name;
        if (!rules.find.isEmpty())
            name.replace(rules.find, rules.replace, Qt::CaseInsensitive);
        auto [base, extension] = split(name, item.folder, item.name.lastIndexOf(QLatin1Char('.')) <= 0);
        switch (rules.letterCase) {
        case RenameRules::KeepCase:
            break;
        case RenameRules::Lower:
            base = base.toLower();
            break;
        case RenameRules::Upper:
            base = base.toUpper();
            break;
        case RenameRules::Title:
            base = titled(base);
            break;
        }
        base = rules.prefix + base + rules.suffix;
        if (rules.numberFrom >= 0) {
            const QString number = QStringLiteral("%1").arg(rules.numberFrom + i, width, 10, QLatin1Char('0'));
            base = base.isEmpty() ? number : base + QLatin1Char(' ') + number;
        }
        rows << RenameRow{item.name, base + extension, {}};
    }

    // Every item ends with a name, changed or not, and no two may share one.
    QHash<QString, int> taken;
    for (const RenameRow &row : rows)
        ++taken[row.to];
    const QSet<QString> elsewhere(others.begin(), others.end());
    for (RenameRow &row : rows) {
        if (!row.changed())
            continue;
        if (const FsError bad = LocalFileSystem::checkName(row.to); bad.failed())
            row.problem = bad.message;
        else if (taken.value(row.to) > 1)
            row.problem = tr("Another item would have this name too.");
        else if (elsewhere.contains(row.to))
            row.problem = tr("This folder already has an item with this name.");
    }
    return rows;
}

QList<QPair<QString, QString>> BatchRename::steps(const QList<QPair<QString, QString>> &moves, const QString &tag) {
    QList<QPair<QString, QString>> pending;
    for (const auto &move : moves)
        if (move.first != move.second)
            pending << move;
    // The names the moves still waiting hold now.
    QSet<QString> held;
    for (const auto &move : std::as_const(pending))
        held.insert(move.first);
    QList<QPair<QString, QString>> steps;
    while (!pending.isEmpty()) {
        bool moved = false;
        for (qsizetype i = 0; i < pending.size(); ++i) {
            if (held.contains(pending[i].second))
                continue;
            steps << pending[i];
            held.remove(pending[i].first);
            pending.removeAt(i--);
            moved = true;
        }
        if (moved)
            continue;
        // Every name wanted is held by another waiting move: a ring. One
        // steps aside, which frees its name for the move that wants it.
        QPair<QString, QString> &aside = pending.first();
        const QString temporaryName = QStringLiteral(".%1.%2.airlift-rename").arg(aside.first.left(64), tag);
        steps << qMakePair(aside.first, temporaryName);
        held.remove(aside.first);
        held.insert(temporaryName);
        aside.first = temporaryName;
    }
    return steps;
}

bool BatchRename::temporary(const QString &name) {
    return name.endsWith(QLatin1String(".airlift-rename"));
}
