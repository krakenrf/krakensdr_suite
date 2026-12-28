// A block of a bearing archive (.bha): byte 0 the table (1 seconds, 2 records,
// 3 minutes), then the rows (2 bytes) and the columns, which are deflated here.
// Byte 0 = 0x80 + table: the rest is the sealed block as it is.
#include "bearing_archive.hpp"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include <zlib.h>

using namespace bhist::arch;

namespace {
void uv(std::string& o, uint64_t v) {
    while (v >= 0x80) { o += static_cast<char>(v | 0x80); v >>= 7; }
    o += static_cast<char>(v);
}
uint64_t rd(const std::string& s, size_t* i) {
    uint64_t v = 0;
    for (int k = 0; *i < s.size(); k += 7) {
        const uint8_t b = static_cast<uint8_t>(s[(*i)++]);
        v |= uint64_t(b & 0x7f) << k;
        if (!(b & 0x80)) break;
    }
    return v;
}
void seed(const std::string& path, const std::string& z) {   // a sealed block, inflated
    size_t i = 2;
    const uint64_t rows = rd(z, &i), len = rd(z, &i);
    std::string body(len, '\0');
    uLongf n = static_cast<uLongf>(len);
    if (uncompress(reinterpret_cast<Bytef*>(body.data()), &n, reinterpret_cast<const Bytef*>(z.data() + i), static_cast<uLong>(z.size() - i)) != Z_OK) abort();
    std::ofstream f(path, std::ios::binary);
    f << z[0] << static_cast<char>(rows & 255) << static_cast<char>(rows >> 8) << body;
    std::ofstream g(path + "-sealed", std::ios::binary);
    g << static_cast<char>(0x80 | z[0]) << z;
}
}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    const char* d = getenv("KT_SEEDS");
    if (!d) return 0;
    std::vector<SecRow> s(5);
    std::vector<RecRow> r(5);
    std::vector<MinRow> m(4);
    for (size_t i = 0; i < 5; i++) {
        s[i].t = 1760000000 + static_cast<int64_t>(i);
        s[i].track = r[i].track = 3;
        s[i].nf = i == 2 ? 0 : 7;
        if (s[i].nf) s[i].lobe.assign(NB, static_cast<uint8_t>(i * 9));
        s[i].lat = 410000000 + static_cast<int64_t>(i);
        s[i].lon = 1740000000;
        r[i].t = 1760000000000 + 500 * static_cast<int64_t>(i);
        r[i].brg = 11.5 * static_cast<double>(i);
        r[i].lat = 41.1;
        r[i].spec.assign(NB, static_cast<uint8_t>(i));
    }
    for (size_t i = 0; i < 4; i++) {
        m[i].t = 1760000040 + 60 * static_cast<int64_t>(i);
        m[i].track = 3;
        m[i].nsec = 60;
        m[i].hist.assign(NB, 4);
        if (i & 1) { m[i].hraw = m[i].hgps = m[i].hist; m[i].ngps = 9; }
    }
    const std::string dir = d;
    seed(dir + "/secs", encode_secs(s));
    seed(dir + "/recs", encode_recs(r));
    const std::string z = encode_mins(m);
    std::ofstream g(dir + "/mins-sealed", std::ios::binary);
    g << static_cast<char>(0x83) << z;
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 3) return 0;
    std::string z;
    const int tbl = data[0] & 0x7f;
    if (data[0] & 0x80) {
        z.assign(reinterpret_cast<const char*>(data) + 1, size - 1);
    } else {
        uLongf n = compressBound(static_cast<uLong>(size - 3));
        std::string c(n, '\0');
        compress2(reinterpret_cast<Bytef*>(c.data()), &n, data + 3, static_cast<uLong>(size - 3), 1);
        c.resize(n);
        z += static_cast<char>(tbl);
        z += static_cast<char>(CODEC);
        uv(z, static_cast<uint64_t>(data[1]) | static_cast<uint64_t>(data[2]) << 8);
        uv(z, size - 3);
        z += c;
    }
    std::vector<SecRow> s;
    std::vector<RecRow> r;
    std::vector<MinRow> m;
    if (tbl == T_SECS && decode_secs(z.data(), z.size(), 3, &s))
        for (auto& x : s) if (!x.lobe.empty() && x.lobe.size() != NB) abort();
    if (tbl == T_RECS && decode_recs(z.data(), z.size(), 3, &r)) encode_recs(r);
    if (tbl == T_MINS && decode_mins(z.data(), z.size(), 3, &m)) encode_mins(m);
    return 0;
}
