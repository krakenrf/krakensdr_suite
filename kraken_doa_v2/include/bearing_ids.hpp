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
// headings) and the points (per ID one section a reader can skip).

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
};

// ---- the open piece (the worker's) ---------------------------------------------
struct Pt {                          // a second's frames / packets of one ID
    double c = 0, s = 0;             // the sum of their bearings' unit vectors (circular mean)
    double csum = 0;                 // confidences
    int nfr = 0;                     // results combined
    int n = 0;                       // frames / packets they are from
};
struct PId {
    std::string plugin;
    bool packet = false;
    std::map<int, Pt> pts;           // second in the piece (0..59) -> point
};
struct Piece {
    int64_t track = 0, t0 = 0;
    int64_t k = 0;                   // the chunk its row is in (0: not written yet)
    std::map<std::string, PId> ids;
    std::array<Hd, PIECE_S> hd{};
    std::array<uint32_t, PIECE_S> fand{};   // (the frames' flags ANDed: F_POS / F_NORTH / F_HDG_OK)
    Piece() { fand.fill(~0u); }
    bool empty() const { return ids.empty(); }
    // one result into its second: rec = the bearing as recorded (deg), conf 0..1, n frames / packets
    // true: a new (ID, second)
    bool add(int sec, const std::string& tid, const std::string& plugin, bool packet, double rec, double conf, int n, const Hd& h);
};

// ---- a piece as stored ---------------------------------------------------------
struct DPt {
    int sec = 0;                     // in the piece
    int brg = 0;                     // as recorded, decidegrees 0..3599
    int conf = 0;                    // 0..255
    int n = 0;
};
struct DId {
    std::string tid, plugin;
    bool packet = false;
    int npts = 0, f = 0, l = 0;      // points; first / last second in the piece
    int lbrg = 0, lconf = 0;         // the last point's bearing (decideg, as recorded) and confidence (0..255)
    int ln = 0;                      // its frames / packets
    int mbrg = 0;                    // the circular mean of the piece's points (decideg, as recorded): the long spans' rows
    std::vector<DPt> pts;            // (decoded only when asked for)
    bool have_pts = false;
};
struct DPiece {
    int64_t track = 0, t0 = 0, k = 0;
    bool arch = false;
    std::vector<DId> ids;
    std::array<Hd, PIECE_S> hd{};
    std::string blob;                // the points' blob, undecoded (each_piece's keep: decoded later for some IDs)
};

// the blobs (deflated; a varint of the raw size first)
std::string enc_head(const Piece& p);
std::string enc_pts(const Piece& p);
bool dec_head(const void* d, size_t n, DPiece* out);
// the points of the IDs want holds (nullptr: all) into out->ids[i].pts (dec_head first)
bool dec_pts(const void* d, size_t n, DPiece* out, const std::set<std::string>* want = nullptr);
// a stored piece back into an open one (a piece already in the store for that key: added to)
void merge_into(const DPiece& d, Piece* p);

// a point's bearing in a bearing frame (0 as recorded, 1 relative, 2 GPS course, 3 compass, 4 fixed) - the
// VFO seconds' rule (sec_frame): relative = as recorded - the heading used; by a source = relative + its
// heading. NaN: that heading not known then
double frame_brg(double rec_deg, const Hd& h, int frame);
// the same in integers: a recorded bearing (decideg) in the frame, centidegrees 0..35999; -1 = that heading unknown
int frame_cd(int rec_dd, const Hd& h, int frame);

// circular mean of unit vectors: degrees 0..360 (NaN: none)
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

// the bytes an archive block of ID pieces holds: codec 1, then per piece t0, k, its two blobs
struct ArchPiece {
    int64_t t0 = 0, k = 0;
    std::string head, pts;
};
std::string enc_block(const std::vector<ArchPiece>& v);
bool dec_block(const void* d, size_t n, std::vector<ArchPiece>* out);

}  // namespace bids
}  // namespace bhist
