#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QThread>
#include <QTimer>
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
        m_watchdog.start();
        QPointer<QObject> guard(context);
        // The worker outlives this object when it is slow to stop, so it
        // holds no `this`: it posts back through a QPointer.
        QMetaObject::invokeMethod(
            m_worker,
            [worker = m_worker, self = QPointer<Connection>(this), request, work = std::move(work),
             done = std::move(done), guard]() mutable {
                FileSystem &fileSystem = *worker->fileSystem;
                Result result = work(fileSystem, request.token, request.id);
                const State state{fileSystem.capabilities(), fileSystem.home(), fileSystem.connected()};
                post(self, [request, done = std::move(done), guard, result = std::move(result), state](Connection &c) mutable {
                    c.m_live.remove(request.id);
                    c.m_stopped.remove(request.id);
                    c.setState(state);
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
    // As of the last request: where a server starts, and whether it is
    // connected (the local disk always is).
    QString home() const { return m_state.home; }
    bool connected() const { return m_state.connected; }
    void cancelAll();
    // Ids are unique across every connection.
    static RequestId nextId();

signals:
    void capabilitiesChanged();
    void stateChanged();

private:
    struct Worker : QObject {
        std::unique_ptr<FileSystem> fileSystem;
        // For interrupt() from the window's thread.
        std::atomic<FileSystem *> target{nullptr};
    };
    struct State {
        Capabilities capabilities;
        QString home;
        bool connected = false;
    };
    void setState(const State &state);
    void watch();
    // From the worker thread, onto this object's: safe, because the
    // destructor waits for the worker before this object goes.
    // Runs `call` on the window's thread, unless the connection is gone.
    static void post(QPointer<Connection> self, std::function<void(Connection &)> call) {
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, call = std::move(call)] {
                if (self)
                    call(*self);
            },
            Qt::QueuedConnection);
    }

    // Deleted when it finishes, which can be after this object.
    QThread *m_thread = nullptr;
    Worker *m_worker = nullptr;
    QHash<RequestId, CancelToken> m_live;
    Capabilities m_capabilities;
    State m_state;
    // A request cancelled but still running after a while is stuck in a
    // blocking call: its file system is interrupted (plan, rule 5).
    QTimer m_watchdog;
    QHash<RequestId, qint64> m_stopped;
};
