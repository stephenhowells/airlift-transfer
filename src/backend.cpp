#include "backend.h"

#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>

#include "localfilesystem.h"

namespace {
constexpr int RecentSize = 30;
constexpr int UndoMs = 8000;
} // namespace

Backend::Backend(Folders folders, QObject *parent)
    : QObject(parent), m_folders(std::move(folders)),
      m_local([] { return std::make_unique<LocalFileSystem>(); }, QStringLiteral("airlift-local")) {
    if (m_folders.config.isEmpty())
        m_folders.config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/airlift-transfer";
    if (m_folders.state.isEmpty())
        m_folders.state = QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + "/airlift-transfer";
    if (m_folders.home.isEmpty())
        m_folders.home = QDir::homePath();
    opener = [](const QUrl &url) { return QDesktopServices::openUrl(url); };

    m_undoExpiry.setSingleShot(true);
    m_undoExpiry.setInterval(UndoMs);
    connect(&m_undoExpiry, &QTimer::timeout, this, [this] {
        m_undo.reset();
        emit undoableChanged();
    });
    m_stateSave.setSingleShot(true);
    m_stateSave.setInterval(1000);
    connect(&m_stateSave, &QTimer::timeout, this, &Backend::saveState);

    loadConfig();
    QJsonObject state;
    if (QFile file(m_folders.state + "/state.json"); file.open(QIODevice::ReadOnly))
        state = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &path : state.value("recent").toArray())
        if (path.isString() && path.toString().startsWith('/'))
            m_recent << path.toString();

    m_left = new Pane(&m_local, m_folders.home, true, this);
    m_right = new Pane(&m_local, m_folders.home, true, this);
    for (Pane *pane : {m_left, m_right}) {
        pane->setShowHidden(m_showHidden);
        pane->setSortOrder(m_sort);
        connect(pane, &Pane::locationChanged, this, [this, pane] {
            m_recent.removeAll(pane->path());
            m_recent.prepend(pane->path());
            while (m_recent.size() > RecentSize)
                m_recent.removeLast();
            m_stateSave.start();
        });
    }
    // Where each pane was; at first, home beside Downloads.
    const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const auto saved = [&](const char *key, const QString &fallback) {
        const QString path = state.value(key).toString();
        return path.startsWith('/') ? path : fallback;
    };
    m_left->open(saved("left", m_folders.home));
    m_right->open(saved("right", downloads.isEmpty() ? m_folders.home : downloads));
}

Backend::~Backend() {
    saveState();
}

QVariantList Backend::places() const {
    const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    QVariantList places;
    for (const Place &place : m_places)
        places << QVariantMap{{"name", place.name},
                              {"path", place.path},
                              {"icon", place.path == m_folders.home ? "home" : place.path == downloads ? "download" : "folder"}};
    return places;
}

void Backend::setShowHidden(bool show) {
    if (show == m_showHidden)
        return;
    m_showHidden = show;
    m_left->setShowHidden(show);
    m_right->setShowHidden(show);
    saveConfig();
    emit showHiddenChanged();
}

void Backend::setSortField(int field) {
    SortOrder order = m_sort;
    order.field = SortOrder::Field(std::clamp(field, 0, 2));
    if (order == m_sort)
        return;
    m_sort = order;
    m_left->setSortOrder(m_sort);
    m_right->setSortOrder(m_sort);
    saveConfig();
    emit sortChanged();
}

void Backend::setSortDescending(bool descending) {
    if (descending == m_sort.descending)
        return;
    m_sort.descending = descending;
    m_left->setSortOrder(m_sort);
    m_right->setSortOrder(m_sort);
    saveConfig();
    emit sortChanged();
}

void Backend::setDivider(double divider) {
    divider = std::clamp(divider, 0.2, 0.8);
    if (qFuzzyCompare(divider, m_divider))
        return;
    m_divider = divider;
    saveConfig();
    emit dividerChanged();
}

void Backend::pin(int side) {
    const QString path = pane(side)->path();
    if (path.isEmpty() || isPinned(path))
        return;
    m_places << Place{pane(side)->title(), path};
    saveConfig();
    emit placesChanged();
}

void Backend::unpin(const QString &path) {
    if (m_places.removeIf([&](const Place &place) { return place.path == path; }) == 0)
        return;
    saveConfig();
    emit placesChanged();
}

bool Backend::isPinned(const QString &path) const {
    return std::any_of(m_places.begin(), m_places.end(), [&](const Place &place) { return place.path == path; });
}

QVariantList Backend::goToItems() const {
    QVariantList items;
    for (const QVariant &value : places()) {
        const QVariantMap place = value.toMap();
        items << QVariantMap{{"title", place.value("name")},
                             {"detail", displayPath(place.value("path").toString())},
                             {"glyph", place.value("icon")},
                             {"value", place.value("path")}};
    }
    for (const QString &path : m_recent) {
        if (isPinned(path))
            continue;
        items << QVariantMap{{"title", path == m_folders.home ? tr("Home") : FileEntry::visibleName(Paths::name(path))},
                             {"detail", displayPath(path)},
                             {"glyph", "folder"},
                             {"value", path}};
    }
    return items;
}

QString Backend::displayPath(const QString &path) const {
    if (path == m_folders.home)
        return QStringLiteral("~");
    if (path.startsWith(m_folders.home + '/'))
        return FileEntry::visibleName(QStringLiteral("~") + path.mid(m_folders.home.size()));
    return FileEntry::visibleName(path);
}

QString Backend::expand(const QString &typed, const QString &base) const {
    QString path = typed.trimmed();
    if (path.startsWith(QLatin1String("file://")))
        path = QUrl(path).toLocalFile();
    else if (path == QLatin1String("~"))
        path = m_folders.home;
    else if (path.startsWith(QLatin1String("~/")))
        path = m_folders.home + path.mid(1);
    else if (!path.startsWith('/'))
        path = Paths::join(base, path);
    return QDir::cleanPath(path);
}

void Backend::offerUndo(Undo undo, const QString &text) {
    m_undo = std::move(undo);
    m_undoExpiry.start();
    emit undoableChanged();
    emit undoOffered(text);
}

// A name no folder can hold is refused before it is joined to a path, where
// a slash would make it a move; the answer comes after the request's id.
int Backend::refuse(const FsError &error) {
    const int id = int(Connection::nextId());
    QTimer::singleShot(0, this, [this, id, error] { emit answered(id, error.message); });
    return id;
}

int Backend::rename(int side, const QString &name, const QString &newName) {
    if (const FsError bad = LocalFileSystem::checkName(newName); bad.failed())
        return refuse(bad);
    Pane *target = pane(side);
    const QString folder = target->path();
    const QString from = Paths::join(folder, name), to = Paths::join(folder, newName);
    const auto request = m_local.run<FsError>(
        this, [from, to](FileSystem &fs, const CancelToken &token, RequestId) { return fs.rename(from, to, token); },
        [this, target, folder, from, to, name, newName](RequestId id, const FsError &error) {
            if (!error.failed()) {
                if (target->path() == folder)
                    target->select(newName);
                offerUndo({Undo::Rename, {{to, from}}, folder},
                          tr("Renamed %1 to %2.").arg(FileEntry::visibleName(name), FileEntry::visibleName(newName)));
                for (Pane *pane : {m_left, m_right})
                    if (pane->path() == folder)
                        pane->reload();
            }
            emit answered(int(id), error.message);
        });
    return int(request.id);
}

int Backend::makeFolder(int side, const QString &name) {
    if (const FsError bad = LocalFileSystem::checkName(name); bad.failed())
        return refuse(bad);
    Pane *target = pane(side);
    const QString folder = target->path();
    const QString path = Paths::join(folder, name);
    const auto request = m_local.run<FsError>(
        this, [path](FileSystem &fs, const CancelToken &token, RequestId) { return fs.makeFolder(path, token); },
        [this, target, folder, name](RequestId id, const FsError &error) {
            if (!error.failed()) {
                if (target->path() == folder)
                    target->select(name);
                for (Pane *pane : {m_left, m_right})
                    if (pane->path() == folder)
                        pane->reload();
            }
            emit answered(int(id), error.message);
        });
    return int(request.id);
}

int Backend::goToPath(int side, const QString &typed) {
    Pane *target = pane(side);
    const QString path = expand(typed, target->path());
    const auto request = m_local.run<std::pair<FsError, FileEntry>>(
        this,
        [path](FileSystem &fs, const CancelToken &token, RequestId) {
            FileEntry entry;
            const FsError error = fs.stat(path, entry, token);
            return std::make_pair(error, entry);
        },
        [this, target, path](RequestId id, const std::pair<FsError, FileEntry> &result) {
            const auto &[error, entry] = result;
            if (error.kind == FsError::NotFound) {
                emit answered(int(id), tr("There's nothing at %1. Check the path.").arg(displayPath(path)));
                return;
            }
            if (error.failed()) {
                emit answered(int(id), error.message);
                return;
            }
            if (entry.isFolder()) {
                target->open(path);
            } else {
                target->open(Paths::parent(path));
                target->select(Paths::name(path));
            }
            emit answered(int(id), QString());
        });
    return int(request.id);
}

void Backend::trash(int side, const QStringList &names) {
    if (names.isEmpty())
        return;
    const QString folder = pane(side)->path();
    QStringList paths;
    for (const QString &name : names)
        paths << Paths::join(folder, name);
    m_local.run<std::pair<FsError, QStringList>>(
        this,
        [paths](FileSystem &fs, const CancelToken &token, RequestId) {
            QStringList trashed;
            const FsError error = fs.trash(paths, trashed, token);
            return std::make_pair(error, trashed);
        },
        [this, folder, paths](RequestId, const std::pair<FsError, QStringList> &result) {
            const auto &[error, trashed] = result;
            if (!trashed.isEmpty()) {
                Undo undo{Undo::Trash, {}, folder};
                for (int i = 0; i < trashed.size(); ++i)
                    undo.moves << qMakePair(trashed[i], paths[i]);
                offerUndo(undo, trashed.size() == 1
                                    ? tr("Moved %1 to the trash.").arg(FileEntry::visibleName(Paths::name(paths[0])))
                                    : tr("Moved %Ln items to the trash.", "", int(trashed.size())));
            }
            if (error.failed())
                emit notice(error.message, true, error.detail);
            for (Pane *pane : {m_left, m_right})
                if (pane->path() == folder)
                    pane->reload();
        });
}

void Backend::undo() {
    if (!m_undo)
        return;
    const Undo undo = *std::exchange(m_undo, std::nullopt);
    m_undoExpiry.stop();
    emit undoableChanged();
    m_local.run<FsError>(
        this,
        [undo](FileSystem &fs, const CancelToken &token, RequestId) {
            for (const auto &[now, was] : undo.moves) {
                const FsError error = undo.kind == Undo::Rename ? fs.rename(now, was, token) : fs.restore(now, was, token);
                if (error.failed())
                    return error;
            }
            return FsError();
        },
        [this, undo](RequestId, const FsError &error) {
            if (error.failed())
                emit notice(error.message, true, error.detail);
            for (Pane *pane : {m_left, m_right}) {
                if (pane->path() != undo.folder)
                    continue;
                // The keyboard goes back to what was put back.
                pane->select(Paths::name(undo.moves.first().second));
                pane->reload();
            }
        });
}

void Backend::copyLink(int side) {
    const QStringList names = pane(side)->selection();
    if (names.isEmpty())
        return;
    QStringList links;
    for (const QString &name : names)
        links << QString::fromUtf8(QUrl::fromLocalFile(pane(side)->pathOf(name)).toEncoded());
    QGuiApplication::clipboard()->setText(links.join('\n'));
    emit notice(links.size() == 1 ? tr("Copied the link.") : tr("Copied %Ln links.", "", int(links.size())), false, {});
}

void Backend::copyPath(int side) {
    const QStringList names = pane(side)->selection();
    if (names.isEmpty())
        return;
    QStringList paths;
    for (const QString &name : names)
        paths << pane(side)->pathOf(name);
    QGuiApplication::clipboard()->setText(paths.join('\n'));
    emit notice(paths.size() == 1 ? tr("Copied the path.") : tr("Copied %Ln paths.", "", int(paths.size())), false, {});
}

void Backend::copyText(const QString &text) {
    QGuiApplication::clipboard()->setText(text);
    emit notice(tr("Copied."), false, {});
}

void Backend::openFile(int side, const QString &name) {
    if (name.isEmpty())
        return;
    if (!opener(QUrl::fromLocalFile(pane(side)->pathOf(name))))
        emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.")
                        .arg(FileEntry::visibleName(name)),
                    true, {});
}

int Backend::info(int side, const QString &name) {
    const QString path = pane(side)->pathOf(name);
    const auto request = m_local.run<std::pair<FsError, FileEntry>>(
        this,
        [path](FileSystem &fs, const CancelToken &token, RequestId) {
            FileEntry entry;
            const FsError error = fs.stat(path, entry, token);
            return std::make_pair(error, entry);
        },
        [this, path](RequestId id, const std::pair<FsError, FileEntry> &result) {
            const auto &[error, entry] = result;
            if (error.failed()) {
                emit infoReady(int(id), {{"error", error.message}, {"detail", error.detail}});
                return;
            }
            emit infoReady(int(id), {{"name", FileEntry::visibleName(entry.name)},
                                     {"kind", entry.kind},
                                     {"size", double(entry.size)},
                                     {"modified", double(entry.modified)},
                                     {"mode", int(entry.mode)},
                                     {"owner", entry.owner},
                                     {"group", entry.group},
                                     {"linkTarget", FileEntry::visibleName(entry.linkTarget)},
                                     {"path", displayPath(path)},
                                     {"folder", entry.isFolder()}});
        });
    return int(request.id);
}

void Backend::openArguments(const QStringList &arguments, const QString &directory) {
    for (const QString &argument : arguments) {
        const QUrl url = QUrl::fromUserInput(argument, directory, QUrl::AssumeLocalFile);
        if (url.isLocalFile()) {
            emit openRequested(url.toLocalFile());
            return;
        }
        emit notice(tr("Airlift can't open %1 addresses yet.").arg(url.scheme()), true, {});
        return;
    }
}

void Backend::loadConfig() {
    QJsonObject config;
    if (QFile file(m_folders.config + "/config.json"); file.open(QIODevice::ReadOnly))
        config = QJsonDocument::fromJson(file.readAll()).object();
    if (config.contains("places")) {
        for (const QJsonValue &value : config.value("places").toArray()) {
            const QJsonObject place = value.toObject();
            if (place.value("path").toString().startsWith('/'))
                m_places << Place{place.value("name").toString(), place.value("path").toString()};
        }
    } else {
        m_places << Place{tr("Home"), m_folders.home};
        const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        if (!downloads.isEmpty() && downloads != m_folders.home)
            m_places << Place{Paths::name(downloads), downloads};
    }
    m_showHidden = config.value("showHidden").toBool();
    const QJsonObject sort = config.value("sort").toObject();
    m_sort.field = SortOrder::Field(std::clamp(sort.value("field").toInt(), 0, 2));
    m_sort.descending = sort.value("descending").toBool();
    m_divider = std::clamp(config.value("divider").toDouble(0.5), 0.2, 0.8);
}

void Backend::saveConfig() {
    QJsonArray places;
    for (const Place &place : std::as_const(m_places))
        places << QJsonObject{{"name", place.name}, {"path", place.path}};
    const QJsonObject config{{"places", places},
                             {"showHidden", m_showHidden},
                             {"sort", QJsonObject{{"field", int(m_sort.field)}, {"descending", m_sort.descending}}},
                             {"divider", m_divider}};
    if (!writePrivate(m_folders.config + "/config.json", config))
        emit notice(tr("Your settings couldn't be saved in %1.").arg(m_folders.config), true, {});
}

void Backend::saveState() {
    m_stateSave.stop();
    writePrivate(m_folders.state + "/state.json",
                 QJsonObject{{"left", m_left->path()}, {"right", m_right->path()}, {"recent", QJsonArray::fromStringList(m_recent)}});
}

// Settings and state are the user's alone, whatever the umask: the folder
// is 0700, and an empty file made 0600 first means QSaveFile, which keeps
// the permissions of the file it replaces, never writes it anywhere more open.
bool Backend::writePrivate(const QString &path, const QJsonObject &object) const {
    const QString folder = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(folder) || !QFile::setPermissions(folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
        return false;
    if (!QFileInfo::exists(path)) {
        QFile placeholder(path);
        if (!placeholder.open(QIODevice::WriteOnly))
            return false;
    }
    if (!QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner))
        return false;
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    return file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(object).toJson()) >= 0 && file.commit();
}
