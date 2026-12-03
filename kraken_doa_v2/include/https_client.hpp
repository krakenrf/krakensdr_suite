#pragma once

// A small blocking HTTPS/1.1 client for requests that SEND data: a JSON
// POST, or a PUT whose body is streamed from a callback (a file of hundreds
// of MB is never held in memory), with progress and a cancel flag. The
// server's certificate is verified (CA roots: utils/tls_compat.hpp; on Linux
// SSL_CERT_FILE / SSL_CERT_DIR are honoured, which the tests use). One
// connection per request, "Connection: close". Used by submit.cpp (Send IQ to
// KrakenRF); geo_http.cpp keeps its own GET.

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace https {

struct Url {
    std::string host;     // as in the URL (an IPv6 literal without the brackets)
    int port = 443;
    std::string target;   // path + query, "/" at least
};
// "https://host[:port][/path][?query]" -> *u. Only https.
bool parse_url(const std::string& url, Url* u, std::string* err);

// Reads up to `max` bytes of the body into buf; returns the count (0 only at
// the end), or -1 with *err set.
using BodyReader = std::function<int64_t(char* buf, size_t max, std::string* err)>;

struct Request {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;   // Host, Content-Length, Connection are added
    std::string body;                 // used when `reader` is empty
    BodyReader reader;                // streamed body of exactly `body_length` bytes
    int64_t body_length = 0;
    const std::atomic<bool>* cancel = nullptr;                // checked between blocks
    std::function<void(int64_t sent, int64_t total)> progress;   // body bytes written so far
    int timeout_s = 60;               // connect / each send / each receive
    size_t max_answer = 1 << 20;
};

struct Response {
    int status = 0;                   // 0 = no HTTP answer
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;   // names lowercased
};

// true = an HTTP answer arrived (any status: check resp->status); false =
// none (*err: no network, TLS, a timeout, cancelled - *cancelled set)
bool request(const Request& req, Response* resp, std::string* err, bool* cancelled = nullptr);

}  // namespace https
