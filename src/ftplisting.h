#pragma once

#include <QByteArray>
#include <QDateTime>

#include "fileentry.h"

// An FTP server's folder listing, a line at a time. MLSD (RFC 3659) is
// machine-readable and preferred; LIST has no standard, so its two common
// shapes are read: Unix `ls -l` (vsftpd, ProFTPD, Pure-FTPd, FileZilla
// Server and most others) and DOS (IIS, Windows CE). tests/listings holds
// real listings from those servers, which the tests read.
namespace FtpListing {

// One MLSD or MLST line: facts, a space, then the name as it is (leading
// spaces included). False for a line that shows no item: ".", "..", the
// folder itself, or a line without facts.
bool parseMlsd(QByteArrayView line, FileEntry &entry);

// One LIST line. A Unix date without a year ("Dec 24 09:12") is the latest
// such moment not after a day past `now`, as ls means it. Times without a
// zone are taken as UTC: LIST doesn't say the server's. False for "total",
// ".", "..", and a line in neither shape.
bool parseList(QByteArrayView line, FileEntry &entry, const QDateTime &now);

// Splits a listing arriving in chunks into lines, LF or CRLF, keeping an
// unfinished line for the next chunk.
class Lines {
public:
    // Appends a chunk and returns the lines it completed.
    QList<QByteArray> add(QByteArrayView chunk);
    // The last line, if the listing didn't end with a line break.
    QByteArray rest();

private:
    QByteArray m_pending;
};

} // namespace FtpListing
