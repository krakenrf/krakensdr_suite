#pragma once

// Signal ID (docs/dev/signal-classifier.md, Runtime): the service's rules for
// which tracks the pages get when several tuners look at overlapping bands,
// as pure functions - sigclass_service.cpp uses them, and
// tools/sigclass_rules_test.cpp checks their invariants on random inputs.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace sigsvc::rules {

// Two tracks of different tuners are one signal (wideband scan's overlapping
// edges, independent tuners on the same band): centres closer than half the
// wider one's width + 500 Hz, widths within 3x.
template <class T>
bool same_signal(const T& a, const T& b) {
    if (a.tuner == b.tuner) return false;
    const double d = a.hz > b.hz ? a.hz - b.hz : b.hz - a.hz;
    if (!(d < 0.5 * std::max(a.bw, b.bw) + 500.0)) return false;
    const double ra = std::max(a.bw, 1.0) / std::max(b.bw, 1.0);
    return ra <= 3.0 && ra >= 1.0 / 3.0;
}

// the better of two views of one signal first: one with a class, then the
// stronger (each tuner has its own antenna: live, one MPT1327 control channel
// read 15 dB SNR on CH0 and 3.6 dB on CH1 - the newer CH1 view, p 0.40, hid
// CH0's sure label) - the view sent last (`sent`: its id was in the previous
// list) counting STICKY_DB stronger -, then (an exact tie at the margin) the
// challenger, then the one in its tuner's latest snapshot (fresh), the more
// recently seen, the more often seen, the lower tuner, the lower frequency.
// A lexicographic key of each view's own values: a strict weak order (a
// margin inside the comparison would not be one - a 1 dB chain a < b < c
// with c 3 dB over a).
// INV-K (2026-11-24): one label per signal - who looked last decides only
// how fresh it looks. The view sent last stays the one sent for as long as
// it is published at all (its tracker holds it, inside its tuner's band, not
// a hidden class: the service's filters before this rule), whichever tuner
// looked last; it hands over only when (1) it is gone, (2) it has no class
// and another view has one, (3) another is at least STICKY_DB stronger. The
// freshness no longer comes first: two antennas within a few dB took turns
// as either band got its look - live, a signal at 416.090 MHz sent as CH0's
// view (26.6 dB, "DMR") and CH1's (26.4 dB, "MPT1327") in turn (until
// 59795de always, then (8837d87, INV-J) whenever the sent view went stale
// while the other was fresh: 33 changes, 6 class flips in 100 s with two
// overlapping tuners on one recording). A brand-new signal (nothing sent):
// classed, then the SNR, then fresh - fresh before the class and the SNR
// (the old order) cannot be kept together with a sticky margin that ignores
// freshness: a sent stale view S, a fresh O1 1 dB under it and a stale O2
// 3.5 dB over it would make S < O2 < O1 < S - not an order.
constexpr double STICKY_DB = 3.0;
template <class T>
bool better(const T& a, const T& b) {
    if (a.cls.empty() != b.cls.empty()) return !a.cls.empty();
    const double sa = double(a.snr) + (a.sent ? STICKY_DB : 0.0), sb = double(b.snr) + (b.sent ? STICKY_DB : 0.0);
    if (sa != sb) return sa > sb;
    if (a.sent != b.sent) return !a.sent;
    if (a.fresh != b.fresh) return a.fresh;
    if (a.seen_real != b.seen_real) return a.seen_real > b.seen_real;
    if (a.hits != b.hits) return a.hits > b.hits;
    if (a.tuner != b.tuner) return a.tuner < b.tuner;
    return a.hz < b.hz;
}

// One signal seen by two (or more) tuners is sent once: the tracks are taken
// best first, each unless a same_signal() one was taken already. A kept one
// then carries the FRESHNESS of its signal: fresh if it or any same_signal()
// view is, seen_real the latest of them (the page's age the smallest - the
// label does not fade while some tuner still sees the signal); everything
// else is its own. Result sorted by hz. Invariants (tested): a subset of the
// input, every kept track unchanged but for that freshness (a self-move once
// emptied the strings of every track in front of the first dropped one); no
// two kept tracks are same_signal(); every dropped one has a kept
// same_signal() one of another tuner that is better(); one tuner's tracks
// never drop each other; sorted by hz; idempotent. INV-K: with the views
// kept marked `sent` and fed back, the same views are kept whatever the
// freshness does, as long as no class comes or goes and no SNR moves 1.5 dB
// or more from where it was when they were chosen (pairwise less than
// STICKY_DB): every view dropped before is still preceded by the view that
// dropped it (sent: + STICKY_DB), and the kept ones never meet each other.
// A sent view that went, lost its class to a classed one, or was overtaken
// by STICKY_DB is replaced at once.
template <class T>
void drop_overlap_duplicates(std::vector<T>& pub) {
    const auto by_hz = [](const T& a, const T& b) { return a.hz < b.hz; };
    if (pub.size() < 2) return;
    bool multi = false;
    double max_bw = 0.0;
    for (const T& k : pub) {
        multi = multi || k.tuner != pub[0].tuner;
        max_bw = std::max(max_bw, k.bw);
    }
    if (!multi) {
        std::sort(pub.begin(), pub.end(), by_hz);
        return;
    }
    const size_t n = pub.size();
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; i++) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return better(pub[a], pub[b]); });
    const double reach = 0.5 * max_bw + 500.0;   // (no partner is farther)
    std::vector<std::pair<double, size_t>> taken;  // (hz, index), sorted by hz
    std::vector<uint8_t> keep(n, 0);
    for (size_t i : order) {
        const auto lo = std::lower_bound(taken.begin(), taken.end(), std::make_pair(pub[i].hz - reach, size_t(0)));
        bool dup = false;
        for (auto it = lo; it != taken.end() && it->first <= pub[i].hz + reach && !dup; ++it)
            dup = same_signal(pub[it->second], pub[i]);
        if (dup) continue;
        keep[i] = 1;
        taken.insert(std::upper_bound(taken.begin(), taken.end(), std::make_pair(pub[i].hz, i)), std::make_pair(pub[i].hz, i));
    }
    // the signal's freshness on the kept views (from the input values, before any is changed)
    std::vector<std::pair<double, size_t>> all(n);
    for (size_t i = 0; i < n; i++) all[i] = {pub[i].hz, i};
    std::sort(all.begin(), all.end());
    std::vector<uint8_t> fr(n, 0);
    std::vector<double> seen(n, 0.0);
    for (size_t i = 0; i < n; i++) {
        if (!keep[i]) continue;
        bool f = pub[i].fresh;
        double sr = pub[i].seen_real;
        for (auto it = std::lower_bound(all.begin(), all.end(), std::make_pair(pub[i].hz - reach, size_t(0)));
             it != all.end() && it->first <= pub[i].hz + reach; ++it)
            if (same_signal(pub[i], pub[it->second])) {
                f = f || pub[it->second].fresh;
                sr = std::max(sr, pub[it->second].seen_real);
            }
        fr[i] = f;
        seen[i] = sr;
    }
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        if (!keep[i]) continue;
        pub[i].fresh = fr[i] != 0;
        pub[i].seen_real = seen[i];
        if (w != i) pub[w] = std::move(pub[i]);   // (never a self-move)
        w++;
    }
    pub.resize(w);
    std::sort(pub.begin(), pub.end(), by_hz);
}

// --- tuners in turn (wideband scan, independent mode, generic RTL-SDRs) -------

// a tuner as the scheduler sees it. The band fields belong to the BAND the
// tuner stands for (tuners on one band carry the same values; regroup()
// says where they go when tuners move)
struct TunerSlot {
    uint64_t hz = 0;               // its centre (0 = none)
    int64_t settle_until_ms = 0;   // retuned: no look before this
    uint64_t looks = 0;            // looks at its band since the band's start (mode change, switch-on, retune)
    int64_t last_seq = -1;         // the look number of the band's latest look (-1: none; a new band: its tuner's own) - the tokens
    int64_t turn_seq = -1;         // the band's place in the turn: its latest look, a new band's start (the oldest goes first)
    int64_t prio_seq = INT64_MIN;  // the TUNER's own: the look number of its latest look ahead of the turn (as its
                                   // band's lead) - never copied between tuners: a tuner hopping onto another
                                   // tuner's band and off again got that band's token and overtook twice
    int64_t ready_ms = 0;          // when the band began waiting for its first look (first come, first served)
};

// tuners within this of each other are on one band: one look serves them all
constexpr uint64_t SAME_BAND_HZ = 1000;

inline uint64_t hz_dist(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

// per tuner the tuner that stands for its band (the lowest-numbered one on
// it; -1: no frequency). Invariants (tested): rep[rep[i]] == rep[i];
// rep[i] <= i; |hz[i] - hz[rep[i]]| <= SAME_BAND_HZ; two representatives
// are never on one band.
inline std::vector<int> band_reps(const std::vector<TunerSlot>& t) {
    std::vector<int> rep(t.size(), -1);
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i].hz == 0) continue;
        rep[i] = int(i);
        for (size_t j = 0; j < i; j++)
            if (rep[j] == int(j) && hz_dist(t[i].hz, t[j].hz) <= SAME_BAND_HZ) {
                rep[i] = int(j);
                break;
            }
    }
    return rep;
}

// After tuners moved: which old slot's tracker each representative takes
// (src; -1 a new, empty one) and whether it continues that slot's BAND (same
// - then also its band fields; else the band is new). old_band_hz[s]: the
// band slot s's tracker served (0: none - not a representative). A band that
// stays occupied keeps its tracker whichever tuner now stands for it (it holds
// absolute Hz: no gap in its labels when a lower tuner joins or the lead
// leaves); a tuner that moved to a band nobody was on keeps its own tracker -
// the old band's tracks stay out of sight and come back if it returns - unless
// another tuner continues that old band, then it starts empty. Invariants
// (tested, INV-E): a representative on a band some old slot served continues
// exactly that slot; no tracker goes to two; a representative not continuing
// a band gets a tracker of no band now occupied.
struct Regroup {
    std::vector<int> src;
    std::vector<uint8_t> same;
};
inline Regroup regroup(const std::vector<uint64_t>& old_band_hz, const std::vector<TunerSlot>& t, const std::vector<int>& rep) {
    const size_t M = t.size();
    Regroup g{std::vector<int>(M, -1), std::vector<uint8_t>(M, 0)};
    std::vector<uint8_t> taken(old_band_hz.size(), 0);
    for (size_t r = 0; r < M; r++) {
        if (rep[r] != int(r)) continue;
        for (size_t s = 0; s < old_band_hz.size(); s++)
            if (!taken[s] && old_band_hz[s] != 0 && hz_dist(old_band_hz[s], t[r].hz) <= SAME_BAND_HZ) {
                g.src[r] = int(s);
                g.same[r] = 1;
                taken[s] = 1;
                break;
            }
    }
    for (size_t r = 0; r < M; r++)
        if (rep[r] == int(r) && g.src[r] < 0 && r < old_band_hz.size() && !taken[r]) {
            g.src[r] = int(r);   // (its own: the old band's tracks out of sight)
            taken[r] = 1;
        }
    return g;
}

// The tuners' frequencies now (hz; 0 = none): a retuned tuner (not a first
// sight) settles settle_ms; the bands (reps), and - when anything changed
// (moved) - which tracker each band continues (the result's src, to apply to
// the trackers) and its band fields: a band that goes on keeps its looks, its
// last look; a new band starts at 0 looks (a first look ahead of its turn,
// waiting from its settle's end) with its turn counted from now (seq_now:
// behind every band looked before it); a tuner's token is its own (prio_seq
// is never copied); the tuners sharing a band carry its other fields.
inline Regroup update_bands(std::vector<TunerSlot>& slots, std::vector<uint64_t>& band_hz, std::vector<int>& reps,
                            const std::vector<uint64_t>& hz, int64_t now_ms, int64_t settle_ms, int64_t seq_now, bool& moved) {
    const size_t M = hz.size();
    moved = slots.size() != M || reps.size() != M;
    slots.resize(M);
    band_hz.resize(M, 0);
    const std::vector<TunerSlot> before = slots;
    for (size_t i = 0; i < M; i++) {
        TunerSlot& s = slots[i];
        if (hz[i] == s.hz) continue;
        if (s.hz != 0 && hz[i] != 0) s.settle_until_ms = now_ms + settle_ms;
        s.hz = hz[i];
        moved = true;
    }
    if (!moved) return Regroup{};
    const std::vector<int> nr = band_reps(slots);
    Regroup g = regroup(band_hz, slots, nr);
    for (size_t i = 0; i < M; i++) {
        if (nr[i] != int(i)) continue;
        TunerSlot& s = slots[i];
        if (g.same[i]) {
            const TunerSlot& o = before[size_t(g.src[i])];
            s.looks = o.looks;
            s.last_seq = o.last_seq;
            s.turn_seq = o.turn_seq;
            s.ready_ms = o.ready_ms;
        } else {
            s.looks = 0;
            s.ready_ms = std::max(now_ms, s.settle_until_ms);
            s.turn_seq = seq_now;   // (its turn counts from now: behind the bands looked before - INV-A; its
                                    // last look stays the tuner's own - the tokens: a never-looked band would block them)
        }
        band_hz[i] = s.hz;
    }
    for (size_t i = 0; i < M; i++) {
        const int r = nr[i];
        if (r == int(i)) continue;
        band_hz[i] = 0;
        if (r < 0) continue;
        slots[i].looks = slots[size_t(r)].looks;
        slots[i].last_seq = slots[size_t(r)].last_seq;
        slots[i].turn_seq = slots[size_t(r)].turn_seq;
        slots[i].ready_ms = slots[size_t(r)].ready_ms;
    }
    reps = nr;
    return g;
}

// A restart (Signal ID switched on, an operating-mode change; the trackers
// were cleared): every band's next look is a first look again (no looks,
// waiting from now - or from its settle's end), and that is all - the bands,
// their turn and latest look, the tuners' tokens and the worker's cursor go
// on. Restarts must not decide who is looked at: with every band waiting
// from the same moment, pick_band's tie (the older latest look first) takes
// the band whose latest look is the oldest, so with nothing retuned the
// order goes on across any number of restarts (INV-H). A tuner that moved
// meanwhile (the slots are not followed while off or in coherent mode) is a
// retune at the next update_bands: it settles. Until 2026-11-24 a restart
// cleared the slots: every band tied with the same token, ties went in
// cursor order and a first look did not move the cursor - restarts faster
// than a round of first looks looked at the same low-numbered tuners every
// time (the reviewer's model, 1200 s, Signal ID toggled every 3 s: looks
// [200, 200, 83, 4, 0]). Keeping only each tuner's latest look and token
// was not enough: a band a tuner shares after the restart took its lead's
// latest look, and a tuner whose band was renewed so after every restart
// was the "oldest" every time (the model: one band 8 looks in a row).
inline void restart_bands(std::vector<TunerSlot>& slots, int64_t now_ms) {
    for (TunerSlot& s : slots) {
        s.looks = 0;
        s.ready_ms = std::max(now_ms, s.settle_until_ms);
    }
}

// The next band to look at. -1: none ready (no frequency, or settling after
// a retune). Two passes:
//  - a band that has had no look since its start (switch-on, mode change,
//    retune) is taken AHEAD of its turn (first_look = true; the cursor stays)
//    - first come first served (ready_ms) - but only while it holds its
//    token: a band that took a look ahead of its turn gets the next one only
//    after every other ready band has had a look since (prio_seq < their
//    last_seq). A tuner retuned again and again (a scanner, a user stepping a
//    pane) once took every other look: 120 s with one tuner retuned every
//    2.8 s gave looks [1, 42, 41, 8, 1]
//  - else the ready band whose latest look is the oldest (turn_seq; a
//    new band's counts from its start; rr moves past it). With nothing
//    retuned this is the old round robin exactly.
// Ties in either pass: the band whose latest look (last_seq) is older, then
// cursor order from rr - except two bands both waiting for their first look
// in the second pass (their tokens spent, both new since the same look): the
// one that began waiting first goes first (ready_ms; until 2026-11-24 the
// older latest look - a band whose lead had just taken over another tuner's
// new band then overtook a band waiting since before it a second time:
// INV-C, found by the rules test's S1 model, seed 99; the same scenario
// without S1 at a 45 ms analysis). After a restart (restart_bands: every band
// new, the same ready_ms and turn) this makes every pick, while nothing is
// retuned, the band whose latest look is the oldest - restarts do not change
// the order (INV-H).
// Invariants (tested, R = ready bands): INV-A every band ready and not
// retuned through 2R consecutive looks gets one in them (restarts
// included); INV-B a single retune, nothing else changing, gets its first
// look before any other band's next one; INV-C a band waiting for its first
// look is overtaken at most once by each band that began waiting later;
// INV-D without retunes the order is the cursor's round robin; INV-H with
// restarts (mode changes, Signal ID toggled) at any rate and nothing
// retuned, every band gets at least 1 / (2R) of the looks of any stretch of
// at least 4R looks; the pick is a representative with a frequency, not
// settling.
inline int pick_band(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t now_ms, bool& first_look) {
    const int M = int(t.size());
    first_look = false;
    if (M == 0) return -1;
    rr = ((rr % M) + M) % M;
    const auto ready = [&](int i) { return rep[size_t(i)] == i && t[size_t(i)].hz != 0 && now_ms >= t[size_t(i)].settle_until_ms; };
    const auto token = [&](int i) {
        for (int j = 0; j < M; j++)
            if (j != i && ready(j) && !(t[size_t(j)].last_seq > t[size_t(i)].prio_seq)) return false;
        return true;
    };
    // (ties: the older latest look first, then cursor order - INV-H)
    const auto older = [&](int i, int p) { return t[size_t(i)].last_seq < t[size_t(p)].last_seq; };
    int pick = -1;
    for (int k = 0; k < M; k++) {   // ahead of the turn
        const int i = (rr + k) % M;
        if (!ready(i) || t[size_t(i)].looks != 0 || !token(i)) continue;
        if (pick < 0 || t[size_t(i)].ready_ms < t[size_t(pick)].ready_ms ||
            (t[size_t(i)].ready_ms == t[size_t(pick)].ready_ms && older(i, pick)))
            pick = i;
    }
    if (pick >= 0) {
        first_look = true;
        return pick;
    }
    // (two first looks tied in the turn: first come first served, as ahead of the turn - INV-C)
    const auto before = [&](int i, int p) {
        const TunerSlot &a = t[size_t(i)], &b = t[size_t(p)];
        if (a.looks == 0 && b.looks == 0 && a.ready_ms != b.ready_ms) return a.ready_ms < b.ready_ms;
        return older(i, p);
    };
    for (int k = 0; k < M; k++) {   // the oldest look
        const int i = (rr + k) % M;
        if (!ready(i)) continue;
        if (pick < 0 || t[size_t(i)].turn_seq < t[size_t(pick)].turn_seq ||
            (t[size_t(i)].turn_seq == t[size_t(pick)].turn_seq && before(i, pick)))
            pick = i;
    }
    if (pick >= 0) rr = (pick + 1) % M;
    return pick;
}

// a look at band `ch` (number seq) happened: its band fields on every tuner on it
inline void note_look(std::vector<TunerSlot>& t, const std::vector<int>& rep, int ch, bool first_look, int64_t seq) {
    for (size_t i = 0; i < t.size(); i++) {
        if (rep[i] != ch) continue;
        t[i].looks++;
        t[i].last_seq = seq;
        t[i].turn_seq = seq;
        if (first_look && int(i) == ch) t[i].prio_seq = seq;   // (the lead's own)
    }
}

// the longest a track nobody sees keeps its label (INV-F): wall time since it
// was last seen, whatever its band's looks
constexpr double TRACK_CEILING_S = 180.0;

// --- the published track ids (INV-I) -------------------------------------------
// The pages key a label's row, a list row and a press held across a state
// message by the track id. A tracker numbers its own tracks (1, 2, ... - a
// new tracker starts at 1 again), so the id the pages get is the service's
// own: each tracker carries a book (its track id -> the published id), which
// moves with the tracker (regroup), and a track the book has not seen yet
// gets the next number of ONE counter of the whole run. Invariants (tested):
// (a) the ids published at one time are distinct; (b) within a run an id is
// never published for two different tracks (one tracker instance's one
// track); (c) a track keeps its id for as long as its tracker holds it -
// across any regrouping that keeps its band occupied (INV-E keeps the
// tracker). Ids are 1, 2, 3, ... : far below 2^53 (JSON, JavaScript) - at
// 1000 new tracks a second that is 285 000 years. Until 2026-11-24 the id
// was the tracker's id x 8 + its slot: a band whose lead changed gave its
// tracks new ids (9 -> 10 ...), and after a swap or a new tracker in a slot
// an id that had named one signal named another.
struct TrackPubId {
    int id = 0;          // the tracker's track id
    int64_t pub = 0;     // the id the pages get
};
// the tracker's tracks now (after its update): the book follows them, new
// ones numbered from next_pub (the run's counter)
inline void follow_ids(std::vector<TrackPubId>& book, const std::vector<int>& ids_now, int64_t& next_pub) {
    std::vector<TrackPubId> nb;
    nb.reserve(ids_now.size());
    for (int id : ids_now) {
        int64_t pub = -1;
        for (const TrackPubId& e : book)
            if (e.id == id) {
                pub = e.pub;
                break;
            }
        if (pub < 0) pub = ++next_pub;
        nb.push_back({id, pub});
    }
    book = std::move(nb);
}
// a track's published id (-1: not in the book)
inline int64_t pub_id(const std::vector<TrackPubId>& book, int id) {
    for (const TrackPubId& e : book)
        if (e.id == id) return e.pub;
    return -1;
}


// The CPU budget: analysis takes at most `share` of the wall time - after a
// look the next starts `plan()` seconds after this one's start (the analysis
// time / share, clamped to [min_s, max_s], as before). A band's FIRST look
// may skip that rest (its labels show a round earlier); the analysis it did
// not wait for is a debt, at most `debt_cap_s`, paid back by the following
// periods (each at most doubled). Invariants (tested): with no first looks
// the periods are exactly the old rule's; the debt stays within [0, the
// largest cap so far] (the cap follows the analysis time); the analysis over
// any stretch is within share x the time + the cap (+ the max_s clamp's
// excess, as before); normal looks pay the debt back (where the max_s clamp
// leaves room: analysis <= max_s x share / 2 - beyond, it only blocks first
// looks).
struct Budget {
    double share = 0.04, min_s = 1.0, max_s = 10.0;
    double debt_s = 0.0;
    double planned_s = 0.0;   // the period planned after the latest look
    double plan(double ana_s) {
        const double r = std::min(debt_s, ana_s);
        planned_s = std::clamp((ana_s + r) / share, min_s, max_s);
        return planned_s;
    }
    // may the next look start already, elapsed_s after the latest one's start?
    bool may_skip(double elapsed_s, double ana_s, double debt_cap_s) const {
        return debt_s + std::max(0.0, ana_s - elapsed_s * share) <= debt_cap_s;
    }
    // the next look starts elapsed_s after the latest one's start
    void started(double elapsed_s, double ana_s) {
        const double covered = elapsed_s * share;
        if (elapsed_s >= planned_s - 1e-3) debt_s = std::max(0.0, debt_s - std::max(0.0, covered - ana_s));   // waited: paid
        else debt_s = std::max(0.0, debt_s + ana_s - covered);                                               // early: owed
    }
};

// R6's budget across modes (2026-12-06): sweep mode's looks run on their own Budget (share 0.15,
// no floor per snapshot - min_s 0; the 10 s ceiling), the other modes' on theirs (4 %, 1 .. 10 s).
// ONE clock: the next look, whichever mode, waits out the period the latest look planned (`last`
// names the budget that planned it); a first look may skip that rest only when the latest look was
// of its own mode - never across a change between sweep mode and the others. TWO debts: each
// Budget's debt is run up only by its own mode's first looks and paid only by the periods its own
// looks planned (at a change the period waited out is the latest look's, so it pays THAT mode's
// debt). Invariants (tested, run_mode_budget): (a) a look of the other modes plans exactly the old
// rule's period from its own debt, and without sweep-mode looks the periods are exactly the old
// rule's; (b) a sweep-mode look never changes the other modes' debt, nor theirs sweep mode's;
// (c) no look starts before the latest look's period across a change of mode; (d) each mode's
// analysis <= its share x the time after its looks (each look owns the time to the next look's
// start) + its debt cap + one look; the total over any run <= 0.15 x W + both caps + one look.
// Mode class: 0 the other modes, 1 sweep mode.
struct ModeBudgets {
    Budget b[2];
    int last = -1;   // the class whose look planned the period running now (-1: no look yet)
    ModeBudgets() {
        b[1].share = 0.15;
        b[1].min_s = 0.0;
    }
    double planned_s() const { return last < 0 ? 0.0 : b[last].planned_s; }
    bool may_skip(int m, double elapsed_s, double ana_s, double debt_cap_s) const {
        if (last >= 0 && last != m) return false;   // (no skip across a change of mode)
        return b[m].may_skip(elapsed_s, ana_s, debt_cap_s);
    }
    // the next look (of class m) starts elapsed_s after the latest one's start
    void started(int m, double elapsed_s, double ana_s) {
        if (last < 0) return;
        b[last].started(elapsed_s, ana_s);   // (across a change: waited out - pays the latest look's own mode)
        (void)m;
    }
    double plan(int m, double ana_s) {
        last = m;
        return b[m].plan(ana_s);
    }
};

// --- sweep mode: looks on a held round (2026-12-06) ---------------------------------
// docs/dev/signal-classifier.md, "Sweep mode: looks on a held round" (the contract C2,
// R1 - R12; the receiver's part). The rules below are pure: no clock, no hidden state.

// R4: which round the next hold takes. Per hop of the plan (index h): hot = busy (R5)
// or holding a track; in_view = its band meets a window some page shows zoomed in;
// last_seq = the number of the hold that last looked at it (-1: never - since the
// range was set; kept over a disable and a mode change, so a restart of the service
// changes nothing). rounds: per round its hops (round r of the plan: the k-th tuner's
// hop blo[k] + r where that is below bhi[k]).
struct SweepHop {
    bool hot = false;
    bool in_view = false;
    int64_t last_seq = -1;
    // R4b: its latest look left a track seen once that the one-hit rule held back (a class, not
    // hidden, not sure) - one_hit; that latest look was itself a confirming look - confirmed
    bool one_hit = false;
    bool confirmed = false;
};
// R4b: the hop wants a confirming look - once per ordinary look (never two in a row)
inline bool sweep_wants_confirm(const SweepHop& s) { return s.one_hit && !s.confirmed && s.last_seq >= 0; }
// holds: the holds taken so far (the slot counter). Every fourth hold (holds % 4 == 3)
// goes to the round robin; the other three to the busy queue while it is not empty
// (else to the round robin as well). rr = which queue the pick came from.
// Busy queue (rounds with a hot hop), best first:
//  (1) a hot hop never looked at that is in view: more such hops first, then the lower round;
//  (2) a hot hop never looked at: more such hops first, then the lower round;
//  (3) the rest by their hot hop looked at longest ago (the oldest last_seq), a tie of
//      that age broken by in view (a round with a hot hop in view first), then more hot
//      hops of that age, then the lower round. ("in view" only breaks a tie: as a class of
//      its own ahead of the age two in-view busy rounds would take every busy slot and a
//      third busy round would wait for the round robin - 4 R holds, not the bound below.)
// Round robin (over every round that has a hop): the round whose oldest hop was looked
// at longest ago (never = -1 first), then the lower round.
// Invariants (tested, tools/sigclass_rules_test.cpp): P1 every round with a hop is
// looked at within 4 R holds, whatever the hot map does from hold to hold; P2 while a
// hot hop never looked at exists, every busy-slot pick holds one (it waits for no hop
// looked at before, the round-robin slot apart); P3 with the hot map fixed, no hot hop
// waits more than floor(4 B / 3) + 2 holds for its next look (B = rounds with a hot hop);
// P4 the choice is a function of its arguments only, unchanged when every last_seq is
// shifted by a constant (no clock). Returns -1 when no round has a hop.
// R4b, the confirming look (2026-12-06): a round with a hop that wants one
// (sweep_wants_confirm: its latest look, an ordinary one, left a one-hit track the one-hit rule
// held back) goes ahead of the busy queue's tiers (1) - (3) in a busy slot (tier 0: the wanting hop
// looked at longest ago first, then the lower round); never in the round-robin slot. `confirm`
// says the pick was one: the caller then marks EVERY hop of the round `confirmed` (its look was a
// confirming one), so no hop gets two confirming looks in a row and a round's confirm wants an
// ordinary look of it first. With R4b the invariants are (tested, run_choose):
//  P1 unchanged (the round-robin slot is untouched);
//  P2 while a hot hop never looked at exists, every busy-slot pick that is NOT a confirming look
//     holds one;
//  P3 with the hot map fixed, no hot hop waits more than 4 B + 2 holds - three times the bound
//     without R4b: a confirming hold needs an ordinary hold of its round since its last one, so of
//     any 4 holds (1 round robin, 3 busy) at least 1 is an ordinary busy pick; in the worst case
//     (every ordinary look leaves a one-hit track) the busy slots go confirm, confirm, ordinary.
//     A hop that makes a new one-hit track in every look therefore cannot starve the others;
//  P5 when some round wants a confirming look, every busy-slot pick is a confirming one, and a
//     confirming pick holds a hop that wants one (the earliest-looked such hop first);
//  P6 no hop gets two confirming looks in a row.
inline int choose_round(const std::vector<SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr,
                        bool& confirm) {
    const int R = int(rounds.size());
    rr = false;
    confirm = false;
    struct Key {
        int tier = 4;
        int64_t a = 0, b = 0, c = 0;   // compared in order, smaller first
    };
    const auto less = [](const Key& x, const Key& y) {
        if (x.tier != y.tier) return x.tier < y.tier;
        if (x.a != y.a) return x.a < y.a;
        if (x.b != y.b) return x.b < y.b;
        return x.c < y.c;
    };
    int best_busy = -1, best_rr = -1;
    Key kb, kr;
    for (int r = 0; r < R; r++) {
        if (rounds[size_t(r)].empty()) continue;
        int n1 = 0, n2 = 0, nhot = 0;
        int64_t oldest_hot = std::numeric_limits<int64_t>::max(), oldest = std::numeric_limits<int64_t>::max();
        int64_t oldest_confirm = std::numeric_limits<int64_t>::max();
        bool wants_confirm = false;
        bool view_at_oldest = false;
        int n_at_oldest = 0;
        for (int h : rounds[size_t(r)]) {
            const SweepHop& s = hop[size_t(h)];
            oldest = std::min(oldest, s.last_seq);
            if (sweep_wants_confirm(s)) {
                wants_confirm = true;
                oldest_confirm = std::min(oldest_confirm, s.last_seq);
            }
            if (!s.hot) continue;
            nhot++;
            if (s.last_seq < 0) {
                n2++;
                if (s.in_view) n1++;
            }
        }
        for (int h : rounds[size_t(r)]) {
            const SweepHop& s = hop[size_t(h)];
            if (s.hot) oldest_hot = std::min(oldest_hot, s.last_seq);
        }
        for (int h : rounds[size_t(r)]) {
            const SweepHop& s = hop[size_t(h)];
            if (s.hot && s.last_seq == oldest_hot) {
                n_at_oldest++;
                view_at_oldest = view_at_oldest || s.in_view;
            }
        }
        const Key k_rr{0, oldest, r, 0};
        if (best_rr < 0 || less(k_rr, kr)) {
            best_rr = r;
            kr = k_rr;
        }
        if (nhot == 0 && !wants_confirm) continue;
        Key k;
        if (wants_confirm) k = {0, oldest_confirm, r, 0};   // R4b
        else if (n1 > 0) k = {1, -n1, r, 0};
        else if (n2 > 0) k = {2, -n2, r, 0};
        else k = {3, oldest_hot, view_at_oldest ? 0 : 1, int64_t(-n_at_oldest) * (int64_t(1) << 32) + r};
        if (best_busy < 0 || less(k, kb)) {
            best_busy = r;
            kb = k;
        }
    }
    if (best_rr < 0) return -1;
    if (holds % 4 != 3 && best_busy >= 0) {
        confirm = kb.tier == 0;
        return best_busy;
    }
    rr = true;
    return best_rr;
}
// (R4 alone: no hop wants a confirming look)
inline int choose_round(const std::vector<SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    bool confirm = false;
    return choose_round(hop, rounds, holds, rr, confirm);
}

// R6: holds take at most `share` of the time - the next hold is asked for no earlier
// than hold_ms / share after the latest hold BEGAN (its first packet, as the tap saw it:
// a hold begins when the sweep comes to its round, which can be a sweep after the ask).
// Invariants (tested): no two hold starts closer than ceil(hold_ms / share); over any
// window W the time held is at most share x W + hold_ms (each hold lasting hold_ms).
inline int64_t next_hold_ms(int64_t last_start_ms, int64_t hold_ms, double share) {
    if (last_start_ms == std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
    return last_start_ms + static_cast<int64_t>(std::ceil(static_cast<double>(hold_ms) / share));
}

// R9: expiry by looks at the track's hop (sweep mode only; the 45 s / 6 looks / 180 s rules
// and INV-F's ceiling do not apply - a hop's next look can be minutes away). The hop's tracker
// runs on a clock that counts ITS looks (look n at n); a track last seen at look `last` goes when
// SWEEP_MISSED_LOOKS looks in a row did not have it - checked AFTER the look's update, so a
// track seen in a look never goes in that look. (The core's own expiry, run at the start of an
// update, is set beyond it: SWEEP_MISSED_LOOKS + 0.5 looks.) Invariants (tested): a track seen
// in look n stays through looks n + 1 .. n + SWEEP_MISSED_LOOKS - 1 and goes after look n +
// SWEEP_MISSED_LOOKS if not seen again; a track seen in a look never goes in that look.
constexpr int SWEEP_MISSED_LOOKS = 3;
inline bool sweep_track_gone(double look_now, double last_seen_look) {
    return look_now - last_seen_look >= SWEEP_MISSED_LOOKS - 1e-9;
}

// R8 / R10: a hop's track as the sweep's list sends it. The hop's band: its centre +-
// step / 2, inside the sweep's range [start, stop]. The hop's tracker sees its whole
// capture (the core's detections reach +-0.47 fs, 172 kHz past the hop's band at 2.4 MS/s),
// so a track belongs to the hop whose band holds its centre (`sweep_hop_owns`). Its band
// (`sweep_hop_band`, the core's lo_hz / hi_hz): a BAND-FILLING track's (the core's
// fills_band, or the part inside the hop's band covers >= 90 % of it) is limited to the
// hop's band - so a wide signal's pieces in neighbouring hops meet EXACTLY at the edge the
// two hop bands share (a band-filling track's core band is the capture +-0.47 fs); any other
// track's only to what its snapshot saw and to the sweep's range (a 1.5 MHz signal whose top
// lies past its hop's edge keeps its whole bracket - R10, D2 of 2026-12-06). Returns the
// band-filling flag. A band-filling piece whose centre lies OUTSIDE the range belongs to the
// end hop its band reaches into: the last hop's centre can lie past `stop` (H = ceil(span /
// step)), and so does a band-filling track's centre there (its capture's) - by its centre
// alone no hop would own that piece and a wide signal over the range's top would lose it. The
// same holds for a track that is NOT band-filling once more than SWEEP_STRADDLE_HZ of it lies
// inside the range (2026-12-06, R3's random test: a signal 800.36 - 806.81 MHz in a sweep to
// 801.21 - the end hop's capture saw 800.36 - 802.23, centroid past the range - was lost
// whole although 846 kHz of it is in the range); a track with SWEEP_STRADDLE_HZ or less inside
// the range (a narrow signal just past it, a skirt) stays out.
constexpr double SWEEP_STRADDLE_HZ = 50e3;   // (R10 (3) too)
inline void sweep_hop_bounds(double f0, double step, int h, double start, double stop, double& blo, double& bhi) {
    const double c = f0 + static_cast<double>(h) * step;
    blo = std::max(start, c - 0.5 * step);
    bhi = std::min(stop, c + 0.5 * step);
}
inline bool sweep_hop_owns(double centre_hz, double lo_hz, double hi_hz, bool fills, double start, double stop, double blo,
                           double bhi) {
    if (centre_hz >= blo && centre_hz < bhi) return true;
    if (centre_hz >= start && centre_hz < stop) return false;                                          // in the range: another hop's
    if (!fills && !(std::min(hi_hz, stop) - std::max(lo_hz, start) > SWEEP_STRADDLE_HZ)) return false;   // past it, little inside
    if (std::min(hi_hz, bhi) <= std::max(lo_hz, blo)) return false;                                    // nothing of it in this hop
    return centre_hz < start ? blo <= start : bhi >= stop;               // past the range: its end hop's
}
inline bool sweep_hop_band(double core_lo, double core_hi, bool core_fills, double start, double stop, double blo, double bhi,
                           double& lo, double& hi) {
    const double clo = std::clamp(core_lo, blo, bhi), chi = std::clamp(core_hi, blo, bhi);
    const bool fill = core_fills || (chi - clo) >= 0.9 * (bhi - blo);
    if (fill) {
        lo = clo;
        hi = chi;
    } else {
        lo = std::clamp(core_lo, start, stop);
        hi = std::clamp(core_hi, start, stop);
    }
    return fill;
}

// R10: one label for a wide signal, whatever the grid (2026-12-06). T has: hop (the hop whose
// tracker holds it), id, cls, lo, hi, hz, bw, p, snr, age, fill (its band fills its hop's band,
// or the core's fills_band), seen_real, fresh, and band_lo / band_hi (its hop's band: the hop
// centre +- SWEEP_STEP_HZ / 2 within the sweep's range). Neighbouring hops: |hop difference| ==
// 1, their shared edge E = the lower one's band_hi. "Reaches E": lo <= E + touch_hz (from
// above) / hi >= E - touch_hz (from below). Three sentences:
// (1) MEMBERS: band-filling tracks of neighbouring hops that both reach their shared edge are
//     linked whatever their classes; a GROUP is a connected component of links (a band-filling
//     track with no link is a group of one). A group of 2+ members is sent as ONE track: id the
//     lowest of its members; class the one with the largest sum of p over the members (a tie: a
//     non-empty class before "", then the class of the lowest-id member among the tied); p that
//     sum / the number of members; snr the largest, age the smallest, fresh if any member is,
//     seen_real the latest; every other field (the class's name, family ..., hop, band, hits)
//     from the lowest-id member OF THAT CLASS; lo / hi the union (with the pieces'), hz its
//     middle, bw its width, fill true.
// (2) PIECES: a track that is not band-filling and reaches an edge of its hop's band where a
//     band-filling track of the neighbour across that edge reaches the same edge belongs to that
//     track's group whatever its class and width: it leaves, the union takes its lo / hi, nothing
//     else of it (not its id, class, p, snr, age, fresh, seen_real). Several such neighbours:
//     the lowest id's group; both edges: the lower edge's. (In the service a track reaching both
//     edges of a band of 20 kHz or more is band-filling - sweep_hop_band - so the last case
//     does not arise there.) A group of one member with pieces is sent as that member with the
//     union's lo / hi (hz, bw, fill true) - nothing else changes.
// (3) STRADDLERS: two tracks of neighbouring hops, neither band-filling nor a piece, whose
//     brackets both CROSS the shared edge by at least straddle_hz (the lower one's hi >= E +
//     straddle_hz, the upper one's lo <= E - straddle_hz) are linked; each connected component
//     is sent as ONE track: lo / hi the union (hz, bw from it), the lowest id, everything else
//     from the member whose bracket (hi - lo) is the widest (a tie: the lowest id).
// A track in none of these is sent unchanged.
// Invariants (tested, tools/sigclass_rules_test.cpp run_merge / run_merge_tracker):
// (a) a group's id is the lowest id of its members (pieces excluded), so it stays while that
//     member lives; (b) the result does not depend on the input order; (c) WHO is joined depends
//     only on hop, fill, lo / hi and the bands - never on cls, p, snr, age, fresh (so a piece's
//     or a member's class or p changing between publishes never turns one label into two or
//     back); (d) a piece gives its group nothing but lo / hi; (e) a track joined with none is
//     unchanged; (f) the union covers no hop without a member, piece or straddler, beyond what a
//     non-band-filling one's own bracket reaches past its hop's edge (< 0.47 fs - step / 2);
//     (g) two straddlers' brackets overlap by >= 2 straddle_hz, so two signals whose brackets
//     overlap by less are never joined as straddlers, and a track whose centre lies in its own
//     hop's band and whose half-width is under straddle_hz never straddles (two narrow signals
//     either side of an edge: never joined); (h) a piece's neighbour not looked at yet, or gone
//     (its tracker expired the track): the piece is sent on its own, with its own class and p,
//     until a band-filling neighbour reaching the edge is there again (the list is made anew
//     every publish).
// Precondition: ids are unique (the service's pub ids are). (SWEEP_STRADDLE_HZ: above, 50 kHz.)
template <class T>
void merge_wide(std::vector<T>& v, double touch_hz, double straddle_hz = SWEEP_STRADDLE_HZ) {
    const size_t n = v.size();
    if (n < 2) return;
    constexpr size_t NONE = std::numeric_limits<size_t>::max();
    std::vector<size_t> parent(n);
    for (size_t i = 0; i < n; i++) parent[i] = i;
    const auto find = [&](size_t x) {
        while (parent[x] != x) x = parent[x] = parent[parent[x]];
        return x;
    };
    const auto unite = [&](size_t a, size_t b) {
        const size_t ra = find(a), rb = find(b);
        if (ra != rb) parent[std::max(ra, rb)] = std::min(ra, rb);
    };
    // (the hop of i reaches the edge it shares with hop h +- 1)
    const auto reach_up = [&](const T& a) { return a.hi >= a.band_hi - touch_hz; };
    const auto reach_down = [&](const T& a) { return a.lo <= a.band_lo + touch_hz; };
    std::vector<size_t> ord(n);
    for (size_t i = 0; i < n; i++) ord[i] = i;
    std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return v[a].hop != v[b].hop ? v[a].hop < v[b].hop : v[a].id < v[b].id; });
    // (1) members
    std::vector<uint8_t> linked(n, 0);
    bool any = false;
    for (size_t x = 0; x < n; x++) {
        const T& a = v[ord[x]];
        if (!a.fill || !reach_up(a)) continue;
        for (size_t y = x + 1; y < n && v[ord[y]].hop <= a.hop + 1; y++) {
            const T& b = v[ord[y]];
            if (b.hop != a.hop + 1 || !b.fill || !(b.lo <= a.band_hi + touch_hz)) continue;
            linked[ord[x]] = linked[ord[y]] = 1;
            unite(ord[x], ord[y]);
            any = true;
        }
    }
    // (2) pieces: absorbed[i] = the band-filling neighbour whose group takes it
    std::vector<size_t> absorbed(n, NONE);
    for (size_t i = 0; i < n; i++) {
        const T& s = v[i];
        if (s.fill) continue;
        for (int side = 0; side < 2 && absorbed[i] == NONE; side++) {   // 0: the lower edge, 1: the upper
            const double edge = side ? s.band_hi : s.band_lo;
            if (side ? !reach_up(s) : !reach_down(s)) continue;
            size_t best = NONE;
            for (size_t j = 0; j < n; j++) {
                const T& b = v[j];
                if (j == i || !b.fill || b.hop != s.hop + (side ? 1 : -1)) continue;
                if (side ? !(b.lo <= edge + touch_hz) : !(b.hi >= edge - touch_hz)) continue;
                if (best == NONE || b.id < v[best].id) best = j;
            }
            absorbed[i] = best;
        }
        if (absorbed[i] != NONE) any = true;
    }
    // (3) straddlers: neither band-filling nor a piece, neighbouring hops, both crossing the edge
    std::vector<uint8_t> strad(n, 0);
    for (size_t x = 0; x < n; x++) {
        const size_t i = ord[x];
        const T& a = v[i];
        if (a.fill || absorbed[i] != NONE || !(a.hi >= a.band_hi + straddle_hz)) continue;
        for (size_t y = x + 1; y < n && v[ord[y]].hop <= a.hop + 1; y++) {
            const size_t j = ord[y];
            const T& b = v[j];
            if (b.hop != a.hop + 1 || b.fill || absorbed[j] != NONE || !(b.lo <= a.band_hi - straddle_hz)) continue;
            strad[i] = strad[j] = 1;
            unite(i, j);
            any = true;
        }
    }
    if (!any) return;
    // one output per root (pieces aside). low: the lowest id; lead: whose fields the output carries
    // - (1) the lowest-id member of the winning class, (3) the widest bracket, else the track itself
    std::vector<size_t> lead(n, NONE), low(n, NONE), cnt(n, 0);
    std::vector<float> gp(n, 0.0f);   // (1) a member group's p
    for (size_t i = 0; i < n; i++) {
        if (absorbed[i] != NONE) continue;
        const size_t r = find(i);
        cnt[r]++;
        if (low[r] == NONE || v[i].id < v[low[r]].id) low[r] = i;
    }
    for (size_t i = 0; i < n; i++) {   // (1) the class vote of each member group: the sum of p per class
        const size_t r = find(i);
        if (!linked[i] || lead[r] != NONE) continue;
        std::vector<std::pair<std::string, double>> sums;   // (class, sum of p)
        std::vector<size_t> first;                          // the class's lowest-id member
        for (size_t j = 0; j < n; j++) {
            if (!linked[j] || find(j) != r) continue;
            size_t k = 0;
            while (k < sums.size() && sums[k].first != v[j].cls) k++;
            if (k == sums.size()) {
                sums.push_back({std::string(v[j].cls), 0.0});
                first.push_back(j);
            }
            sums[k].second += double(v[j].p);
            if (v[j].id < v[first[k]].id) first[k] = j;
        }
        size_t w = 0;
        for (size_t k = 1; k < sums.size(); k++) {
            const bool ke = sums[k].first.empty(), we = sums[w].first.empty();
            if (sums[k].second > sums[w].second || (sums[k].second == sums[w].second && (we != ke ? we : v[first[k]].id < v[first[w]].id)))
                w = k;
        }
        lead[r] = first[w];
        gp[r] = float(sums[w].second / double(cnt[r]));
    }
    for (size_t i = 0; i < n; i++) {   // (3) the widest bracket
        if (!strad[i]) continue;
        const size_t r = find(i);
        const double wi = v[i].hi - v[i].lo;
        if (lead[r] == NONE) {
            lead[r] = i;
            continue;
        }
        const double wl = v[lead[r]].hi - v[lead[r]].lo;
        if (wi > wl || (wi == wl && v[i].id < v[lead[r]].id)) lead[r] = i;
    }
    std::vector<T> out;
    out.reserve(n);
    std::vector<size_t> head(n, NONE);   // root -> index in out
    std::vector<uint8_t> grown(n, 0);    // root: joined with something (its hz / bw from the union)
    for (size_t i = 0; i < n; i++) {
        if (absorbed[i] != NONE) continue;
        const size_t r = find(i);
        if (head[r] == NONE) {
            head[r] = out.size();
            out.push_back(v[lead[r] != NONE ? lead[r] : i]);
            T& m = out.back();
            m.id = v[low[r]].id;
            m.lo = v[i].lo;
            m.hi = v[i].hi;
            if (linked[i]) {   // (1): the members' p, snr, age, freshness
                m.p = gp[r];
                m.snr = v[i].snr, m.age = v[i].age, m.fresh = v[i].fresh, m.seen_real = v[i].seen_real;
            }
            grown[r] = linked[i] || strad[i];
            continue;
        }
        T& m = out[head[r]];
        m.lo = std::min(m.lo, v[i].lo);
        m.hi = std::max(m.hi, v[i].hi);
        if (linked[i]) {
            m.snr = std::max(m.snr, v[i].snr);
            m.age = std::min(m.age, v[i].age);
            m.fresh = m.fresh || v[i].fresh;
            m.seen_real = std::max(m.seen_real, v[i].seen_real);
        }
    }
    for (size_t i = 0; i < n; i++) {   // (2) the pieces: their lo / hi into the union, nothing else
        if (absorbed[i] == NONE) continue;
        const size_t r = find(absorbed[i]);
        T& m = out[head[r]];
        m.lo = std::min(m.lo, v[i].lo);
        m.hi = std::max(m.hi, v[i].hi);
        grown[r] = 1;
    }
    for (size_t r = 0; r < n; r++) {
        if (head[r] == NONE || !grown[r]) continue;
        T& m = out[head[r]];
        m.hz = 0.5 * (m.lo + m.hi);
        m.bw = m.hi - m.lo;
    }
    v = std::move(out);
}

// R11: which tracks are sent - at most max_n, those in view first, then the most recently
// seen (seen_real), then the lower frequency, and only while the message stays within
// max_bytes (bytes[i]: track i's JSON with its comma). Returns the chosen indices (in that
// order; the caller sorts by frequency). Invariants (tested): at most max_n; the bytes
// within max_bytes; the choice is a prefix of the order (no track sent while one before it
// in the order is left out).
inline std::vector<size_t> cap_tracks(const std::vector<uint8_t>& in_view, const std::vector<double>& seen_real,
                                      const std::vector<double>& hz, const std::vector<size_t>& bytes, size_t max_n, size_t max_bytes) {
    const size_t n = in_view.size();
    std::vector<size_t> ord(n);
    for (size_t i = 0; i < n; i++) ord[i] = i;
    std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) {
        if (in_view[a] != in_view[b]) return in_view[a] > in_view[b];
        if (seen_real[a] != seen_real[b]) return seen_real[a] > seen_real[b];
        if (hz[a] != hz[b]) return hz[a] < hz[b];
        return a < b;
    });
    std::vector<size_t> out;
    size_t used = 0;
    for (size_t i : ord) {
        if (out.size() >= max_n || used + bytes[i] > max_bytes) break;
        used += bytes[i];
        out.push_back(i);
    }
    return out;
}

// --- sweep mode: how a look ends and the pace after it (2026-12-06, after the independent
// review: R2b, R12b, R1b; docs/dev/signal-classifier.md, *The receiver (sweep mode)*) ----------
// R2b: the packets a hold asks for. heimdall counts its P packets from the dwell's flag clear,
// the tap from its arming; a request that reaches heimdall inside a running dwell of its round
// finds at most hop_packets - 1 of that dwell's packets out already (the dwell would have
// ended), so P = the snapshot's packets (look_packets, its 2 spare included) + hop_packets
// leaves the whole snapshot after the arming. hop_packets is heimdall's sweep_hop_packets
// (ceil(dwell_ms x 2.4e6 / (1000 x 16384)), at least 1); P is limited to heimdall's ceiling
// (max_packets: then, at dwells over ~4.5 s, a hold that lands late in a dwell can stay short
// of a snapshot - R12b ends that look with what came).
inline int look_request_packets(int look_packets, int dwell_ms, int max_packets) {
    const int64_t num = static_cast<int64_t>(std::max(dwell_ms, 0)) * 2400000, den = int64_t(1000) * 16384;
    const int64_t hop = std::max<int64_t>(1, (num + den - 1) / den);
    return static_cast<int>(std::clamp<int64_t>(look_packets + hop, 1, max_packets));
}
// The time n packets take at 2.4 MS/s (ms, rounded up)
inline int64_t packets_ms(int n) { return (static_cast<int64_t>(std::max(n, 0)) * 16384 * 1000 + 2399999) / 2400000; }

// R12b / R1b: what ends the wait for a look, first match wins:
//  ABANDON  Signal ID off, a stop, a mode change, a plan change (heimdall drops it too), the
//           sweep paused during a hold, or resumed during a paused (R3) capture - nothing analysed
//  NOISE    the noise source in a packet (parked as elsewhere) - nothing analysed
//  LAYOUT   the channel count changed in the stream - nothing analysed (the buffers' channels moved)
//  OLD      heimdall has no set_sweep_look (its status, or "Unknown command" before its status said)
//  FULL     every waited snapshot is full
//  GONE     heimdall's status: our request (which it had taken) stands no more - done, short or
//           dropped; nothing more will come of it. It counts LOOK_GONE_GRACE_MS after the status
//           said so: heimdall's status leaves at the hold's last packet, while that packet still
//           has the stream's pipeline (conversion, 8091, the receiver's queue) ahead of it - a
//           snapshot that completes in the grace ends the look FULL
//  REFUSED  heimdall refused it ("set_sweep_look: ...")
//  TIMEOUT  the timeout (R12: two sweeps + 2 s + the longest hold)
enum class LookEnd { WAIT, ABANDON, NOISE, LAYOUT, OLD, FULL, GONE, REFUSED, TIMEOUT };
constexpr int64_t LOOK_GONE_GRACE_MS = 300;
// GONE once the grace has passed since the status said it (gone_ms: then, < 0 not said)
inline bool look_gone(int64_t gone_ms, int64_t now_ms) { return gone_ms >= 0 && now_ms - gone_ms >= LOOK_GONE_GRACE_MS; }
// heimdall took OUR ask: its control line is set_sweep_look's own reply for that round and those packets,
// {"status":"success","look":{"round":r,"packets":P}} (P > 0). Only from then may a status saying "none"
// mean the request is over: heimdall's status and replies keep their order on the connection, so every
// status after this reply was made after the request stood. Other replies carry a "look" object too - a
// set_sweep's reply holds the whole sweep status, "look":{"round":-1,"packets":0,...} - and one that left
// before our ask was taken would make the next status's "none" (also made before it) end the look while
// heimdall still holds it (2026-12-06, the random rig run, seed 202: GONE 400 ms after the ask, the hold
// 414 ms later, never cancelled)
inline bool look_reply_taken(const std::string& line, int round, int packets) {
    if (packets <= 0) return false;
    return line == "{\"status\":\"success\",\"look\":{\"round\":" + std::to_string(round) + ",\"packets\":" + std::to_string(packets) + "}}";
}
struct LookWait {
    bool abandon = false, noise = false, layout = false, old_heimdall = false, full = false, gone = false, refused = false,
         timed_out = false;
};
inline LookEnd look_end(const LookWait& w) {
    if (w.abandon) return LookEnd::ABANDON;
    if (w.noise) return LookEnd::NOISE;
    if (w.layout) return LookEnd::LAYOUT;
    if (w.old_heimdall) return LookEnd::OLD;
    if (w.full) return LookEnd::FULL;
    if (w.gone) return LookEnd::GONE;
    if (w.refused) return LookEnd::REFUSED;
    if (w.timed_out) return LookEnd::TIMEOUT;
    return LookEnd::WAIT;
}
inline const char* look_end_name(LookEnd e) {
    switch (e) {
        case LookEnd::WAIT: return "wait";
        case LookEnd::ABANDON: return "abandon";
        case LookEnd::NOISE: return "noise";
        case LookEnd::LAYOUT: return "layout";
        case LookEnd::OLD: return "old";
        case LookEnd::FULL: return "full";
        case LookEnd::GONE: return "gone";
        case LookEnd::REFUSED: return "refused";
        case LookEnd::TIMEOUT: return "timeout";
    }
    return "?";
}
// What follows an end. cancel: a request of ours may still stand at heimdall, so it is cancelled
// (R1b: nothing is left standing) - every end but GONE (heimdall said it is over) and OLD
// (heimdall took nothing); the caller sends it only in sweep mode (R1). analyse: the full
// snapshots are analysed (R12b: a look ends with what came) - FULL, GONE, REFUSED, TIMEOUT.
// counts: the round counts as looked at (R4's ages, its slot counter) and, when no snapshot
// was full, as a miss (R12: 3 in a row park "no data from the receiver"); a hop whose tuner
// delivered nothing counts as looked at with nothing learned (its tracker's clock - R9 - does
// not move: no snapshot, nothing seen or missed). An abandoned / noise / layout / old end
// counts nothing (no look was had, nothing was missed).
struct LookAfter {
    bool cancel = false, analyse = false, counts = false;
};
inline LookAfter look_after(LookEnd e) {
    LookAfter a;
    a.cancel = e != LookEnd::GONE && e != LookEnd::OLD && e != LookEnd::WAIT;
    a.analyse = e == LookEnd::FULL || e == LookEnd::GONE || e == LookEnd::REFUSED || e == LookEnd::TIMEOUT;
    a.counts = a.analyse;
    return a;
}
// R12: a look that counts is a miss only when no tuner's snapshot came
inline bool look_missed(const LookAfter& a, int full_snapshots) { return a.counts && full_snapshots == 0; }

// R6 after ANY ask (every end above, abandons too: no path asks outside R6): where the hold
// began and how long it held, as the next ask's pace counts it - next_hold_ms(start, held,
// share). tap_start_ms: when the tap's latest full tuner began its run (< 0: no tuner ran - the
// hold, if heimdall made one, was not seen). end_ms: when the receiver stopped the hold - its
// cancel, or when heimdall's status said the request was over (that status trails heimdall's
// own end, so the time is never under-counted). Seen: start = the tap's start, held = end -
// start. Not seen: heimdall may have held anywhere between the ask and the end; the start that
// asks the longest pause - start + held / share with held = end - start up to max_hold - is
// max(ask, end - max_hold): so the pace is never shorter than any hold heimdall could have made
// needs. held is then limited to [min_hold, max_hold]: max_hold = the request's packets' time
// (heimdall's hold cannot run longer, a stall ends it short); min_hold = the snapshot's time, so
// an ask that ended at once (a refusal, a layout change) still waits min_hold / share before the
// next - a fault that repeats cannot make the receiver ask more often than R6's 3.46 s.
// Invariants (tested, run_look_end): start >= the ask when not seen; held within [min_hold,
// max_hold]; for every hold heimdall could have made inside [ask, end] (start s, length d <=
// min(end - s, max_hold)), start + held / share >= s + d / share.
struct HoldSpan {
    int64_t start = 0, held = 0;
};
inline HoldSpan hold_span(int64_t ask_ms, int64_t end_ms, int64_t tap_start_ms, int64_t max_hold_ms, int64_t min_hold_ms) {
    HoldSpan s;
    end_ms = std::max(end_ms, ask_ms);
    if (tap_start_ms >= 0) s.start = std::min(tap_start_ms, end_ms);
    else s.start = std::max(ask_ms, end_ms - max_hold_ms);
    s.held = std::clamp(end_ms - s.start, std::min(min_hold_ms, max_hold_ms), max_hold_ms);
    return s;
}

// R5: a hop is busy when its measured spectrum holds a level that noise alone gives in fewer
// than 1 hop of 20. The noise model is the sweep engine's own (sweep.cpp, spread_db): a bin
// averaged over m Hann frames, in units of the noise mean, is Gamma(m, 1/m). Three tests, each
// at a third of the false-alarm rate (union <= 1/20):
//  (1) one bin over the hop's own noise mean (a carrier);
//  (2) the mean of a window of w bins (about one 12.5 kHz channel) over it, windows at a
//      stride of w / 2 (a channel whose power is spread below one bin's threshold);
//  (3) the hop's own noise level over the sweep's noise line by more than test (1)'s
//      threshold over the noise median (a signal that fills the hop: it has no noise of its
//      own to stand over).
// Correlations are counted: 50 %-overlapped Hann frames (their powers correlate 1/36:
// m_eff = K / (1 + 2 (K - 1) / (36 K))), neighbouring Hann bins (a window's sum is a weighted sum
// of exponentials over its covariance's eigenvalues - hann_bin_eigs -, its tail by a saddlepoint
// approximation). The maximum over U bins / n windows of a correlated set is below that of U
// independent ones, so the bins' correlation only lowers the false-alarm rate.
// The noise mean is not known, nor flat: what reaches the engine is the hop's spectrum after its
// shape correction, and on the rig that left a tilt and a ripple of +-1.5 dB across the hop (the
// first engine version, one mean per hop, flagged 90 - 100 % of noise-only hops: test (1) at
// N 128 is +1.3 dB over the mean, test (2) at N 4096 / 20 ms +1.1 dB). So the mean is LOCAL: the
// 10th percentile of windows of `wb` bins (an eighth of the hop, ~240 kHz; at a stride of wb / 2,
// interpolated between their centres) taken to the mean by Gamma(m_eff)'s 10th percentile
// (`p10_m`) - a signal narrower than ~0.9 wb leaves a window's 10th percentile on the noise; a
// wider one is in part taken for noise (busy is a hint; one that fills the hop is test (3)'s).
// The estimate's own error (the 10th percentile of wb correlated bins: relative standard deviation
// `sigma_mean`) is averaged into each test's false-alarm rate (7-point Gauss-Hermite).
// Gamma's regularized upper tail Q(a, x) for real a > 0 (the series below a + 1, Lentz's
// continued fraction above), and its inverse by bisection.
inline double gamma_upper(double a, double x) {
    if (!(x > 0.0)) return 1.0;
    const double lg = std::lgamma(a);
    if (x < a + 1.0) {
        double sum = 1.0 / a, del = sum, ap = a;
        for (int n = 0; n < 100000; n++) {
            ap += 1.0;
            del *= x / ap;
            sum += del;
            if (std::fabs(del) < std::fabs(sum) * 1e-15) break;
        }
        return std::max(0.0, 1.0 - sum * std::exp(-x + a * std::log(x) - lg));
    }
    const double tiny = 1e-300;
    double b = x + 1.0 - a, c = 1.0 / tiny, d = 1.0 / b, h = d;
    for (int i = 1; i < 100000; i++) {
        const double an = -i * (i - a);
        b += 2.0;
        d = an * d + b;
        if (std::fabs(d) < tiny) d = tiny;
        c = b + an / c;
        if (std::fabs(c) < tiny) c = tiny;
        d = 1.0 / d;
        const double del = d * c;
        h *= del;
        if (std::fabs(del - 1.0) < 1e-15) break;
    }
    return std::exp(-x + a * std::log(x) - lg) * h;
}
// x with Q(a, x) = q (0 < q < 1)
inline double gamma_upper_inv(double a, double q) {
    double lo = 0.0, hi = a + 10.0 * std::sqrt(a) + 50.0;
    while (gamma_upper(a, hi) > q) hi *= 2.0;
    for (int i = 0; i < 200 && hi - lo > 1e-12 * hi; i++) {
        const double mid = 0.5 * (lo + hi);
        (gamma_upper(a, mid) > q ? lo : hi) = mid;
    }
    return 0.5 * (lo + hi);
}
// Test (2)'s noise model, exactly: the w neighbouring Hann bins' complex values have the
// covariance toeplitz(1, -2/3, 1/6) (Hann = 0.5 X[k] - 0.25 X[k-1] - 0.25 X[k+1] of independent
// bins); their power sum is sum_j lambda_j E_j over its eigenvalues (E_j exponential, Gamma(k) after
// k frames). A Gamma with matched moments has too light a tail out at 1e-5 (lambda_max ~ 2.67: the
// simulated false alarms came out 2 - 3x the nominal rate), so the tail is the Lugannani-Rice
// saddlepoint approximation of that weighted sum. Eigenvalues: Jacobi for w <= 160, beyond it the
// Toeplitz symbol 1 - (4/3) cos t + (1/3) cos 2t at t = pi j / (w + 1) (w > 160: N 65536's 341 bins)
inline std::vector<double> hann_bin_eigs(int w) {
    std::vector<double> e;
    if (w <= 0) return e;
    if (w > 160) {
        for (int j = 1; j <= w; j++) {
            const double t = M_PI * j / (w + 1.0);
            e.push_back(std::max(0.0, 1.0 - (4.0 / 3.0) * std::cos(t) + (1.0 / 3.0) * std::cos(2.0 * t)));
        }
        return e;
    }
    const size_t n = size_t(w);
    std::vector<double> a(n * n, 0.0);
    for (size_t i = 0; i < n; i++) {
        a[i * n + i] = 1.0;
        if (i + 1 < n) a[i * n + i + 1] = a[(i + 1) * n + i] = -2.0 / 3.0;
        if (i + 2 < n) a[i * n + i + 2] = a[(i + 2) * n + i] = 1.0 / 6.0;
    }
    for (int sweep = 0; sweep < 60; sweep++) {   // cyclic Jacobi rotations
        double off = 0.0;
        for (size_t p = 0; p < n; p++)
            for (size_t q = p + 1; q < n; q++) off += a[p * n + q] * a[p * n + q];
        if (off < 1e-22) break;
        for (size_t p = 0; p < n; p++)
            for (size_t q = p + 1; q < n; q++) {
                const double apq = a[p * n + q];
                if (std::fabs(apq) < 1e-300) continue;
                const double th = 0.5 * (a[q * n + q] - a[p * n + p]) / apq;
                const double t = (th >= 0 ? 1.0 : -1.0) / (std::fabs(th) + std::sqrt(th * th + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
                for (size_t k = 0; k < n; k++) {
                    const double akp = a[k * n + p], akq = a[k * n + q];
                    a[k * n + p] = c * akp - s * akq;
                    a[k * n + q] = s * akp + c * akq;
                }
                for (size_t k = 0; k < n; k++) {
                    const double apk = a[p * n + k], aqk = a[q * n + k];
                    a[p * n + k] = c * apk - s * aqk;
                    a[q * n + k] = s * apk + c * aqk;
                }
            }
    }
    for (size_t i = 0; i < n; i++) e.push_back(std::max(0.0, a[i * n + i]));
    return e;
}
// P(the mean of the w bins' powers over k frames > m0), in units of the noise mean (Lugannani-Rice)
inline double window_tail(const std::vector<double>& lam, double k, double m0) {
    const double w = double(lam.size());
    double cmax = 0.0;
    for (double l : lam) cmax = std::max(cmax, l / (w * k));
    if (!(m0 > 1.0) || cmax <= 0.0) return 1.0;
    const auto k1 = [&](double t) {   // kappa'(t)
        double s = 0.0;
        for (double l : lam) {
            const double c = l / (w * k);
            s += k * c / (1.0 - c * t);
        }
        return s;
    };
    double lo = 0.0, hi = (1.0 - 1e-13) / cmax;
    for (int i = 0; i < 200; i++) {
        const double mid = 0.5 * (lo + hi);
        (k1(mid) < m0 ? lo : hi) = mid;
    }
    const double t = 0.5 * (lo + hi);
    double kap = 0.0, k2 = 0.0;
    for (double l : lam) {
        const double c = l / (w * k);
        kap -= k * std::log1p(-c * t);
        k2 += k * c * c / ((1.0 - c * t) * (1.0 - c * t));
    }
    const double r = std::sqrt(std::max(0.0, 2.0 * (t * m0 - kap))), u = t * std::sqrt(k2);
    if (!(r > 1e-6) || !(u > 1e-12)) return 0.5;
    const double phi = std::exp(-0.5 * r * r) / std::sqrt(2.0 * M_PI);
    return std::clamp(0.5 * std::erfc(r / std::sqrt(2.0)) + phi * (1.0 / u - 1.0 / r), 0.0, 1.0);
}
constexpr double BUSY_FALSE_ALARM = 1.0 / 20.0;   // per hop, the three tests together
constexpr double BUSY_CHANNEL_HZ = 12500.0;       // test (2)'s window
struct BusyThresholds {
    int frames = 0, bins = 0, w = 0, windows = 0;
    double m_eff = 0;
    int wb = 0;                // the local mean's window, bins
    double p10_m = 0.0;        // Gamma(m_eff, 1/m_eff)'s 10th percentile (a window's 10th percentile -> its mean)
    double sigma_mean = 0.0;   // the local mean estimate's relative standard deviation
    double t_bin = 0;     // (1): one bin / the noise mean
    double t_win = 0;     // (2): a window's mean / the noise mean (0: no window test - w < 2)
    double t_floor_db = 0;   // (3): the hop's noise median over the line, dB
};
// frames: Hann frames the hop averaged (overlapped: 50 % overlap); bins: the hop's U bins;
// bin_hz: the FFT's bin width
inline BusyThresholds busy_thresholds(int frames, bool overlapped, int bins, double bin_hz) {
    BusyThresholds t;
    t.frames = std::max(frames, 1);
    t.bins = std::max(bins, 1);
    const double K = t.frames;
    t.m_eff = overlapped && K > 1 ? K / (1.0 + 2.0 * (K - 1.0) / (36.0 * K)) : K;
    const double m = t.m_eff;
    // the local mean: windows of an eighth of the hop (at least 8 bins; the whole hop if shorter)
    t.wb = std::min(t.bins, std::max(8, t.bins / 8));
    const double p10_m = gamma_upper_inv(m, 0.9) / m;
    t.p10_m = p10_m;
    // its sample estimate's error: p (1 - p) / (n_eff f^2), n_eff = wb / 1.944 (Hann neighbours:
    // 1 + 2 (4/9 + 1/36)), f = Gamma(m, 1/m)'s density at the percentile
    {
        const double y = m * p10_m;
        const double f = m * std::exp((m - 1.0) * std::log(y) - y - std::lgamma(m));
        t.sigma_mean = std::sqrt(0.09 * 1.944 / t.wb) / (f * p10_m);
    }
    // a test's false-alarm rate with the estimate's error averaged in (7-point Gauss-Hermite: the
    // estimate (1 + d) x the mean, d ~ N(0, sigma) - a bin over t x (1 + d) of the true mean)
    static const double gh_x[7] = {-3.750439717725742, -2.366759410734541, -1.154405394739968, 0.0,
                                   1.154405394739968, 2.366759410734541, 3.750439717725742};
    static const double gh_w[7] = {5.482688559722184e-04, 3.075712396758645e-02, 2.401231786050127e-01, 4.571428571428571e-01,
                                   2.401231786050127e-01, 3.075712396758645e-02, 5.482688559722184e-04};
    const auto averaged = [&](const auto& tail1, int n, double thr) {   // P(the max of n > thr)
        double p = 0.0;
        for (int i = 0; i < 7; i++) {
            const double d = std::max(-0.5, t.sigma_mean * gh_x[i]);
            const double q1 = tail1(thr * (1.0 + d));
            p += gh_w[i] * -std::expm1(n * std::log1p(-std::min(q1, 1.0 - 1e-16)));
        }
        return p;
    };
    const auto solve = [&](const auto& tail1, int n, double q, double lo, double hi) {
        while (averaged(tail1, n, hi) > q && hi < 1e6) hi *= 2.0;
        for (int i = 0; i < 60; i++) {
            const double mid = 0.5 * (lo + hi);
            (averaged(tail1, n, mid) > q ? lo : hi) = mid;
        }
        return 0.5 * (lo + hi);
    };
    const double q = BUSY_FALSE_ALARM / 3.0;
    t.t_bin = solve([&](double x) { return gamma_upper(m, m * x); }, t.bins, q, 1.0, 2.0);
    const double med = gamma_upper_inv(m, 0.5) / m;
    t.t_floor_db = 10.0 * std::log10(t.t_bin / med);
    t.w = static_cast<int>(std::lround(BUSY_CHANNEL_HZ / bin_hz));
    if (t.w >= 2 && t.w * 2 <= t.bins) {
        const std::vector<double> lam = hann_bin_eigs(t.w);
        const int stride = std::max(1, t.w / 2);
        t.windows = (t.bins - t.w) / stride + 1;
        t.t_win = solve([&](double x) { return window_tail(lam, m, x); }, t.windows, q, 1.0, 2.0);
    } else {
        t.w = 0;
    }
    return t;
}
// the local noise mean of every bin (units of x): windows of wb bins at a stride of wb / 2 (the
// last one ending at n), each its 10th percentile / p10_m, linear between the windows' centres.
// The scratch of local_mean / hop_busy (grown once, then reused: no allocation per hop)
struct BusyScratch {
    std::vector<float> mean, work;
    std::vector<std::pair<double, double>> pts;   // (a window's centre, its mean)
};
inline void local_mean(const float* x, int n, int wb, double p10_m, BusyScratch& sc) {
    std::vector<float>& out = sc.mean;
    std::vector<float>& work = sc.work;
    std::vector<std::pair<double, double>>& pts = sc.pts;
    out.assign(static_cast<size_t>(std::max(n, 0)), 1.0f);
    if (n <= 0) return;
    wb = std::clamp(wb, 1, n);
    const int stride = std::max(1, wb / 2);
    pts.clear();
    if (work.size() < static_cast<size_t>(wb)) work.resize(static_cast<size_t>(wb));
    for (int a = 0;; a += stride) {
        const int lo = std::min(a, n - wb);
        std::copy(x + lo, x + lo + wb, work.begin());
        const size_t q = std::min(static_cast<size_t>(wb - 1), static_cast<size_t>(0.1 * wb));
        std::nth_element(work.begin(), work.begin() + static_cast<long>(q), work.begin() + wb);
        pts.push_back({lo + 0.5 * (wb - 1), std::max(1e-30, static_cast<double>(work[q]) / p10_m)});
        if (lo + wb >= n) break;
    }
    size_t j = 0;
    for (int i = 0; i < n; i++) {
        while (j + 1 < pts.size() && pts[j + 1].first <= i) j++;
        double v;
        if (i <= pts.front().first) v = pts.front().second;
        else if (j + 1 >= pts.size()) v = pts.back().second;
        else {
            const double f = (i - pts[j].first) / (pts[j + 1].first - pts[j].first);
            v = pts[j].second + f * (pts[j + 1].second - pts[j].second);
        }
        out[static_cast<size_t>(i)] = static_cast<float>(v);
    }
}
// which tests fired (bit 0: one bin, 1: the window, 2: the floor); 0 = not busy.
// x: the hop's bins (any scale: each is taken over its local noise mean); floor_over_db: its noise
// median over the sweep's noise line (dB). The window sums run over windows at the thresholds'
// stride. sc: scratch (allocation-free once grown)
inline int hop_busy(const float* x, int n, const BusyThresholds& t, double floor_over_db, BusyScratch& sc) {
    int bits = 0;
    local_mean(x, n, t.wb > 0 ? t.wb : n, t.p10_m > 0 ? t.p10_m : 1.0, sc);
    const std::vector<float>& mean = sc.mean;
    float mx = 0.0f;
    for (int i = 0; i < n; i++) mx = std::max(mx, x[i] / mean[static_cast<size_t>(i)]);
    if (mx > t.t_bin) bits |= 1;
    if (t.w >= 2 && n >= t.w) {
        const int stride = std::max(1, t.w / 2);
        double s = 0.0;
        for (int i = 0; i < t.w; i++) s += x[i] / mean[static_cast<size_t>(i)];
        double best = s;
        for (int i = t.w; i < n; i++) {   // (running sum; a window counted at every stride)
            s += x[i] / mean[static_cast<size_t>(i)] - x[i - t.w] / mean[static_cast<size_t>(i - t.w)];
            if ((i - t.w + 1) % stride == 0) best = std::max(best, s);
        }
        if (best / t.w > t.t_win) bits |= 2;
    }
    if (floor_over_db > t.t_floor_db) bits |= 4;
    return bits;
}

// R5b: the busy test's price (2026-12-06, the review's A2: at every hop's commit it doubled the
// sweep engine's CPU). The engine asks at each hop's commit whether to test that hop
// (`busy_pace_due`) and, after a test, books what it cost (`busy_pace_spent`). A CPU credit
// grows by `share` x the wall time between commits, capped at `cap_s` (so a stall - no hop
// committed - buys no burst), and a test is due only while the credit is positive. Hops go IN
// TURN: a hop is due again only `gap` after its last test, gap = SWEEP_BUSY_TURN x H x (a test's
// cost, an average) / share - a turn over all H hops at the share, with 25 % to spare: the share
// buys more tests than the turn needs, so the credit stays positive and a hop is tested at its
// first commit after the gap (without the spare the demand equals the supply and a hop can
// starve). A test spends its measured cost (the credit may go negative by one test). `reset`
// (the gate off -> on, a new grid): every hop due, no credit. Invariants (run_busy_pace, a
// simulated sweep with stalls, resets and costs that jump): (P1) the tests started from any
// commit at t_a up to a test at t_j cost at most share x (t_j - t_a) + cap_s + the last one's
// cost (a window may start right after a stall: the cap, not the stall's time, bounds it); (P2) no
// hop is tested twice within the gap in force at its second test; (P3) a hop committed once per
// sweep (period T) is tested again within 2 x gap + 2 T of its last test (+ any stall between),
// and within that of a reset; (P4) the decisions are a function of the inputs (no clock read:
// the engine passes `now`). The worst bit age is therefore ~gap + T - for a 911-hop plan,
// docs/dev/signal-classifier.md (R5b) has the measured figures. What R4 sees of an untested
// hop: its last bit (0 after a reset: "not busy" - busy is a hint, the round robin reaches
// every round).
constexpr double SWEEP_BUSY_SHARE = 0.02;
constexpr double SWEEP_BUSY_TURN = 1.25;
struct BusyPace {
    double credit_s = 0.0;
    int64_t last_ns = std::numeric_limits<int64_t>::min();   // the previous commit (min: none)
    double cost_s = 0.0;                                     // a test's cost, an average (0: none measured)
    std::vector<int64_t> tested_ns;                          // per hop: its last test (min: never)
    void reset(int H) {
        credit_s = 0.0;
        last_ns = std::numeric_limits<int64_t>::min();
        tested_ns.assign(size_t(std::max(H, 0)), std::numeric_limits<int64_t>::min());
    }
};
inline double busy_pace_gap_s(const BusyPace& b, double share) {
    return share > 0.0 ? SWEEP_BUSY_TURN * double(b.tested_ns.size()) * b.cost_s / share : 0.0;
}
inline bool busy_pace_due(BusyPace& b, int h, int64_t now_ns, double share, double cap_s) {
    if (h < 0 || size_t(h) >= b.tested_ns.size()) return false;
    if (b.last_ns != std::numeric_limits<int64_t>::min() && now_ns > b.last_ns)
        b.credit_s = std::min(cap_s, b.credit_s + share * double(now_ns - b.last_ns) * 1e-9);
    if (b.last_ns == std::numeric_limits<int64_t>::min() || now_ns > b.last_ns) b.last_ns = now_ns;
    if (!(b.credit_s > 0.0)) return false;
    const int64_t t = b.tested_ns[size_t(h)];
    return t == std::numeric_limits<int64_t>::min() || double(now_ns - t) * 1e-9 >= busy_pace_gap_s(b, share);
}
inline void busy_pace_spent(BusyPace& b, int h, int64_t now_ns, double cost_s) {
    b.credit_s -= cost_s;
    if (h >= 0 && size_t(h) < b.tested_ns.size()) b.tested_ns[size_t(h)] = now_ns;
    b.cost_s = b.cost_s > 0.0 ? b.cost_s + 0.1 * (cost_s - b.cost_s) : cost_s;
}

}  // namespace sigsvc::rules
