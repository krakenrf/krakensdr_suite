// The three HTTPS clients against the test server on 127.0.0.1:<port>
//   <exe> <port> request|geo|stream <path>     (every host name is that server)
// Prints: <ok 0/1> <status> <body bytes> <error>
#include "geo_http.hpp"
#include "https_client.hpp"

#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <netdb.h>
#include <string>

static const char* g_port = "0";
// (in front of libc's: geo::https_get always asks for port 443)
extern "C" int getaddrinfo(const char*, const char*, const addrinfo* hints, addrinfo** res) {
    static const auto real = reinterpret_cast<int (*)(const char*, const char*, const addrinfo*, addrinfo**)>(dlsym(RTLD_NEXT, "getaddrinfo"));
    return real("127.0.0.1", g_port, hints, res);
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    g_port = argv[1];
    const std::string how = argv[2], path = argv[3];
    std::string body, err;
    int status = 0;
    bool ok = false;
    size_t n = 0;
    if (how == "geo") {
        ok = geo::https_get("kt.test", path, "kt", &body, &status, &err);
        n = body.size();
    } else if (how == "request") {
        https::Request q;
        https::Response r;
        q.url = "https://kt.test" + path;
        q.timeout_s = 20;
        ok = https::request(q, &r, &err);
        status = r.status;
        n = r.body.size();
    } else {
        https::StreamRequest q;
        https::Response h;
        https::StreamResult r;
        q.url = "https://kt.test" + path;
        q.idle_timeout_s = 10;
        q.deadline_ms = https::steady_ms() + 40000;
        q.on_body = [&](const char*, size_t k) { n += k; return n < (64u << 20); };
        ok = https::stream(q, &h, &r, &err) && r.complete;
        status = h.status;
    }
    printf("%d %d %zu %s\n", ok, status, n, err.c_str());
    return 0;
}
