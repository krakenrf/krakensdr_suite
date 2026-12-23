// The road file's preamble: docs/dev/navigation.md rules F2 / F3.

#include "roads_preamble.hpp"

#include <cstring>
#include <fstream>
#include <system_error>
#include <filesystem>

#include <zlib.h>

namespace roads {
namespace {

constexpr char MAGIC[8] = {'K', 'R', 'R', 'O', 'A', 'D', 'S', '\n'};
constexpr size_t OFF_VERSION = 8, OFF_FLAGS = 12, OFF_SIZE = 16, OFF_CREATED = 24, OFF_OSM_TIME = 32, OFF_BBOX = 40,
                 OFF_NODES = 56, OFF_EDGES = 64, OFF_METRES = 72, OFF_NAMES = 80, OFF_RESTRICTIONS = 88, OFF_CRC = 124,
                 OFF_NAME = 128;

void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
uint32_t get32(const uint8_t* p) { uint32_t v = 0; for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(p[i]) << (8 * i); return v; }
uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= static_cast<uint64_t>(p[i]) << (8 * i); return v; }

// zlib's CRC-32 of bytes 0 - 123 and 128 - 255 (the CRC's own four bytes left out)
uint32_t preamble_crc(const uint8_t* b) {
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, b, static_cast<uInt>(OFF_CRC));
    c = crc32(c, b + OFF_NAME, static_cast<uInt>(PREAMBLE_BYTES - OFF_NAME));
    return static_cast<uint32_t>(c);
}

}   // namespace

void preamble_encode(const Preamble& p, uint8_t out[PREAMBLE_BYTES]) {
    std::memset(out, 0, PREAMBLE_BYTES);
    std::memcpy(out, MAGIC, sizeof MAGIC);
    put32(out + OFF_VERSION, p.version);
    put32(out + OFF_FLAGS, p.left_hand ? 1u : 0u);
    put64(out + OFF_SIZE, p.file_bytes);
    put64(out + OFF_CREATED, static_cast<uint64_t>(p.created_ms));
    put64(out + OFF_OSM_TIME, static_cast<uint64_t>(p.osm_time_s));
    put32(out + OFF_BBOX, static_cast<uint32_t>(p.min_lat_e7));
    put32(out + OFF_BBOX + 4, static_cast<uint32_t>(p.min_lon_e7));
    put32(out + OFF_BBOX + 8, static_cast<uint32_t>(p.max_lat_e7));
    put32(out + OFF_BBOX + 12, static_cast<uint32_t>(p.max_lon_e7));
    put64(out + OFF_NODES, p.nodes);
    put64(out + OFF_EDGES, p.edges);
    put64(out + OFF_METRES, p.metres);
    put64(out + OFF_NAMES, p.names);
    put64(out + OFF_RESTRICTIONS, p.restrictions);
    size_t n = p.name.size() < PREAMBLE_NAME_MAX ? p.name.size() : PREAMBLE_NAME_MAX;
    while (n > 0 && n < p.name.size() && (static_cast<uint8_t>(p.name[n]) & 0xC0) == 0x80) n--;   // not inside a character
    std::memcpy(out + OFF_NAME, p.name.data(), n);
    put32(out + OFF_CRC, preamble_crc(out));
}

bool preamble_decode(const uint8_t in[PREAMBLE_BYTES], uint64_t real_file_bytes, Preamble* p, std::string* why) {
    auto fail = [why](const char* s) { if (why) *why = s; return false; };
    if (std::memcmp(in, MAGIC, sizeof MAGIC) != 0) return fail("not a road file");
    const uint32_t version = get32(in + OFF_VERSION);
    if (version != ROADS_FORMAT_VERSION) return fail("made by another version - add the extract again");
    if (get32(in + OFF_CRC) != preamble_crc(in)) return fail("damaged");
    const uint64_t size = get64(in + OFF_SIZE);
    if (size > real_file_bytes) return fail("cut short");
    if (size != real_file_bytes || size < PREAMBLE_BYTES) return fail("damaged");
    if (!p) return true;
    p->version = version;
    p->left_hand = (get32(in + OFF_FLAGS) & 1u) != 0;
    p->file_bytes = size;
    p->created_ms = static_cast<int64_t>(get64(in + OFF_CREATED));
    p->osm_time_s = static_cast<int64_t>(get64(in + OFF_OSM_TIME));
    p->min_lat_e7 = static_cast<int32_t>(get32(in + OFF_BBOX));
    p->min_lon_e7 = static_cast<int32_t>(get32(in + OFF_BBOX + 4));
    p->max_lat_e7 = static_cast<int32_t>(get32(in + OFF_BBOX + 8));
    p->max_lon_e7 = static_cast<int32_t>(get32(in + OFF_BBOX + 12));
    p->nodes = get64(in + OFF_NODES);
    p->edges = get64(in + OFF_EDGES);
    p->metres = get64(in + OFF_METRES);
    p->names = get64(in + OFF_NAMES);
    p->restrictions = get64(in + OFF_RESTRICTIONS);
    size_t n = 0;
    while (n < PREAMBLE_NAME_MAX && in[OFF_NAME + n] != 0) n++;
    p->name.assign(reinterpret_cast<const char*>(in + OFF_NAME), n);
    return true;
}

bool preamble_read(const std::string& path, Preamble* p, std::string* why) {
    auto fail = [why](const char* s) { if (why) *why = s; return false; };
    std::error_code ec;
    const std::uintmax_t real = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) return fail("can't be read");
    std::ifstream f(path, std::ios::binary);
    if (!f) return fail("can't be read");
    uint8_t b[PREAMBLE_BYTES];
    f.read(reinterpret_cast<char*>(b), PREAMBLE_BYTES);
    if (f.gcount() != static_cast<std::streamsize>(PREAMBLE_BYTES)) {
        // shorter than a preamble: a road file cut at its start, or something else altogether
        const bool magic = f.gcount() >= static_cast<std::streamsize>(sizeof MAGIC) && std::memcmp(b, MAGIC, sizeof MAGIC) == 0;
        return fail(magic ? "cut short" : "not a road file");
    }
    return preamble_decode(b, static_cast<uint64_t>(real), p, why);
}

}   // namespace roads
