// A SigMF archive (its tar checksums are put right first, so a mutation
// reaches the parser), or the metadata of one
#include "sigmf.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {
std::string path() {
    static const std::string p = [] {
        const char* o = getenv("KT_OUT");
        return std::string(o ? o : ".") + "/in-" + std::to_string(getpid()) + ".sigmf";
    }();
    return p;
}
void fix_checksums(std::string& t) {
    for (size_t o = 0; o + 512 <= t.size(); o += 512) {
        if (memcmp(&t[o + 257], "ustar", 5) != 0) continue;
        memset(&t[o + 148], ' ', 8);
        unsigned sum = 0;
        for (size_t i = 0; i < 512; i++) sum += static_cast<unsigned char>(t[o + i]);
        char c[8];
        snprintf(c, sizeof c, "%06o", sum);
        memcpy(&t[o + 148], c, 7);
    }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string t(reinterpret_cast<const char*>(data), size);
    if (!t.empty() && t[0] == '{') {   // metadata: an archive around it
        const std::string samples(4096, 'x');
        std::string a = sigmf::tar_file_header("r/a.sigmf-meta", t.size(), 1) + t;
        a.append(sigmf::tar_pad(t.size()), '\0');
        a += sigmf::tar_file_header("r/a.sigmf-data", samples.size(), 1) + samples;
        a.append(sigmf::TAR_END_BYTES, '\0');
        t = a;
    } else {
        fix_checksums(t);
    }
    {
        std::ofstream f(path(), std::ios::binary | std::ios::trunc);
        f.write(t.data(), static_cast<std::streamsize>(t.size()));
    }
    sigmf::Recording r;
    std::string err, text;
    if (sigmf::open_recording(path(), &r, &err)) {
        for (const auto& s : r.streams) {
            if (s.data_offset > t.size() || s.data_bytes > t.size() - s.data_offset) {
                fprintf(stderr, "samples outside the file\n");
                abort();
            }
            sigmf::read_stream_meta(r, s, &text, &err);
        }
        sigmf::band_width_hz(r, nullptr);
    }
    unlink(path().c_str());
    return 0;
}
