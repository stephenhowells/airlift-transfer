#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <atomic>
#include <map>
#include <memory>

#include "filesystem.h"

typedef void CURLM;

struct HttpRequest {
    QByteArray method;
    // Already encoded; curl is told to send the path as it is.
    QByteArray url;
    QList<QPair<QByteArray, QByteArray>> headers;
    QByteArray body;
};

struct HttpResponse {
    int status = 0;
    // Lowercased names.
    QHash<QByteArray, QByteArray> headers;
    QByteArray body;
    // Set when no answer came: a refused connection, a timeout, a TLS
    // problem, or the request was cancelled or interrupted.
    FsError transport;
};

// HTTP through one curl multi handle, so every request shares its
// connections and a multipart upload can keep several parts in flight. Like
// a FileSystem it belongs to one thread; only interrupt() may be called
// from another.
class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient &) = delete;
    HttpClient &operator=(const HttpClient &) = delete;

    // Blocks until the answer, cancellation or interruption.
    HttpResponse perform(HttpRequest request, const CancelToken &token);
    // Starts a request alongside others; its number for waitAny().
    int start(HttpRequest request);
    // Waits for any started request to end, and returns its number and
    // answer; -1 when none is in flight. Without `wait`, it moves what it
    // can and returns -1 at once when none has ended.
    int waitAny(HttpResponse &response, const CancelToken &token, bool wait = true);
    int inFlight() const { return int(m_transfers.size()); }
    // Drops every started request without waiting for its answer.
    void cancelAll();
    // From any thread: breaks off whatever is waiting, which then fails.
    void interrupt() { m_interrupted = true; }

private:
    struct Transfer;
    void finish(Transfer *transfer, HttpResponse &response, const FsError &failed);

    CURLM *m_multi = nullptr;
    std::map<int, std::unique_ptr<Transfer>> m_transfers;
    int m_next = 1;
    std::atomic<bool> m_interrupted{false};
};
