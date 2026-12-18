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
// - the data component of B1C / NavIC L1 (in quadrature with its pilot) is
//   turned onto the real axis (SigDef::data_quad)
// - the coherent sums of its loops follow the symbols the decoder reports
//   (sym_epochs / sym_phase), and a sign the decoder knows beyond them
//   (wipe(): the GLONASS meander once the time mark is found) is taken off
//   the prompts of a signal without a pilot, the loops' and the decoder's.
//   Until the decoder knows its symbol phase the sums are aligned to k %
//   sym_epochs() == 0: a decoder whose symbols are short (GLONASS's 10 ms
//   meander, SBAS / D2's 2 ms) keeps them clean by saying a short
//   sym_epochs() (1, 2 ...) until it has the phase, the real one after
// - every epoch's data prompt reaches epoch(), in order; the decoder does its
//   own symbol / frame sync (bit sync, preambles, the time mark, Viterbi ...)
// - re-keying (GLONASS: the slot from string 4): set `key`; the receiver moves
//   ctx->eph[old] to the new key, decoder.cpp the table row / talker / map
//   point / spoofing entry, and the next channel on that FDMA k starts with it
// - almanacs into ctx->alm[key] let the acquisition of the other satellites
//   of the system skip those below the horizon and search the rest narrowly
// - authentication (OSNMA ...): set `auth` / `auth_by`; other spoofing
//   findings: ctx->hints (spoof.cpp scores both)

#include "eph.hpp"
#include "signals.hpp"

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

namespace gnss {

// a module's spoofing finding (spoof.cpp scores it with its own checks): sent
// again each time it is seen - a finding not seen for 15 s expires
struct SpoofHint {
    std::string check;   // an id unique to the module and the kind: "osnma_tag", "glo_k" ...
    int key = 0;         // the satellite it concerns (0 = none / the whole system)
    int weight = 1;      // 1 a hint, 2 a sign, 3 a strong sign (3 or more in all = "spoofing likely")
    std::string text;    // what the facts / the event log say: "E11: an OSNMA tag failed"
};

// what the receiver and every decoder share. A module whose state spans
// satellites (SBAS corrections, OSNMA keys / TESLA chain, almanac collectors)
// keeps it in its OWN struct, made on first use:
//   SbasState& s = ctx->state<SbasState>();          // one per NavCtx (reset() drops it)
//   const SbasState* s = ctx.find_state<SbasState>();   // (a const NavCtx: nullptr = none yet)
// so no module edits this header. The state is found by its TYPE (typeid): a
// struct in an anonymous / <file>_impl namespace is a different type in every
// .cpp, so one used by two files (nav_sbas.cpp's decoder and the MeasCorrReg
// that reads it in sbas_corr.cpp) goes into a header of the module's own in a
// named namespace (sbas.hpp: namespace gnss::sbas { struct State { ... }; });
// one file's own may stay file-local. State a new decoder run must NOT lose -
// keys learnt from a message sent once in hours (Galileo OSNMA's public key and
// TESLA chain: a DSM-PKR every ~6 h) - is kept_state<T>() instead: reset() keeps it
struct NavCtx {
    std::map<int, Eph> eph;            // the latest complete ephemeris per satellite key (kept across losses)
    // almanacs (or any reduced orbit: Kepler / STATE; GLONASS's as Kepler elements
    // with Eph::k = its FDMA channel) per satellite key: the acquisition predicts a
    // satellite's Doppler and visibility from its ephemeris, else from these
    std::map<int, Eph> alm;
    IonoUtc iu;                        // GPS Klobuchar + UTC (LNAV page 18, GPS satellites only)
    TimeRefs tr;                       // the systems' time relations (eph.hpp)
    std::vector<std::string> notes;    // events for the decoder's log (taken by decoder.cpp)
    std::vector<std::string> log;      // debug lines (Host::log)
    std::vector<SpoofHint> hints;      // spoofing findings (taken by decoder.cpp -> spoof.cpp)
    double host_t = 0;                 // Host::time() of the receiver's newest sample
    // FDMA (GLONASS): the satellite a channel k turned out to carry (a decoder
    // re-keyed it, string 4's slot) and when - the next channel on k starts with
    // that key (and its kept ephemeris) at once, unless that satellite is below
    // the horizon by then; its decoder re-keys if it differs
    struct FdmaKey {
        int key = 0;
        double t = 0;
    };
    std::map<int, FdmaKey> fdma_key;
    // the plugin's options as decoder.cpp got them (key -> value as sent, "" = default):
    // a module's own switches (SBAS: sbas_corr) - kept by reset()
    std::map<std::string, std::string> opt;
    // the receiver's OWN GST estimate for the Galileo OSNMA time-synchronisation rule (seconds;
    // NaN = unknown): the PC clock (pc_clock on), an AUTHENTICATED Galileo fix, or with
    // osnma_cold_start the receiver's own decoded time (decoder.cpp fills it each second);
    // rx_gst_host = the Host::time() it is valid at
    double rx_gst = std::numeric_limits<double>::quiet_NaN();
    double rx_gst_host = 0;
    // a module's shared state (see above)
    template <class T>
    T& state() {
        return get<T>(ext_);
    }
    template <class T>
    const T* find_state() const {
        return find<T>(ext_);
    }
    // ... and one reset() keeps (see above)
    template <class T>
    T& kept_state() {
        return get<T>(kept_);
    }
    template <class T>
    const T* find_kept_state() const {
        return find<T>(kept_);
    }
    // a new decoder run (the receiver's reset): notes / log / hints are left to be taken,
    // opt / rx_gst and the kept states stay
    void reset() {
        eph.clear();
        alm.clear();
        iu = IonoUtc{};
        tr = TimeRefs{};
        fdma_key.clear();
        ext_.clear();
    }

private:
    using States = std::map<std::type_index, std::shared_ptr<void>>;
    States ext_, kept_;
    template <class T>
    static T& get(States& m) {
        std::shared_ptr<void>& p = m[std::type_index(typeid(T))];
        if (!p) p = std::make_shared<T>();
        return *static_cast<T*>(p.get());
    }
    template <class T>
    static const T* find(const States& m) {
        auto it = m.find(std::type_index(typeid(T)));
        return it == m.end() ? nullptr : static_cast<const T*>(it->second.get());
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
    // the GPS week of the decoded time at the time reference - time_at(ref_epoch())
    // as GPS time (-1 = unknown): the fix's date (decoder.cpp adds the week that
    // turns between that frame and the fix). Follow the week's turn at TOW 0 (LNAV:
    // subframe 1 says it only 6 s later)
    virtual int gps_week() const { return -1; }
    // Host time of the last frame that carried its time (checked the running time, or set it):
    // a channel that coasted through a cut has its time again only then (Spoof). Every good frame
    // does in most messages; I/NAV's pages only in words 0 / 5 / 6
    virtual double time_seen_t() const { return last_frame_t; }
    virtual const char* state() const = 0;     // "tracking", "bit sync", "frame sync", "ephemeris" ...
    // extra table details of this satellite (label, value)
    virtual std::vector<std::pair<std::string, std::string>> details() const { return {}; }

    int key;                                    // the satellite (a decoder may re-key it: a GLONASS slot learnt -
                                                // the receiver moves its ctx->eph entry and tells decoder.cpp)
    NavCtx* const ctx;
    Sig sig = Sig::GPS_CA;                      // its signal and code (GLONASS: the FDMA channel k) - set by
    int prn = 0;                                // make_navdec right after the factory (not in the constructor)
    int frames = 0, frame_fail = 0;             // good / failed frames (subframes, pages, strings)
    int time_jumps = 0;                         // decoded time vs predicted
    double last_jump_s = 0;
    double last_frame_t = -1;                   // Host time of the last good frame
    int eph_mismatch = 0;                       // ephemeris changed without a new issue of data
    // its data is another satellite's - one of the two is the other's cross-correlation (a
    // strong satellite's code read through a weaker one's carries its data): dup_key = that
    // satellite (its clock / orbit subframe at the same time, bit for bit), foreign_orbit = an
    // orbit its own system doesn't fly. The receiver drops the weaker channel / this one
    int dup_key = 0;
    bool foreign_orbit = false;
    // navigation-message authentication (Galileo OSNMA, QZSS QZNMA): 0 = none / not
    // yet, +1 = its data authenticated, -1 = a check failed (a strong spoofing sign);
    // auth_by names the scheme ("OSNMA") for the facts
    int auth = 0;
    const char* auth_by = "";
};

using NavFactory = std::unique_ptr<NavDec> (*)(int key, NavCtx* ctx);
struct NavReg {
    NavReg(Sig s, NavFactory f);
};
// the decoder of signal s's data component for satellite key (code prn); nullptr: none registered
std::unique_ptr<NavDec> make_navdec(Sig s, int key, int prn, NavCtx* ctx);
bool navdec_available(Sig s);
// a signal without a pilot and with symbols shorter than 20 ms (SigDef::sym_ms)
// but no decoder registered (SBAS today): a stand-in that decodes nothing and
// only finds the symbols' phase - by energy, LNAV's bit sync over the 2 / 10 ms
// symbols; a signal with a secondary code (B1I D1's NH) from its sync, the bit
// = one code period - so the receiver's coherent sums keep to them (cut at k %
// sym_ms instead they straddled the edges half the time: SBAS at 44 dB-Hz read
// a phase lock of 0.32). Its frames stay 0, time_known() false
std::unique_ptr<NavDec> make_symsync(Sig s, int key, int prn, NavCtx* ctx);

// ---- a satellite with two messages under one key (Eph::msg) ----
// ctx->eph holds one ephemeris per key - the fix's and the searches'. For a satellite that
// sends two (BeiDou D1 / D2 + B-CNAV1, NavIC L5 + L1 SPS) the rule is: the message of the
// signal TRACKED NOW. Its pseudoranges are corrected with that message's group delay
// (Eph::tgd), and the other message's elements may be another issue; both signals are never
// tracked at once (B1I / B1C, L5 / L1: more than the 2.4 MHz apart), so the other message's is
// one kept from the other band. A decoder of such a message therefore
//  - starts with eph_claim(): another message's ephemeris under its key gives way to its own
//    message's last one (eph_last), or is removed until its own comes (its channel is
//    tracked already: the aided search that needed it is done);
//  - checks "changed without a new issue of data" against its own message's last one only
//    (eph_last - AODE, IODE, IODEC count apart: another message's of the same number isn't
//    the same set);
//  - stores with eph_store(): ctx->eph (replacing another message's) and its message's last
struct EphByMsg {
    std::map<std::pair<int, EphMsg>, Eph> last;   // (key, message) -> the last ephemeris of that message
};
Eph* eph_last(NavCtx* ctx, int key, EphMsg m);
void eph_store(NavCtx* ctx, const Eph& e);
// sig: the decoder's signal for the log line ("B1I")
void eph_claim(NavCtx* ctx, int key, EphMsg m, const char* sig);

}  // namespace gnss
