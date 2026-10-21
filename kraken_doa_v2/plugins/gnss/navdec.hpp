#pragma once

// Navigation message decoders: one per tracked channel, made by
// make_navdec(sig, key, prn, ctx) from a registry that the nav_<msg>.cpp files
// fill themselves (no shared file changes per message):
//
//   // nav_inav.cpp
//   namespace gnss { namespace { namespace nav_inav_impl {
//   class Inav : public NavDec { ... };
//   std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<Inav>(key, ctx); }
//   const NavReg reg_nav_inav(Sig::GAL_E1, make);
//   } } }
//
// The receiver (receiver.cpp) hands the decoder every epoch of the channel's
// DATA component (one code period: 1 / 4 / 10 ms) and takes the satellite's
// transmit time ONLY from time_at(): the pseudorange is time_at(k) + the code
// phase inside epoch k. A decoder puts a complete ephemeris into
// ctx->eph[key] (with Eph::t_complete = ctx->host_t), the broadcast time
// relations into ctx->tr, events into ctx->notes (the event log: "G05:
// ephemeris decoded ..."), debug lines into ctx->log. A signal without a
// registered decoder is tracked without one (no time: SBAS today).
//
// What the receiver does for every signal, so a decoder needn't:
// - a SECONDARY CODE registered for the loops' component (signals.hpp:
//   Galileo E1-C's CS25, the B1C / L1C pilots' overlays, B1I D1's NH code) is
//   synchronised from the prompts' signs, then wiped off; the decoder is told
//   where it starts (secondary_sync). On a signal without a pilot (B1I) the
//   prompts it gets are the wiped ones - the NH code's start is the bit edge.
//   On a pilot signal the pilot's polarity is known from it: the data prompt
//   then has an absolute sign (the data symbol x the ICD's fixed data / pilot
//   relation - check it against your sync pattern once)
// - the data component of B1C (in quadrature with its pilot) is turned onto
//   the real axis (SigDef::data_quad)
// - the coherent sums of its loops follow the symbols the decoder reports
//   (sym_epochs / sym_phase), and a sign the decoder knows beyond them
//   (wipe(): the GLONASS meander once the time mark is found) is taken off
//   the prompts of a signal without a pilot, the loops' and the decoder's

#include "eph.hpp"
#include "signals.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnss {

// what the receiver and every decoder share. A module whose state spans
// satellites (SBAS corrections, OSNMA keys / TESLA chain) adds ONE member
// here - the one shared header such a module touches
struct NavCtx {
    std::map<int, Eph> eph;            // the latest complete ephemeris per satellite key (kept across losses)
    IonoUtc iu;                        // GPS Klobuchar + UTC (LNAV page 18, GPS satellites only)
    TimeRefs tr;                       // the systems' time relations (eph.hpp)
    std::vector<std::string> notes;    // events for the decoder's log (taken by decoder.cpp)
    std::vector<std::string> log;      // debug lines (Host::log)
    double host_t = 0;                 // Host::time() of the receiver's newest sample
    // FDMA (GLONASS): the satellite a channel k turned out to carry (a decoder
    // re-keyed it, string 4's slot) and when - the next channel on k starts with
    // that key (and its kept ephemeris) at once; its decoder re-keys if it differs
    struct FdmaKey {
        int key = 0;
        double t = 0;
    };
    std::map<int, FdmaKey> fdma_key;
    // a new decoder run (the receiver's reset): notes / log are left to be taken
    void reset() {
        eph.clear();
        iu = IonoUtc{};
        tr = TimeRefs{};
        fdma_key.clear();
    }
};

class NavDec {
public:
    NavDec(int key_, NavCtx* ctx_) : key(key_), ctx(ctx_) {}
    virtual ~NavDec() = default;
    NavDec(const NavDec&) = delete;
    NavDec& operator=(const NavDec&) = delete;
    // epoch k (code periods since the channel began; only while it is phase
    // tracked, in order): the data component's prompt (complex; on the real
    // axis when the PLL is locked - sign ambiguous unless the pilot's polarity
    // is known, see above); ok = C/N0 over the lock limit; locked_ms = time in
    // phase lock (ms)
    virtual void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) = 0;
    // epoch k was not correlated (heimdall's calibration noise, a gap in the
    // input): the symbol clock runs on through it, its symbol is lost
    virtual void gap(int64_t k) { (void)k; }
    // the satellite's transmit time at the START of epoch k in its own system
    // time (seconds of week; GLONASS: seconds of day) - false until known
    virtual bool time_at(int64_t k, double* t) const = 0;
    virtual bool time_known() const = 0;
    // the epoch the time reference was taken at (the start of the latest frame; -1 = none)
    virtual int64_t ref_epoch() const { return -1; }
    // forget the time and the frame sync until the next frame (the decoder
    // found it inconsistent with the other satellites)
    virtual void drop_time() {}
    // the symbols of the prompts it gets: epoch k starts a symbol when
    // k % sym_epochs() == sym_phase() (-1 = not synchronised yet). The
    // receiver's coherent sums keep within them (a decoder that doesn't say:
    // 1 epoch). After a wipe() the symbols that are left (GLONASS: 20 ms)
    virtual int sym_phase() const { return -1; }
    virtual int sym_epochs() const { return 1; }
    // a sign epoch k's prompt carries beyond its symbol that the decoder knows
    // (+1 / -1; 0 = none known): taken off the prompts of a signal without a
    // pilot - the loops' and the ones handed to epoch() (the GLONASS meander
    // once the time mark gave its phase)
    virtual int wipe(int64_t k) const {
        (void)k;
        return 0;
    }
    // the receiver synchronised the loops' component's secondary code: epoch
    // k0 + n x period starts it (its prompts are wiped from k0 on); k0 < 0 =
    // lost again (prompts unwiped until the next sync)
    virtual void secondary_sync(int64_t k0, int period) {
        (void)k0;
        (void)period;
    }
    // the GPS week of the decoded time (-1 = unknown): the fix's date
    virtual int gps_week() const { return -1; }
    virtual const char* state() const = 0;     // "tracking", "bit sync", "frame sync", "ephemeris" ...
    // extra table details of this satellite (label, value)
    virtual std::vector<std::pair<std::string, std::string>> details() const { return {}; }

    int key;                                    // the satellite (a decoder may re-key it: a GLONASS slot learnt)
    NavCtx* const ctx;
    Sig sig = Sig::GPS_CA;                      // its signal and code (GLONASS: the FDMA channel k) - set by
    int prn = 0;                                // make_navdec right after the factory (not in the constructor)
    int frames = 0, frame_fail = 0;             // good / failed frames (subframes, pages, strings)
    int time_jumps = 0;                         // decoded time vs predicted
    double last_jump_s = 0;
    double last_frame_t = -1;                   // Host time of the last good frame
    int eph_mismatch = 0;                       // ephemeris changed without a new issue of data
};

using NavFactory = std::unique_ptr<NavDec> (*)(int key, NavCtx* ctx);
struct NavReg {
    NavReg(Sig s, NavFactory f);
};
// the decoder of signal s's data component for satellite key (code prn); nullptr: none registered
std::unique_ptr<NavDec> make_navdec(Sig s, int key, int prn, NavCtx* ctx);
bool navdec_available(Sig s);

}  // namespace gnss
