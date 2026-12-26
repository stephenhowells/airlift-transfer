#include "backend.h"

#include <QClipboard>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <limits>

#include "ftpfilesystem.h"
#include "localfilesystem.h"
#include "portalfilepicker.h"

namespace {
constexpr int RecentSize = 30;
constexpr int UndoMs = 8000;
} // namespace

Backend::Backend(Folders folders, Ssh ssh, QObject *parent)
    : QObject(parent), m_folders(std::move(folders)),
      m_sshConfig((ssh.settings.sshDir.isEmpty() ? QDir::homePath() + "/.ssh" : ssh.settings.sshDir) + "/config"),
      m_local([] { return std::make_unique<LocalFileSystem>(); }, QStringLiteral("airlift-local")),
      m_servers(ssh.settings, ssh.secrets ? ssh.secrets : std::make_shared<KeyringSecretStore>()) {
    if (m_folders.config.isEmpty())
        m_folders.config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/airlift-transfer";
    if (m_folders.state.isEmpty())
        m_folders.state = QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + "/airlift-transfer";
    if (m_folders.home.isEmpty())
        m_folders.home = QDir::homePath();
    if (m_folders.cache.isEmpty())
        m_folders.cache = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/airlift-transfer";
    opener = [](const QUrl &url) { return QDesktopServices::openUrl(url); };
    editor = [this](const QString &path) {
        // Omarchy opens $EDITOR, in a terminal when it needs one.
        const QString launcher = QStandardPaths::findExecutable(QStringLiteral("omarchy-launch-editor"));
        if (!launcher.isEmpty())
            return QProcess::startDetached(launcher, {path});
        return opener(QUrl::fromLocalFile(path));
    };
    m_ownedImages = new PreviewImages;
    m_images = m_ownedImages;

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
    connect(&m_servers, &ServerLibrary::changed, this, [this] {
        saveConfig();
        emit serversChanged();
        emit sidebarChanged();
    });
    connect(&m_servers, &ServerLibrary::connectionsChanged, this, [this] {
        emit serversChanged();
        emit sidebarChanged();
    });
    connect(&m_servers, &ServerLibrary::keyringMissing, this, [this] {
        emit notice(tr("No keyring is running, so Airlift will remember passwords only until it quits."), false, {});
    });
    connect(this, &Backend::placesChanged, this, &Backend::sidebarChanged);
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
        pane->sources = [this](const QString &id) -> std::optional<Pane::Source> {
            const Server *server = m_servers.find(id);
            if (!server)
                return std::nullopt;
            // Plain FTP says so wherever the pane shows its protocol.
            const QString protocol = server->encrypted() ? server->protocolName()
                                                         : tr("%1  ·  Not encrypted").arg(server->protocolName());
            return Pane::Source{server->label(), protocol, m_servers.connection(id)};
        };
        connect(&m_servers, &ServerLibrary::sourceChanged, pane, &Pane::refreshSource);
        connect(pane, &Pane::locationChanged, this, [this, pane] {
            m_stateSave.start();
            // Recent folders are this computer's; servers are in Go to by name.
            if (pane->remote() || pane->path().isEmpty())
                return;
            m_recent.removeAll(pane->path());
            m_recent.prepend(pane->path());
            while (m_recent.size() > RecentSize)
                m_recent.removeLast();
            m_stateSave.start();
        });
    }

    TransferEngine::Ends ends;
    ends.factory = [this](const QString &source) -> TransferSlot::Factory {
        if (source.isEmpty())
            return [] { return std::make_unique<LocalFileSystem>(); };
        return m_servers.factory(source);
    };
    ends.label = [this](const QString &source) {
        const Server *server = m_servers.find(source);
        return server ? server->label() : tr("a server");
    };
    ends.limit = [this](const QString &source) {
        const Server *server = m_servers.find(source);
        return server ? server->transfers : 3;
    };
    ends.mayAsk = [this](const QString &source) {
        const Server *server = m_servers.find(source);
        return server && (server->signIn == Server::Password || server->protocol == Server::Ftp);
    };
    m_transfers = std::make_unique<TransferEngine>(ends, m_folders.state + QStringLiteral("/journal.sqlite3"));
    EditSessions::Hooks edits;
    edits.connection = [this](const QString &source) { return m_servers.connection(source); };
    edits.label = ends.label;
    edits.open = [this](const QString &path) { return editor(path); };
    edits.send = [this](const QString &source, const QString &sourcePath, const QString &dest, const QString &destPath,
                        const std::optional<FileEntry> &expected, EditSessions::Done done) {
        m_transfers->send(source, sourcePath, dest, destPath, expected, std::move(done));
    };
    m_edits = std::make_unique<EditSessions>(edits, m_folders.cache + QStringLiteral("/edit"));
    connect(m_edits.get(), &EditSessions::notice, this, &Backend::notice);
    SyncSession::Hooks sync;
    sync.connection = [this](const QString &source) { return connectionFor(source); };
    sync.label = ends.label;
    sync.send = [this](const QString &source, const QString &sourceFolder, const QList<TransferEngine::Copy> &copies,
                       const QString &dest, const QString &destFolder) {
        m_transfers->addCopies(source, sourceFolder, copies, dest, destFolder);
    };
    sync.changed = [this](const QString &source, const QString &folder) {
        for (Pane *pane : {m_left, m_right})
            if (pane->source() == source && (pane->path() == folder || pane->path().startsWith(Paths::join(folder, QString()))))
                pane->reload();
    };
    m_sync = std::make_unique<SyncSession>(sync);
    m_sync->setIgnore(m_syncIgnore);
    connect(m_sync.get(), &SyncSession::notice, this, &Backend::notice);
    connect(m_sync.get(), &SyncSession::ignoreChanged, this, [this] {
        m_syncIgnore = m_sync->ignore();
        saveConfig();
    });
    // Each pane lists what is arriving in the folder it shows, and fills
    // those rows as the bytes land.
    const auto showArrivals = [this] {
        for (Pane *pane : {m_left, m_right})
            pane->model()->setArrivals(m_transfers->arrivals(pane->source(), pane->path()));
    };
    connect(m_transfers.get(), &TransferEngine::arrivalsChanged, this, showArrivals);
    connect(m_transfers.get(), &TransferEngine::progressChanged, this, showArrivals);
    for (Pane *pane : {m_left, m_right})
        connect(pane, &Pane::locationChanged, this, showArrivals);
    connect(m_transfers.get(), &TransferEngine::folderChanged, this, &Backend::reloadFolder);
    connect(m_transfers.get(), &TransferEngine::journalFailed, this, [this] {
        emit notice(tr("Airlift can't save its transfer list, so unfinished transfers won't carry on after a restart."),
                    true, {});
    });
    // Where each pane was; at first, home beside Downloads.
    const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const auto saved = [&](const char *key, const QString &fallback) {
        const QString path = state.value(key).toString();
        return path.startsWith('/') ? path : fallback;
    };
    // A pane left on a server opens there again, connecting as it does.
    const auto restore = [&](Pane *pane, const char *key, const QString &fallback) {
        const QString source = state.value(QString::fromLatin1(key) + "Source").toString();
        if (!source.isEmpty() && m_servers.find(source))
            pane->openSource(source, state.value(key).toString());
        else
            pane->open(saved(key, fallback));
    };
    restore(m_left, "left", m_folders.home);
    restore(m_right, "right", downloads.isEmpty() ? m_folders.home : downloads);
}

Backend::~Backend() {
    saveState();
    delete m_ownedImages;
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

QVariantList Backend::servers() const {
    QVariantList servers;
    for (const Server &server : m_servers.servers()) {
        const QString user = server.user.isEmpty() ? QString() : server.user + QLatin1Char('@');
        QString detail = user + server.host;
        if (server.protocol == Server::Ftp)
            detail += QStringLiteral(" · ") + server.protocolName();
        if (server.storage()) {
            // The bucket, if not already its name, and where it is.
            const QString where = server.protocol == Server::R2 ? QStringLiteral("R2")
                                : server.endpoint.isEmpty()     ? QStringLiteral("Amazon S3")
                                                                : QUrl(server.endpointUrl()).host();
            detail = server.bucket.isEmpty() || server.label() == server.bucket ? where : server.bucket + QStringLiteral(" · ") + where;
        }
        servers << QVariantMap{{"id", server.id},
                               {"name", server.label()},
                               {"folder", server.folder},
                               {"detail", detail},
                               {"connected", m_servers.connected(server.id)}};
    }
    return servers;
}

QVariantList Backend::sidebarItems() const {
    QVariantList items;
    for (const QVariant &value : places()) {
        QVariantMap place = value.toMap();
        place.insert("kind", "place");
        place.insert("section", tr("Places"));
        items << place;
    }
    // Servers without a folder first, under Servers, then each folder's in
    // the order the folders first appear.
    QStringList folders{QString()};
    for (const Server &server : m_servers.servers())
        if (!folders.contains(server.folder))
            folders << server.folder;
    for (const QString &folder : folders)
        for (const QVariant &value : servers()) {
            QVariantMap server = value.toMap();
            if (server.value("folder").toString() != folder)
                continue;
            server.insert("kind", "server");
            server.insert("section", folder.isEmpty() ? tr("Servers") : folder);
            server.insert("icon", "server");
            items << server;
        }
    return items;
}

void Backend::openPlace(int side, const QString &path) {
    pane(side)->openSource(QString(), path);
}

void Backend::goTo(int side, const QString &value) {
    if (value.startsWith(QLatin1String("server:")))
        openServer(side, value.mid(7));
    else
        openPlace(side, value);
}

void Backend::openServer(int side, const QString &id, const QString &path) {
    const Server *server = m_servers.find(id);
    if (!server)
        return;
    pane(side)->openSource(id, path.isEmpty() ? server->path : path);
}

QStringList Backend::sshHosts() const {
    return sshConfigHosts(m_sshConfig);
}

QVariantMap Backend::serverForm(const QString &id) const {
    const Server *server = m_servers.find(id);
    if (!server)
        return {};
    return {{"id", server->id},
            {"protocol", int(server->protocol)},
            {"name", server->name},
            {"folder", server->folder},
            {"host", server->host},
            {"port", server->port > 0 ? QString::number(server->port) : QString()},
            {"user", server->user},
            {"signIn", int(server->signIn)},
            {"keyFile", server->keyFile},
            {"path", server->path},
            {"accessKey", server->accessKey},
            {"region", server->region},
            {"endpoint", server->protocol == Server::S3 ? server->endpoint : QString()},
            {"bucket", server->bucket},
            {"pathStyle", server->pathStyle},
            {"account", server->account},
            {"jurisdiction", server->jurisdiction},
            {"publicUrl", server->publicUrl},
            {"tls", int(server->tls)},
            {"pinFingerprint", server->pinFingerprint}};
}

QVariantMap Backend::saveServer(const QVariantMap &form) {
    // What the form doesn't show (regions learned, R2 behind a proxy) stays.
    const QString existing = form.value("id").toString();
    Server server = m_servers.find(existing) ? *m_servers.find(existing) : Server();
    server.id = existing;
    server.protocol = Server::Protocol(std::clamp(form.value("protocol").toInt(), 0, 3));
    server.name = form.value("name").toString();
    server.folder = form.value("folder").toString();
    if (server.storage()) {
        server.accessKey = form.value("accessKey").toString().trimmed();
        server.bucket = form.value("bucket").toString().trimmed();
        server.publicUrl = form.value("publicUrl").toString().trimmed();
        const QString secret = form.value("secret").toString().trimmed();
        if (existing.isEmpty() && secret.isEmpty())
            return {{"problem", tr("Type the secret access key.")}};
        if (server.protocol == Server::R2) {
            // The account ID, or the S3 API address copied from the dashboard.
            const QString typed = form.value("account").toString();
            QString account, jurisdiction = form.value("jurisdiction").toString(), bucket;
            if (!typed.trimmed().isEmpty() && !takeApartR2(typed, account, jurisdiction, bucket))
                return {{"problem", tr("Paste the account ID, or the S3 API address, from the R2 page of the Cloudflare dashboard.")}};
            server.account = account;
            server.jurisdiction = jurisdiction;
            if (server.bucket.isEmpty())
                server.bucket = bucket;
        } else {
            server.region = form.value("region").toString().trimmed();
            server.endpoint = form.value("endpoint").toString().trimmed();
            server.pathStyle = form.value("pathStyle").toBool();
        }
        if (const QString problem = server.problem(); !problem.isEmpty())
            return {{"problem", problem}};
        if (existing.isEmpty())
            server.transfers = 6;
        const QString id = m_servers.save(server);
        const Server *saved = m_servers.find(id);
        if (!secret.isEmpty())
            m_servers.storeSecret(saved->secretAccount(), tr("Airlift: %1").arg(saved->label()), secret);
        const QString token = form.value("token").toString().trimmed();
        if (!token.isEmpty())
            m_servers.storeSecret(saved->tokenAccount(), tr("Airlift: %1 session token").arg(saved->label()), token);
        return {{"id", id}};
    }
    // A saved password is for one user on one host: not sent elsewhere.
    const bool moved = !existing.isEmpty() && (server.host != form.value("host").toString().trimmed()
                                               || server.user != form.value("user").toString());
    server.host = form.value("host").toString().trimmed();
    server.user = form.value("user").toString();
    const bool ftp = server.protocol == Server::Ftp;
    server.signIn = ftp ? Server::Password : Server::SignIn(std::clamp(form.value("signIn").toInt(), 0, 2));
    server.keyFile = server.signIn == Server::KeyFile ? form.value("keyFile").toString().trimmed() : QString();
    server.path = form.value("path").toString().trimmed();
    if (ftp) {
        const Server::FtpTls tls = Server::FtpTls(std::clamp(form.value("tls").toInt(), 0, 2));
        // A certificate trusted for one way of connecting, or one let go.
        if (tls != server.tls || form.value("forgetCertificate").toBool()) {
            server.pin.clear();
            server.pinFingerprint.clear();
        }
        server.tls = tls;
    }
    const QString port = form.value("port").toString().trimmed();
    bool number = true;
    server.port = port.isEmpty() ? 0 : port.toInt(&number);
    if (!number || server.port < 0 || server.port > 65535)
        return {{"problem", tr("Type a port from 1 to 65535, or leave it empty for %1.").arg(server.defaultPort())}};
    if (const QString problem = server.problem(); !problem.isEmpty())
        return {{"problem", problem}};
    const QString id = m_servers.save(server);
    const QString password = form.value("password").toString();
    const Server *saved = m_servers.find(id);
    if (server.signIn == Server::Password && !password.isEmpty())
        // To the keyring once the server takes it, not before.
        m_servers.holdSecret(saved->passwordAccount(), tr("Airlift: %1").arg(saved->label()), password);
    else if (moved)
        m_servers.forgetSecret(saved->passwordAccount());
    return {{"id", id}};
}

void Backend::removeServer(const QString &id) {
    m_servers.remove(id);
}

void Backend::disconnectServer(const QString &id) {
    m_servers.disconnect(id);
}

void Backend::setFilePicker(std::unique_ptr<FilePicker> picker) {
    m_picker = std::move(picker);
    connect(m_picker.get(), &FilePicker::openSelected, this, [this](const QUrl &url) {
        const QString path = url.toLocalFile();
        emit keyFileChosen(path.startsWith(m_folders.home + '/') ? QStringLiteral("~") + path.mid(m_folders.home.size()) : path);
    });
    connect(m_picker.get(), &FilePicker::failed, this, [this](const QString &message) { emit notice(message, true, {}); });
}

void Backend::chooseKeyFile() {
    if (!m_picker)
        setFilePicker(std::make_unique<PortalFilePicker>());
    m_picker->openKeyFile();
}

Connection *Backend::connectionFor(const QString &source) {
    return source.isEmpty() ? &m_local : m_servers.connection(source);
}

void Backend::reloadFolder(const QString &source, const QString &folder) {
    for (Pane *pane : {m_left, m_right})
        if (pane->source() == source && pane->path() == folder)
            pane->reload();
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
    for (const QVariant &value : servers()) {
        const QVariantMap server = value.toMap();
        items << QVariantMap{{"title", server.value("name")},
                             {"detail", server.value("detail")},
                             {"glyph", "server"},
                             {"value", QStringLiteral("server:") + server.value("id").toString()}};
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

QString Backend::expand(const QString &typed, const QString &base, const QString &home) const {
    QString path = typed.trimmed();
    if (path.startsWith(QLatin1String("file://")))
        path = QUrl(path).toLocalFile();
    else if (path == QLatin1String("~"))
        path = home;
    else if (path.startsWith(QLatin1String("~/")))
        path = home + path.mid(1);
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
    const QString source = target->source(), folder = target->path();
    const QString from = Paths::join(folder, name), to = Paths::join(folder, newName);
    const auto request = target->connection()->run<FsError>(
        this, [from, to](FileSystem &fs, const CancelToken &token, RequestId) { return fs.rename(from, to, token); },
        [this, target, source, folder, from, to, name, newName](RequestId id, const FsError &error) {
            if (!error.failed()) {
                if (target->source() == source && target->path() == folder)
                    target->select(newName);
                offerUndo({Undo::Rename, {{to, from}}, folder, source},
                          tr("Renamed %1 to %2.").arg(FileEntry::visibleName(name), FileEntry::visibleName(newName)));
                reloadFolder(source, folder);
            }
            emit answered(int(id), error.message);
        });
    return int(request.id);
}

QList<RenameRow> Backend::renamePlan(int side, const QStringList &names, const QVariantMap &rules) {
    const FileListModel *model = pane(side)->model();
    // Numbered in the order the pane shows them, not the order marked.
    QStringList ordered = names;
    std::sort(ordered.begin(), ordered.end(), [model](const QString &a, const QString &b) { return model->find(a) < model->find(b); });
    const QSet<QString> chosen(names.begin(), names.end());
    QList<RenameItem> items;
    for (const QString &name : std::as_const(ordered))
        items << RenameItem{name, model->isFolder(model->find(name))};
    QStringList others;
    for (const FileEntry &entry : model->entries())
        if (!chosen.contains(entry.name))
            others << entry.name;
    RenameRules parsed;
    parsed.find = rules.value("find").toString();
    parsed.replace = rules.value("replace").toString();
    parsed.letterCase = RenameRules::Case(std::clamp(rules.value("letterCase").toInt(), 0, 3));
    parsed.prefix = rules.value("prefix").toString();
    parsed.suffix = rules.value("suffix").toString();
    parsed.numberFrom = rules.contains("numberFrom") ? rules.value("numberFrom").toInt() : -1;
    QList<RenameRow> rows = BatchRename::plan(items, parsed, others);
    // A bucket's folder is renamed by copying everything in it, which the
    // single rename counts and asks about first; a batch doesn't.
    if (!pane(side)->connection()->capabilities().has(Capabilities::CheapFolderRename))
        for (int i = 0; i < rows.size(); ++i)
            if (items[i].folder && rows[i].changed())
                rows[i].problem = tr("Rename folders here one at a time, so Airlift can say how much each copies.");
    return rows;
}

QVariantList Backend::planRenames(int side, const QStringList &names, const QVariantMap &rules) {
    QVariantList rows;
    for (const RenameRow &row : renamePlan(side, names, rules))
        rows << QVariantMap{{"from", FileEntry::visibleName(row.from)},
                            {"to", FileEntry::visibleName(row.to)},
                            {"changed", row.changed()},
                            {"problem", row.problem}};
    return rows;
}

void Backend::batchRename(int side, const QStringList &names, const QVariantMap &rules) {
    QList<QPair<QString, QString>> moves;
    for (const RenameRow &row : renamePlan(side, names, rules)) {
        if (!row.problem.isEmpty()) {
            emit notice(row.problem, true, {});
            return;
        }
        if (row.changed())
            moves << qMakePair(row.from, row.to);
    }
    // Names that swap or chain run in an order where each is free when
    // its turn comes; FileSystem::rename never replaces.
    const QList<QPair<QString, QString>> steps = BatchRename::steps(moves, QUuid::createUuid().toString(QUuid::Id128).left(8));
    if (steps.isEmpty())
        return;
    Pane *target = pane(side);
    const QString source = target->source(), folder = target->path();
    const QString current = target->model()->nameAt(target->currentIndex());
    QString currentTo;
    for (const auto &move : std::as_const(moves))
        if (move.first == current)
            currentTo = move.second;
    auto done = std::make_shared<int>(0);
    target->connection()->run<FsError>(
        this,
        [steps, folder, done](FileSystem &fs, const CancelToken &token, RequestId) {
            for (const auto &[from, to] : steps) {
                if (const FsError error = fs.rename(Paths::join(folder, from), Paths::join(folder, to), token); error.failed())
                    return error;
                ++*done;
            }
            return FsError();
        },
        [this, target, source, folder, steps, done, currentTo, total = int(moves.size())](RequestId, const FsError &error) {
            // Undone last first, so a ring unwinds through its temporary name.
            Undo undo{Undo::Rename, {}, folder, source};
            int renamed = 0;
            for (int i = *done - 1; i >= 0; --i) {
                undo.moves << qMakePair(Paths::join(folder, steps[i].second), Paths::join(folder, steps[i].first));
                renamed += BatchRename::temporary(steps[i].second) ? 0 : 1;
            }
            if (!currentTo.isEmpty() && !error.failed() && target->source() == source && target->path() == folder)
                target->select(currentTo);
            if (*done == 0)
                emit notice(error.message, true, error.detail);
            else if (error.failed())
                offerUndo(undo, tr("Renamed %1 of %Ln items. %2", "", total).arg(renamed).arg(error.message));
            else
                offerUndo(undo, tr("Renamed %Ln items.", "", total));
            reloadFolder(source, folder);
        });
}

int Backend::makeFolder(int side, const QString &name) {
    if (const FsError bad = LocalFileSystem::checkName(name); bad.failed())
        return refuse(bad);
    Pane *target = pane(side);
    const QString source = target->source(), folder = target->path();
    const QString path = Paths::join(folder, name);
    const auto request = target->connection()->run<FsError>(
        this, [path](FileSystem &fs, const CancelToken &token, RequestId) { return fs.makeFolder(path, token); },
        [this, target, source, folder, name](RequestId id, const FsError &error) {
            if (!error.failed()) {
                if (target->source() == source && target->path() == folder)
                    target->select(name);
                reloadFolder(source, folder);
            }
            emit answered(int(id), error.message);
        });
    return int(request.id);
}

int Backend::goToPath(int side, const QString &typed, bool local) {
    Pane *target = pane(side);
    // A path from this computer, or one on the server the pane shows.
    const bool here = local || !target->remote();
    const QString source = here ? QString() : target->source();
    const QString base = here && target->remote() ? m_folders.home : target->path();
    const QString path = expand(typed, base.isEmpty() ? QStringLiteral("/") : base, here ? m_folders.home : target->home());
    const auto request = connectionFor(source)->run<std::pair<FsError, FileEntry>>(
        this,
        [path](FileSystem &fs, const CancelToken &token, RequestId) {
            FileEntry entry;
            const FsError error = fs.stat(path, entry, token);
            return std::make_pair(error, entry);
        },
        [this, target, source, path](RequestId id, const std::pair<FsError, FileEntry> &result) {
            const auto &[error, entry] = result;
            if (error.kind == FsError::NotFound) {
                emit answered(int(id), tr("There's nothing at %1. Check the path.").arg(source.isEmpty() ? displayPath(path) : path));
                return;
            }
            if (error.failed()) {
                emit answered(int(id), error.message);
                return;
            }
            if (entry.isFolder()) {
                target->openSource(source, path);
            } else {
                target->openSource(source, Paths::parent(path));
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
                Undo undo{Undo::Trash, {}, folder, QString()};
                for (int i = 0; i < trashed.size(); ++i)
                    undo.moves << qMakePair(trashed[i], paths[i]);
                offerUndo(undo, trashed.size() == 1
                                    ? tr("Moved %1 to the trash.").arg(FileEntry::visibleName(Paths::name(paths[0])))
                                    : tr("Moved %Ln items to the trash.", "", int(trashed.size())));
            }
            if (error.failed())
                emit notice(error.message, true, error.detail);
            reloadFolder(QString(), folder);
        });
}

void Backend::remove(int side, const QStringList &names) {
    if (names.isEmpty())
        return;
    Pane *target = pane(side);
    const QString source = target->source(), folder = target->path();
    QStringList paths;
    for (const QString &name : names)
        paths << Paths::join(folder, name);
    target->connection()->run<FsError>(
        this, [paths](FileSystem &fs, const CancelToken &token, RequestId) { return fs.remove(paths, token); },
        [this, source, folder, names](RequestId, const FsError &error) {
            if (error.failed())
                emit notice(error.message, true, error.detail);
            else
                emit notice(names.size() == 1 ? tr("Deleted %1.").arg(FileEntry::visibleName(names[0]))
                                              : tr("Deleted %Ln items.", "", int(names.size())),
                            false, {});
            reloadFolder(source, folder);
        });
}

int Backend::setPermissions(int side, const QString &name, int mode) {
    Pane *target = pane(side);
    const QString source = target->source(), folder = target->path();
    const QString path = Paths::join(folder, name);
    const auto request = target->connection()->run<FsError>(
        this, [path, mode](FileSystem &fs, const CancelToken &token, RequestId) { return fs.setPermissions(path, quint32(mode), token); },
        [this, source, folder](RequestId id, const FsError &error) {
            if (!error.failed())
                reloadFolder(source, folder);
            emit answered(int(id), error.message);
        });
    return int(request.id);
}

void Backend::undo() {
    if (!m_undo)
        return;
    const Undo undo = *std::exchange(m_undo, std::nullopt);
    m_undoExpiry.stop();
    emit undoableChanged();
    Connection *connection = connectionFor(undo.source);
    if (!connection)
        return;
    connection->run<FsError>(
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
                if (pane->source() != undo.source || pane->path() != undo.folder)
                    continue;
                // The keyboard goes back to what was put back.
                pane->select(Paths::name(undo.moves.first().second));
                pane->reload();
            }
        });
}

void Backend::copyLink(int side, int seconds) {
    const QStringList names = pane(side)->selection();
    if (names.isEmpty())
        return;
    const Server *server = m_servers.find(pane(side)->source());
    if (server && server->storage()) {
        // A bucket's folder is only a prefix: there is nothing to link to.
        for (const QString &name : names)
            if (pane(side)->model()->isFolder(pane(side)->model()->find(name))) {
                emit notice(tr("Links are to files. Choose files, not folders."), true, {});
                return;
            }
        const Capabilities capabilities = pane(side)->connection()->capabilities();
        if (!capabilities.has(Capabilities::PublicLink) && seconds <= 0) {
            emit linkLifetimeWanted(side);
            return;
        }
        QStringList paths;
        for (const QString &name : names)
            paths << pane(side)->pathOf(name);
        auto links = std::make_shared<QStringList>();
        const qint64 lasts = capabilities.has(Capabilities::PublicLink) ? 0 : seconds;
        pane(side)->connection()->run<FsError>(
            this,
            [paths, lasts, links](FileSystem &fs, const CancelToken &token, RequestId) {
                for (const QString &path : paths) {
                    QString url;
                    if (const FsError error = fs.link(path, lasts, url, token); error.failed())
                        return error;
                    *links << url;
                }
                return FsError();
            },
            [this, links, lasts](RequestId, const FsError &error) {
                if (error.failed()) {
                    emit notice(error.message, true, error.detail);
                    return;
                }
                QGuiApplication::clipboard()->setText(links->join('\n'));
                const QString copied = links->size() == 1 ? tr("Copied the link.") : tr("Copied %Ln links.", "", int(links->size()));
                const QString lifetime = lasts >= 86400 ? tr("Anyone with it can download for %Ln days.", "", int(lasts / 86400))
                                       : lasts > 0      ? tr("Anyone with it can download for %Ln hours.", "", int(lasts / 3600))
                                                        : QString();
                emit notice(lifetime.isEmpty() ? copied : copied + QLatin1Char(' ') + lifetime, false, {});
            });
        return;
    }
    // A server's sftp:// or ftp:// address, never with a password; a
    // file:// one here.
    QStringList links;
    for (const QString &name : names)
        links << (server ? server->address(pane(side)->pathOf(name))
                         : QString::fromUtf8(QUrl::fromLocalFile(pane(side)->pathOf(name)).toEncoded()));
    QGuiApplication::clipboard()->setText(links.join('\n'));
    emit notice(links.size() == 1 ? tr("Copied the link.") : tr("Copied %Ln links.", "", int(links.size())), false, {});
}

int Backend::countItems(int side, const QString &name) {
    const QString path = pane(side)->pathOf(name);
    auto items = std::make_shared<qint64>(0);
    const auto request = pane(side)->connection()->run<FsError>(
        this, [path, items](FileSystem &fs, const CancelToken &token, RequestId) { return fs.count(path, *items, token); },
        [this, items](RequestId id, const FsError &error) { emit counted(int(id), *items, error.message); });
    return int(request.id);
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

void Backend::edit(int side) {
    Pane *from = pane(side);
    const QStringList names = from->selection();
    if (names.size() != 1) {
        if (names.size() > 1)
            emit notice(tr("Select one file to edit it."), false, {});
        return;
    }
    if (from->model()->isFolder(from->model()->find(names[0]))) {
        emit notice(tr("Folders can't be edited. Choose a file."), false, {});
        return;
    }
    const QString path = from->pathOf(names[0]);
    if (from->remote()) {
        m_edits->edit(from->source(), path);
        return;
    }
    if (!editor(path))
        emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.").arg(FileEntry::visibleName(names[0])),
                    true, {});
}

void Backend::openFile(int side, const QString &name) {
    if (name.isEmpty())
        return;
    if (pane(side)->remote()) {
        emit notice(tr("Press E to open a copy of %1 and send each save back to %2.")
                        .arg(FileEntry::visibleName(name), pane(side)->sourceName()),
                    false, {});
        return;
    }
    if (!opener(QUrl::fromLocalFile(pane(side)->pathOf(name))))
        emit notice(tr("%1 couldn't be opened. Check that an app is set up for this kind of file.")
                        .arg(FileEntry::visibleName(name)),
                    true, {});
}

int Backend::info(int side, const QString &name) {
    const QString path = pane(side)->pathOf(name);
    const bool remote = pane(side)->remote();
    const auto request = pane(side)->connection()->run<std::pair<FsError, FileEntry>>(
        this,
        [path](FileSystem &fs, const CancelToken &token, RequestId) {
            FileEntry entry;
            const FsError error = fs.stat(path, entry, token);
            return std::make_pair(error, entry);
        },
        [this, path, remote](RequestId id, const std::pair<FsError, FileEntry> &result) {
            const auto &[error, entry] = result;
            if (error.failed()) {
                emit infoReady(int(id), {{"error", error.message}, {"detail", error.detail}});
                return;
            }
            emit infoReady(int(id), {{"name", FileEntry::visibleName(entry.name)},
                                     {"kind", entry.kind},
                                     {"size", exactSize(entry.size)},
                                     {"modified", double(entry.modified)},
                                     {"mode", int(entry.mode)},
                                     {"owner", entry.owner},
                                     {"group", entry.group},
                                     {"linkTarget", FileEntry::visibleName(entry.linkTarget)},
                                     {"path", remote ? FileEntry::visibleName(path) : displayPath(path)},
                                     {"folder", entry.isFolder()}});
        });
    return int(request.id);
}

int Backend::preview(int side, const QString &name) {
    endPreview();
    Pane *target = pane(side);
    const int row = target->model()->find(name);
    const qint64 size = row >= 0 ? target->model()->at(row).size : -1;
    const QString shown = FileEntry::visibleName(name);
    if (row >= 0 && target->model()->isFolder(row)) {
        const int id = int(Connection::nextId());
        QTimer::singleShot(0, this, [this, id, shown] {
            emit previewReady(id, {{"kind", "none"}, {"name", shown}, {"message", tr("Folders have no preview. Press Enter to open this one.")}});
        });
        return id;
    }
    const QString path = target->pathOf(name);
    m_preview = target->connection()->run<Preview>(
        this, [path, size](FileSystem &fs, const CancelToken &token, RequestId) { return PreviewReader::read(fs, path, size, token); },
        [this, shown](RequestId id, const Preview &preview) {
            static const char *const kinds[] = {"image", "text", "none", "failed"};
            QVariantMap answer{{"kind", kinds[preview.kind]},
                               {"name", shown},
                               {"type", preview.type},
                               {"text", preview.text},
                               {"cut", preview.cut},
                               {"message", preview.message},
                               {"detail", preview.error.detail}};
            if (preview.kind == Preview::Image && m_images) {
                const QString key = QString::number(id);
                m_images->insert(key, preview.image);
                answer.insert("source", QStringLiteral("image://preview/") + key);
                answer.insert("width", preview.image.width());
                answer.insert("height", preview.image.height());
            }
            emit previewReady(int(id), answer);
        });
    return int(m_preview.id);
}

void Backend::endPreview() {
    m_preview.token.cancel();
}

// "%Ln bytes" counts in an int: past 2 GiB the plural form is chosen by the
// last six digits (all any language's rules look at), and the whole number
// written in.
QString Backend::exactSize(qint64 size) {
    if (size <= std::numeric_limits<int>::max())
        return tr("%Ln bytes", "", int(size));
    const int form = int(size % 1000000) + 1000000;
    return tr("%Ln bytes", "", form).replace(QLocale().toString(form), QLocale().toString(qlonglong(size)));
}

void Backend::openArguments(const QStringList &arguments, const QString &directory) {
    for (const QString &argument : arguments) {
        const QUrl url = QUrl::fromUserInput(argument, directory, QUrl::AssumeLocalFile);
        if (url.isLocalFile()) {
            emit openRequested(url.toLocalFile());
            return;
        }
        // sftp://user@host:port/path opens a saved server that matches, or
        // one for this session; ftp:// with TLS required, as every FTP
        // server here is unless the person chooses otherwise, and ftps://
        // with implicit TLS. A password in the address is ignored.
        const QString scheme = url.scheme().toLower();
        if ((scheme == QLatin1String("sftp") || scheme == QLatin1String("ftp") || scheme == QLatin1String("ftps")) && !url.host().isEmpty()) {
            Server server;
            if (scheme != QLatin1String("sftp")) {
                server.protocol = Server::Ftp;
                server.signIn = Server::Password;
                server.tls = scheme == QLatin1String("ftps") ? Server::ImplicitTls : Server::ExplicitTls;
            }
            server.host = url.host();
            server.name = url.host();
            server.user = url.userName();
            server.port = url.port(0) == server.defaultPort() ? 0 : url.port(0);
            const QString path = url.path();
            if (server.protocol == Server::Ftp && !FtpFileSystem::sendable(server.user + path)) {
                emit notice(tr("That address has a line break in it, which FTP can't send."), true, {});
                return;
            }
            emit serverOpenRequested(m_servers.visitorFor(server), path == QLatin1String("/") ? QString() : path);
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
    // Rules cleared on purpose stay cleared.
    m_syncIgnore = config.contains("syncIgnore") ? config.value("syncIgnore").toString() : IgnoreRules::defaults();
    m_servers.load(config.value("servers").toArray());
}

void Backend::saveConfig() {
    QJsonArray places;
    for (const Place &place : std::as_const(m_places))
        places << QJsonObject{{"name", place.name}, {"path", place.path}};
    const QJsonObject config{{"places", places},
                             {"showHidden", m_showHidden},
                             {"sort", QJsonObject{{"field", int(m_sort.field)}, {"descending", m_sort.descending}}},
                             {"divider", m_divider},
                             {"syncIgnore", m_syncIgnore},
                             {"servers", m_servers.toJson()}};
    if (!writePrivate(m_folders.config + "/config.json", config))
        emit notice(tr("Your settings couldn't be saved in %1.").arg(m_folders.config), true, {});
}

void Backend::saveState() {
    m_stateSave.stop();
    QJsonObject state{{"left", m_left->path()}, {"right", m_right->path()}, {"recent", QJsonArray::fromStringList(m_recent)}};
    // Visitors from an sftp:// address aren't saved, so neither is a pane on one.
    for (Pane *pane : {m_left, m_right}) {
        const QString side = pane == m_left ? QStringLiteral("left") : QStringLiteral("right");
        if (pane->remote() && m_servers.saved(pane->source()))
            state.insert(side + "Source", pane->source());
        else if (pane->remote())
            state.insert(side, m_folders.home);
    }
    writePrivate(m_folders.state + "/state.json", state);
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

void Backend::transfer(int side, const QStringList &names) {
    Pane *from = pane(side), *to = pane(side == 1 ? 0 : 1);
    if (names.isEmpty())
        return;
    if (to->path().isEmpty() || to->failed()) {
        emit notice(tr("Open a folder in the other pane to send to."), true, {});
        return;
    }
    if (from->source() == to->source() && from->path() == to->path()) {
        emit notice(tr("The other pane shows this same folder. Open another folder there first."), true, {});
        return;
    }
    QList<TransferEngine::Item> items;
    for (const QString &name : names) {
        const int row = from->model()->find(name);
        if (row < 0)
            continue;
        const FileEntry &entry = from->model()->at(row);
        const QString path = Paths::join(from->path(), name);
        if (entry.isFolder() && from->source() == to->source() && (to->path() == path || to->path().startsWith(path + '/'))) {
            emit notice(tr("%1 can't be sent into itself.").arg(FileEntry::visibleName(name)), true, {});
            return;
        }
        items << TransferEngine::Item{name, entry.type == FileEntry::Folder, entry.size, entry.modified};
    }
    m_transfers->add(from->source(), from->path(), items, to->source(), to->path());
}

bool Backend::openSync(int side) {
    Pane *from = pane(side), *to = pane(side == 1 ? 0 : 1);
    if (from->path().isEmpty() || from->failed() || to->path().isEmpty() || to->failed()) {
        emit notice(tr("Open a folder in each pane to sync them."), true, {});
        return false;
    }
    if (from->source() == to->source()) {
        const auto inside = [](const QString &folder, const QString &path) {
            return path == folder || path.startsWith(Paths::join(folder, QString()));
        };
        if (from->path() == to->path()) {
            emit notice(tr("The other pane shows this same folder. Open another folder there first."), true, {});
            return false;
        }
        if (inside(from->path(), to->path()) || inside(to->path(), from->path())) {
            emit notice(tr("One folder is inside the other, so they can't be synced. Choose two separate folders."), true, {});
            return false;
        }
    }
    m_sync->open(from->source(), from->path(), to->source(), to->path());
    return true;
}

void Backend::dropUrls(int side, const QList<QUrl> &urls) {
    QStringList paths;
    for (const QUrl &url : urls)
        if (url.isLocalFile())
            paths << QDir::cleanPath(url.toLocalFile());
    if (paths.isEmpty()) {
        emit notice(tr("Airlift takes files from this computer only."), true, {});
        return;
    }
    Pane *to = pane(side);
    if (to->path().isEmpty() || to->failed()) {
        emit notice(tr("Open a folder in this pane to drop files into it."), true, {});
        return;
    }
    const QString dest = to->source(), destFolder = to->path();
    // Each item as it is now, read off the window's thread.
    m_local.run<QList<QPair<QString, FileEntry>>>(
        this,
        [paths](FileSystem &fs, const CancelToken &token, RequestId) {
            QList<QPair<QString, FileEntry>> found;
            for (const QString &path : paths) {
                FileEntry entry;
                if (!fs.stat(path, entry, token).failed())
                    found << qMakePair(path, entry);
            }
            return found;
        },
        [this, dest, destFolder](RequestId, const QList<QPair<QString, FileEntry>> &found) {
            // One batch per folder the items came from, in the order dropped.
            QStringList folders;
            QHash<QString, QList<TransferEngine::Item>> items;
            for (const auto &[path, entry] : found) {
                const QString folder = Paths::parent(path);
                // Dropped back where it came from: nothing to do.
                if (dest.isEmpty() && folder == destFolder)
                    continue;
                if (entry.isFolder() && dest.isEmpty() && (destFolder == path || destFolder.startsWith(path + '/'))) {
                    emit notice(tr("%1 can't be sent into itself.").arg(FileEntry::visibleName(entry.name)), true, {});
                    return;
                }
                if (entry.type == FileEntry::Special)
                    continue;
                if (!folders.contains(folder))
                    folders << folder;
                items[folder] << TransferEngine::Item{Paths::name(path), entry.type == FileEntry::Folder, entry.size, entry.modified};
            }
            for (const QString &folder : std::as_const(folders))
                m_transfers->add(QString(), folder, items.value(folder), dest, destFolder);
        });
}

QStringList Backend::dragUrls(int side) {
    if (pane(side)->remote())
        return {};
    QStringList urls;
    for (const QString &name : pane(side)->selection())
        urls << QString::fromUtf8(QUrl::fromLocalFile(pane(side)->pathOf(name)).toEncoded());
    return urls;
}

// org.freedesktop.Notifications, without waiting for an answer.
void Backend::notifyDesktop(const QString &text) {
    QDBusMessage message = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.Notifications"),
                                                          QStringLiteral("/org/freedesktop/Notifications"),
                                                          QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("Notify"));
    message << QStringLiteral("Airlift") << uint(0) << QStringLiteral("airlift-transfer") << QStringLiteral("Airlift") << text
            << QStringList() << QVariantMap{{QStringLiteral("desktop-entry"), QStringLiteral("airlift-transfer")}} << int(-1);
    QDBusConnection::sessionBus().asyncCall(message);
}

void Backend::quit() {
    m_transfers->suspendAll();
    QCoreApplication::quit();
}
