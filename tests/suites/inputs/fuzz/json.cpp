// The JSON readers (tree and flat) and the escaper
#include "geo_address.hpp"
#include "utils/json_escape.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string t(reinterpret_cast<const char*>(data), size);
    geo::Json j;
    geo::json_parse(t, &j);
    std::string v;
    for (const char* k : {"a", "name", "command", "lat"}) json_find(t, k, v);
    // what the escaper writes, the reader gives back as valid JSON
    const std::string q = "{\"k\":\"" + json_escape(t) + "\"}";
    geo::Json e;
    if (!geo::json_parse(q, &e)) {
        fprintf(stderr, "json_escape() wrote text that is not JSON\n");
        abort();
    }
    return 0;
}
