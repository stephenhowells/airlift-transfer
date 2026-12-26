#include "connection.h"

#include <QDateTime>

namespace {
// How long a cancelled request may keep running before its socket is shut.
constexpr qint64 StuckMs = 2000;
// How long closing a connection waits for its thread before leaving it.
constexpr int StopWaitMs = 3000;
} // namespace

Connection::Connection(Factory factory, const QString &name, QObject *parent) : QObject(parent) {
    Q_ASSERT(thread() == QCoreApplication::instance()->thread());
    m_thread = new QThread;
    m_thread->setObjectName(name);
    m_worker = new Worker;
    m_worker->moveToThread(m_thread);
    // The file system goes on its own thread, after whatever it is doing.
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread->start();
    m_watchdog.setInterval(500);
    connect(&m_watchdog, &QTimer::timeout, this, &Connection::watch);
    QMetaObject::invokeMethod(
        m_worker,
        [worker = m_worker, self = QPointer<Connection>(this), factory = std::move(factory)] {
            worker->fileSystem = factory();
            worker->target = worker->fileSystem.get();
            const State state{worker->fileSystem->capabilities(), worker->fileSystem->home(),
                              worker->fileSystem->connected()};
            post(self, [state](Connection &c) { c.setState(state); });
        },
        Qt::QueuedConnection);
}

Connection::~Connection() {
    cancelAll();
    // Whatever it is blocked in gives up now, so the wait below is short.
    if (FileSystem *target = m_worker->target.exchange(nullptr))
        target->interrupt();
    m_thread->quit();
    if (m_thread->wait(StopWaitMs)) {
        delete m_thread;
        return;
    }
    // Still stuck in a call that won't be interrupted: it finishes on its
    // own, and the window doesn't wait for it.
    qWarning("A connection thread (%s) took more than %d ms to stop", qPrintable(m_thread->objectName()), StopWaitMs);
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    if (m_thread->isFinished())
        delete m_thread;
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
            if (FileSystem *target = m_worker->target.load())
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
        [self = QPointer<Connection>(this), path, chunk, guard](FileSystem &fileSystem, const CancelToken &token,
                                                                RequestId id) {
            ForwardingSink sink;
            sink.forward = [self, chunk, guard, token, id](const FileEntries &entries) {
                post(self, [chunk, guard, token, id, entries](Connection &) {
                    if (guard && !token.stopped())
                        chunk(id, entries);
                });
            };
            return fileSystem.list(path, sink, token);
        },
        std::move(done));
}
