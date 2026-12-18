// Galileo OSNMA receiver (OSNMA SIS ICD 1.1, Receiver Guidelines 1.3; research
// spec .tmp/gnss_research/galileo_osnma/SPEC.md): DSM-PKR (Merkle tree), DSM-KROOT
// (ECDSA P-256 / P-521), TESLA chain keys, tags (ADKD 0 / 4 / 12), MACSEQ, status
// handling (renewal / revocation / alert), the time-synchronisation rule.
// Fed page by page by the E1-B I/NAV decoder; standard library + crypto.hpp only,
// no I/O. Memory is bounded (the last ~7 min of sub-frames, <= 16 DSMs, a few
// chains / keys), so it can run for months.
//
// Trust: the Merkle root is the only anchor (compiled in: the operational root,
// overridable). Public keys enter ONLY through a Merkle proof against a configured
// root - a DSM-PKR from the signal or add_public_key() with the same proof (e.g. the
// GSC's XML); a DSM-KROOT is accepted only with such a key, and keys / tags only
// through a verified DSM-KROOT. A DSM-KROOT changes the status (key in force, chain
// revocation, Don't use, alert) only when the NMA header it signs is the one being
// broadcast: a genuine but replayed DSM-KROOT can't revoke the chain in force.
//
// Use by the I/NAV decoder:
//   Engine e(cfg);                       // cfg.roots[i].min_pkid = the PKID persisted from the last run
//   for each CRC-valid nominal page:     e.add_page(page);   (rx_gst = the host clock as GST)
//   ephemeris built from words 1-5:      e.data_authenticated(svid, 0, nav_data_id(0, w), now) -> trust it
//   periodically:                        e.take_events(), e.summary() (persist summary().pkid / root)
// Not thread-safe: one Engine per receiver, called from one thread.

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnss::osnma {

constexpr int MAX_SVID = 36;                 // Galileo SVID / PRN 1..36 ([SIS] Table 12)
constexpr int64_t GST_WEEK_S = 604800;

struct MerkleRoot {
    std::array<uint8_t, 32> x{};             // x_4,0
    bool sha3 = false;                       // tree hashed with SHA3-256 instead of SHA-256 ([SIS] 6.2)
    // Public keys of this tree below this PKID are refused ([RG] 4.2.2). Pass the Summary::pkid in
    // force when the engine last ran (with Summary::root = this entry): a revoked key keeps its leaf
    // in the tree, so without it a restart would accept a replayed DSM-PKR of a revoked key.
    int min_pkid = 0;
};
// The operational root in force since 2024-01-15 (SPEC 10.2: 832E15ED...).
MerkleRoot operational_root();
// 64 hex digits (spaces, ':' and a 0x prefix ignored); false if malformed. min_pkid is set to 0.
bool parse_merkle_root(const std::string& hex, MerkleRoot* out, bool sha3 = false);

// A MAC look-up table row ([SIS] Annex C) that is not compiled in: slots "00S 00E 04S
// 12S FLX ..." for the MACK of the first / second 30 s of a GST minute (seq2 empty:
// every MACK uses seq1). An entry with a compiled-in ID replaces that row.
struct MacltEntry { int id = 0; std::string seq1, seq2; };

struct Config {
    std::vector<MerkleRoot> roots{operational_root()};   // applicable (+ future) roots ([RG] 3.1)
    double time_unc_s = 1.0;                 // B: the receiver's GST uncertainty ([RG] C, Eq. 6)
    bool require_rx_time = true;             // a page without rx_gst authenticates nothing
    int lt_min_bits = 40;                    // Lt_min ([SDD] 2.1.5.2): tag bits per authenticated data
    bool partial_subframes = true;           // use incomplete sub-frames and merge DSM blocks across them ([RG] 3)
    bool derive_keys = true;                 // keep the keys a multi-step TESLA check passes through ([RG] 5.5.4)
    int64_t nma_check_max_age_s = 3600;      // authenticate only while a DSM-KROOT verified the broadcast
                                             // header that recently ([RG] 4.2.1: at least hourly); 0 = off
    int max_key_steps = 6000;                // TESLA hashes per key check (2 days of sub-frames)
    std::vector<MacltEntry> extra_maclt;
};

// One CRC-valid nominal E1-B page (even + odd part) - alert pages are not passed.
struct Page {
    int svid = 0;                            // PRNA = the PRN being TRACKED, not the message's SVID ([RG] 3.5)
    int64_t gst = 0;                         // GST of the page start: WN * 604800 + TOW (odd seconds, [OS] Table 38)
    std::array<uint8_t, 16> word{};          // the 128-bit word: even data 112 bits + odd data 16 bits, type in the 6 MSBs
    std::array<uint8_t, 5> osnma{};          // the 40-bit OSNMA field (HKROOT byte, then 32 MACK bits); all zero = none
    // The receiver's OWN GST (e.g. the NTP-disciplined PC clock -> GPS time -> GST) at the moment
    // the page start arrived, NaN = unknown. |rx_gst - gst| must stay < 15 s (all tags) / < 165 s
    // (slow MAC only) and Config::time_unc_s (B) below the same limits ([RG] 2.1, 5.3.1, Annex C);
    // >= 165 s: the page is dropped. A caller that only knows "now" can pass now - 2 s + latency.
    double rx_gst = NAN;
};

// The identity of one set of navigation data ([SIS] Annex B, Table 14): the first 8 bytes
// (big-endian) of SHA-256 of the ADKD's bits. ADKD 0 / 12: words = {WT1, WT2, WT3, WT4, WT5},
// ADKD 4: words = {WT6, WT10}; each a 128-bit word laid out as Page::word. 0 for another ADKD.
// The caller hashes the words its ephemeris / time offsets were built from and asks
// Engine::data_authenticated() about exactly them (an IODnav is no proof: a spoofer can keep it).
uint64_t nav_data_id(int adkd, const uint8_t* const words[]);

enum class Status : uint8_t { None, Ok, Failed };

// One satellite's data of one ADKD (0 ephemeris / clock / health, 4 GST-UTC / GST-GPS,
// 12 = ADKD 0's words by slow MAC): the newest verdict and counters, for display and
// the spoofing checks. Whether particular data is authenticated: data_authenticated().
struct AdkdState {
    Status status = Status::None;            // newest verdict; reset to None by a verified Don't use and
                                             // by the revocation of the chain that authenticated it
    int64_t ok = 0;                          // verified tags (NMAS Test / Operational, not dummy)
    int64_t fail = 0;                        // failed tags booked to this satellite (Event::blame), not dummy
    int64_t data_gst = -1;                   // sub-frame the newest authenticated data was received in
    int64_t fail_gst = -1;                   // sub-frame of the data of the newest failed tag
    int iodnav = -1;                         // ADKD 0 / 12: IODnav of the newest authenticated data (information only)
    int acc_bits = 0;                        // tag bits verified on that data (>= Lt_min: authenticated)
    int fail_run = 0;                        // consecutive sub-frames with a failed tag (a spoofing sign from 2 on)
    uint64_t data_id = 0;                    // nav_data_id() of the data the accumulation is on
};

enum class Ev : uint8_t {
    NmaHeader,      // broadcast NMA header changed (id = header byte)
    PkrVerified,    // DSM-PKR verified against a Merkle root: a public key (id = PKID)
    PkrFailed,      // DSM-PKR hashes to no configured root (forged, or a new tree)
    PkrRejected,    // unusable: reserved key type, PKID below the floor, bad point, wrong block count
    AlertMessage,   // OSNMA Alert Message verified (OAM DSM-PKR, or a DSM-KROOT signed with CPKS = AM): OSNMA stopped
    KrootVerified,  // DSM-KROOT signature verified (id = PKID; text says if its header isn't the broadcast one)
    KrootFailed,    // DSM-KROOT signature does not verify with its PKID's key(s) (forged; once per content + header)
    KrootRejected,  // DSM-KROOT refused: PKID below the floor, reserved parameters, wrong block count, revoked chain
    KrootNoKey,     // complete DSM-KROOT whose PKID has no verified key yet (once per PKID)
    PkInForce,      // a public key entered into force (id = PKID)
    PkDiscarded,    // a public key discarded: renewed, revoked, or its Merkle tree renewed (id = PKID)
    MerkleRenewal,  // CPKS = NMT verified / a key of another configured root took over
    ChainNew,       // a TESLA chain (id = CID) learnt from a DSM-KROOT
    ChainInForce,   // first verified key of the broadcast chain (id = CID)
    ChainRevoked,   // a chain revoked (CREV / PKREV, id = CID): its keys never authenticate again
    KeyFailed,      // a TESLA key that does not hash to the chain (svid = a sender, text lists all)
    KeyDisagree,    // different keys from different satellites in one sub-frame
    TagFailed,      // tag verification failed (svid = PRNA, prnd, adkd, id = CTR, blame)
    MacseqFailed,   // MACSEQ failed: the FLX tags of that MACK are discarded (svid = PRNA)
    TimeSync,       // time-synchronisation level changed (id = 2 all tags / 1 slow MAC only / 0 none)
    DontUse,        // NMAS = Don't use, verified (by a tag or a DSM-KROOT): nothing authenticates
    NmaStale,       // no DSM-KROOT verified the broadcast header for nma_check_max_age_s: authentication suspended
    DsmFailRepeat,  // a DSM-KROOT / DSM-PKR that FAILED before (its verdict cached, no new KrootFailed / PkrFailed)
                    // is still being broadcast: a block of it in this sub-frame (id = DSM ID; once per sub-frame)
};

struct Event {
    Ev type = Ev::NmaHeader;
    int64_t gst = 0;                         // GST_SF of the sub-frame being processed; add_public_key():
                                             // the newest processed one (-1 before the first)
    int svid = 0, prnd = 0, adkd = -1, id = -1;
    // TagFailed: the satellite the failure is booked to (AdkdState::fail) - PRND when the MACK proved
    // itself (its Tag0 verified, MACSEQ not failed) and PRND's data wasn't verified otherwise (its
    // data is suspect), else PRNA (its MACK is suspect: one bad channel can't blame the others)
    int blame = 0;
    // TagFailed / MacseqFailed in a MACK whose Tag0 verified NMAS = Don't use: the system's own word
    // that nothing is to be used then ([RG]: no authentication) - logged, not a sign (the genuine
    // 13 Dec 2023 revocation: the revoked chain's last MACK's MACSEQ failed, its tags verified)
    bool dont_use = false;
    std::string text;                        // one line for the event log
};

struct Summary {
    int nmas = -1, cid = -1, cpks = -1;      // newest broadcast NMA header (-1 = none yet)
    bool header_verified = false;            // ... is the header signed in the newest verified DSM-KROOT
    int64_t kroot_gst = -1;                  // sub-frame of the newest DSM-KROOT verification of the broadcast header
    int pkid = -1, npkt = 0, root = -1;      // key in force: PKID, type (1 P-256, 3 P-521), index in Config::roots
    int pks = 0;                             // verified public keys held
    bool chain = false;                      // the broadcast CID's chain has verified keys
    int chain_cid = -1, hf = -1, mf = -1, lk = 0, lt = 0, maclt = -1;
    int64_t gst0 = -1, key_gst = -1;         // its GST0, the sub-frame of its newest verified key
    int time_level = 0;                      // 2 all tags, 1 slow MAC (ADKD 12) only, 0 none ([RG] 2.1)
    double time_offset_s = NAN;              // newest GST_Rx - GST_SIS
    bool alert = false;                      // stopped by an OSNMA Alert Message ([SIS] 5.7)
    bool dont_use = false;                   // the newest verified NMA status is Don't use ([RG] Table 3)
    bool nma_stale = false;                  // authentication suspended (no recent DSM-KROOT)
    int sv_osnma = 0;                        // satellites with OSNMA in the newest processed sub-frame
    int sv_auth = 0;                         // satellites with ADKD 0 data authenticated in the last 10 min
    int64_t last_sf = -1;                    // newest processed sub-frame
    // satellite sub-frames with OSNMA processed so far, of them with a page's OSNMA field WITHHELD
    // (the page received - CRC-valid, not the dummy message - but its field zero) / with a page LOST
    // (not received); the withheld fields by page index (0 = page 1)
    int64_t sf_osnma = 0, sf_withheld = 0, sf_lost = 0;
    std::array<int64_t, 15> withheld_slot{};
    int64_t tags_ok = 0, tags_fail = 0, keys_ok = 0, keys_fail = 0;
    int64_t macseq_fail = 0, kroot_ok = 0, kroot_fail = 0, pkr_ok = 0, pkr_fail = 0;
    // what is being collected (for the status line): the most complete DSM-KROOT / DSM-PKR being
    // received - its blocks with all 13 bytes and the block count its block 0 gives (0: block 0 not yet
    // complete) -, the PKID a complete DSM-KROOT waits for (no verified key: -1 none), the satellites
    // that sent OSNMA in the last 10 min and the newest sub-frame with OSNMA on any satellite
    int kroot_blocks = 0, kroot_nb = 0, kroot_wait_pkid = -1, pkr_blocks = 0, pkr_nb = 0;
    int sv_osnma_10min = 0;
    uint64_t sv_osnma_10min_mask = 0;            // ... which (bit SVID)
    int64_t osnma_sf = -1;
};

// Sub-frames are processed once most live satellites' pages are 2 pages into the next one (or
// at flush()), so results lag the signal by ~35 s (+30 s for a tag's key, +330 s for ADKD 12).
// That closing time is the (lower) median of the satellites delivering pages: one channel with a
// wrong time can neither close the others' sub-frames early nor fill the window with its own.
class Engine {
public:
    explicit Engine(const Config& cfg = Config());
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) noexcept;               // a moved-from Engine may only be destroyed or assigned to
    Engine& operator=(Engine&&) noexcept;

    void reset();                            // forget everything learnt (keys, chains, counters); config kept
    void add_page(const Page& p);            // pages in time order (per satellite strictly, across them within seconds)
    // A navigation word obtained another way for sub-frame gst_sf (e.g. words 1-4 recovered
    // from Reed-Solomon words 17-20, [SIS] B.1); only before that sub-frame is processed.
    void add_word(int svid, int64_t gst_sf, const uint8_t word[16]);
    void flush();                            // process every open sub-frame (end of data / before a long gap)
    // A public key with its Merkle path (MID, the 4 ITN nodes level 0 first, [SIS] Table 4),
    // e.g. from the GSC XML: stored only if it hashes to a configured root and its PKID is not
    // below that tree's floor (MerkleRoot::min_pkid, the key in force).
    bool add_public_key(int npkt, int pkid, const uint8_t* npk, size_t len, int mid, const uint8_t itn[4][32]);
    void set_time_uncertainty(double b_s);

    const AdkdState& state(int svid, int adkd) const;   // adkd 0, 4 or 12
    // Is THIS navigation data (id = nav_data_id() of the words in use) of svid authenticated:
    // verified by tags worth >= Lt_min, received within max_age_s before now_gst (< 0: the newest
    // processed sub-frame) - and not after it (more than a sub-frame): data "received" in the
    // caller's future (its time went back - a replay, a looped recording) doesn't count? ADKD 12
    // authenticates ADKD 0's words (slow MAC): a caller that accepts either asks for both. False
    // after an alert, while a verified Don't use is in force, while the NMA status is stale, and
    // for data of a chain revoked since.
    bool data_authenticated(int svid, int adkd, uint64_t data_id, int64_t now_gst = -1, int64_t max_age_s = 600) const;
    // Some data of svid / adkd was authenticated within max_age_s (same conditions) - for display
    // only: it says nothing about the words a caller is using.
    bool recently_authenticated(int svid, int adkd, int64_t now_gst = -1, int64_t max_age_s = 600) const;
    // Does svid send OSNMA (it is of the subset that does, [SIS] 1): 1 yes (a page with a non-zero
    // OSNMA field), 0 no (8 nominal pages in a row without one: 16 s at least), -1 not known yet.
    // Learnt page by page (no sub-frame lag), kept across a loss of its signal.
    int sends_osnma(int svid) const;
    // How much the engine needs the OSNMA satellites' data: 2 = every sender helps (no public key,
    // no TESLA chain in force, NMA status stale, or keys stopped coming), 1 = chain in force and keys
    // coming (one or two senders suffice). Cheap (no DSM walk), for the receiver's slot choice.
    int needs_data() const;
    Summary summary() const;
    std::vector<Event> take_events();        // the events since the last call (<= 2000 kept, oldest dropped)
    std::vector<std::pair<std::string, int64_t>> stats() const;   // counters by name, non-zero only
    int64_t stat(const std::string& name) const;
    std::vector<std::pair<std::string, int64_t>> sizes() const;   // what it holds (the memory bound, for tests)

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

const char* ev_name(Ev e);

}  // namespace gnss::osnma
