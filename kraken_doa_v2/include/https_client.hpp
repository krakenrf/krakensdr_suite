#pragma once

// A small blocking HTTPS/1.1 client for requests that SEND data: a JSON
// POST, or a PUT whose body is streamed from a callback (a file of hundreds
// of MB is never held in memory), with progress and a cancel flag. The
// server's certificate is verified (CA roots: utils/tls_compat.hpp; on Linux
// SSL_CERT_FILE / SSL_CERT_DIR are honoured, which the tests use). One
// connection per request, "Connection: close". Used by submit.cpp (Send IQ to
// KrakenRF); geo_http.cpp keeps its own GET. stream() is a GET / HEAD whose body
// goes to a callback piece by piece, non-blocking with an idle limit and a cancel
// flag checked every 200 ms: road data's downloads (roads_fetch.cpp).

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

// --- a GET / HEAD whose body goes to a callback (road data's downloads,
// roads_fetch.cpp; request() above is not changed by it). A non-blocking socket
// polled in slices of 200 ms: the cancel flag is seen within that at every
// stage (connect, TLS, headers, body) - only the name lookup can take longer.
// No byte for idle_timeout_s at any stage is a break. Redirects are not
// followed (the caller looks at 3xx and Location). Bodies: Content-Length,
// chunked, or until the server closes.
struct StreamRequest {
    std::string method = "GET";       // GET or HEAD
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;   // Host, Connection are added
    const std::atomic<bool>* cancel = nullptr;
    int idle_timeout_s = 60;
    size_t max_head = 65536;          // status line + headers
    // the status line and the headers came (resp->body empty): false = the body is not read
    std::function<bool(const Response& head)> on_head;
    // a part of the body (at most 64 KiB at a time): false = stop reading
    std::function<bool(const char* p, size_t n)> on_body;
};
struct StreamResult {
    bool answered = false;    // a status line and headers came (*head is filled)
    bool complete = false;    // the whole body came (its length, the last chunk, or the server's close of a body without either)
    bool cancelled = false;
    bool timed_out = false;   // no byte for idle_timeout_s
    bool stopped = false;     // on_head / on_body said stop
    int64_t body_bytes = 0;   // handed to on_body
    int64_t length = -1;      // Content-Length (-1: not sent / chunked)
};
// false + *err: no answer, or the body broke off (res says which); true: the
// answer and its whole body (or on_head / on_body stopped it)
bool stream(const StreamRequest& req, Response* head, StreamResult* res, std::string* err);

// a header's value (names lowercased in Response), "" when absent
std::string header(const Response& r, const std::string& lower_name);

}  // namespace https
