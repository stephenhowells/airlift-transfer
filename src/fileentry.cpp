#include "fileentry.h"

namespace {

bool bidiControl(char32_t c) {
    return c == 0x061C || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

} // namespace

QString FileEntry::visibleName(const QString &name) {
    bool plain = true;
    for (const QChar c : name) {
        const char16_t u = c.unicode();
        if (u < 0x20 || (u >= 0x7F && u < 0xA0) || bidiControl(u)) {
            plain = false;
            break;
        }
    }
    if (plain)
        return name;

    QString shown;
    shown.reserve(name.size() + 8);
    for (const QChar c : name) {
        const char16_t u = c.unicode();
        if (u < 0x20)
            shown += QChar(0x2400 + u);
        else if (u == 0x7F)
            shown += QChar(0x2421);
        else if ((u > 0x7F && u < 0xA0) || bidiControl(u))
            shown += QStringLiteral("‹U+%1›").arg(QString::number(u, 16).toUpper().rightJustified(4, QLatin1Char('0')));
        else
            shown += c;
    }
    return shown;
}
