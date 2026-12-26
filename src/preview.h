#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QQuickImageProvider>

#include "filesystem.h"

// What Space shows of a file: a picture, the start of a text, or a
// sentence saying why there is neither. Read on the pane's connection
// thread, from a bounded part of the file.
struct Preview {
    enum Kind { Image, Text, None, Failed };
    Kind kind = None;
    QImage image;
    QString text;
    // The text is the file's first part only.
    bool cut = false;
    // Why there is no preview, or what went wrong.
    QString message;
    FsError error;
    // "PNG image", from the file's name and first bytes.
    QString type;
};

class PreviewReader {
    Q_DECLARE_TR_FUNCTIONS(PreviewReader)

public:
    // How much is read at most: a text's first part, and a whole picture.
    // Decimal, as every size Airlift shows: "The first 128 KB".
    static constexpr qint64 TextLimit = 128 * 1000;
    static constexpr qint64 ImageLimit = 40 * 1000 * 1000;
    // A picture is decoded no larger than this on its longer side.
    static constexpr int ImageSide = 2048;

    // `size` as listed, or -1 when unknown.
    static Preview read(FileSystem &fs, const QString &path, qint64 size, const CancelToken &token);
};

// The picture Space shows, as image://preview/<key>. Decoded off the GUI
// thread before it is put here; only the latest few are kept.
class PreviewImages : public QQuickImageProvider {
public:
    PreviewImages() : QQuickImageProvider(QQuickImageProvider::Image) {}
    void insert(const QString &key, const QImage &image);
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;

private:
    QMutex m_mutex;
    QHash<QString, QImage> m_images;
    QStringList m_order;
};
