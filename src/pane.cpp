#include "pane.h"

#include <QDir>

namespace {
// Folders kept for showing at once when they are opened again.
constexpr int CacheSize = 16;
} // namespace

Pane::Pane(Connection *connection, const QString &home, bool watch, QObject *parent)
    : QObject(parent), m_connection(connection), m_home(home), m_watching(watch) {
    connect(m_connection, &Connection::capabilitiesChanged, this, &Pane::capabilitiesChanged);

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
    if (m_path == m_home)
        return tr("Home");
    return Paths::name(m_path);
}

QVariantList Pane::crumbs() const {
    QVariantList crumbs;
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

void Pane::open(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (clean == m_path) {
        reload();
        return;
    }
    if (!m_path.isEmpty()) {
        m_back << m_path;
        m_forward.clear();
        emit historyChanged();
    }
    go(clean, {});
}

bool Pane::openRow(int row) {
    if (!m_model.isFolder(row))
        return false;
    open(pathOf(m_model.nameAt(row)));
    return true;
}

void Pane::up() {
    if (m_path == QLatin1String("/") || m_path.isEmpty())
        return;
    m_back << m_path;
    m_forward.clear();
    emit historyChanged();
    // The keyboard lands on the folder just left.
    go(Paths::parent(m_path), Paths::name(m_path));
}

void Pane::back() {
    if (m_back.isEmpty())
        return;
    m_forward << m_path;
    const QString path = m_back.takeLast();
    emit historyChanged();
    go(path, m_path.startsWith(path + QLatin1Char('/')) ? m_path.mid(path.size() + 1).section('/', 0, 0) : QString());
}

void Pane::forward() {
    if (m_forward.isEmpty())
        return;
    m_back << m_path;
    const QString path = m_forward.takeLast();
    emit historyChanged();
    go(path, {});
}

void Pane::go(const QString &path, const QString &select) {
    m_request.token.cancel();
    // What the last folder showed is kept, to show at once next time.
    if (!m_path.isEmpty() && m_shownPath == m_path && !m_error.failed()) {
        m_cache.removeIf([this](const auto &entry) { return entry.first == m_path; });
        m_cache.append({m_path, m_model.entries()});
        while (m_cache.size() > CacheSize)
            m_cache.removeFirst();
    }
    m_path = path;
    m_wanted = select;
    m_currentName.clear();
    m_current = -1;
    m_model.clearMarks();
    if (!m_model.filter().isEmpty()) {
        m_model.setFilter(QString());
        emit filterChanged();
    }
    setError({});
    const auto cached = std::find_if(m_cache.cbegin(), m_cache.cend(), [&](const auto &entry) { return entry.first == path; });
    if (cached != m_cache.cend()) {
        m_model.setEntries(cached->second, false);
        m_shownPath = path;
    } else {
        m_model.clear();
        m_shownPath.clear();
    }
    setLoading(false, cached != m_cache.cend());
    emit locationChanged();
    emit currentChanged();
    request();
}

void Pane::reload() {
    if (!m_path.isEmpty())
        request();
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
    if (!m_watching || watched == QStringList{m_path})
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
