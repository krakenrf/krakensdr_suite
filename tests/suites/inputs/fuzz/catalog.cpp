// The road data server's list of regions (a GeoJSON of any size), and the
// lookups the page makes in it. parse_catalog is private to roads_fetch.cpp:
// the file is taken in whole, what else it needs is dropped by the linker.
#include "roads_fetch.cpp"

static void need(bool ok, const char* what) {
    if (ok) return;
    fprintf(stderr, "Assertion: %s\n", what);
    abort();
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
    using namespace roads::fetch;
    https::Url base;
    base.host = "kt.test";
    base.port = 443;
    base.target = "/index.json";
    Catalog c;
    std::string why;
    if (!parse_catalog(std::string_view(reinterpret_cast<const char*>(d), n), base, &c, &why)) return 0;
    for (const Entry& e : c.e) {
        need(is_finite_value(e.area), "a region of a size that is no number");
        need(!e.id.empty() && e.id.find_first_of("/\\\"<>") == std::string::npos && e.id[0] != '.', "an id that is no file name");
        for (const Poly& p : e.polys)
            for (const Ring& r : p.rings)
                for (double v : r.ll) need(is_finite_value(v), "a coordinate that is no number");
    }
    need(c.list_json.find('\n') == std::string::npos, "a line break in the list");
    return 0;
}
