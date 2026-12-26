#pragma once

#include <QMetaType>
#include <QString>
#include <QVector>

// One item in a folder, as any file system lists it. Kept small and free of
// QVariant so a 50,000-entry folder is cheap to hold, copy and diff.
struct FileEntry {
    enum Type : quint8 { File, Folder, Link, Special };

    QString name;
    qint64 size = 0;
    // Milliseconds since the epoch; 0 when the file system doesn't say.
    qint64 modified = 0;
    // How far `modified` may be from the true time, beyond a second's
    // rounding: an FTP listing that shows minutes is good to 60 s, one that
    // shows only the date to a day. Sync allows for it.
    qint64 modifiedWithin = 0;
    // Permission bits (07777); 0 when the file system has none.
    quint32 mode = 0;
    Type type = File;
    // A link to a folder opens like one.
    bool linkToFolder = false;
    QString linkTarget;
    // Which version of the file this is, where the server says (S3's
    // ETag): carrying on is only safe into the same one.
    QString version;
    // Filled in by stat() only, for Info: owner, group and a description
    // of the type ("PNG image").
    QString owner, group, kind;

    bool isFolder() const { return type == Folder || (type == Link && linkToFolder); }
    bool hidden() const { return name.startsWith(QLatin1Char('.')); }
    // What a refresh compares: a change to any of these updates the row.
    bool sameAs(const FileEntry &other) const {
        return size == other.size && modified == other.modified && mode == other.mode && type == other.type
            && linkToFolder == other.linkToFolder && linkTarget == other.linkTarget;
    }

    // A name as it can safely be shown: control characters as their Unicode
    // control pictures (a newline as ␊) and bidirectional controls, which
    // can make "gpj.exe" look like "exe.jpg", spelled out as ‹U+202E›.
    static QString visibleName(const QString &name);
};

using FileEntries = QVector<FileEntry>;

Q_DECLARE_METATYPE(FileEntry)
