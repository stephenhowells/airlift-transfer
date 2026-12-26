#include "ftplisting.h"

#include <QRegularExpression>
#include <QTimeZone>

namespace FtpListing {

namespace {

// "20261224091233" or "20240414201045.570", always UTC (RFC 3659).
qint64 mlsdTime(const QString &text) {
    QDateTime time = QDateTime::fromString(text.left(14), QStringLiteral("yyyyMMddHHmmss"));
    if (!time.isValid())
        return 0;
    time.setTimeZone(QTimeZone::UTC);
    qint64 ms = time.toMSecsSinceEpoch();
    if (text.size() > 15 && text.at(14) == QLatin1Char('.'))
        ms += qint64(QStringView(text).mid(15, 3).toString().leftJustified(3, QLatin1Char('0')).toInt());
    return ms;
}

// "rwxr-xr-x" with set-id and sticky letters (s S t T) as ls writes them.
quint32 modeOf(QStringView perms) {
    quint32 mode = 0;
    static const quint32 bits[9] = {0400, 0200, 0100, 040, 020, 010, 04, 02, 01};
    for (int i = 0; i < 9 && i < perms.size(); ++i) {
        const QChar c = perms.at(i);
        if (c == QLatin1Char('-'))
            continue;
        if ((i % 3) == 2) {
            // Execute column: s/t carry execute, S/T don't.
            const bool lower = c == QLatin1Char('x') || c == QLatin1Char('s') || c == QLatin1Char('t');
            if (lower)
                mode |= bits[i];
            if (c.toLower() == QLatin1Char('s'))
                mode |= i == 2 ? 04000 : 02000;
            else if (c.toLower() == QLatin1Char('t'))
                mode |= 01000;
        } else {
            mode |= bits[i];
        }
    }
    return mode;
}

int monthOf(const QString &text) {
    static const QStringList names{"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    const qsizetype english = names.indexOf(text.left(3).toLower());
    if (english >= 0)
        return int(english) + 1;
    // Chinese and Japanese servers write "3月".
    if (text.endsWith(QChar(0x6708)))
        return text.chopped(1).toInt();
    return 0;
}

qint64 utc(int year, int month, int day, int hour, int minute) {
    const QDateTime time(QDate(year, month, day), QTime(hour, minute), QTimeZone::UTC);
    return time.isValid() ? time.toMSecsSinceEpoch() : 0;
}

bool unixLine(const QString &line, FileEntry &entry, const QDateTime &now) {
    // The type and permissions, then an optional ACL or xattr mark (+ . @).
    static const QRegularExpression head(QStringLiteral("^([-dlcbpsfD])([-rwxsStTlL]{9})[+.@]?"));
    const auto start = head.match(line);
    if (!start.hasMatch())
        return false;
    // The size just before the date: the leftmost such run, since a name
    // may hold anything. A device has "major, minor" in place of a size.
    static const QRegularExpression named(QStringLiteral(
        "\\s(\\d+|\\d+,\\s*\\d+)\\s+([A-Za-z]{3}|\\d{1,2}\\x{6708})\\s+(\\d{1,2})\\x{65e5}?\\s+(\\d{1,2}:\\d{2}|\\d{4}\\x{5e74}?)\\s(.*)$"));
    static const QRegularExpression numeric(
        QStringLiteral("\\s(\\d+|\\d+,\\s*\\d+)\\s+(\\d{4})-(\\d{2})-(\\d{2})\\s+(\\d{1,2}):(\\d{2})\\s(.*)$"));
    const qsizetype from = start.capturedEnd();
    QString sizeText, name, middle;
    qint64 modified = 0;
    // A listing line shows minutes, or for an older file only the date.
    qint64 within = 60000;
    if (const auto m = named.match(line, from - 1); m.hasMatch() && monthOf(m.captured(2)) > 0) {
        const int month = monthOf(m.captured(2)), day = m.captured(3).toInt();
        const QString when = m.captured(4);
        if (when.contains(QLatin1Char(':'))) {
            const int hour = when.section(QLatin1Char(':'), 0, 0).toInt(), minute = when.section(QLatin1Char(':'), 1).toInt();
            const QDate today = now.toUTC().date();
            int year = today.year();
            // Within the last six months, as ls shows them: never far ahead.
            modified = utc(year, month, day, hour, minute);
            if (modified > now.toMSecsSinceEpoch() + qint64(86400000))
                modified = utc(year - 1, month, day, hour, minute);
        } else {
            modified = utc(QStringView(when).left(4).toInt(), month, day, 0, 0);
            within = qint64(86400000);
        }
        sizeText = m.captured(1);
        name = m.captured(5);
        middle = line.mid(from, m.capturedStart() - from);
    } else if (const auto n = numeric.match(line, from - 1); n.hasMatch()) {
        modified = utc(n.captured(2).toInt(), n.captured(3).toInt(), n.captured(4).toInt(), n.captured(5).toInt(), n.captured(6).toInt());
        sizeText = n.captured(1);
        name = n.captured(7);
        middle = line.mid(from, n.capturedStart() - from);
    } else {
        return false;
    }
    if (modified == 0 || name.isEmpty())
        return false;

    entry = FileEntry();
    const QChar type = start.captured(1).at(0);
    entry.type = type == QLatin1Char('d') || type == QLatin1Char('D') ? FileEntry::Folder
               : type == QLatin1Char('l')                            ? FileEntry::Link
               : type == QLatin1Char('-') || type == QLatin1Char('f') ? FileEntry::File
                                                                       : FileEntry::Special;
    entry.mode = modeOf(start.captured(2));
    entry.modified = modified;
    entry.modifiedWithin = within;
    // A device has no size, and a folder's is its directory block, as in MLSD.
    entry.size = sizeText.contains(QLatin1Char(',')) || entry.type == FileEntry::Folder ? 0 : sizeText.toLongLong();
    // Between the permissions and the size: a link count, then the owner,
    // then the group, which may hold spaces ("Domain Users").
    QStringList words = middle.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (!words.isEmpty() && words.size() > 1 && words.first().toUInt() > 0)
        words.removeFirst();
    if (!words.isEmpty())
        entry.owner = words.takeFirst();
    entry.group = words.join(QLatin1Char(' '));
    if (entry.type == FileEntry::Link) {
        const qsizetype arrow = name.indexOf(QLatin1String(" -> "));
        if (arrow > 0) {
            entry.linkTarget = name.mid(arrow + 4);
            name.truncate(arrow);
        }
    }
    entry.name = name;
    return name != QLatin1String(".") && name != QLatin1String("..");
}

// A carriage return or a NUL can't be sent back in a command: sent, a CR
// would end it early and start another. (A line break ends the line.)
bool plain(const QString &line) {
    return !line.contains(QLatin1Char('\r')) && !line.contains(QChar(0));
}

bool dosLine(const QString &line, FileEntry &entry) {
    // "12-24-26  09:12AM       <DIR>          public", 24-hour on Windows CE,
    // a four-digit year on some. A file's size is followed by one space.
    static const QRegularExpression dos(QStringLiteral(
        "^(\\d{2})-(\\d{2})-(\\d{2}|\\d{4})\\s+(\\d{1,2}):(\\d{2})\\s*([AaPp][Mm])?\\s+(?:<DIR>\\s+(.+)|(\\d[\\d,]*) (.+))$"));
    const auto m = dos.match(line);
    if (!m.hasMatch())
        return false;
    int year = m.captured(3).toInt();
    if (m.captured(3).size() == 2)
        year += year < 70 ? 2000 : 1900;
    int hour = m.captured(4).toInt();
    const QString half = m.captured(6).toUpper();
    if (half == QLatin1String("PM") && hour < 12)
        hour += 12;
    else if (half == QLatin1String("AM") && hour == 12)
        hour = 0;
    entry = FileEntry();
    entry.modified = utc(year, m.captured(1).toInt(), m.captured(2).toInt(), hour, m.captured(5).toInt());
    entry.modifiedWithin = 60000;
    if (!m.captured(7).isEmpty()) {
        entry.type = FileEntry::Folder;
        entry.name = m.captured(7);
    } else {
        entry.type = FileEntry::File;
        entry.size = m.captured(8).remove(QLatin1Char(',')).toLongLong();
        entry.name = m.captured(9);
    }
    return entry.modified != 0 && entry.name != QLatin1String(".") && entry.name != QLatin1String("..");
}

} // namespace

bool parseMlsd(QByteArrayView bytes, FileEntry &entry) {
    const QString line = QString::fromUtf8(bytes);
    if (!plain(line))
        return false;
    // Facts end with ';' and one space. A value can hold a space (a link's
    // target in Pure-FTPd's OS.unix=slink:), so look for both together.
    const qsizetype end = line.indexOf(QLatin1String("; "));
    const qsizetype space = end >= 0 ? end + 1 : line.indexOf(QLatin1Char(' '));
    if (space <= 0)
        return false;
    const QString name = line.mid(space + 1);
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
        return false;
    entry = FileEntry();
    entry.name = name;
    bool typed = false;
    // Fact names are case-insensitive (IIS and Serv-U write "Type=file").
    for (const QString &fact : QStringView(line).left(space).toString().split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const qsizetype equals = fact.indexOf(QLatin1Char('='));
        if (equals <= 0)
            continue;
        const QString key = fact.left(equals).toLower(), value = fact.mid(equals + 1);
        if (key == QLatin1String("type")) {
            const QString type = value.toLower();
            typed = true;
            if (type == QLatin1String("cdir") || type == QLatin1String("pdir"))
                return false;
            if (type == QLatin1String("dir")) {
                entry.type = FileEntry::Folder;
            } else if (type == QLatin1String("file")) {
                entry.type = FileEntry::File;
            } else if (type.startsWith(QLatin1String("os.unix=slink")) || type == QLatin1String("os.unix=symlink")) {
                // Pure-FTPd writes "slink:target" (often with no target),
                // ProFTPD just "symlink".
                entry.type = FileEntry::Link;
                const qsizetype colon = value.indexOf(QLatin1Char(':'));
                if (colon > 0)
                    entry.linkTarget = value.mid(colon + 1);
            } else {
                entry.type = FileEntry::Special;
            }
        } else if (key == QLatin1String("size") || key == QLatin1String("sizd")) {
            entry.size = value.toLongLong();
        } else if (key == QLatin1String("modify")) {
            entry.modified = mlsdTime(value);
        } else if (key == QLatin1String("unix.mode")) {
            bool ok = false;
            const quint32 mode = value.toUInt(&ok, 8);
            if (ok)
                entry.mode = mode & 07777;
        } else if (key == QLatin1String("unix.ownername") || (key == QLatin1String("unix.owner") && entry.owner.isEmpty())
                   || (key == QLatin1String("unix.uid") && entry.owner.isEmpty())) {
            entry.owner = value;
        } else if (key == QLatin1String("unix.groupname") || (key == QLatin1String("unix.group") && entry.group.isEmpty())
                   || (key == QLatin1String("unix.gid") && entry.group.isEmpty())) {
            entry.group = value;
        }
    }
    // A folder's size is its directory block, not anything inside it.
    if (entry.type == FileEntry::Folder)
        entry.size = 0;
    return typed;
}

bool parseList(QByteArrayView bytes, FileEntry &entry, const QDateTime &now) {
    QString line = QString::fromUtf8(bytes);
    if (line.endsWith(QLatin1Char('\r')))
        line.chop(1);
    if (line.isEmpty() || line.startsWith(QLatin1String("total ")) || !plain(line))
        return false;
    if (unixLine(line, entry, now))
        return true;
    if (dosLine(line, entry))
        return true;
    return false;
}

QList<QByteArray> Lines::add(QByteArrayView chunk) {
    m_pending.append(chunk);
    QList<QByteArray> lines;
    qsizetype start = 0;
    for (qsizetype end; (end = m_pending.indexOf('\n', start)) >= 0; start = end + 1) {
        qsizetype stop = end;
        if (stop > start && m_pending.at(stop - 1) == '\r')
            --stop;
        lines << m_pending.mid(start, stop - start);
    }
    m_pending.remove(0, start);
    return lines;
}

QByteArray Lines::rest() {
    QByteArray last = std::exchange(m_pending, {});
    if (last.endsWith('\r'))
        last.chop(1);
    return last;
}

} // namespace FtpListing
