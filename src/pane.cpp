#include "pane.h"

#include <QDir>

namespace {
// Folders kept for showing at once when they are opened again.
constexpr int CacheSize = 16;
} // namespace

Pane::Pane(Connection *connection, const QString &home, bool watch, QObject *parent)
    : QObject(parent), m_local(connection), m_connection(connection), m_home(home), m_watching(watch) {
    m_capabilitiesHook = connect(m_connection, &Connection::capabilitiesChanged, this, &Pane::capabilitiesChanged);

    // After each listing, sort or filter, the keyboard stays on the same
    // name, or lands on the one asked for, or stays near where it was.
    connect(&m_model, &FileListModel::applied, this, [this] {
        int row = -1;
        if (!m_wanted.isEmpty() && (row = m_model.find(m_wanted)) >= 0)
            m_wanted.clear();
        if (row < 0 && !m_currentName.isEmpty())
            row = m_model.find(m_currentName);
        if (row < 0)
            row = m_model.rowCount() > 0 ? std::clamp(m_current, 0, m_model.rowCount() - 1) : -1;
        m_current = -2;
        setCurrentIndex(row);
    });

    m_partial.setSingleShot(true);
    m_partial.setInterval(300);
    connect(&m_partial, &QTimer::timeout, this, [this] {
        if (m_incoming.isEmpty())
            return;
        m_model.setEntries(m_incoming, m_shownPath == m_path);
        m_shownPath = m_path;
    });
    m_slow.setSingleShot(true);
    m_slow.setInterval(300);
    connect(&m_slow, &QTimer::timeout, this, [this] { setLoading(true, m_settled); });

    // A folder that changes is listed again, at most every so often: a busy
    // one, such as a build's output, would otherwise be listed without end.
    m_changed.setSingleShot(true);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        if (m_changed.isActive())
            return;
        m_changed.setInterval(m_model.total() > 5000 ? 1500 : 300);
        m_changed.start();
    });
    connect(&m_changed, &QTimer::timeout, this, &Pane::reload);
}

QString Pane::title() const {
    if (remote())
        return m_path.isEmpty() || m_path == QLatin1String("/") ? m_sourceName : FileEntry::visibleName(Paths::name(m_path));
    if (m_path == m_home)
        return tr("Home");
    return FileEntry::visibleName(Paths::name(m_path));
}

QVariantList Pane::crumbs() const {
    QVariantList crumbs;
    // A server's path reads from its name: "web-01 / var / www".
    if (remote()) {
        crumbs << QVariantMap{{"name", m_sourceName}, {"path", QStringLiteral("/")}};
        QString path;
        for (const QString &name : m_path.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
            path += QLatin1Char('/') + name;
            crumbs << QVariantMap{{"name", FileEntry::visibleName(name)}, {"path", path}};
        }
        return crumbs;
    }
    QString base, rest;
    if (m_path == m_home || m_path.startsWith(m_home + QLatin1Char('/'))) {
        crumbs << QVariantMap{{"name", QStringLiteral("~")}, {"path", m_home}};
        base = m_home;
        rest = m_path.mid(m_home.size());
    } else {
        crumbs << QVariantMap{{"name", QStringLiteral("/")}, {"path", QStringLiteral("/")}};
        base = QString();
        rest = m_path;
    }
    QString path = base;
    for (const QString &name : rest.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        path += QLatin1Char('/') + name;
        crumbs << QVariantMap{{"name", FileEntry::visibleName(name)}, {"path", path}};
    }
    return crumbs;
}

void Pane::setCurrentIndex(int index) {
    index = m_model.rowCount() == 0 ? -1 : std::clamp(index, -1, m_model.rowCount() - 1);
    if (index == m_current)
        return;
    m_current = index;
    m_currentName = m_model.nameAt(index);
    emit currentChanged();
}

void Pane::setFilter(const QString &filter) {
    if (filter == m_model.filter())
        return;
    m_model.setFilter(filter);
    emit filterChanged();
}

void Pane::setLoading(bool loading, bool settled) {
    if (loading == m_loading && settled == m_settled)
        return;
    m_loading = loading;
    m_settled = settled;
    emit loadingChanged();
}

void Pane::setError(const FsError &error) {
    if (error == m_error)
        return;
    m_error = error;
    emit errorChanged();
}

bool Pane::realFolders(const QString &source) const {
    if (source.isEmpty())
        return true;
    const std::optional<Source> found = sources ? sources(source) : std::nullopt;
    return found && found->connection && found->connection->capabilities().has(Capabilities::RealFolders);
}

void Pane::open(const QString &path) {
    // A bucket's keys can hold "." and ".." as names: only a real folder's
    // path is tidied.
    const QString clean = realFolders(m_source) ? QDir::cleanPath(path) : path;
    if (clean == m_path) {
        reload();
        return;
    }
    push();
    go({m_source, clean}, {});
}

void Pane::openSource(const QString &source, const QString &path) {
    if (source == m_source && !path.isEmpty()) {
        open(path);
        return;
    }
    push();
    go({source, source.isEmpty() && path.isEmpty() ? m_home : path.isEmpty() || !realFolders(source) ? path : QDir::cleanPath(path)}, {});
}

bool Pane::openRow(int row) {
    if (!m_model.isFolder(row))
        return false;
    open(pathOf(m_model.nameAt(row)));
    return true;
}

// The folder being left joins the back history; a server whose home isn't
// known yet has nowhere to come back to.
void Pane::push() {
    if (m_path.isEmpty())
        return;
    m_back << Location{m_source, m_path};
    m_forward.clear();
    emit historyChanged();
}

void Pane::up() {
    if (m_path == QLatin1String("/") || m_path.isEmpty())
        return;
    push();
    // The keyboard lands on the folder just left.
    go({m_source, Paths::parent(m_path)}, Paths::name(m_path));
}

void Pane::back() {
    if (m_back.isEmpty())
        return;
    if (!m_path.isEmpty())
        m_forward << Location{m_source, m_path};
    const Location location = m_back.takeLast();
    emit historyChanged();
    const bool parent = location.source == m_source && m_path.startsWith(location.path + QLatin1Char('/'));
    go(location, parent ? m_path.mid(location.path.size() + 1).section('/', 0, 0) : QString());
}

void Pane::forward() {
    if (m_forward.isEmpty())
        return;
    if (!m_path.isEmpty())
        m_back << Location{m_source, m_path};
    const Location location = m_forward.takeLast();
    emit historyChanged();
    go(location, {});
}

// Takes the connection of another source; false if it is gone.
bool Pane::useSource(const QString &source) {
    std::optional<Source> found;
    if (source.isEmpty())
        found = Source{{}, {}, m_local};
    else if (sources)
        found = sources(source);
    if (!found)
        return false;
    m_source = source;
    m_sourceName = found->name;
    m_protocol = found->protocol;
    if (found->connection != m_connection) {
        disconnect(m_capabilitiesHook);
        m_connection = found->connection;
        m_capabilitiesHook = connect(m_connection, &Connection::capabilitiesChanged, this, &Pane::capabilitiesChanged);
        emit capabilitiesChanged();
    }
    if (remote() && !m_watcher.directories().isEmpty())
        m_watcher.removePaths(m_watcher.directories());
    return true;
}

void Pane::refreshSource(const QString &source) {
    if (source.isEmpty() || source != m_source)
        return;
    m_request.token.cancel();
    m_cache.removeIf([&](const auto &entry) { return entry.first.source == source; });
    m_shownPath.clear();
    const std::optional<Source> found = sources ? sources(source) : std::nullopt;
    if (!found) {
        // Gone: home to this computer, and nothing in the history leads back.
        m_back.removeIf([&](const Location &location) { return location.source == source; });
        m_forward.removeIf([&](const Location &location) { return location.source == source; });
        emit historyChanged();
        m_path.clear();
        go({QString(), m_home}, {});
        return;
    }
    useSource(source);
    emit locationChanged();
    setError({});
    reload();
}

void Pane::go(const Location &wanted, const QString &select) {
    m_request.token.cancel();
    // What the last folder showed is kept, to show at once next time.
    if (!m_path.isEmpty() && m_shownPath == m_path && !m_error.failed()) {
        const Location here{m_source, m_path};
        m_cache.removeIf([&](const auto &entry) { return entry.first == here; });
        m_cache.append({here, m_model.entries()});
        while (m_cache.size() > CacheSize)
            m_cache.removeFirst();
    }
    Location location = wanted;
    if (location.source != m_source && !useSource(location.source)) {
        useSource(QString());
        location = {QString(), m_home};
    }
    // A server's home, once it has said where that is.
    if (location.path.isEmpty())
        location.path = m_connection->home();
    m_path = location.path;
    m_wanted = select;
    m_currentName.clear();
    m_current = -1;
    m_model.clearMarks();
    if (!m_model.filter().isEmpty()) {
        m_model.setFilter(QString());
        emit filterChanged();
    }
    setError({});
    const auto cached = std::find_if(m_cache.cbegin(), m_cache.cend(), [&](const auto &entry) { return entry.first == location; });
    if (!m_path.isEmpty() && cached != m_cache.cend()) {
        m_model.setEntries(cached->second, false);
        m_shownPath = m_path;
    } else {
        m_model.clear();
        m_shownPath.clear();
    }
    setLoading(false, !m_path.isEmpty() && cached != m_cache.cend());
    emit locationChanged();
    emit currentChanged();
    if (m_path.isEmpty())
        findHome();
    else
        request();
}

// Connects to the server, which says where its user's home is.
void Pane::findHome() {
    m_partial.stop();
    m_slow.start();
    m_request = m_connection->run<FsError>(
        this, [](FileSystem &fileSystem, const CancelToken &token, RequestId) { return fileSystem.connect(token); },
        [this](RequestId id, const FsError &error) {
            if (id != m_request.id || error.kind == FsError::Cancelled)
                return;
            m_slow.stop();
            if (error.failed()) {
                setError(error);
                setLoading(false, true);
                return;
            }
            go({m_source, m_connection->home()}, m_wanted);
        });
}

void Pane::reload() {
    if (!m_path.isEmpty())
        request();
    else if (remote())
        findHome();
}

void Pane::request() {
    m_request.token.cancel();
    m_incoming.clear();
    m_partial.stop();
    m_slow.start();
    m_request = m_connection->list(
        this, m_path,
        [this](RequestId id, const FileEntries &entries) {
            if (id != m_request.id)
                return;
            m_incoming += entries;
            if (!m_partial.isActive())
                m_partial.start();
        },
        [this](RequestId id, const FsError &error) {
            if (id != m_request.id || error.kind == FsError::Cancelled)
                return;
            m_partial.stop();
            m_slow.stop();
            setError(error);
            setLoading(false, true);
            if (error.failed()) {
                m_model.clear();
                m_shownPath.clear();
                m_incoming.clear();
                return;
            }
            m_model.setEntries(m_incoming, m_shownPath == m_path);
            m_shownPath = m_path;
            watch();
        });
}

// Watched once it has been read, so a folder that can't be read isn't.
void Pane::watch() {
    const QStringList watched = m_watcher.directories();
    if (!m_watching || remote() || watched == QStringList{m_path})
        return;
    if (!watched.isEmpty())
        m_watcher.removePaths(watched);
    m_watcher.addPath(m_path);
}

void Pane::step(int delta) {
    const int count = m_model.rowCount();
    if (count == 0)
        return;
    setCurrentIndex(m_current < 0 ? (delta > 0 ? 0 : count - 1) : std::clamp(m_current + delta, 0, count - 1));
}

void Pane::extend(int delta) {
    if (m_current >= 0)
        m_model.setMarked(m_current, true);
    step(delta);
    m_model.setMarked(m_current, true);
}

void Pane::toggleMark(int row) {
    m_model.setMarked(row, !m_model.isMarked(row));
}

void Pane::toggleMarkAll() {
    if (m_model.markedCount() == m_model.rowCount())
        m_model.clearMarks();
    else
        m_model.markAll();
}

void Pane::markTo(int row) {
    if (row < 0 || row >= m_model.rowCount())
        return;
    const int from = m_current < 0 ? row : m_current;
    for (int i = std::min(from, row); i <= std::max(from, row); ++i)
        m_model.setMarked(i, true);
    setCurrentIndex(row);
}

QStringList Pane::selection() const {
    const QStringList marked = m_model.markedNames();
    if (!marked.isEmpty())
        return marked;
    const QString current = m_model.nameAt(m_current);
    return current.isEmpty() ? QStringList() : QStringList{current};
}

void Pane::select(const QString &name) {
    const int row = m_model.find(name);
    if (row >= 0) {
        setCurrentIndex(row);
        m_wanted.clear();
    } else {
        m_wanted = name;
    }
}
