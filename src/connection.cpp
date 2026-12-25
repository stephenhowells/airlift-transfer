#include "connection.h"

Connection::Connection(Factory factory, const QString &name, QObject *parent) : QObject(parent) {
    m_thread.setObjectName(name);
    m_worker = new Worker;
    m_worker->moveToThread(&m_thread);
    m_thread.start();
    QMetaObject::invokeMethod(
        m_worker,
        [this, factory = std::move(factory)] {
            m_worker->fileSystem = factory();
            const Capabilities capabilities = m_worker->fileSystem->capabilities();
            post([this, capabilities] {
                m_capabilities = capabilities;
                emit capabilitiesChanged();
            });
        },
        Qt::QueuedConnection);
}

Connection::~Connection() {
    cancelAll();
    // The file system goes on its own thread, after whatever it is doing.
    QMetaObject::invokeMethod(m_worker, [worker = m_worker] { delete worker; }, Qt::QueuedConnection);
    m_thread.quit();
    m_thread.wait();
}

RequestId Connection::nextId() {
    static std::atomic<RequestId> next{0};
    return ++next;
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
