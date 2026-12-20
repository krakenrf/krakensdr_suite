// A streaming reader of OpenStreetMap extracts (.osm.pbf): include/osm_pbf.hpp,
// docs/dev/nav-road-file.md. Written from the format's description.

#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#define _FILE_OFFSET_BITS 64   // 64-bit file offsets on 32-bit Linux (armv7l) too
#endif

#include "osm_pbf.hpp"

#include <cerrno>
#include <cstring>

#include <zlib.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace osmpbf {
namespace {

constexpr const char* DAMAGED = "The extract is damaged or cut short - download it again.";

[[noreturn]] void damaged(const char* s = DAMAGED) { throw Damaged(s); }

int seek64(std::FILE* f, int64_t pos) {
#ifdef _WIN32
    return _fseeki64(f, pos, SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(pos), SEEK_SET);
#endif
}

int64_t tell_end(std::FILE* f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return -1;
    return _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0) return -1;
    return static_cast<int64_t>(ftello(f));
#endif
}

bool eq(std::string_view a, const char* b) { return a == std::string_view(b); }

// A feature name for a sentence: printable ASCII only, at most 40 characters
std::string printable(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (out.size() >= 40) break;
        if (c >= 0x20 && c < 0x7f) out += c;
    }
    return out;
}

}   // namespace

// ---- Pb ----

uint64_t Pb::varint() {
    uint64_t v = 0;
    for (int i = 0; i < 10; i++) {
        if (p >= e) damaged();
        const uint8_t b = *p++;
        if (i == 9 && b > 1) damaged();   // more than 64 bits
        v |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) return v;
    }
    damaged();   // an 11th byte
}

bool Pb::next(uint32_t* field, uint32_t* wire, uint64_t* v, Pb* sub) {
    if (p >= e) return false;
    const uint64_t k = varint();
    *field = static_cast<uint32_t>(k >> 3);
    *wire = static_cast<uint32_t>(k & 7);
    if ((k >> 3) == 0 || (k >> 3) > 0x1fffffff) damaged();
    switch (*wire) {
        case 0:
            *v = varint();
            break;
        case 1:
            if (size() < 8) damaged();
            p += 8;
            break;
        case 5:
            if (size() < 4) damaged();
            p += 4;
            break;
        case 2: {
            const uint64_t n = varint();
            if (n > size()) damaged();
            *sub = Pb(p, p + n);
            p += n;
            break;
        }
        default:
            damaged();
    }
    return true;
}

// ---- Bytes ----

uint8_t* Bytes::reserve(size_t n) {
    if (n > cap_) {
        size_t c = cap_ ? cap_ : 64 * 1024;
        while (c < n) c *= 2;
        if (c > BLOB_RAW_MAX && n <= BLOB_RAW_MAX) c = BLOB_RAW_MAX;
        buf_.reset();   // the old one first: never both at once
        cap_ = 0;
        buf_.reset(new uint8_t[c]);   // not zeroed: untouched pages cost nothing
        cap_ = c;
    }
    size_ = n;
    return buf_.get();
}

// ---- File ----

void File::open(const std::string& path) {
    close();
#ifdef _WIN32
    const int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w(wn > 0 ? static_cast<size_t>(wn) : 1u, L'\0');
    if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], wn);
    f_ = _wfopen(w.c_str(), L"rb");
#else
    f_ = std::fopen(path.c_str(), "rb");
#endif
    if (!f_) throw ReadError(std::string("can't open the extract: ") + std::strerror(errno));
    std::setvbuf(f_, nullptr, _IONBF, 0);   // reads are large or few: no stdio buffer
    size_ = tell_end(f_);
    at_ = -1;
    if (size_ < 0) {
        close();
        throw ReadError("can't read the extract's size");
    }
}

void File::close() {
    if (f_) std::fclose(f_);
    f_ = nullptr;
    size_ = 0;
    at_ = -1;
}

void File::read_exact(int64_t pos, void* dst, size_t n) {
    if (pos < 0 || pos > size_ || static_cast<uint64_t>(size_ - pos) < n) damaged();
    if (at_ != pos) {
        if (seek64(f_, pos) != 0) throw ReadError(std::string("can't read the extract: ") + std::strerror(errno));
        at_ = pos;
    }
    const size_t got = std::fread(dst, 1, n, f_);
    if (got != n) {
        at_ = -1;
        if (std::ferror(f_)) throw ReadError(std::string("can't read the extract: ") + std::strerror(errno));
        damaged();   // shorter than its size said: cut while we read
    }
    at_ = pos + static_cast<int64_t>(n);
}

bool File::blob_at(int64_t pos, BlobRef* out) {
    if (pos == size_) return false;
    uint8_t l4[4];
    if (size_ - pos < 4) damaged();
    read_exact(pos, l4, 4);
    const uint32_t hl = static_cast<uint32_t>(l4[0]) << 24 | static_cast<uint32_t>(l4[1]) << 16 |
                        static_cast<uint32_t>(l4[2]) << 8 | l4[3];
    if (hl == 0 || hl > BLOB_HEADER_MAX) damaged();
    uint8_t hdr[BLOB_HEADER_MAX];
    read_exact(pos + 4, hdr, hl);
    Pb h(hdr, hdr + hl);
    uint32_t fld, wire;
    uint64_t v = 0;
    Pb s;
    std::string_view type;
    bool have_type = false, have_size = false;
    uint64_t datasize = 0;
    while (h.next(&fld, &wire, &v, &s)) {
        if (fld == 1 && wire == 2) {
            type = std::string_view(reinterpret_cast<const char*>(s.p), s.size());
            have_type = true;
        } else if (fld == 3 && wire == 0) {
            datasize = v;
            have_size = true;
        }
    }
    if (!have_type || !have_size) damaged();
    if (datasize > BLOB_RAW_MAX) damaged();
    out->header_pos = pos;
    out->data_pos = pos + 4 + hl;
    out->data_size = static_cast<uint32_t>(datasize);
    if (out->data_pos > size_ || static_cast<uint64_t>(size_ - out->data_pos) < datasize) damaged();
    if (eq(type, "OSMHeader")) out->is_header = true;
    else if (eq(type, "OSMData")) out->is_header = false;
    else damaged("This is not an OSM extract (.osm.pbf).");
    return true;
}

void File::read_blob(const BlobRef& ref, Bytes* out) {
    // The Blob message's fields, read from the file a few bytes at a time:
    // raw_size, and where the data is (raw or zlib_data)
    const int64_t end = ref.data_pos + ref.data_size;
    int64_t pos = ref.data_pos;
    uint64_t raw_size = 0;
    bool have_raw_size = false;
    int kind = 0;   // 1 raw, 3 zlib
    int64_t data_at = 0;
    uint64_t data_len = 0;
    while (pos < end) {
        uint8_t b[20];
        const size_t n = static_cast<size_t>(end - pos < 20 ? end - pos : 20);
        read_exact(pos, b, n);
        Pb p(b, b + n);
        const uint64_t k = p.varint();
        const uint32_t fld = static_cast<uint32_t>(k >> 3), wire = static_cast<uint32_t>(k & 7);
        if (fld == 0) damaged();
        if (wire == 0) {
            const uint64_t v = p.varint();
            if (fld == 2) {
                raw_size = v;
                have_raw_size = true;
            }
            pos += p.p - b;
        } else if (wire == 2) {
            const uint64_t len = p.varint();
            const int64_t at = pos + (p.p - b);
            if (len > static_cast<uint64_t>(end - at)) damaged();
            if (fld == 1 || fld == 3) {
                if (kind != 0) damaged();   // two data fields
                kind = static_cast<int>(fld);
                data_at = at;
                data_len = len;
            } else if (fld == 4) {
                damaged("Compressed with lzma: not supported - get the extract from Geofabrik.");
            } else if (fld == 5) {
                damaged("Compressed with bzip2: not supported - get the extract from Geofabrik.");
            } else if (fld == 6) {
                damaged("Compressed with lz4: not supported - get the extract from Geofabrik.");
            } else if (fld == 7) {
                damaged("Compressed with zstd: not supported - get the extract from Geofabrik.");
            }
            pos = at + static_cast<int64_t>(len);
        } else if (wire == 1) {
            pos += (p.p - b) + 8;
        } else if (wire == 5) {
            pos += (p.p - b) + 4;
        } else {
            damaged();
        }
        if (pos > end) damaged();
    }
    if (kind == 0) damaged();
    if (kind == 1) {
        if (data_len > BLOB_RAW_MAX) damaged();
        if (have_raw_size && raw_size != data_len) damaged();
        uint8_t* dst = out->reserve(static_cast<size_t>(data_len));
        if (data_len) read_exact(data_at, dst, static_cast<size_t>(data_len));
        return;
    }
    // zlib: exactly raw_size bytes out
    if (!have_raw_size || raw_size == 0 || raw_size > BLOB_RAW_MAX) damaged();
    uint8_t* dst = out->reserve(static_cast<size_t>(raw_size));
    constexpr size_t CHUNK = 64 * 1024;
    uint8_t* in = zin_.reserve(CHUNK);
    z_stream z;
    std::memset(&z, 0, sizeof z);
    if (inflateInit(&z) != Z_OK) throw ReadError("zlib failed to start");
    struct End {
        z_stream* z;
        ~End() { inflateEnd(z); }
    } end_guard{&z};
    z.next_out = dst;
    z.avail_out = static_cast<uInt>(raw_size);
    int64_t at = data_at;
    uint64_t left = data_len;
    int rc = Z_OK;
    // one byte past raw_size: a stream that goes on writes there and is
    // refused. It outlives the loop: zlib keeps z.next_out between calls.
    uint8_t extra = 0;
    while (rc != Z_STREAM_END) {
        if (z.avail_in == 0) {
            if (left == 0) damaged();   // the stream is cut
            const size_t n = static_cast<size_t>(left < CHUNK ? left : CHUNK);
            read_exact(at, in, n);
            at += static_cast<int64_t>(n);
            left -= n;
            z.next_in = in;
            z.avail_in = static_cast<uInt>(n);
        }
        if (z.avail_out == 0) {
            // raw_size is full but the stream goes on: raw_size lied
            z.next_out = &extra;
            z.avail_out = 1;
            rc = inflate(&z, Z_NO_FLUSH);
            if (z.avail_out == 0) damaged();
            if (rc == Z_STREAM_END) break;
            if (rc != Z_OK && rc != Z_BUF_ERROR) damaged();
            continue;
        }
        rc = inflate(&z, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) damaged();
        if (rc == Z_BUF_ERROR && z.avail_in != 0 && z.avail_out != 0) damaged();
        if (z.total_out > raw_size) damaged();   // into `extra`: longer than raw_size said
    }
    if (z.total_out != raw_size) damaged();   // shorter than raw_size said
}

// ---- header ----

Header parse_header(const uint8_t* data, size_t n) {
    Header h;
    Pb m(data, data + n);
    uint32_t fld, wire;
    uint64_t v = 0;
    Pb s;
    while (m.next(&fld, &wire, &v, &s)) {
        if ((fld == 4 || fld == 5) && wire == 2) {
            // rule I9: ways that carry their own positions leave the nodes
            // out - the roads would be cut to crumbs
            const std::string_view f(reinterpret_cast<const char*>(s.p), s.size());
            if (f == "LocationsOnWays")
                throw Damaged("This extract has no separate node positions - use a plain .osm.pbf.");
        }
        if (fld == 4 && wire == 2) {
            const std::string_view f(reinterpret_cast<const char*>(s.p), s.size());
            if (f != "OsmSchema-V0.6" && f != "DenseNodes")
                throw Damaged("The extract needs \"" + printable(f) + "\", which is not supported - get it from Geofabrik.");
        } else if (fld == 5 && wire == 2) {
            const std::string_view f(reinterpret_cast<const char*>(s.p), s.size());
            if (f == "Sort.Type_then_ID") h.sorted = true;
        } else if (fld == 32 && wire == 0) {
            const int64_t t = static_cast<int64_t>(v);
            h.osm_time_s = (t > 0 && t < 32503680000LL) ? t : 0;   // before the year 3000
        }
    }
    return h;
}

// ---- Block ----

void Block::parse(const uint8_t* data, size_t n) {
    data_ = data;
    n_ = n;
    strtab_ = Pb();
    nstr_ = 0;
    ngroups_ = 0;
    granularity_ = 100;
    lat_off_ = lon_off_ = 0;
    has_nodes_ = has_ways_ = has_relations_ = false;
    Pb m(data, data + n);
    uint32_t fld, wire;
    uint64_t v = 0;
    Pb s;
    bool have_strtab = false;
    while (m.next(&fld, &wire, &v, &s)) {
        if (fld == 1 && wire == 2) {
            strtab_ = s;
            have_strtab = true;
        } else if (fld == 2 && wire == 2) {
            if (ngroups_ >= MAX_GROUPS) damaged();
            groups_[ngroups_++] = s;
        } else if (fld == 17 && wire == 0) {
            const int64_t g = static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(v)));
            if (g <= 0 || v > 0x7fffffffu) damaged();
            granularity_ = g;
        } else if (fld == 19 && wire == 0) {
            lat_off_ = static_cast<int64_t>(v);
        } else if (fld == 20 && wire == 0) {
            lon_off_ = static_cast<int64_t>(v);
        }
    }
    if (!have_strtab) damaged();
    // the string table's index: count, then the offset of each entry
    uint32_t count = 0;
    {
        Pb t = strtab_, sub;
        while (t.next(&fld, &wire, &v, &sub)) {
            if (fld == 1 && wire == 2) {
                if (++count > STRINGS_MAX) damaged("The extract is damaged (a block has too many strings).");
            }
        }
    }
    if (count > str_cap_) {
        str_off_.reset();
        str_cap_ = 0;
        uint32_t c = 4096;
        while (c < count) c *= 2;
        str_off_.reset(new uint32_t[c]);
        str_cap_ = c;
    }
    {
        // the same walk, keeping where each entry's length varint starts
        Pb t = strtab_;
        while (t.more()) {
            const uint8_t* keyp = t.p;
            const uint64_t k = t.varint();
            if (k == ((1u << 3) | 2u)) {
                if (nstr_ >= count) damaged();
                str_off_[nstr_++] = static_cast<uint32_t>(t.p - data_);
                const uint64_t len = t.varint();
                if (len > t.size()) damaged();
                t.p += len;
            } else {
                t.p = keyp;   // any other field: the generic walk skips it
                Pb sub;
                t.next(&fld, &wire, &v, &sub);
            }
        }
        if (nstr_ != count) damaged();
    }
    // which kinds the groups hold
    for (uint32_t g = 0; g < ngroups_; g++) {
        Pb gp = groups_[g], sub;
        while (gp.next(&fld, &wire, &v, &sub)) {
            if (fld == 1 || fld == 2) has_nodes_ = true;
            else if (fld == 3) has_ways_ = true;
            else if (fld == 4) has_relations_ = true;
        }
    }
}

std::string_view Block::str(uint64_t i) const {
    if (i >= nstr_) damaged("The extract is damaged (a string index is out of range).");
    Pb p(data_ + str_off_[i], data_ + n_);
    const uint64_t len = p.varint();
    if (len > p.size()) damaged();
    return std::string_view(reinterpret_cast<const char*>(p.p), static_cast<size_t>(len));
}

int32_t Block::coord(int64_t offset, int64_t v, bool lat) const {
    // nanodegrees = offset + granularity * v, checked; then 1e-7 degrees, rounded
    int64_t prod, nano;
    if (__builtin_mul_overflow(granularity_, v, &prod) || __builtin_add_overflow(offset, prod, &nano))
        damaged("The extract is damaged (a node's position is out of range).");
    int64_t q = nano / 100, r = nano % 100;
    if (r >= 50) q++;
    else if (r <= -50) q--;
    const int64_t lim = lat ? 900000000LL : 1800000000LL;
    if (q < -lim || q > lim) damaged("The extract is damaged (a node's position is out of range).");
    return static_cast<int32_t>(q);
}

void Block::read_node(Pb m, Node* n) const {
    n->tags = Tags();
    n->tags.b_ = this;
    int64_t la = 0, lo = 0;
    bool have_lat = false, have_lon = false;
    uint32_t f2, w2;
    uint64_t v2 = 0;
    Pb s;
    while (m.next(&f2, &w2, &v2, &s)) {
        if (f2 == 1 && w2 == 0) n->id = static_cast<int64_t>(v2 >> 1) ^ -static_cast<int64_t>(v2 & 1);
        else if (f2 == 2 && w2 == 2) n->tags.keys_ = s;
        else if (f2 == 3 && w2 == 2) n->tags.vals_ = s;
        else if (f2 == 8 && w2 == 0) {
            la = static_cast<int64_t>(v2 >> 1) ^ -static_cast<int64_t>(v2 & 1);
            have_lat = true;
        } else if (f2 == 9 && w2 == 0) {
            lo = static_cast<int64_t>(v2 >> 1) ^ -static_cast<int64_t>(v2 & 1);
            have_lon = true;
        }
    }
    if (!have_lat || !have_lon) damaged();
    n->lat_e7 = coord(lat_off_, la, true);
    n->lon_e7 = coord(lon_off_, lo, false);
}

}   // namespace osmpbf
