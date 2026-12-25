#include "connection.h"

#include <QDateTime>

namespace {
// How long a cancelled request may keep running before its socket is shut.
constexpr qint64 StuckMs = 2000;
} // namespace

Connection::Connection(Factory factory, const QString &name, QObject *parent) : QObject(parent) {
    m_thread.setObjectName(name);
    m_worker = new Worker;
    m_worker->moveToThread(&m_thread);
    m_thread.start();
    m_watchdog.setInterval(500);
    connect(&m_watchdog, &QTimer::timeout, this, &Connection::watch);
    QMetaObject::invokeMethod(
        m_worker,
        [this, factory = std::move(factory)] {
            m_worker->fileSystem = factory();
            m_target = m_worker->fileSystem.get();
            const State state{m_worker->fileSystem->capabilities(), m_worker->fileSystem->home(),
                              m_worker->fileSystem->connected()};
            post([this, state] { setState(state); });
        },
        Qt::QueuedConnection);
}

Connection::~Connection() {
    cancelAll();
    // Whatever it is blocked in gives up now, so the wait below is short.
    if (FileSystem *target = m_target.exchange(nullptr))
        target->interrupt();
    // The file system goes on its own thread, after whatever it is doing.
    QMetaObject::invokeMethod(m_worker, [worker = m_worker] { delete worker; }, Qt::QueuedConnection);
    m_thread.quit();
    m_thread.wait();
}

RequestId Connection::nextId() {
    static std::atomic<RequestId> next{0};
    return ++next;
}

void Connection::setState(const State &state) {
    const bool capabilities = state.capabilities.flags != m_capabilities.flags;
    const bool changed = state.home != m_state.home || state.connected != m_state.connected;
    m_capabilities = state.capabilities;
    m_state = state;
    if (capabilities)
        emit capabilitiesChanged();
    if (changed)
        emit stateChanged();
}

void Connection::watch() {
    if (m_live.isEmpty()) {
        m_watchdog.stop();
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = m_live.cbegin(); it != m_live.cend(); ++it) {
        if (!it.value().stopped())
            continue;
        const qint64 since = m_stopped.value(it.key(), 0);
        if (since == 0) {
            m_stopped.insert(it.key(), now);
        } else if (since > 0 && now - since >= StuckMs) {
            // Once per request: -1 marks it done.
            m_stopped.insert(it.key(), -1);
            if (FileSystem *target = m_target.load())
                target->interrupt();
        }
    }
}

void Connection::cancelAll() {
    for (const CancelToken &token : std::as_const(m_live))
        token.cancel();
}

namespace {

// Hands each chunk of a listing on as it arrives.
struct ForwardingSink : ListSink {
    std::function<void(const FileEntries &)> forward;
    void add(const FileEntries &entries) override { forward(entries); }
};

} // namespace

Connection::Request Connection::list(QObject *context, const QString &path,
                                     std::function<void(RequestId, const FileEntries &)> chunk,
                                     std::function<void(RequestId, const FsError &)> done) {
    QPointer<QObject> guard(context);
    return run<FsError>(
        context,
        [this, path, chunk, guard](FileSystem &fileSystem, const CancelToken &token, RequestId id) {
            ForwardingSink sink;
            sink.forward = [this, chunk, guard, token, id](const FileEntries &entries) {
                post([chunk, guard, token, id, entries] {
                    if (guard && !token.stopped())
                        chunk(id, entries);
                });
            };
            return fileSystem.list(path, sink, token);
        },
        std::move(done));
}
