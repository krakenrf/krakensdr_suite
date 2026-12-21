#include "https_client.hpp"
#include "utils/net_compat.hpp"   // sockets: BSD on Linux, Winsock on Windows
#include "utils/tls_compat.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <sys/time.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace https {

bool parse_url(const std::string& url, Url* u, std::string* err) {
    *u = Url();
    const std::string scheme = "https://";
    if (url.size() <= scheme.size() || url.compare(0, scheme.size(), scheme) != 0) {
        *err = "not an https URL";
        return false;
    }
    const size_t hs = scheme.size();
    size_t he = url.find_first_of("/?#", hs);
    if (he == std::string::npos) he = url.size();
    std::string hostport = url.substr(hs, he - hs);
    if (hostport.find('@') != std::string::npos) { *err = "user info in the URL"; return false; }
    if (!hostport.empty() && hostport[0] == '[') {                    // [v6]:port
        const size_t rb = hostport.find(']');
        if (rb == std::string::npos) { *err = "bad host in the URL"; return false; }
        u->host = hostport.substr(1, rb - 1);
        if (rb + 1 < hostport.size()) {
            if (hostport[rb + 1] != ':') { *err = "bad host in the URL"; return false; }
            u->port = atoi(hostport.c_str() + rb + 2);
        }
    } else {
        const size_t c = hostport.rfind(':');
        u->host = hostport.substr(0, c);
        if (c != std::string::npos) u->port = atoi(hostport.c_str() + c + 1);
    }
    if (u->host.empty() || u->port <= 0 || u->port > 65535) { *err = "bad host in the URL"; return false; }
    for (char ch : u->host) {
        if (!(isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' || ch == ':')) {
            *err = "bad host in the URL";
            return false;
        }
    }
    std::string target = url.substr(he);
    const size_t hash = target.find('#');
    if (hash != std::string::npos) target.resize(hash);
    if (target.empty() || target[0] == '?') target = "/" + target;
    for (char ch : target) {
        if (static_cast<unsigned char>(ch) <= 0x20 || ch == 0x7f) { *err = "bad characters in the URL"; return false; }
    }
    u->target = target;
    return true;
}

namespace {

struct Conn {
    int fd = -1;
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    ~Conn() {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        if (fd >= 0) sock_close(fd);
    }
};

bool connect_tls(Conn* c, const Url& u, int timeout_s, std::string* err) {
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string port = std::to_string(u.port);
    if (getaddrinfo(u.host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        *err = "no internet connection (cannot resolve " + u.host + ")";
        return false;
    }
    for (auto* ai = res; ai; ai = ai->ai_next) {
        int fd = sock_socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        timeval tv{timeout_s, 0};
        sock_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        sock_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#ifdef _WIN32
        // SO_SNDTIMEO doesn't bound connect() on Windows
        const bool ok = sock_connect_timeout(fd, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen), timeout_s * 1000) == 0;
#else
        const bool ok = ::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0;
#endif
        if (ok) { c->fd = fd; break; }
        sock_close(fd);
    }
    freeaddrinfo(res);
    if (c->fd < 0) { *err = "cannot connect to " + u.host; return false; }
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx || tls_load_system_roots(c->ctx) != 1) { *err = "TLS setup failed"; return false; }
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
    c->ssl = SSL_new(c->ctx);
    if (!c->ssl) { *err = "TLS setup failed"; return false; }
    SSL_set_fd(c->ssl, c->fd);
    SSL_set_tlsext_host_name(c->ssl, u.host.c_str());
    if (tls_set_peer_name(c->ssl, u.host.c_str()) != 1) { *err = "bad host name " + u.host; return false; }
    if (SSL_connect(c->ssl) != 1) {
        const long vr = SSL_get_verify_result(c->ssl);
        *err = vr != X509_V_OK ? "certificate of " + u.host + " rejected: " + X509_verify_cert_error_string(vr)
                               : "TLS handshake with " + u.host + " failed";
        return false;
    }
    return true;
}

bool write_all(SSL* ssl, const char* p, size_t n) {
    while (n > 0) {
        const int chunk = static_cast<int>(std::min<size_t>(n, 1 << 20));
        const int w = SSL_write(ssl, p, chunk);
        if (w <= 0) return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(tolower(ch)); });
    return s;
}

}  // namespace

bool request(const Request& req, Response* resp, std::string* err, bool* cancelled) {
    *resp = Response();
    if (cancelled) *cancelled = false;
    auto is_cancelled = [&] {
        if (req.cancel && req.cancel->load()) {
            if (cancelled) *cancelled = true;
            *err = "cancelled";
            return true;
        }
        return false;
    };
    Url u;
    if (!parse_url(req.url, &u, err)) return false;
    if (is_cancelled()) return false;
    Conn c;
    if (!connect_tls(&c, u, req.timeout_s, err)) return false;

    const bool streamed = static_cast<bool>(req.reader);
    const int64_t length = streamed ? req.body_length : static_cast<int64_t>(req.body.size());
    std::string head = req.method + " " + u.target + " HTTP/1.1\r\nHost: " +
                       (u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host) +
                       (u.port != 443 ? ":" + std::to_string(u.port) : "") + "\r\n";
    for (const auto& [k, v] : req.headers) {
        if (k.find_first_of("\r\n:") != std::string::npos || v.find_first_of("\r\n") != std::string::npos) {
            *err = "bad request header";
            return false;
        }
        head += k + ": " + v + "\r\n";
    }
    if (length > 0 || req.method == "POST" || req.method == "PUT") head += "Content-Length: " + std::to_string(length) + "\r\n";
    head += "Connection: close\r\n\r\n";
    if (!write_all(c.ssl, head.data(), head.size())) { *err = "sending the request failed"; return false; }

    if (streamed) {
        std::unique_ptr<char[]> buf(new char[1 << 20]);
        int64_t sent = 0;
        while (sent < length) {
            if (is_cancelled()) return false;
            const size_t want = static_cast<size_t>(std::min<int64_t>(length - sent, 1 << 20));
            const int64_t got = req.reader(buf.get(), want, err);
            if (got < 0) return false;
            if (got == 0) { *err = "the file ended early (it changed while it was sent?)"; return false; }
            if (!write_all(c.ssl, buf.get(), static_cast<size_t>(got))) {
                *err = is_cancelled() ? "cancelled" : "the connection broke while sending (no answer for " + std::to_string(req.timeout_s) + " s?)";
                return false;
            }
            sent += got;
            if (req.progress) req.progress(sent, length);
        }
    } else if (!req.body.empty()) {
        if (!write_all(c.ssl, req.body.data(), req.body.size())) { *err = "sending the request failed"; return false; }
        if (req.progress) req.progress(length, length);
    }

    std::string raw;
    char rb[16384];
    for (;;) {
        const int n = SSL_read(c.ssl, rb, sizeof rb);
        if (n <= 0) break;
        raw.append(rb, static_cast<size_t>(n));
        if (raw.size() > req.max_answer + 65536) { *err = "the answer is too large"; return false; }
    }
    const size_t e = raw.find("\r\n\r\n");
    if (e == std::string::npos) { *err = raw.empty() ? "no answer from " + u.host : "a bad HTTP answer from " + u.host; return false; }
    const std::string headtxt = raw.substr(0, e);
    if (sscanf(headtxt.c_str(), "HTTP/%*s %d", &resp->status) != 1) { *err = "a bad HTTP answer from " + u.host; return false; }
    size_t p = headtxt.find("\r\n");
    while (p != std::string::npos) {
        const size_t q = headtxt.find("\r\n", p + 2);
        const std::string line = headtxt.substr(p + 2, q == std::string::npos ? std::string::npos : q - p - 2);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            size_t vs = colon + 1;
            while (vs < line.size() && line[vs] == ' ') vs++;
            resp->headers.emplace_back(lower(line.substr(0, colon)), line.substr(vs));
        }
        p = q;
    }
    std::string data = raw.substr(e + 4);
    bool chunked = false;
    for (const auto& [k, v] : resp->headers) chunked = chunked || (k == "transfer-encoding" && lower(v).find("chunked") != std::string::npos);
    if (chunked) {
        size_t q = 0;
        for (;;) {
            const size_t le = data.find("\r\n", q);
            if (le == std::string::npos) { *err = "the answer was cut off"; return false; }
            const size_t len = strtoul(data.substr(q, le - q).c_str(), nullptr, 16);
            if (len == 0) break;
            if (le + 2 + len > data.size()) { *err = "the answer was cut off"; return false; }
            resp->body.append(data, le + 2, len);
            q = le + 2 + len + 2;
        }
    } else {
        resp->body = std::move(data);
    }
    return true;
}

// --- stream(): a GET / HEAD with its body to a callback, on a non-blocking socket ------------------------
std::string header(const Response& r, const std::string& name) {
    for (const auto& [k, v] : r.headers)
        if (k == name) return v;
    return "";
}

namespace {

constexpr int SLICE_MS = 200;   // the cancel flag is looked at least this often

int64_t now_ms() {
    timeval tv{};
    gettimeofday(&tv, nullptr);
    return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
}

struct NbConn {
    int fd = -1;
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    ~NbConn() {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }   // (non-blocking: sends its close_notify if it can, never waits)
        if (ctx) SSL_CTX_free(ctx);
        if (fd >= 0) sock_close(fd);
    }
};

enum class Wait { Ready, Cancelled, Idle, Error };

// until the socket is readable / writable, the cancel flag, or idle_ms after `since`
Wait wait_fd(int fd, bool for_write, const std::atomic<bool>* cancel, int64_t since, int64_t idle_ms) {
    for (;;) {
        if (cancel && cancel->load()) return Wait::Cancelled;
        const int64_t left = since + idle_ms - now_ms();
        if (left <= 0) return Wait::Idle;
        pollfd p{};
        p.fd = static_cast<decltype(p.fd)>(fd);
        p.events = for_write ? POLLOUT : POLLIN;
        const int n = sock_poll(&p, 1, static_cast<int>(std::min<int64_t>(left, SLICE_MS)));
        if (n < 0) {
            if (errno == EINTR) continue;
            return Wait::Error;
        }
        if (n > 0) return Wait::Ready;
    }
}

// connect on a non-blocking socket, the cancel flag looked at every slice. select() on the write and
// except sets (WSAPoll missed a refused connect before Windows 10 2004: net_compat's sock_connect_timeout)
bool connect_nb(NbConn* c, const Url& u, const StreamRequest& rq, StreamResult* res, std::string* err) {
    struct addrinfo hints{}, *ai0 = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string port = std::to_string(u.port);
    if (getaddrinfo(u.host.c_str(), port.c_str(), &hints, &ai0) != 0 || !ai0) {
        *err = "no internet connection (cannot resolve " + u.host + ")";
        return false;
    }
    const int64_t idle_ms = static_cast<int64_t>(rq.idle_timeout_s) * 1000;
    bool cancelled = false, timed_out = false;
    for (auto* ai = ai0; ai && c->fd < 0 && !cancelled && !timed_out; ai = ai->ai_next) {
        int fd = sock_socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
#ifdef SO_NOSIGPIPE
        { int one = 1; sock_setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }   // (macOS: EPIPE, never SIGPIPE)
#endif
        if (!sock_fits_fd_set(fd, 1) || !sock_set_nonblocking(fd, true)) { sock_close(fd); continue; }
        sock_loopback_fast_refuse(fd);
        bool ok = sock_connect(fd, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen)) == 0;
        if (!ok && (errno == EINPROGRESS || errno == EWOULDBLOCK)) {
            const int64_t t0 = now_ms();
            for (;;) {
                if (rq.cancel && rq.cancel->load()) { cancelled = true; break; }
                const int64_t left = t0 + idle_ms - now_ms();
                if (left <= 0) { timed_out = true; break; }
#ifdef _WIN32
                const SOCKET sfd = static_cast<SOCKET>(fd);
#else
                const int sfd = fd;
#endif
                fd_set w, x;
                FD_ZERO(&w);
                FD_ZERO(&x);
                FD_SET(sfd, &w);
                FD_SET(sfd, &x);
                const int64_t sl = std::min<int64_t>(left, SLICE_MS);
                timeval tv{static_cast<decltype(tv.tv_sec)>(sl / 1000), static_cast<decltype(tv.tv_usec)>((sl % 1000) * 1000)};
                const int n = sock_select(fd + 1, nullptr, &w, &x, &tv);
                if (n == 0) continue;
                if (n < 0) { if (errno == EINTR) continue; break; }
                int e = 0;
                socklen_t el = sizeof e;
                sock_getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
                ok = e == 0 && !FD_ISSET(sfd, &x);
                break;
            }
        }
        if (ok) c->fd = fd;
        else sock_close(fd);
    }
    freeaddrinfo(ai0);
    if (cancelled) { res->cancelled = true; *err = "cancelled"; return false; }
    if (c->fd < 0) {
        res->timed_out = timed_out;
        *err = timed_out ? "no answer from " + u.host : "cannot connect to " + u.host;
        return false;
    }
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx || tls_load_system_roots(c->ctx) != 1) { *err = "TLS setup failed"; return false; }
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
    c->ssl = SSL_new(c->ctx);
    if (!c->ssl) { *err = "TLS setup failed"; return false; }
    SSL_set_fd(c->ssl, c->fd);
    SSL_set_tlsext_host_name(c->ssl, u.host.c_str());
    if (tls_set_peer_name(c->ssl, u.host.c_str()) != 1) { *err = "bad host name " + u.host; return false; }
    int64_t t0 = now_ms();
    for (;;) {
        ERR_clear_error();
        const int r = SSL_connect(c->ssl);
        if (r == 1) return true;
        const int e = SSL_get_error(c->ssl, r);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
            const long vr = SSL_get_verify_result(c->ssl);
            *err = vr != X509_V_OK ? "certificate of " + u.host + " rejected: " + X509_verify_cert_error_string(vr)
                                   : "TLS handshake with " + u.host + " failed";
            return false;
        }
        const Wait w = wait_fd(c->fd, e == SSL_ERROR_WANT_WRITE, rq.cancel, t0, idle_ms);
        if (w == Wait::Cancelled) { res->cancelled = true; *err = "cancelled"; return false; }
        if (w == Wait::Idle) { res->timed_out = true; *err = "no answer from " + u.host; return false; }
        if (w == Wait::Error) { *err = "TLS handshake with " + u.host + " failed"; return false; }
        t0 = now_ms();   // (a byte moved: the idle limit counts from here)
    }
}

}  // namespace

bool stream(const StreamRequest& rq, Response* head, StreamResult* res, std::string* err) {
    *head = Response();
    *res = StreamResult();
    Url u;
    if (!parse_url(rq.url, &u, err)) return false;
    if (rq.cancel && rq.cancel->load()) { res->cancelled = true; *err = "cancelled"; return false; }
    NbConn c;
    if (!connect_nb(&c, u, rq, res, err)) return false;
    const int64_t idle_ms = static_cast<int64_t>(rq.idle_timeout_s) * 1000;

    std::string out = rq.method + " " + u.target + " HTTP/1.1\r\nHost: " +
                      (u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host) +
                      (u.port != 443 ? ":" + std::to_string(u.port) : "") + "\r\n";
    for (const auto& [k, v] : rq.headers) {
        if (k.find_first_of("\r\n:") != std::string::npos || v.find_first_of("\r\n") != std::string::npos) {
            *err = "bad request header";
            return false;
        }
        out += k + ": " + v + "\r\n";
    }
    out += "Connection: close\r\n\r\n";
    int64_t last = now_ms();   // the last byte that moved: every wait's idle limit counts from it
    auto io_wait = [&](int e) {
        const Wait w = wait_fd(c.fd, e == SSL_ERROR_WANT_WRITE, rq.cancel, last, idle_ms);
        if (w == Wait::Cancelled) { res->cancelled = true; *err = "cancelled"; }
        else if (w == Wait::Idle) { res->timed_out = true; *err = "no data for " + std::to_string(rq.idle_timeout_s) + " s"; }
        else if (w == Wait::Error) *err = "the connection broke";
        return w == Wait::Ready;
    };
    for (size_t off = 0; off < out.size();) {
        ERR_clear_error();
        const int w = SSL_write(c.ssl, out.data() + off, static_cast<int>(out.size() - off));
        if (w > 0) { off += static_cast<size_t>(w); last = now_ms(); continue; }
        const int e = SSL_get_error(c.ssl, w);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) { *err = "sending the request failed"; return false; }
        if (!io_wait(e)) return false;
    }

    // one read: > 0 bytes, 0 = the server closed, -1 = a fault (*err set)
    std::unique_ptr<char[]> rbuf(new char[65536]);
    auto read_some = [&]() -> int {
        for (;;) {
            if (rq.cancel && rq.cancel->load()) { res->cancelled = true; *err = "cancelled"; return -1; }
            ERR_clear_error();
            const int n = SSL_read(c.ssl, rbuf.get(), 65536);
            if (n > 0) { last = now_ms(); return n; }
            const int e = SSL_get_error(c.ssl, n);
            if (e == SSL_ERROR_ZERO_RETURN) return 0;
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                if (!io_wait(e)) return -1;
                continue;
            }
            // a close without TLS's close_notify (SSL_ERROR_SYSCALL, or OpenSSL 3's "unexpected eof"): the
            // stream's end - whether a body is whole is decided by its length
            if (e == SSL_ERROR_SYSCALL) return 0;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
            if (e == SSL_ERROR_SSL && ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) return 0;
#endif
            *err = "the connection broke";
            return -1;
        }
    };

    // the status line and the headers
    std::string raw;
    size_t he = std::string::npos;
    while (he == std::string::npos) {
        const int n = read_some();
        if (n < 0) return false;
        if (n == 0) { *err = raw.empty() ? "no answer from " + u.host : "a bad HTTP answer from " + u.host; return false; }
        raw.append(rbuf.get(), static_cast<size_t>(n));
        he = raw.find("\r\n\r\n");
        if (he == std::string::npos && raw.size() > rq.max_head) { *err = "a bad HTTP answer from " + u.host; return false; }
    }
    const std::string headtxt = raw.substr(0, he);
    if (headtxt.compare(0, 5, "HTTP/") != 0 || sscanf(headtxt.c_str(), "HTTP/%*s %d", &head->status) != 1 || head->status < 100 ||
        head->status > 999) {
        *err = "a bad HTTP answer from " + u.host;
        return false;
    }
    for (size_t p = headtxt.find("\r\n"); p != std::string::npos;) {
        const size_t q = headtxt.find("\r\n", p + 2);
        const std::string line = headtxt.substr(p + 2, q == std::string::npos ? std::string::npos : q - p - 2);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            size_t vs = colon + 1, ve = line.size();
            while (vs < ve && (line[vs] == ' ' || line[vs] == '\t')) vs++;
            while (ve > vs && (line[ve - 1] == ' ' || line[ve - 1] == '\t')) ve--;
            head->headers.emplace_back(lower(line.substr(0, colon)), line.substr(vs, ve - vs));
        }
        p = q;
    }
    res->answered = true;
    const bool chunked = lower(header(*head, "transfer-encoding")).find("chunked") != std::string::npos;
    const std::string cl = header(*head, "content-length");
    if (!chunked && !cl.empty()) {
        int64_t v = 0;
        bool good = cl.size() <= 18;
        for (char ch : cl) {
            if (ch < '0' || ch > '9') { good = false; break; }
            v = v * 10 + (ch - '0');
        }
        if (!good) { *err = "a bad HTTP answer from " + u.host; return false; }
        res->length = v;
    }
    if (rq.on_head && !rq.on_head(*head)) { res->stopped = true; return true; }
    if (rq.method == "HEAD" || head->status == 204 || head->status == 304 || head->status < 200) { res->complete = true; return true; }

    std::string pend = raw.substr(he + 4);   // what came after the headers
    auto deliver = [&](const char* p, size_t n) {
        if (!n) return true;
        res->body_bytes += static_cast<int64_t>(n);
        if (rq.on_body && !rq.on_body(p, n)) { res->stopped = true; return false; }
        return true;
    };
    if (!chunked) {
        const int64_t want = res->length;   // -1: until the server closes
        auto take = [&](const char* p, size_t n) {
            if (want >= 0) n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(n), want - res->body_bytes));
            return deliver(p, n);
        };
        if (!take(pend.data(), pend.size())) return true;
        std::string().swap(pend);
        while (want < 0 || res->body_bytes < want) {
            const int n = read_some();
            if (n < 0) return false;
            if (n == 0) {
                if (want < 0) { res->complete = true; return true; }
                *err = "the connection ended after " + std::to_string(res->body_bytes) + " of " + std::to_string(want) + " bytes";
                return false;
            }
            if (!take(rbuf.get(), static_cast<size_t>(n))) return true;
        }
        res->complete = true;
        return true;
    }
    // chunked: <hex size>[;ext]\r\n <data>\r\n ... 0\r\n (trailers not read: the connection closes)
    int64_t chunk_left = -1;   // -1: a size line is next
    bool crlf_due = false;
    for (;;) {
        for (;;) {
            if (crlf_due) {
                if (pend.size() < 2) break;
                if (pend[0] != '\r' || pend[1] != '\n') { *err = "a bad chunked answer from " + u.host; return false; }
                pend.erase(0, 2);
                crlf_due = false;
            }
            if (chunk_left < 0) {
                const size_t le = pend.find("\r\n");
                if (le == std::string::npos) {
                    if (pend.size() > 4096) { *err = "a bad chunked answer from " + u.host; return false; }
                    break;
                }
                int64_t v = 0;
                size_t i = 0;
                for (; i < le && i < 15; i++) {
                    const char ch = pend[i];
                    const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
                    if (d < 0) break;
                    v = v * 16 + d;
                }
                if (i == 0 || (i < le && pend[i] != ';' && pend[i] != ' ')) { *err = "a bad chunked answer from " + u.host; return false; }
                pend.erase(0, le + 2);
                if (v == 0) { res->complete = true; return true; }
                chunk_left = v;
            }
            if (pend.empty()) break;
            const size_t n = static_cast<size_t>(std::min<int64_t>(chunk_left, static_cast<int64_t>(pend.size())));
            if (!deliver(pend.data(), n)) return true;
            pend.erase(0, n);
            chunk_left -= static_cast<int64_t>(n);
            if (chunk_left == 0) { chunk_left = -1; crlf_due = true; }
        }
        const int n = read_some();
        if (n < 0) return false;
        if (n == 0) { *err = "the connection ended in the middle of the answer"; return false; }
        pend.append(rbuf.get(), static_cast<size_t>(n));
    }
}

}  // namespace https
