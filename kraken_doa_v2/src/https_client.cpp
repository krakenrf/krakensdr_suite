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

}  // namespace https
