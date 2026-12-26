#include "preview.h"

#include <QBuffer>
#include <QImageReader>
#include <QMimeDatabase>
#include <QStringDecoder>

namespace {

// Reads on from where `data` ends until it holds `limit` bytes or the file
// ends; false with `error` set if a read fails.
bool fill(ReadStream &stream, QByteArray &data, qint64 limit, FsError &error, const CancelToken &token) {
    while (data.size() < limit) {
        const qsizetype had = data.size();
        const qint64 chunk = std::min<qint64>(64 * 1024, limit - had);
        data.resize(had + chunk);
        const qint64 got = stream.read(data.data() + had, chunk, error, token);
        data.resize(had + std::max<qint64>(got, 0));
        if (got < 0)
            return false;
        if (got == 0)
            break;
    }
    return true;
}

bool isImage(const QMimeType &type) {
    const QList<QByteArray> supported = QImageReader::supportedMimeTypes();
    if (supported.contains(type.name().toLatin1()))
        return true;
    for (const QString &parent : type.allAncestors())
        if (supported.contains(parent.toLatin1()))
            return true;
    return false;
}

} // namespace

Preview PreviewReader::read(FileSystem &fs, const QString &path, qint64 size, const CancelToken &token) {
    Preview preview;
    const auto failed = [&preview](const FsError &error) {
        preview.kind = Preview::Failed;
        preview.error = error;
        preview.message = error.message;
        return preview;
    };
    std::unique_ptr<ReadStream> stream;
    if (const FsError error = fs.openRead(path, 0, stream, token); error.failed())
        return failed(error);
    QByteArray data;
    FsError error;
    // Enough to tell a picture or a text from anything else.
    if (!fill(*stream, data, 4096, error, token))
        return failed(error);
    const QMimeType type = QMimeDatabase().mimeTypeForFileNameAndData(Paths::name(path), data);
    preview.type = type.comment();
    if (data.isEmpty()) {
        preview.message = tr("This file is empty.");
        return preview;
    }

    if (isImage(type)) {
        // A picture is decoded whole, so a large one isn't read at all.
        if (size > ImageLimit) {
            preview.message = tr("This picture is too large to preview.");
            return preview;
        }
        if (!fill(*stream, data, ImageLimit + 1, error, token))
            return failed(error);
        if (data.size() > ImageLimit) {
            preview.message = tr("This picture is too large to preview.");
            return preview;
        }
        QBuffer buffer(&data);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        reader.setDecideFormatFromContent(true);
        reader.setAutoTransform(true);
        // Decoded no larger than it can be shown, which also bounds the
        // memory a picture claiming huge dimensions can take.
        QSize shown = reader.size();
        if (shown.isValid() && (shown.width() > ImageSide || shown.height() > ImageSide)) {
            shown.scale(ImageSide, ImageSide, Qt::KeepAspectRatio);
            reader.setScaledSize(shown);
        }
        preview.image = reader.read();
        if (preview.image.isNull()) {
            preview.message = tr("This picture can't be read. It may be damaged, or in a form Airlift doesn't know.");
            return preview;
        }
        preview.kind = Preview::Image;
        return preview;
    }

    // A text is anything a text type, or UTF-8 without a NUL: code and
    // configuration files often have types of their own.
    QStringDecoder sniff(QStringDecoder::Utf8);
    // Converted to be checked: the decoder only decodes when asked for text.
    const QString start = sniff(data);
    Q_UNUSED(start)
    if (!type.inherits(QStringLiteral("text/plain")) && (data.contains('\0') || sniff.hasError())) {
        preview.message = tr("Airlift can't preview this kind of file.");
        return preview;
    }
    if (!fill(*stream, data, TextLimit + 1, error, token))
        return failed(error);
    if (data.size() > TextLimit) {
        preview.cut = true;
        data.truncate(TextLimit);
        // Ends on a whole line where there is one not too far back.
        const qsizetype line = data.lastIndexOf('\n');
        if (line > TextLimit / 2)
            data.truncate(line + 1);
    }
    // A character cut in two at the end stays in the decoder, unshown.
    QStringDecoder decoder(QStringDecoder::Utf8);
    preview.text = decoder(data);
    preview.text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    preview.kind = Preview::Text;
    return preview;
}

void PreviewImages::insert(const QString &key, const QImage &image) {
    QMutexLocker locker(&m_mutex);
    m_images.insert(key, image);
    m_order.removeAll(key);
    m_order << key;
    while (m_order.size() > 3)
        m_images.remove(m_order.takeFirst());
}

QImage PreviewImages::requestImage(const QString &id, QSize *size, const QSize &) {
    QMutexLocker locker(&m_mutex);
    const QImage image = m_images.value(id);
    if (size)
        *size = image.size();
    return image;
}
