#pragma once

// IDs in the bearing history (docs/dev/bearing-history.md "IDs in the history"):
// the store's pieces of ID points and how they are written and read. A piece =
// the points of one frequency's track in one minute, written in one chunk (k):
// per ID (a talker of talker_doa.hpp: a unit ID, an aircraft, a device ...) and
// second its bearing (the peak of its own MUSIC spectrum, as recorded: from
// north by the heading used, relative without one), confidence and how many
// frames / packets it is from; per second the heading sources of its frames
// (the bearing frames), once for every ID. Two blobs: the head (per ID a
// summary - the lists and the long spans read only these - and the seconds'
// headings) and the points (per ID one section a reader can skip). A third,
// the lobes (2026-12-20, "The lobe per ID"): per ID and second with a point
// the mean of its results' MUSIC spectra, 360 u8 as a VFO second's lobe - in
// a column of its own (idp.lb, idblk.lb), written once the minute is over,
// keyed by the ID text so a program before it leaves it alone.

#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace bhist {
namespace bids {

constexpr int PIECE_S = 60;          // a piece: one minute (UTC, t0 = its first second)
constexpr int NONE_H = -1;           // a heading not known (centidegrees otherwise)
// the flags of a second (bearing_history.hpp's F_*)
constexpr uint32_t FL_POS = 1, FL_NORTH = 2, FL_STATIC = 4, FL_COMPASS = 8, FL_HDG_OK = 16;

// the headings of a second: as a VFO second keeps them (its last frame's; F_POS / F_NORTH / F_HDG_OK only when
// every frame had them)
struct Hd {
    bool set = false;
    uint32_t flags = 0;
    int hdg = NONE_H;                // the heading used (centideg) - with FL_NORTH
    int hg = NONE_H, hc = NONE_H, hf = NONE_H;   // GPS course / compass / fixed heading (centideg)
    int hb = 0;                      // arch::HB_* bits
    // the station's position (1e-7 deg, the VFO seconds' unit) - with FL_POS (its last result's, as the headings);
    // has_pos false: not known (FL_POS missing, or a head 1, which has none)
    bool has_pos = false;
    int64_t lat = 0, lon = 0;
};

// ---- the open piece (the worker's) ---------------------------------------------
// a second's results of one ID: each weighs as the frames / packets it is from (n) - so two stored points of one
// second (a second split over two rows) combine by their n into what one row would hold (combine())
struct Pt {
    double c = 0, s = 0;             // the sum of their bearings' unit vectors x their n (circular mean)
    double csum = 0;                 // confidences x n
    int nfr = 0;                     // results combined
    int n = 0;                       // frames / packets they are from (the weight)
};
// (the lobe per ID, 2026-12-20) a second's lobe of one ID: the mean of its results' lobes (each 360 x 1 deg as
// recorded, min..max -> 0..1), each weighed by its n - as a VFO second's lobe is its frames' mean. While results may
// still come it is a sum (acc); settled it is the mean min..max -> 0..255 (q, the stored form) and its weight
constexpr int LOBE_BINS = 360;
struct Lobe {
    std::vector<float> acc;          // (hot) sum of n x the result's lobe (0..1 a bin)
    std::vector<uint8_t> q;          // (settled) the mean, min..max -> 0..255
    double w = 0;                    // the n of the results in it
    // (settled, fix round 1 F5) the sum's min and max q stands for: a later result joins the sum q came from (to half a
    // level a bin) - not q's stretched 0..255 as if it were the mean. A lobe read from a row has none (sc false): it
    // joins as q / 255 x w, the stored form's only rule
    float mn = 0, mx = 0;
    bool sc = false;
    void add(const uint8_t* lobe, double n);
    void settle();                   // acc -> q (nothing when already settled)
    size_t bytes() const { return acc.capacity() * sizeof(float) + q.capacity() + 56; }
};
struct PId {
    std::string plugin;
    bool packet = false;
    std::map<int, Pt> pts;           // second in the piece (0..59) -> point
    std::map<int, Lobe> lobes;       // second -> its lobe (the seconds whose results had one)
};
struct Piece {
    int64_t track = 0, t0 = 0;
    int64_t k = 0;                   // the chunk its row is in (0: not written yet)
    std::map<std::string, PId> ids;
    std::array<Hd, PIECE_S> hd{};
    std::array<uint32_t, PIECE_S> fand{};   // (the frames' flags ANDed: F_POS / F_NORTH / F_HDG_OK)
    int settled = 0;                 // (the lobes of the seconds before it are settled - settle_lobes walks from there)
    Piece() { fand.fill(~0u); }
    bool empty() const { return ids.empty(); }
    // one result into its second: rec = the bearing as recorded (deg), conf 0..1, n frames / packets; lobe: its 360
    // bins as recorded (nullptr: none) - true: a new (ID, second)
    bool add(int sec, const std::string& tid, const std::string& plugin, bool packet, double rec, double conf, int n, const Hd& h,
             const uint8_t* lobe = nullptr);
    // every lobe of a second before before_sec settled (q) - all with INT32_MAX
    void settle_lobes(int before_sec = INT32_MAX);
    size_t lobe_bytes() const;
    bool has_lobes() const;
};

// ---- a piece as stored ---------------------------------------------------------
struct DPt {
    int sec = 0;                     // in the piece
    int brg = 0;                     // as recorded, decidegrees 0..3599
    int conf = 0;                    // 0..255
    int n = 0;
};
// (the lobe per ID) a stored lobe: its second, weight (the n of its results) and 360 bins (min..max -> 0..255)
struct DLobe {
    int sec = 0;
    int w = 1;
    std::vector<uint8_t> v;
};
struct DId {
    std::string tid, plugin;
    bool packet = false;
    int npts = 0, f = 0, l = 0;      // points; first / last second in the piece
    int lbrg = 0, lconf = 0;         // the last point's bearing (decideg, as recorded) and confidence (0..255)
    int ln = 0;                      // its frames / packets
    int mbrg = -1;                   // the circular mean of the piece's points (decideg, as recorded; -1: they cancel)
    // per bearing frame (0 as recorded .. 4 fixed) the points' sum in that frame, each turned by its own second's
    // heading: how many have that frame's heading (fc), the direction of their unit vectors' sum (fmn decideg, -1:
    // none) and its length / fc (fr 0..255) - a long span's row adds fc x fr / 255 x the unit vector of fmn: the
    // circular mean of the row's points in the frame (head 2; a head 1 has none: fsum false, the points are read)
    bool fsum = false;
    std::array<int, 5> fc{}, fmn{}, fr{};
    std::vector<DPt> pts;            // (decoded only when asked for)
    bool have_pts = false;
    std::vector<DLobe> lobes;        // (the lobe per ID: the row's lb, decoded only when asked for; seconds ascending)
};
struct DPiece {
    int64_t track = 0, t0 = 0, k = 0;
    bool arch = false;
    std::vector<DId> ids;
    std::array<Hd, PIECE_S> hd{};
    std::string blob;                // the points' blob, undecoded (each_piece's keep: decoded later for some IDs)
    bool want_pts = false;           // (each_piece's minute hook: a reader that decides per minute wants its points)
};

// "how results become one bearing" - the one rule every writer and reader uses: a set of unit vectors (each x its
// weight) has a bearing only when their sum is longer than 1/10,000 of the weights (results that cancel - 10 and
// 190 deg - or a non-finite value: none; never 0 deg). Degrees 0..360, NaN = none
double mean_deg(double c, double s, double w);
// an open piece as it is stored: each second's point (its bearing - a second without one is not a point -, its
// confidence, its n), the IDs without a point left out, the heads' summaries (summarize); lobes: with each point's
// lobe (the hot sums as their mean) - the 5-s flushes before the lobes are written leave them out
DPiece stored(const Piece& p, bool lobes = false);
// the head's summaries of every ID from its points (pts decoded): npts, f, l, the last point, mbrg and the five
// frames' sums
void summarize(DPiece* p);
// two rows of one key (track, minute) - a second in both (the chunk changed within it, a restart): b (the later
// row) into a, as one row would hold them: a second's two points by their n (n summed, confidence by n), its
// headings the later row's with F_POS / F_NORTH / F_HDG_OK only when both had them. Both with every ID's points
void combine(DPiece* a, const DPiece& b);

// ---- the lobe per ID (2026-12-20; the doc's "The lobe per ID") ---------------------------------------------------
// The row's third blob (idp.lb, an archive block's idblk.lb): per ID its lobes, keyed by the ID text - not by the
// head's order, so a row whose head and points an older program rewrote (its span delete) still reads right: a lobe
// counts only with a point of its ID and second. Per ID one section a reader can skip, deflated alone (an ID's
// moment inflates its own section only). "" = no lobe in the piece (the column NULL)
std::string enc_lobes(const DPiece& p);
// the lobes of the IDs want holds (nullptr: all) into out->ids[i].lobes - the IDs of out (dec_head first); a section
// of an ID out does not hold is skipped. false: malformed
bool dec_lobes(const void* d, size_t n, DPiece* out, const std::set<std::string>* want = nullptr);
// one ID's lobes from a blob alone - its section inflated, the others skipped (false: none there, or malformed - *bad
// then); lobe_of: its lobe of second sec
bool lobes_of(const void* d, size_t n, const std::string& tid, std::vector<DLobe>* out, bool* bad = nullptr);
bool lobe_of(const void* d, size_t n, const std::string& tid, int sec, DLobe* out, bool* bad = nullptr);
// two lobes of one second (two rows of a key): b into a by their weights, min..max -> 0..255 again
void mean_lobe(DLobe* a, const DLobe& b);
// the encoder's section codec (1 = a bin less its neighbour; 0 raw, 2 less the previous second: read too) and deflate
// level (6) - tests set others
extern int g_lobe_codec;
extern int g_lobe_zlevel;

// the blobs (deflated; a varint of the raw size first); the head summarized (stored() / summarize())
std::string enc_head(const DPiece& p);
std::string enc_pts(const DPiece& p);
bool dec_head(const void* d, size_t n, DPiece* out);
// the points of the IDs want holds (nullptr: all) into out->ids[i].pts (dec_head first)
bool dec_pts(const void* d, size_t n, DPiece* out, const std::set<std::string>* want = nullptr);
// a stored piece back into an open one (a piece already in the store for that key: added to - its points as
// results of their n, its seconds' flags ANDed with the open piece's)
void merge_into(const DPiece& d, Piece* p);

// a point's bearing in a bearing frame (0 as recorded, 1 relative, 2 GPS course, 3 compass, 4 fixed) - the
// VFO seconds' rule (sec_frame): relative = as recorded - the heading used; by a source = relative + its
// heading. NaN: that heading not known then
double frame_brg(double rec_deg, const Hd& h, int frame);
// the same in integers: a recorded bearing (decideg) in the frame, centidegrees 0..35999; -1 = that heading unknown
int frame_cd(int rec_dd, const Hd& h, int frame);

// the direction of a vector: degrees 0..360 (NaN: none) - a mean of results: mean_deg (it knows their weight)
inline double circ_deg(double c, double s) {
    if (!(c * c + s * s > 1e-18)) return NAN;
    double d = std::atan2(s, c) * 180.0 / M_PI;
    return d < 0 ? d + 360.0 : d;
}

// the handle of an ID on the wire: I<track>.<the ID text's UTF-8 bytes as lowercase hex> ("" text: I<track>.)
std::string handle(int64_t track, const std::string& tid);
bool parse_handle(const std::string& h, int64_t* track, std::string* tid);
std::string hex_of(const std::string& s);
bool unhex(const std::string& h, std::string* out);
// (an ID on every frequency, 2026-12-06) strict forms: lowercase hex pairs only; a plugin name [a-z0-9_]{0,32}
bool unhex_lc(const std::string& h, std::string* out);
bool plugin_ok(const std::string& p);
// the cross-frequency handle X<plugin>.<hex>: the ID text under that plugin on every track (the first '.' ends the
// plugin; "X.<hex>" = the empty plugin), <= 600 characters
std::string xhandle(const std::string& plugin, const std::string& tid);
bool parse_xhandle(const std::string& h, std::string* plugin, std::string* tid);

// the bytes an archive block of ID pieces holds: codec 1, then per piece t0, k, its two blobs
struct ArchPiece {
    int64_t t0 = 0, k = 0;
    std::string head, pts;
    std::string lb;                  // (the lobe per ID) its lobes' blob ("": none) - in the block's lb column, not in data
};
std::string enc_block(const std::vector<ArchPiece>& v);
bool dec_block(const void* d, size_t n, std::vector<ArchPiece>* out);
// (the lobe per ID) the block's lobes, beside its data (idblk.lb: an older program reads data alone): version 1, the
// count, each piece's lb length, then the blobs in the block's order - "" when no piece has lobes. A reader takes
// one piece's without the others (lobes_index: the head - its first bytes - gives each piece's offset and length)
std::string enc_block_lobes(const std::vector<ArchPiece>& v);
// the head of such a column (its first bytes - LOBES_HEAD_MAX are enough for ID_BLOCK pieces): per piece its
// offset and length in the column (total: the column's bytes - every length is checked against what is left).
// false: not that layout, cut short or damaged
constexpr size_t LOBES_HEAD_MAX = 1024;
bool lobes_index(const void* d, size_t n, size_t total, std::vector<std::pair<size_t, size_t>>* out);

}  // namespace bids
}  // namespace bhist
