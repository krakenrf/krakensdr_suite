#pragma once

// A streaming reader of OpenStreetMap extracts (.osm.pbf), written here from
// the format's description (the OSM wiki's "PBF Format" page): a file is a
// list of blobs, each a 4-byte big-endian length, a BlobHeader message and a
// Blob message; the first blob is an OSMHeader, the others OSMData blocks
// (PrimitiveBlock: a string table and groups of nodes, dense nodes, ways or
// relations). zlib only. docs/dev/nav-road-file.md.
//
// The file is somebody else's (rule I8 of docs/dev/navigation.md): every
// length, count, index and offset taken from it is checked before use. A
// file that breaks the format, or a limit below, throws Damaged with a
// sentence for the user; a failing read of the file throws ReadError.
//
// Memory: one blob's decompressed bytes (at most BLOB_RAW_MAX) and the
// string table's index of the block being read (at most STRINGS_MAX
// entries); nothing grows with the file.

#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace osmpbf {

inline constexpr uint32_t BLOB_HEADER_MAX = 64 * 1024;          // the format's limit
inline constexpr uint32_t BLOB_RAW_MAX = 32 * 1024 * 1024;      // the format's limit
inline constexpr uint32_t STRINGS_MAX = 1u << 21;               // strings of one block (real blocks: < 100,000)

// Not a readable extract: what() is a short sentence for the user.
class Damaged : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
// The file could not be read (the disk, not the content).
class ReadError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Protocol-buffer reading over [p, e). Every call checks the bounds and
// throws Damaged past them.
struct Pb {
    const uint8_t* p = nullptr;
    const uint8_t* e = nullptr;
    Pb() = default;
    Pb(const uint8_t* b, const uint8_t* end) : p(b), e(end) {}
    bool more() const { return p < e; }
    size_t size() const { return static_cast<size_t>(e - p); }
    uint64_t varint();                 // at most 10 bytes, the 10th at most 1
    int64_t svarint() {                // zigzag
        const uint64_t v = varint();
        return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1);
    }
    // The next field: false at the end. wire 0 -> *v; wire 2 -> *sub; wire 1 / 5
    // skipped. Other wire types (3, 4, 6, 7: groups, unknown) throw.
    bool next(uint32_t* field, uint32_t* wire, uint64_t* v, Pb* sub);
};

// One blob's place in the file.
struct BlobRef {
    int64_t header_pos = 0;   // where its 4-byte length is
    int64_t data_pos = 0;     // where its Blob message starts
    uint32_t data_size = 0;   // the Blob message's bytes
    bool is_header = false;   // OSMHeader (else OSMData)
    int64_t next_pos() const { return data_pos + data_size; }
};

// A buffer that grows to the largest blob read and is never filled with
// zeroes first (its untouched pages cost no memory).
class Bytes {
public:
    uint8_t* reserve(size_t n);
    uint8_t* data() const { return buf_.get(); }
    size_t size() const { return size_; }
    void set_size(size_t n) { size_ = n; }
    size_t capacity() const { return cap_; }

private:
    std::unique_ptr<uint8_t[]> buf_;
    size_t cap_ = 0;
    size_t size_ = 0;
};

// The extract on disk: blob headers and blobs, by position.
class File {
public:
    File() = default;
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { close(); }
    void open(const std::string& path);   // throws ReadError
    void close();
    int64_t size() const { return size_; }
    // The blob whose header starts at `pos`: false at the end of the file
    // (pos == size). Throws Damaged for a cut or bad header.
    bool blob_at(int64_t pos, BlobRef* out);
    // Reads and decompresses a blob (raw or zlib_data); `out` holds its
    // raw_size bytes after. Other compressions are refused by name.
    void read_blob(const BlobRef& ref, Bytes* out);

private:
    void read_exact(int64_t pos, void* dst, size_t n);   // throws Damaged past the end
    std::FILE* f_ = nullptr;
    int64_t size_ = 0;
    int64_t at_ = -1;   // the file position, -1 = unknown
    Bytes zin_;         // compressed input chunks
};

// The OSMHeader block's values the importer uses.
struct Header {
    bool sorted = false;      // optional feature "Sort.Type_then_ID"
    int64_t osm_time_s = 0;   // osmosis_replication_timestamp, 0 = not said
};
// Parses an OSMHeader block. Throws Damaged for a required feature this
// reader does not have ("HistoricalInformation", ...), and for
// "LocationsOnWays" required or optional: such a file has no node positions
// for its roads (rule I9).
Header parse_header(const uint8_t* data, size_t n);

struct Tag {
    std::string_view k, v;
};

// Tags of one element, read in place: k / v index the block's string table.
class Tags {
public:
    // walks the tags; f(Tag) for each
    template <class F>
    void each(F&& f) const;
    bool empty() const { return !keys_.more() && kv_.p == nullptr; }

private:
    friend class Block;
    const class Block* b_ = nullptr;
    Pb keys_, vals_;   // plain: two packed lists
    Pb kv_;            // dense: the node's part of keys_vals, ending at a 0
};

// A way: its id, tags and node references.
struct Way {
    int64_t id = 0;
    Tags tags;
    Pb refs;   // packed sint64, delta coded: use RefIter
};

// a + b of the file's delta-coded values, wrapping (rule I8: no signed
// overflow - a sum past 2^63 is a damaged file's, and its wrapped value is
// checked like any other)
inline int64_t wrap_add(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}

struct RefIter {
    Pb p;
    int64_t id = 0;
    bool next(int64_t* out) {
        if (!p.more()) return false;
        id = wrap_add(id, p.svarint());
        *out = id;
        return true;
    }
};

struct Member {
    int64_t id;
    int type;   // 0 node, 1 way, 2 relation
    std::string_view role;
};

struct Relation {
    int64_t id = 0;
    Tags tags;
    Pb roles, memids, types;   // use for_each_member
};

struct Node {
    int64_t id = 0;
    int32_t lat_e7 = 0, lon_e7 = 0;   // 1e-7 degrees
    Tags tags;
};

// One PrimitiveBlock.
class Block {
public:
    // Parses the block's frame: the string table's index, granularity and
    // offsets, the groups. Throws Damaged.
    void parse(const uint8_t* data, size_t n);
    bool has_nodes() const { return has_nodes_; }
    bool has_ways() const { return has_ways_; }
    bool has_relations() const { return has_relations_; }
    std::string_view str(uint64_t i) const;   // throws Damaged out of range

    // f(const Way&) for each way, in order
    template <class F>
    void ways(F&& f) const;
    // f(const Node&) for each node (plain and dense), in order
    template <class F>
    void nodes(F&& f) const;
    // f(const Relation&) for each relation
    template <class F>
    void relations(F&& f) const;
    // f(const Member&) for each member of r; members past the lists' common
    // length are a damaged block
    template <class F>
    void members(const Relation& r, F&& f) const;

private:
    friend class Tags;
    int32_t coord(int64_t offset, int64_t v, bool lat) const;
    void read_node(Pb m, Node* n) const;
    template <class F>
    void dense(Pb m, F&& f) const;

    const uint8_t* data_ = nullptr;
    size_t n_ = 0;
    Pb strtab_;
    std::unique_ptr<uint32_t[]> str_off_;   // each string's offset from data_ (of its length varint)
    uint32_t nstr_ = 0;
    uint32_t str_cap_ = 0;
    static constexpr uint32_t MAX_GROUPS = 4096;
    Pb groups_[MAX_GROUPS];
    uint32_t ngroups_ = 0;
    int64_t granularity_ = 100, lat_off_ = 0, lon_off_ = 0;
    bool has_nodes_ = false, has_ways_ = false, has_relations_ = false;
};

// ---- inline parts ----

template <class F>
void Tags::each(F&& f) const {
    if (kv_.p) {   // dense: k v k v ... up to the 0 (or the list's end)
        Pb kv = kv_;
        while (kv.more()) {
            const uint64_t k = kv.varint();
            if (k == 0) break;
            if (!kv.more()) throw Damaged("The extract is damaged (a node's tags are cut).");
            const uint64_t v = kv.varint();
            f(Tag{b_->str(k), b_->str(v)});
        }
        return;
    }
    Pb k = keys_, v = vals_;
    while (k.more()) {
        if (!v.more()) throw Damaged("The extract is damaged (tag keys and values differ in number).");
        const uint64_t ki = k.varint(), vi = v.varint();
        f(Tag{b_->str(ki), b_->str(vi)});
    }
    if (v.more()) throw Damaged("The extract is damaged (tag keys and values differ in number).");
}

template <class F>
void Block::ways(F&& f) const {
    for (uint32_t g = 0; g < ngroups_; g++) {
        Pb gp = groups_[g];
        uint32_t fld, wire;
        uint64_t v;
        Pb sub;
        while (gp.next(&fld, &wire, &v, &sub)) {
            if (fld != 3 || wire != 2) continue;
            Way w;
            w.tags.b_ = this;
            Pb m = sub, s;
            uint32_t f2, w2;
            uint64_t v2;
            while (m.next(&f2, &w2, &v2, &s)) {
                if (f2 == 1 && w2 == 0) w.id = static_cast<int64_t>(v2);
                else if (f2 == 2 && w2 == 2) w.tags.keys_ = s;
                else if (f2 == 3 && w2 == 2) w.tags.vals_ = s;
                else if (f2 == 8 && w2 == 2) w.refs = s;
            }
            f(static_cast<const Way&>(w));
        }
    }
}

template <class F>
void Block::relations(F&& f) const {
    for (uint32_t g = 0; g < ngroups_; g++) {
        Pb gp = groups_[g];
        uint32_t fld, wire;
        uint64_t v;
        Pb sub;
        while (gp.next(&fld, &wire, &v, &sub)) {
            if (fld != 4 || wire != 2) continue;
            Relation r;
            r.tags.b_ = this;
            Pb m = sub, s;
            uint32_t f2, w2;
            uint64_t v2;
            while (m.next(&f2, &w2, &v2, &s)) {
                if (f2 == 1 && w2 == 0) r.id = static_cast<int64_t>(v2);
                else if (f2 == 2 && w2 == 2) r.tags.keys_ = s;
                else if (f2 == 3 && w2 == 2) r.tags.vals_ = s;
                else if (f2 == 8 && w2 == 2) r.roles = s;
                else if (f2 == 9 && w2 == 2) r.memids = s;
                else if (f2 == 10 && w2 == 2) r.types = s;
            }
            f(static_cast<const Relation&>(r));
        }
    }
}

template <class F>
void Block::members(const Relation& r, F&& f) const {
    Pb roles = r.roles, ids = r.memids, types = r.types;
    int64_t id = 0;
    while (roles.more() || ids.more() || types.more()) {
        if (!roles.more() || !ids.more() || !types.more())
            throw Damaged("The extract is damaged (a relation's member lists differ in length).");
        const uint64_t role = roles.varint();
        id = wrap_add(id, ids.svarint());
        const uint64_t t = types.varint();
        f(Member{id, t <= 2 ? static_cast<int>(t) : -1, str(role)});
    }
}

template <class F>
void Block::dense(Pb m, F&& f) const {
    Pb ids, lats, lons, kv;
    uint32_t f2, w2;
    uint64_t v2;
    Pb s;
    while (m.next(&f2, &w2, &v2, &s)) {
        if (w2 != 2) continue;
        if (f2 == 1) ids = s;
        else if (f2 == 8) lats = s;
        else if (f2 == 9) lons = s;
        else if (f2 == 10) kv = s;
    }
    int64_t id = 0, la = 0, lo = 0;
    Node n;
    n.tags.b_ = this;
    while (ids.more() || lats.more() || lons.more()) {
        if (!ids.more() || !lats.more() || !lons.more())
            throw Damaged("The extract is damaged (a dense node list's parts differ in length).");
        id = wrap_add(id, ids.svarint());
        la = wrap_add(la, lats.svarint());
        lo = wrap_add(lo, lons.svarint());
        n.id = id;
        n.lat_e7 = coord(lat_off_, la, true);
        n.lon_e7 = coord(lon_off_, lo, false);
        n.tags.kv_ = Pb();
        if (kv.more()) {
            // this node's tags: from here to its 0 (none: the 0 at once)
            const Pb start = kv;
            bool any = false;
            while (kv.more()) {
                const uint64_t k = kv.varint();
                if (k == 0) break;
                if (!kv.more()) throw Damaged("The extract is damaged (a node's tags are cut).");
                kv.varint();
                any = true;
            }
            if (any) n.tags.kv_ = start;
        }
        f(static_cast<const Node&>(n));
    }
}

template <class F>
void Block::nodes(F&& f) const {
    for (uint32_t g = 0; g < ngroups_; g++) {
        Pb gp = groups_[g];
        uint32_t fld, wire;
        uint64_t v;
        Pb sub;
        while (gp.next(&fld, &wire, &v, &sub)) {
            if (wire != 2) continue;
            if (fld == 1) {
                Node n;
                read_node(sub, &n);
                f(static_cast<const Node&>(n));
            } else if (fld == 2) {
                dense(sub, f);
            }
        }
    }
}

}   // namespace osmpbf
