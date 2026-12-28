#pragma once

// A road file (roads/<id>.kroads), read in place through a memory mapping:
// the graph a router searches, its shapes, names and turn restrictions.
// docs/dev/navigation.md rules F1 - F9 (the contract), docs/dev/nav-road-file.md
// (the layout byte by byte, the tag rules that decide what is in it).
//
// Words
//   node    a graph node: a crossing or meeting of roads, a dead end, a
//           barrier, a node with a flag below, the via node of a turn
//           restriction, or the end of an OSM way. Ids 0 .. nodes()-1, in
//           the order of a Hilbert curve over their positions (neighbours on
//           the ground are near each other in the file).
//   piece   one stretch of road between two nodes, with its shape stored
//           once: from node a to node b. Ids 0 .. pieces()-1. A piece may run
//           from a node back to itself (a roundabout drawn as one ring); two
//           pieces may join the same two nodes. A piece is the identity that
//           is equal for the two directions of a road.
//   edge    one direction of a piece: edge id = piece * 2 + dir, dir 0 from a
//           to b, dir 1 from b to a. twin(e) = e ^ 1 is the other direction
//           of the same piece. An edge exists only if traffic may go that way
//           (a one-way road has one of the two); edge_exists() tells. Ids are
//           below edge_id_limit() = 2 * pieces(): size per-edge arrays by it.
//
// Units: positions in 1e-7 degrees (int32, exactly as OSM has them; the
// shape too), lengths in centimetres (uint32), distances of queries in
// metres (double). Lengths are geodesic on the WGS84 ellipsoid (segment_m()),
// summed over the shape's straight segments, rounded once per piece.
//
// Failure: the file is somebody else's (rule F4). open() checks the
// preamble (rule F3) and the section table; every later call checks each
// index and offset it takes from the file and fails (false, -1, an empty
// string) instead of reading outside the mapping. A call that fails on a
// node or piece means that part of the file is damaged: treat the node as a
// dead end. Never a crash, never a hang.
//
// Threads: open() and close() must not run while any other call runs. All
// other calls are const, keep no state between calls and may run from any
// number of threads at once. Everything returned by pointer or string_view
// stays valid until close() (or the object's end).

#include "roads_preamble.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace roads {

inline constexpr uint32_t NO_NODE = 0xFFFFFFFFu;
inline constexpr uint32_t NO_EDGE = 0xFFFFFFFFu;

// The format's own bounds (rule F4): a call that finds more fails before it
// allocates or loops by a size taken from the file.
inline constexpr uint32_t SHAPE_MAX_POINTS = 2000;   // an edge's shape, ends included: an OSM way's most
inline constexpr uint32_t SHAPE_MAX_BYTES = (SHAPE_MAX_POINTS - 2) * 10;   // its inner points: two varints of at most 5 bytes each
inline constexpr uint32_t STR_MAX_BYTES = 255;       // a string (the importer cuts longer ones)
inline constexpr uint32_t NODE_MAX_LIST = 4096;      // piece ends / restrictions at one node (New Zealand: 11 / 8)

// Attr::road_class. A link (motorway_link ...) has its road's class and the
// flag LINK.
enum RoadClass : uint8_t {
    CLASS_MOTORWAY = 1,
    CLASS_TRUNK = 2,
    CLASS_PRIMARY = 3,
    CLASS_SECONDARY = 4,
    CLASS_TERTIARY = 5,
    CLASS_UNCLASSIFIED = 6,
    CLASS_RESIDENTIAL = 7,
    CLASS_LIVING_STREET = 8,
    CLASS_SERVICE = 9,
    CLASS_ROAD = 10,   // highway=road: of unknown kind
    CLASS_TRACK = 11,
    CLASS_FERRY = 12,  // route=ferry (also has the flag FERRY)
};

// Attr::flags
enum WayFlag : uint16_t {
    WAY_ROUNDABOUT = 1u << 0,   // junction=roundabout or circular
    WAY_LINK = 1u << 1,         // highway=*_link
    WAY_FERRY = 1u << 2,
    WAY_TOLL = 1u << 3,
    WAY_TUNNEL = 1u << 4,
    WAY_BRIDGE = 1u << 5,
    WAY_UNPAVED = 1u << 6,      // from surface / tracktype
    WAY_RESTRICTED = 1u << 7,   // private, destination, ... : a route may begin or end here, never pass through
    WAY_SPEED_NONE = 1u << 8,   // maxspeed=none (maxspeed_kmh is then 0)
};

// node_flags()
enum NodeFlag : uint8_t {
    NODE_BARRIER = 1u << 0,          // a barrier a car cannot pass: the node has one piece; roads do not connect through it
    NODE_GATE = 1u << 1,             // a gate or lift gate a car may pass
    NODE_SIGNALS = 1u << 2,          // highway=traffic_signals
    NODE_STOP = 1u << 3,             // highway=stop
    NODE_GIVE_WAY = 1u << 4,         // highway=give_way
    NODE_MINI_ROUNDABOUT = 1u << 5,  // highway=mini_roundabout
    NODE_JUNCTION = 1u << 6,         // highway=motorway_junction: node_exit() has its ref / name
    NODE_RESTRICTIONS = 1u << 7,     // restrictions() has entries for this node
};

// Restriction::type
enum RestrictionType : uint8_t {
    TURN_LEFT = 1,
    TURN_RIGHT = 2,
    TURN_STRAIGHT_ON = 3,
    TURN_U_TURN = 4,
    TURN_ENTRY = 5,   // no_entry: from edges, one to edge
    TURN_EXIT = 6,    // no_exit: one from edge, to edges
};

struct Pos {
    int32_t lat_e7 = 0, lon_e7 = 0;   // 1e-7 degrees
};

// A road's attributes, shared by every piece of the OSM way it came from
// (attr ids 0 .. attrs()-1).
struct Attr {
    uint8_t road_class = 0;      // RoadClass
    int16_t maxspeed_kmh = -1;   // as tagged; -1 not tagged or not readable; 0 with WAY_SPEED_NONE
    uint16_t flags = 0;          // WayFlag
    uint32_t name = 0;           // string ids (str()); 0 = none
    uint32_t ref = 0;
    uint32_t destination = 0;      // links only: destination
    uint32_t destination_ref = 0;  // links only: destination:ref
};

// One edge as seen from a node (out_edges / in_edges).
struct EdgeRef {
    uint32_t edge;        // the directed edge's id
    uint32_t other;       // out_edges: the node it goes to; in_edges: the node it comes from
    uint32_t length_cm;
    uint32_t attr;        // for attr()
};

// One edge in full.
struct EdgeInfo {
    uint32_t edge = NO_EDGE;
    uint32_t piece = 0;        // edge / 2: equal for both directions
    uint32_t from = NO_NODE, to = NO_NODE;
    uint32_t length_cm = 0;
    uint32_t attr = 0;
    bool twin_exists = false;  // traffic may also go the other way (twin(edge))
};

// A turn restriction at a node: arriving on from_edge (its `to` is the
// node), leaving on to_edge (its `from` is the node).
//   only == false: that turn is forbidden.
//   only == true:  arriving on from_edge, only the to_edges of the `only`
//                  entries with that from_edge are allowed.
struct Restriction {
    uint32_t from_edge = NO_EDGE;
    uint32_t to_edge = NO_EDGE;
    bool only = false;
    uint8_t type = 0;   // RestrictionType
};

// A road position near a point (nearest()).
struct Snap {
    uint32_t piece = 0;
    uint32_t node_a = NO_NODE, node_b = NO_NODE;   // the piece's ends
    uint32_t edge_ab = NO_EDGE;   // the edge from a to b, NO_EDGE if traffic may not go that way
    uint32_t edge_ba = NO_EDGE;   // the edge from b to a, NO_EDGE if ...
    uint32_t length_cm = 0;       // the piece's length
    double along_m = 0;           // from node a along the shape to the point
    double lat = 0, lon = 0;      // the point on the road, degrees
    double distance_m = 0;        // from the query point to it
};

class RoadFile {
public:
    RoadFile() = default;
    RoadFile(const RoadFile&) = delete;
    RoadFile& operator=(const RoadFile&) = delete;
    ~RoadFile() { close(); }

    // Maps and checks a road file. O(1): the preamble (rule F3: false + *why
    // "not a road file", "made by another version - add the extract again",
    // "cut short", "damaged"; "can't be read") and the section table; no
    // pass over the data, nothing allocated that grows with the file. A file
    // open here may not be deleted or replaced on Windows until close().
    bool open(const std::string& path, std::string* why);
    void close();
    bool is_open() const { return base_ != nullptr; }

    const Preamble& preamble() const { return pre_; }
    uint32_t nodes() const { return nodes_; }
    uint32_t pieces() const { return pieces_; }
    uint32_t edge_id_limit() const { return pieces_ * 2; }
    uint32_t attrs() const { return attrs_; }
    uint32_t strings() const { return strings_; }   // ids 0 .. strings()-1; 0 is ""

    static uint32_t twin(uint32_t e) { return e ^ 1u; }
    static uint32_t piece_of(uint32_t e) { return e >> 1; }

    // a node's position: false for a bad id
    bool node_pos(uint32_t n, Pos* out) const {
        if (n >= nodes_) return false;
        out->lat_e7 = static_cast<int32_t>(ld32(node_pos_ + 8ull * n));
        out->lon_e7 = static_cast<int32_t>(ld32(node_pos_ + 8ull * n + 4));
        return true;
    }
    // NodeFlag bits, -1 for a bad id
    int node_flags(uint32_t n) const { return n < nodes_ ? node_flags_[n] : -1; }
    // a motorway junction's exit number and name (string ids, 0 = none):
    // false if the node has none
    bool node_exit(uint32_t n, uint32_t* ref, uint32_t* name) const;

    // f(const EdgeRef&) for each edge leaving node n / arriving at node n.
    // false: a bad id or damaged data at this node, more than NODE_MAX_LIST
    // piece ends included (f may have been called for some edges before:
    // drop what it got, treat the node as a dead end).
    template <class F>
    bool out_edges(uint32_t n, F&& f) const {
        return adj(n, false, f);
    }
    template <class F>
    bool in_edges(uint32_t n, F&& f) const {
        return adj(n, true, f);
    }

    // does edge e exist (traffic may go that way)?
    bool edge_exists(uint32_t e) const {
        uint32_t a, b, len, attr, dirs;
        return piece_raw(e >> 1, &a, &b, &len, &attr, &dirs) && (dirs & (1u << (e & 1u)));
    }
    // edge e in full: false for an edge that does not exist or damaged data
    bool edge(uint32_t e, EdgeInfo* out) const;
    // piece p: its ends, length, attr, and which directions exist (bit 0 a
    // to b, bit 1 b to a)
    bool piece(uint32_t p, uint32_t* a, uint32_t* b, uint32_t* length_cm, uint32_t* attr, uint32_t* dirs) const {
        return piece_raw(p, a, b, length_cm, attr, dirs);
    }
    bool attr(uint32_t a, Attr* out) const;

    // The shape of edge e (or of a piece in direction a -> b with e = p * 2,
    // also when that direction does not exist): its points from the edge's
    // `from` node to its `to` node, both included, at most SHAPE_MAX_POINTS.
    // false (and *pts empty) for a bad id or damaged data.
    bool edge_shape(uint32_t e, std::vector<Pos>* pts) const;

    // The k nearest pieces within radius_m metres of (lat, lon) degrees,
    // nearest first (equal distances: lower piece id first), one Snap each
    // (the piece's nearest point). Exact: the true k nearest by the
    // distance below, not "the nearest in the same cell". k 1 .. 64;
    // radius_m 0 .. 100,000. -1 on bad arguments or damaged data (*out
    // then empty), else the count found.
    // Distance: on the plane tangent at the query point, scaled with the
    // WGS84 ellipsoid's radii of curvature there (shapes are straight in
    // degrees); within 0.1 % of the geodesic distance up to 10 km.
    int nearest(double lat, double lon, double radius_m, int k, std::vector<Snap>* out) const;

    // The nearest point of piece p to (lat, lon) by nearest()'s distance
    // (no radius): what nearest() computes for each piece it looks at.
    bool piece_distance(uint32_t p, double lat, double lon, Snap* out) const;

    // The turn restrictions at node n (empty for most nodes: test
    // NODE_RESTRICTIONS first), sorted by from_edge, to_edge. false for a
    // bad id or damaged data.
    bool restrictions(uint32_t n, std::vector<Restriction>* out) const;

    // A string by id: UTF-8 as tagged in OSM (third-party text: escape it
    // before it goes into HTML), at most STR_MAX_BYTES. "" for 0 and for a
    // bad id.
    std::string_view str(uint32_t id) const;

    // The geodesic length in metres of the straight segment from a to b on
    // the WGS84 ellipsoid (Vincenty's inverse formula; good to well under a
    // millimetre). The one length function: the importer uses it for the
    // stored lengths, nearest() for along_m.
    static double segment_m(Pos a, Pos b);

    // For tools: the mapping (data()[0 .. size()-1]).
    const uint8_t* map_data() const { return base_; }
    uint64_t map_size() const { return size_; }

private:
    static uint32_t ld32(const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        v = __builtin_bswap32(v);
#endif
        return v;
    }
    bool piece_raw(uint32_t p, uint32_t* a, uint32_t* b, uint32_t* len, uint32_t* attr, uint32_t* dirs) const {
        if (p >= pieces_) return false;
        const uint8_t* r = pieces_p_ + 16ull * p;
        *a = ld32(r);
        *b = ld32(r + 4);
        *len = ld32(r + 8);
        const uint32_t w = ld32(r + 12);
        *attr = w & 0x3FFFFFFFu;
        *dirs = w >> 30;
        return *a < nodes_ && *b < nodes_ && *attr < attrs_;
    }
    template <class F>
    bool adj(uint32_t n, bool incoming, F& f) const {
        if (n >= nodes_) return false;
        const uint32_t b = ld32(node_inc_ + 4ull * n), e = ld32(node_inc_ + 4ull * n + 4);
        if (b > e || e > inc_count_ || e - b > NODE_MAX_LIST) return false;
        for (uint32_t i = b; i < e; i++) {
            const uint32_t s = ld32(inc_ + 4ull * i);
            const uint32_t p = s >> 1, side = s & 1u;   // side 0: n is the piece's a, 1: its b
            uint32_t a, bb, len, attr, dirs;
            if (!piece_raw(p, &a, &bb, &len, &attr, &dirs)) return false;
            if ((side ? bb : a) != n) return false;
            const uint32_t dir = incoming ? 1u - side : side;   // out of a: dir 0; into a: dir 1
            if (dirs & (1u << dir)) f(EdgeRef{p * 2 + dir, side ? a : bb, len, attr});
        }
        return true;
    }

    bool shape_points(uint32_t p, std::vector<Pos>* pts) const;   // a, inner points, b

    const uint8_t* base_ = nullptr;
    uint64_t size_ = 0;
    Preamble pre_;
    uint32_t nodes_ = 0, pieces_ = 0, attrs_ = 0, strings_ = 0, inc_count_ = 0;
    uint32_t junctions_ = 0, restr_ = 0, shape_bytes_ = 0, str_bytes_ = 0;
    const uint8_t* node_pos_ = nullptr;
    const uint8_t* node_flags_ = nullptr;
    const uint8_t* node_inc_ = nullptr;
    const uint8_t* inc_ = nullptr;
    const uint8_t* pieces_p_ = nullptr;
    const uint8_t* shape_off_ = nullptr;
    const uint8_t* shape_ = nullptr;
    const uint8_t* attrs_p_ = nullptr;
    const uint8_t* str_off_ = nullptr;
    const uint8_t* str_ = nullptr;
    const uint8_t* junc_ = nullptr;
    const uint8_t* restr_p_ = nullptr;
    const uint8_t* rtree_ = nullptr;
    static constexpr int RT_MAX_LEVELS = 12;
    uint32_t rt_levels_ = 0;
    uint32_t rt_first_[RT_MAX_LEVELS] = {};   // first box of each level (0 = the leaves)
    uint32_t rt_count_[RT_MAX_LEVELS] = {};
};

// ---- The layout (docs/dev/nav-road-file.md has it in full) ----
// All little-endian. 0: the preamble (256 bytes). 256: the section table:
// u32 SECTION_MAGIC, u32 SECTION_COUNT, then SECTION_COUNT entries of u64
// offset, u64 bytes, u64 count, then u32 CRC-32 of the table (from byte
// 256), u32 0. Sections start 8-aligned.
inline constexpr uint32_t SECTION_MAGIC = 0x54534B52u;   // "RKST"
inline constexpr uint32_t SECTION_COUNT = 16;
inline constexpr uint64_t SECTION_TABLE_AT = 256;
inline constexpr uint64_t SECTION_TABLE_BYTES = 8 + 24ull * SECTION_COUNT + 8;
inline constexpr uint64_t SECTIONS_AT = SECTION_TABLE_AT + SECTION_TABLE_BYTES;   // 656
inline constexpr uint32_t RTREE_FANOUT = 16;
enum Section : uint32_t {
    SEC_NODE_POS = 0,     // nodes x (i32 lat, i32 lon)
    SEC_NODE_FLAGS = 1,   // nodes x u8
    SEC_NODE_INC = 2,     // (nodes + 1) x u32: first INC entry of each node
    SEC_INC = 3,          // (2 x pieces) x u32: piece * 2 + side (0: the node is the piece's a)
    SEC_PIECES = 4,       // pieces x (u32 a, u32 b, u32 length_cm, u32 attr | dirs << 30)
    SEC_SHAPE_OFF = 5,    // (pieces + 1) x u32: first SHAPE byte of each piece
    SEC_SHAPE = 6,        // bytes: inner points from a towards b, zigzag varint (dlat, dlon) from the point before
    SEC_ATTRS = 7,        // attrs x (u8 class, u8 maxspeed (255 unknown), u16 flags, u32 name, ref, destination, destination_ref)
    SEC_STR_OFF = 8,      // (strings + 1) x u32
    SEC_STR = 9,          // bytes: the strings, sorted, string 0 = ""
    SEC_JUNCTIONS = 10,   // x (u32 node, u32 ref, u32 name), sorted by node
    SEC_RESTR = 11,       // x (u32 node, u32 from_edge, u32 to_edge, u32 type | only << 8), sorted
    SEC_RTREE = 12,       // boxes x (i32 min_lat, min_lon, max_lat, max_lon): leaves (16 pieces each) first, then each level up
};

}   // namespace roads
