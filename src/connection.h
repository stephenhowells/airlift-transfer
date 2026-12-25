#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QThread>
#include <atomic>
#include <functional>

#include "filesystem.h"

using RequestId = quint64;

// Owns one FileSystem on a thread of its own, the only thread that ever
// touches it. The GUI asks it for work and hears back by queued calls:
// every request carries an id, so an answer the window no longer wants can
// be told apart, and a cancel token, so work no longer wanted stops.
class Connection : public QObject {
    Q_OBJECT

public:
    using Factory = std::function<std::unique_ptr<FileSystem>()>;
    struct Request {
        RequestId id = 0;
        CancelToken token;
    };

    // The file system is made on the worker thread, by `factory`.
    explicit Connection(Factory factory, const QString &name, QObject *parent = nullptr);
    // Cancels what is running and waits for the thread to finish.
    ~Connection() override;

    // Runs `work(fileSystem, token, id)` on the worker, then `done(id, result)`
    // here, unless `context` has gone meanwhile.
    template <typename Result, typename Work, typename Done>
    Request run(QObject *context, Work work, Done done) {
        Request request{nextId(), CancelToken()};
        m_live.insert(request.id, request.token);
        QPointer<QObject> guard(context);
        QMetaObject::invokeMethod(
            m_worker,
            [this, request, work = std::move(work), done = std::move(done), guard]() mutable {
                Result result = work(*m_worker->fileSystem, request.token, request.id);
                post([this, request, done = std::move(done), guard, result = std::move(result)]() mutable {
                    m_live.remove(request.id);
                    if (guard)
                        done(request.id, std::move(result));
                });
            },
            Qt::QueuedConnection);
        return request;
    }

    // A listing: `chunk(id, entries)` as each part arrives, then
    // `done(id, error)`. Chunks stop once the token is cancelled.
    Request list(QObject *context, const QString &path, std::function<void(RequestId, const FileEntries &)> chunk,
                 std::function<void(RequestId, const FsError &)> done);

    Capabilities capabilities() const { return m_capabilities; }
    void cancelAll();
    // Ids are unique across every connection.
    static RequestId nextId();

signals:
    void capabilitiesChanged();

private:
    struct Worker : QObject {
        std::unique_ptr<FileSystem> fileSystem;
    };
    // From the worker thread, onto this object's: safe, because the
    // destructor waits for the worker before this object goes.
    void post(std::function<void()> call) { QMetaObject::invokeMethod(this, std::move(call), Qt::QueuedConnection); }

    QThread m_thread;
    Worker *m_worker = nullptr;
    QHash<RequestId, CancelToken> m_live;
    Capabilities m_capabilities;
};
