// doa_settings.json, damaged: the receiver starts, what is saved is whole
// again, and the damaged file is kept beside it.
#include "geo_address.hpp"
#include "settings_store.hpp"
#include "utils/parse_num.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

static std::string read(const char* p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
static void need(bool ok, const char* what) {
    if (ok) return;
    fprintf(stderr, "Assertion: %s\n", what);
    abort();
}

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    need(chdir(getenv("KT_OUT")) == 0, "the scratch folder");
    return 0;
}
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
    const std::string in(reinterpret_cast<const char*>(d), n);
    unlink("doa_settings.json.bad");
    {
        std::ofstream f("doa_settings.json", std::ios::binary | std::ios::trunc);
        f << in;
    }
    geo::Json j;
    const bool whole = geo::json_parse(in, &j) && j.type == geo::Json::OBJ;
    SettingsStore::load();
    for (const std::string& c : SettingsStore::apply_commands())
        need(c.find(':') != std::string::npos, "a command without a name");
    for (const char* k : {"WF_SPEED", "RECORDER_DURATION"}) {   // (numbers: never text, nan or nothing)
        for (const std::string& c : SettingsStore::apply_commands()) {
            const size_t at = c.find(std::string(k) + ":");
            if (at == std::string::npos) continue;
            const std::string v = c.substr(at + std::string(k).size() + 1);
            char* e = nullptr;
            const double x = strtod(v.c_str(), &e);
            need(!v.empty() && !*e && is_finite_value(x), "a number setting that is none");
        }
    }
    if (!whole) need(read("doa_settings.json.bad") == in, "the damaged file was not kept");
    SettingsStore::record("RECORDER_DURATION:31");   // a change, saved over the file
    SettingsStore::flush();
    geo::Json after;
    need(geo::json_parse(read("doa_settings.json"), &after) && after.get("recorder_duration_s") && after.get("recorder_duration_s")->n == 31,
         "the settings saved are not whole");
    SettingsStore::record("RECORDER_DURATION:30");
    return 0;
}
