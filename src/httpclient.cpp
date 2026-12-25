#include "httpclient.h"

#include <QCoreApplication>
#include <QUrl>
#include <curl/curl.h>

namespace {

struct Http {
    Q_DECLARE_TR_FUNCTIONS(Http)
};

// curl_global_init once, before any thread uses curl.
struct CurlGlobal {
    CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobal() { curl_global_cleanup(); }
};

FsError transportError(CURLcode code, const QByteArray &url, const char *detail) {
    const QString host = QUrl::fromEncoded(url).host();
    const QString raw = QString::fromUtf8(detail && *detail ? detail : curl_easy_strerror(code));
    switch (code) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
        return FsError(FsError::Network, Http::tr("Airlift couldn't find %1. Check the address and your connection.").arg(host), raw);
    case CURLE_COULDNT_CONNECT:
        return FsError(FsError::Network, Http::tr("Airlift couldn't reach %1. Check your connection, or try again later.").arg(host), raw);
    case CURLE_OPERATION_TIMEDOUT:
        return FsError(FsError::Timeout, Http::tr("%1 stopped answering. Airlift will try again.").arg(host), raw);
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
        return FsError(FsError::CertificateUntrusted,
                       Http::tr("%1's certificate isn't trusted, so Airlift didn't connect. Check the address.").arg(host), raw);
    case CURLE_SSL_CONNECT_ERROR:
        return FsError(FsError::Network, Http::tr("A secure connection to %1 couldn't be made.").arg(host), raw);
    default:
        return FsError(FsError::Network, Http::tr("The connection to %1 dropped.").arg(host), raw);
    }
}

} // namespace

struct HttpClient::Transfer {
    int number = 0;
    CURL *easy = nullptr;
    curl_slist *headers = nullptr;
    HttpRequest request;
    HttpResponse response;
    qint64 sent = 0;
    char error[CURL_ERROR_SIZE] = {};

    ~Transfer() {
        if (easy)
            curl_easy_cleanup(easy);
        curl_slist_free_all(headers);
    }

    static size_t onWrite(char *data, size_t size, size_t count, void *self) {
        static_cast<Transfer *>(self)->response.body.append(data, qsizetype(size * count));
        return size * count;
    }
    static size_t onRead(char *buffer, size_t size, size_t count, void *self) {
        auto *t = static_cast<Transfer *>(self);
        const qint64 n = std::min<qint64>(qint64(size * count), t->request.body.size() - t->sent);
        memcpy(buffer, t->request.body.constData() + t->sent, size_t(n));
        t->sent += n;
        return size_t(n);
    }
    // A request sent again (a redirect, or a 100-continue refused) starts
    // its body over.
    static int onSeek(void *self, curl_off_t offset, int origin) {
        auto *t = static_cast<Transfer *>(self);
        if (origin != SEEK_SET || offset < 0 || offset > t->request.body.size())
            return CURL_SEEKFUNC_FAIL;
        t->sent = offset;
        return CURL_SEEKFUNC_OK;
    }
    static size_t onHeader(char *data, size_t size, size_t count, void *self) {
        auto *t = static_cast<Transfer *>(self);
        const QByteArray line = QByteArray(data, qsizetype(size * count)).trimmed();
        if (line.startsWith("HTTP/")) {
            // Each status line (a 100 Continue first) starts a new answer.
            t->response.headers.clear();
            t->response.status = line.split(' ').value(1).toInt();
        } else if (const qsizetype colon = line.indexOf(':'); colon > 0) {
            t->response.headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
        return size * count;
    }
};

HttpClient::HttpClient() {
    static CurlGlobal global;
    m_multi = curl_multi_init();
}

HttpClient::~HttpClient() {
    cancelAll();
    curl_multi_cleanup(m_multi);
}

int HttpClient::start(HttpRequest request) {
    if (m_transfers.empty())
        m_interrupted = false;
    auto transfer = std::make_unique<Transfer>();
    Transfer *t = transfer.get();
    t->number = m_next++;
    t->request = std::move(request);
    t->easy = curl_easy_init();
    CURL *e = t->easy;
    curl_easy_setopt(e, CURLOPT_URL, t->request.url.constData());
    // Keys may hold "//", "." and ".."; each names its own object.
    curl_easy_setopt(e, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(e, CURLOPT_USERAGENT, "airlift-transfer");
    curl_easy_setopt(e, CURLOPT_PRIVATE, t);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, t->error);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, &Transfer::onWrite);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, t);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, &Transfer::onHeader);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, t);
    curl_easy_setopt(e, CURLOPT_READFUNCTION, &Transfer::onRead);
    curl_easy_setopt(e, CURLOPT_READDATA, t);
    curl_easy_setopt(e, CURLOPT_SEEKFUNCTION, &Transfer::onSeek);
    curl_easy_setopt(e, CURLOPT_SEEKDATA, t);
    const QByteArray &method = t->request.method;
    bool typed = false;
    for (const auto &[name, value] : t->request.headers) {
        typed |= name.compare("content-type", Qt::CaseInsensitive) == 0;
        t->headers = curl_slist_append(t->headers, (name + ": " + value).constData());
    }
    if (method == "HEAD") {
        curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
    } else if (method == "PUT") {
        curl_easy_setopt(e, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(e, CURLOPT_INFILESIZE_LARGE, curl_off_t(t->request.body.size()));
    } else if (method == "POST") {
        curl_easy_setopt(e, CURLOPT_POST, 1L);
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(t->request.body.size()));
        // curl would otherwise call it a form.
        if (!typed)
            t->headers = curl_slist_append(t->headers, "Content-Type:");
    } else if (method != "GET") {
        curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method.constData());
    }
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, t->headers);
    curl_multi_add_handle(m_multi, e);
    m_transfers.emplace(t->number, std::move(transfer));
    return t->number;
}

void HttpClient::finish(Transfer *t, HttpResponse &response, const FsError &failed) {
    response = std::move(t->response);
    if (failed.failed())
        response.transport = failed;
    curl_multi_remove_handle(m_multi, t->easy);
    m_transfers.erase(t->number);
}

int HttpClient::waitAny(HttpResponse &response, const CancelToken &token, bool wait) {
    while (!m_transfers.empty()) {
        int running = 0;
        curl_multi_perform(m_multi, &running);
        int left = 0;
        while (CURLMsg *message = curl_multi_info_read(m_multi, &left)) {
            if (message->msg != CURLMSG_DONE)
                continue;
            Transfer *t = nullptr;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &t);
            const int number = t->number;
            const CURLcode code = message->data.result;
            finish(t, response, code == CURLE_OK ? FsError() : transportError(code, t->request.url, t->error));
            return number;
        }
        if (token.stopped() || m_interrupted) {
            const bool interrupted = m_interrupted.exchange(false) && !token.stopped();
            Transfer *t = m_transfers.begin()->second.get();
            const int number = t->number;
            finish(t, response,
                   interrupted ? FsError(FsError::Network, Http::tr("The connection stopped answering, so Airlift broke it off."))
                               : FsError(FsError::Cancelled, {}));
            cancelAll();
            return number;
        }
        if (!wait)
            return -1;
        curl_multi_poll(m_multi, nullptr, 0, 100, nullptr);
    }
    return -1;
}

HttpResponse HttpClient::perform(HttpRequest request, const CancelToken &token) {
    // Called with nothing else in flight: a stream sending parts has a
    // client of its own.
    const int number = start(std::move(request));
    HttpResponse response;
    for (;;) {
        const int done = waitAny(response, token);
        if (done == number)
            return response;
        if (done < 0) {
            response = {};
            response.transport = FsError(FsError::Cancelled, {});
            return response;
        }
    }
}

void HttpClient::cancelAll() {
    for (auto &[number, t] : m_transfers)
        curl_multi_remove_handle(m_multi, t->easy);
    m_transfers.clear();
}
