#pragma once

// The road file's preamble (docs/dev/navigation.md rules F2 / F3): the one
// part of a road file that the importer, the reader and the store all read.
// Standard library + zlib's crc32 only.

#include <cstddef>
#include <cstdint>
#include <string>

namespace roads {

inline constexpr uint32_t ROADS_FORMAT_VERSION = 1;   // docs/dev/navigation.md section 7
inline constexpr size_t PREAMBLE_BYTES = 256;
inline constexpr size_t PREAMBLE_NAME_MAX = 127;   // bytes of UTF-8, the NUL not counted

struct Preamble {
    uint32_t version = ROADS_FORMAT_VERSION;
    bool left_hand = false;        // flags bit 0: left-hand traffic
    uint64_t file_bytes = 0;       // the whole file's size
    int64_t created_ms = 0;        // Unix ms
    int64_t osm_time_s = 0;        // the extract's data time, Unix s; 0 = not said
    int32_t min_lat_e7 = 0, min_lon_e7 = 0, max_lat_e7 = 0, max_lon_e7 = 0;   // 1e-7 degrees
    uint64_t nodes = 0;            // graph nodes
    uint64_t edges = 0;            // directed edges
    uint64_t metres = 0;           // total road length
    uint64_t names = 0;            // distinct strings
    uint64_t restrictions = 0;     // turn restrictions kept
    std::string name;              // the region's name, UTF-8
};

// The 256 bytes of `p`: the name cut to PREAMBLE_NAME_MAX at a character
// boundary, the reserved bytes 0, the CRC filled in.
void preamble_encode(const Preamble& p, uint8_t out[PREAMBLE_BYTES]);

// Parses and checks 256 bytes against the file's real size. false + *why
// (rule F3's sentence: "not a road file", "made by another version - add
// the extract again", "cut short", "damaged").
bool preamble_decode(const uint8_t in[PREAMBLE_BYTES], uint64_t real_file_bytes, Preamble* p, std::string* why);

// Reads and checks a file's preamble. false + *why (also "can't be read").
bool preamble_read(const std::string& path, Preamble* p, std::string* why);

}   // namespace roads
