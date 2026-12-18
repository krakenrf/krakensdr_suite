#pragma once

// A greyscale PNG writer: n x m cells (0 - 255, row 0 first) as a PNG file of
// colour type 0, bit depth 1 / 2 / 4 / 8, no interlace - written from the PNG
// specification (W3C PNG, 3rd edition / ISO/IEC 15948): the signature, IHDR,
// one IDAT (a zlib stream of the filtered rows: a filter-type byte, then the
// row's bytes; samples below 8 bits packed from the high bit, each row padded
// to a whole byte), IEND; a chunk is its data's length (4 bytes, big-endian),
// its type, its data and a CRC-32 over type + data. The heat map's rasters on
// the wire (rdf_mapper.cpp, docs/dev/mobile-df.md "The rasters on the wire").

#include <zlib.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pnggray {

// the row filter for every row (Best: the smallest picture of the three)
enum class Filter { None = 0, Sub = 1, Up = 2, Best = 255 };

// a cell (0 - 255) as a level of a bits-deep sample, rounded to the nearest:
// 4 bits (u * 15 + 127) / 255 (0 -> 0, 255 -> 15); 8 bits: the cell itself
inline uint32_t level(uint8_t u, int bits) {
    const uint32_t top = (1u << bits) - 1;
    return (u * top + 127) / 255;
}

namespace detail {
inline void put32(std::string& o, uint32_t v) {
    o += static_cast<char>(v >> 24);
    o += static_cast<char>(v >> 16);
    o += static_cast<char>(v >> 8);
    o += static_cast<char>(v);
}
inline void chunk(std::string& o, const char* type, const uint8_t* d, size_t n) {
    put32(o, static_cast<uint32_t>(n));
    const size_t at = o.size();
    o.append(type, 4);
    if (n) o.append(reinterpret_cast<const char*>(d), n);
    const uLong crc = crc32(0L, reinterpret_cast<const Bytef*>(o.data() + at), static_cast<uInt>(4 + n));
    put32(o, static_cast<uint32_t>(crc));
}
// the packed rows filtered by one type (the byte to the left of a sample
// below 8 bits is the byte before it: bpp 1) and deflated; empty on a failure
inline std::vector<uint8_t> idat(const std::vector<uint8_t>& rows, size_t rb, int h, int type, int zlevel) {
    std::vector<uint8_t> f(static_cast<size_t>(h) * (rb + 1));
    for (int y = 0; y < h; y++) {
        const uint8_t* r = rows.data() + static_cast<size_t>(y) * rb;
        const uint8_t* up = y ? r - rb : nullptr;
        uint8_t* o = f.data() + static_cast<size_t>(y) * (rb + 1);
        *o++ = static_cast<uint8_t>(type);
        for (size_t i = 0; i < rb; i++) {
            const uint8_t pred = type == 1 ? (i ? r[i - 1] : 0) : type == 2 ? (up ? up[i] : 0) : 0;
            o[i] = static_cast<uint8_t>(r[i] - pred);
        }
    }
    uLongf zn = compressBound(static_cast<uLong>(f.size()));
    std::vector<uint8_t> z(zn);
    if (compress2(z.data(), &zn, f.data(), static_cast<uLong>(f.size()), zlevel) != Z_OK) return {};
    z.resize(zn);
    return z;
}
}  // namespace detail

// the PNG file's bytes; empty on a bad argument (size, bits) or a zlib failure
inline std::string encode(const uint8_t* cells, int w, int h, int bits, Filter filter, int zlevel) {
    if (!cells || w <= 0 || h <= 0 || w > 16384 || h > 16384 || (bits != 1 && bits != 2 && bits != 4 && bits != 8))
        return {};
    const size_t rb = (static_cast<size_t>(w) * bits + 7) / 8;
    std::vector<uint8_t> rows(rb * h, 0);
    for (int y = 0; y < h; y++) {
        uint8_t* r = rows.data() + static_cast<size_t>(y) * rb;
        const uint8_t* c = cells + static_cast<size_t>(y) * w;
        if (bits == 8) {
            for (int x = 0; x < w; x++) r[x] = c[x];
            continue;
        }
        for (int x = 0; x < w; x++) {
            const size_t bit = static_cast<size_t>(x) * bits;
            r[bit >> 3] |= static_cast<uint8_t>(level(c[x], bits) << (8 - bits - (bit & 7)));
        }
    }
    std::vector<uint8_t> z;
    for (int t = 0; t <= 2; t++) {
        if (filter != Filter::Best && t != static_cast<int>(filter)) continue;
        std::vector<uint8_t> zt = detail::idat(rows, rb, h, t, zlevel);
        if (zt.empty()) return {};
        if (z.empty() || zt.size() < z.size()) z = std::move(zt);
    }
    if (z.empty()) return {};
    std::string o("\x89PNG\r\n\x1a\n", 8);
    uint8_t ihdr[13] = {static_cast<uint8_t>(w >> 24), static_cast<uint8_t>(w >> 16), static_cast<uint8_t>(w >> 8),
                        static_cast<uint8_t>(w), static_cast<uint8_t>(h >> 24), static_cast<uint8_t>(h >> 16),
                        static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h), static_cast<uint8_t>(bits),
                        0 /* greyscale */, 0 /* deflate */, 0 /* adaptive filtering */, 0 /* no interlace */};
    detail::chunk(o, "IHDR", ihdr, sizeof ihdr);
    detail::chunk(o, "IDAT", z.data(), z.size());
    detail::chunk(o, "IEND", nullptr, 0);
    return o;
}

}  // namespace pnggray
