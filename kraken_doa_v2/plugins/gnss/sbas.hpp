#pragma once

// SBAS L1 (WAAS, EGNOS, MSAS, GAGAN, SDCM, BDSBAS, KASS, SouthPAN ...: PRN
// 120-158) and QZSS L1S (SLAS + DC report, PRN 183-189): the 250-bit
// messages, their decoded state shared by the decoder (nav_sbas.cpp) and the
// corrections for the fix (sbas_corr.cpp, a MeasCorrReg), and the message
// codec the generator (tools/gen_sbas.hpp) builds its streams with.
//
// Sources: ICAO Annex 10 Vol I App. B (preamble, timing, the message type
// list), IS-QZSS-L1S-009 (framing: preamble, CRC-24Q, FEC; the SLAS message
// types 47-51), the field layouts of RTCA DO-229 as RTKLIB 2.4.3 sbas.c
// implements them (BSD-2-Clause, (c) 2007-2020 T. Takasu: MT1-7, 9, 18,
// 24-26, the IGP bands, the UDREI / GIVEI tables) and as the research checked
// them on 160 real MSAS messages (.tmp/gnss_research/qzss_sbas_l1c/SPEC.md
// 5.5, VERIFICATION V.4: MT1-4, 7, 9, 17, 18, 25, 26). UNVERIFIED (no DO-229
// copy, no real example): the MT12 tail after the GPS UTC part (UTC standard
// id, TOW, WN, GLONASS) - decoded as the research lays it out and only shown;
// MT10 / 27 / 28 - named and counted, not decoded; MT1 mask positions
// 139-210 - only GPS (1-37) is corrected; MT17's 3 / 3 / 4 velocity split.
//
// Bit numbers here are 0-based from the first preamble bit (RTKLIB's getbitu).

#include "eph.hpp"
#include "gnss.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gnss::sbas {

constexpr int MSG_BITS = 250;       // 1 s: preamble 8, type 6, data 212, CRC-24Q 24
constexpr int MAX_SLOTS = 51;       // PRN mask slots (MT1)
constexpr int NUM_BANDS = 11;       // IGP bands 0-8 (40 deg of longitude each), 9-10 (polar caps)

// ---- the messages' fields (the codec below writes / reads exactly these) ----
struct MaskMsg {                    // MT1: PRN mask positions 1..210 set, IODP
    std::vector<int> pos;
    int iodp = 0;
};
struct FastMsg {                    // MT2-5 (type 0 = MT0 carrying MT2's content: the "MT0/2" strategy)
    int type = 2, iodf = 0, iodp = 0;
    double prc[13] = {};            // m (0.125)
    int udrei[13] = {};
};
struct IntegMsg {                   // MT6: IODF of MT2..5, UDREI of slots 1-51
    int iodf[4] = {};
    int udrei[MAX_SLOTS] = {};
};
struct DegrMsg {                    // MT7: system latency, IODP, degradation factor indicators
    int t_lat = 0, iodp = 0;
    int ai[MAX_SLOTS] = {};
};
struct GeoNav {                     // MT9: the GEO's ECEF state at t0 (time of day), its clock
    int iodn = 0;                   // (bits 14-21: IODN in DO-229 A / B, reserved since)
    double t0 = 0;                  // s of day (16 s)
    int ura = 15;                   // 15 = do not use for ranging
    double x = 0, y = 0, z = 0, vx = 0, vy = 0, vz = 0, ax = 0, ay = 0, az = 0;
    double af0 = 0, af1 = 0;
};
struct UtcMsg {                     // MT12: GPS-format UTC parameters (+ the UNVERIFIED tail)
    double A1 = 0, A0 = 0, tot = 0;
    int wnt = 0, dtls = 0, wnlsf = 0, dn = 0, dtlsf = 0;
    int utc_id = 0, tow = 0, wn = 0, glo_ind = 0;
};
struct GeoAlm {                     // one MT17 entry (PRN 0 = unused)
    int data_id = 0, prn = 0, health = 0;   // health & status: bit 0 = ranging off, bits 4-7 the provider ID
    double x = 0, y = 0, z = 0, vx = 0, vy = 0, vz = 0;
};
struct AlmMsg {                     // MT17: three GEO almanacs, t0 (time of day, 64 s)
    GeoAlm e[3];
    double t0 = 0;
};
struct IgpMaskMsg {                 // MT18: one band's IGP mask
    int nbands = 0, band = 0, iodi = 0;
    uint8_t mask[201] = {};         // [i - 1] = IGP i of the band
};
struct LongSat {                    // one satellite of a long-term correction half
    int slot = 0, iode = 0;         // slot 1..51 (0 = none)
    double dx = 0, dy = 0, dz = 0, daf0 = 0;
};
struct LongHalf {                   // 106 bits of MT24 / MT25: velocity code 0 = two satellites, 1 = one with rates
    int vcode = 0;
    LongSat s[2];
    double dvx = 0, dvy = 0, dvz = 0, daf1 = 0, t0 = 0;   // vcode 1 (t0: s of day, 16 s)
    int iodp = 0;
};
struct MixedMsg {                   // MT24: 6 fast corrections + a long-term half
    double prc[6] = {};
    int udrei[6] = {};
    int iodp = 0, blk = 0, iodf = 0;
    LongHalf lt;
};
struct LongMsg {                    // MT25
    LongHalf h[2];
};
struct IonoMsg {                    // MT26: 15 IGPs of a band's block
    int band = 0, block = 0, iodi = 0;
    double delay[15] = {};          // vertical delay at L1, m (0.125); dnu: 511 = do not use
    bool dnu[15] = {};
    int givei[15] = {};
};
// QZSS L1S SLAS (IS-QZSS-L1S-009 4.1.2.6-4.1.2.10)
struct SlasStations {               // MT47: up to 5 monitoring stations
    int code[5] = {};               // GMS id (63 = none)
    double lat[5] = {}, lon[5] = {}, hgt[5] = {};
};
struct SlasMask {                   // MT48: IODP + mask numbers 17..197 (GPS 1-64, QZSS 1-9, GLONASS, Galileo, BeiDou 1-36)
    int iodp = 0;
    uint8_t mask[181] = {};
};
struct SlasIod {                    // MT49
    int iodi = 0, iodp = 0;
    uint8_t sv[23] = {};
    int iod[23] = {};
};
struct SlasDgps {                   // MT50: one monitoring station's PRCs
    int iodp = 0, iodi = 0, gms = 0, gms_health = 0;
    uint8_t sv[23] = {};
    double prc[14] = {};            // m (0.04)
};
struct SlasHealth {                 // MT51: 1 = unhealthy, numbers 17..197
    uint8_t h[181] = {};
};

// ---- the codec: one 250-bit message = uint8_t bits[250], one bit each ----
// encode(): clears the block, writes the type and the fields (not the preamble /
// CRC); frame() then sets preamble pre (0 / 1 / 2 = 0x53 / 0x9A / 0xC6: the
// message starting at GPS second s takes s mod 3) and the CRC. decode(): the
// fields of a block whose CRC checked
void frame(uint8_t* b, int pre);
int msg_type(const uint8_t* b);
void encode_null(uint8_t* b, int mt);   // MT63, MT0 without content: the type, zeros
void encode(const MaskMsg& m, uint8_t* b);
void encode(const FastMsg& m, uint8_t* b);
void encode(const IntegMsg& m, uint8_t* b);
void encode(const DegrMsg& m, uint8_t* b);
void encode(const GeoNav& m, uint8_t* b);
void encode(const UtcMsg& m, uint8_t* b);
void encode(const AlmMsg& m, uint8_t* b);
void encode(const IgpMaskMsg& m, uint8_t* b);
void encode(const MixedMsg& m, uint8_t* b);
void encode(const LongMsg& m, uint8_t* b);
void encode(const IonoMsg& m, uint8_t* b);
void encode(const SlasStations& m, uint8_t* b);
void encode(const SlasMask& m, uint8_t* b);
void encode(const SlasIod& m, uint8_t* b);
void encode(const SlasDgps& m, uint8_t* b);
void encode(const SlasHealth& m, uint8_t* b);
void decode(const uint8_t* b, MaskMsg* m);
void decode(const uint8_t* b, FastMsg* m);
void decode(const uint8_t* b, IntegMsg* m);
void decode(const uint8_t* b, DegrMsg* m);
void decode(const uint8_t* b, GeoNav* m);
void decode(const uint8_t* b, UtcMsg* m);
void decode(const uint8_t* b, AlmMsg* m);
void decode(const uint8_t* b, IgpMaskMsg* m);
void decode(const uint8_t* b, MixedMsg* m);
void decode(const uint8_t* b, LongMsg* m);
void decode(const uint8_t* b, IonoMsg* m);
void decode(const uint8_t* b, SlasStations* m);
void decode(const uint8_t* b, SlasMask* m);
void decode(const uint8_t* b, SlasIod* m);
void decode(const uint8_t* b, SlasDgps* m);
void decode(const uint8_t* b, SlasHealth* m);
const char* type_name(int mt, bool l1s);

// The IGP grid (DO-229 A.4.4.9, as RTKLIB's igpband1 / igpband2): IGP `bit`
// (1..201) of band 0-10 -> its latitude / longitude (deg); false = none
bool igp_of(int band, int bit, int* lat, int* lon);
// the inverse: (band, bit) of an IGP, false when no band has it
bool igp_bit(int lat, int lon, int* band, int* bit);

// UDREI -> sigma^2 UDRE (m^2), GIVEI -> sigma^2 GIVE (DO-229 Tables A-6 / A-17,
// RTKLIB's varfcorr / varicorr); <= 0 for 14 / 15 (not monitored / do not use)
double udre_var(int udrei);
double give_var(int givei);

// the SBAS PRN allocations (GPS.gov "L1 C/A PRN code assignments", Jan 2026,
// via the research's 5.6): system and nominal longitude (NAN = several / unknown)
struct PrnInfo {
    int prn;
    const char* system;
    double lon;
};
const PrnInfo* prn_info(int prn);

// ---- the decoded state (NavCtx::state<State>(), one per receiver) ----
struct Geo {                        // what one SBAS satellite (or QZSS L1S signal) broadcast
    int key = 0;                    // S122 / the QZSS satellite (L1S)
    bool l1s = false;
    double last_t = -1;             // host time of its last good message
    std::array<int, 64> n_mt{};     // good messages per type
    double test_t = -1;             // host time of its last MT0 (test mode: do not use)
    bool mt0_content = false;       // ... and it carried MT2's content (SouthPAN's "MT0/2")
    // MT1
    int iodp = -1;
    std::vector<int> mask;          // slot (0-based) -> mask position 1..210
    double mask_t = -1;
    // fast corrections (MT2-5, MT0/2, MT24) + their UDREI (MT6 refreshes it)
    struct Fc {
        double prc = 0, t = -1;     // m, host time
        int udrei = 15, iodf = -1;
    };
    std::array<Fc, MAX_SLOTS> fc{};
    // MT7
    int t_lat = -1;
    std::array<int, MAX_SLOTS> ai{};
    double ai_t = -1;
    // long-term corrections (MT24 / MT25) per slot
    struct Lc {
        int iode = -1;
        bool vel = false;           // velocity code 1: rates about t0
        Vec3 d, dv;                 // m, m/s (ECEF)
        double daf0 = 0, daf1 = 0;  // s, s/s
        double t0 = 0;              // the time of day (s) the rates refer to (velocity code 1)
        double t = -1;              // host time
    };
    std::array<Lc, MAX_SLOTS> lc{};
    // the ionosphere grid (MT18 masks, MT26 delays)
    struct Igp {
        int lat = 0, lon = 0;
        double delay = 0, t = -1;   // vertical, m at L1; host time of its MT26
        int givei = 15;             // 15 = not monitored (or not received)
    };
    std::array<std::vector<Igp>, NUM_BANDS> igp;
    std::array<int, NUM_BANDS> iodi{};
    std::array<double, NUM_BANDS> band_t{};   // host time of the band's MT18 (0 = none)
    int nbands = 0;
    // MT9
    bool nav = false;
    GeoNav gn;
    double nav_t = -1;
    // MT17 (the latest entries, by PRN)
    std::map<int, GeoAlm> alm;
    double alm_t0 = 0, alm_t = -1;  // its t0 (s of day), host time
    // MT12
    bool utc = false;
    UtcMsg u;
    // QZSS L1S (SLAS): the stations, mask, the DGPS corrections per station, health
    std::map<int, std::array<double, 3>> stations;   // GMS id -> lat, lon, hgt
    SlasMask smask;
    double smask_t = -1;
    std::map<int, SlasDgps> dgps;   // GMS id -> its latest MT50
    SlasHealth shealth;
    double shealth_t = -1;
    int dc_reports = 0;             // MT43 / 44
};

struct State {
    std::map<int, Geo> geo;         // by satellite key
    // GPS receive time - host time (s), from the GPS LNAV subframes 4 / 5 (their
    // TOW): the integer second of the SBAS messages (their own stream says it
    // only mod 3; SouthPAN's MT12 says nothing)
    double gps_off = NAN, gps_off_t = -1;
    // a lower offset a GPS satellite gave (by key: the offset, host time) - taken when its
    // next subframe says the same (GPS time went back: a recording looping, a replay)
    std::map<int, std::array<double, 2>> gps_low;
    // what the corrections did in the last fix (sbas_corr.cpp, through the const NavCtx)
    mutable int corr_n = 0, corr_iono = 0, corr_geo = 0;
    mutable double corr_t = -1;
    mutable std::string corr_why;   // why none were applied
};

// GPS time (s of week) at host time h from State::gps_off; false = not known
bool gps_time_at(const State& s, double h, double* t);

}  // namespace gnss::sbas
