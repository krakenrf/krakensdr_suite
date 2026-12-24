// Signal ID: invariant tests of the service's rules (include/sigclass_rules.hpp;
// not part of kraken_doa). Every rule is also run in deliberately broken
// versions (mutants) that the checks must catch.
// Build and run (from kraken_doa_v2):
//   g++ -std=c++20 -O2 -Wall -Wextra -pthread -Iinclude tools/sigclass_rules_test.cpp src/sigclass/tracker.cpp
//     -o /tmp/sigclass_rules_test   (with the core's tracker: R10 on its own tracks; R5's hops run on threads)
//   /tmp/sigclass_rules_test [ROUNDS] [SEED]   (default 200000 12345: minutes; tests/suites/sigclass-rules)
// Exit 0: every invariant held on every input and every mutant was caught.
//
// The verdict does not depend on the seed: each mutant has DIRECTED inputs -
// fixed sequences, the same for every seed - that expose it, and it counts as
// caught only when they do (a mutant the random inputs catch only now and
// then once passed with one seed and failed with another). The random inputs
// (ROUNDS, SEED) add coverage for the real rules; their counts for the
// mutants are printed for information.
#include "sigclass_rules.hpp"
#include "sigclass/sigclass.hpp"

#include <atomic>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

namespace R = sigsvc::rules;

int g_fails = 0;
FILE* g_trace = nullptr;   // (a debugging aid: every look of sim())
// one line per check: a real rule must hold on every input (directed and
// random); a mutant must be caught by its directed inputs
void report(const char* name, bool mutant, int dir_bad, int dir_n, int rnd_bad, int rnd_n, const std::string& first) {
    const bool ok = mutant ? dir_bad > 0 : (dir_bad == 0 && rnd_bad == 0);
    if (!ok) g_fails++;
    std::printf("%s %-50s directed %d / %d, random %d / %d violate%s%s\n", ok ? "PASS" : "FAIL", name, dir_bad, dir_n, rnd_bad, rnd_n,
                first.empty() ? "" : " - first: ", first.c_str());
}

// --- the overlap rule (drop_overlap_duplicates) ---------------------------------
struct T {   // the fields of the service's PubTrack the rules read, + strings
    int id = 0, tuner = 0, hits = 0;
    double hz = 0, bw = 0, seen_real = 0;
    float snr = 0;
    bool fresh = false;
    bool sent = false;   // (its id was in the previous publish - INV-K)
    std::string cls, name;
    bool operator==(const T& o) const {
        return id == o.id && tuner == o.tuner && hits == o.hits && snr == o.snr && hz == o.hz && bw == o.bw && seen_real == o.seen_real &&
               fresh == o.fresh && sent == o.sent && cls == o.cls && name == o.name;
    }
};

using Dedupe = std::function<void(std::vector<T>&)>;

// M1: the shipped code of 9751af3 (compaction by self-move, early scan end)
void m1_old(std::vector<T>& pub) {
    std::sort(pub.begin(), pub.end(), [](const T& a, const T& b) { return a.hz < b.hz; });
    std::vector<uint8_t> drop(pub.size(), 0);
    for (size_t i = 0; i < pub.size(); i++)
        for (size_t j = i + 1; j < pub.size() && pub[j].hz - pub[i].hz < 0.5 * std::max(pub[i].bw, pub[j].bw) + 500.0; j++) {
            const T &a = pub[i], &b = pub[j];
            if (a.tuner == b.tuner || drop[i] || drop[j]) continue;
            const double ra = std::max(a.bw, 1.0) / std::max(b.bw, 1.0);
            if (ra > 3.0 || ra < 1.0 / 3.0) continue;
            const bool keep_a = a.fresh != b.fresh ? a.fresh : a.seen_real != b.seen_real ? a.seen_real > b.seen_real : a.hits >= b.hits;
            drop[keep_a ? j : i] = 1;
        }
    size_t w = 0;
    for (size_t i = 0; i < pub.size(); i++) {
        if (drop[i]) continue;
        // pub[w] = std::move(pub[i]) with w == i: the release build's self-move left the strings empty - made
        // explicit here (what a self-move does is up to the library and its debug mode)
        if (w == i) pub[i].cls.clear(), pub[i].name.clear();
        else pub[w] = std::move(pub[i]);
        w++;
    }
    pub.resize(w);
}
// M2: the old pairwise scan with a correct compaction (only the scan's holes)
void m2_pairwise(std::vector<T>& pub) {
    std::sort(pub.begin(), pub.end(), [](const T& a, const T& b) { return a.hz < b.hz; });
    std::vector<uint8_t> drop(pub.size(), 0);
    for (size_t i = 0; i < pub.size(); i++)
        for (size_t j = i + 1; j < pub.size() && pub[j].hz - pub[i].hz < 0.5 * std::max(pub[i].bw, pub[j].bw) + 500.0; j++) {
            if (drop[i] || drop[j] || !R::same_signal(pub[i], pub[j])) continue;
            drop[R::better(pub[i], pub[j]) ? j : i] = 1;
        }
    std::vector<T> out;
    for (size_t i = 0; i < pub.size(); i++)
        if (!drop[i]) out.push_back(pub[i]);
    pub = out;
}
// M3: one tuner's tracks may drop each other (no tuner test)
void m3_no_tuner(std::vector<T>& pub) {
    std::vector<std::pair<int, int>> map;   // (made distinct per track, then restored)
    for (size_t i = 0; i < pub.size(); i++) {
        map.push_back({int(i) + 1000, pub[i].tuner});
        pub[i].tuner = int(i) + 1000;
    }
    R::drop_overlap_duplicates(pub);
    for (T& k : pub)
        for (auto& m : map)
            if (m.first == k.tuner) {
                k.tuner = m.second;
                break;
            }
}
// M4: the worse one kept
void m4_worse(std::vector<T>& pub) {
    for (T& k : pub) k.fresh = !k.fresh, k.snr = -k.snr, k.seen_real = -k.seen_real, k.hits = -k.hits;
    R::drop_overlap_duplicates(pub);
    for (T& k : pub) k.fresh = !k.fresh, k.snr = -k.snr, k.seen_real = -k.seen_real, k.hits = -k.hits;
}

std::string check_dedupe(const std::vector<T>& in, const Dedupe& f) {
    std::vector<T> out = in;
    f(out);
    std::set<int> ids;
    for (const T& k : out) {
        const T* src = nullptr;
        for (const T& s : in)
            if (s.id == k.id) src = &s;
        if (!src) return "a track not in the input";
        // unchanged but for its signal's freshness (INV-K): fresh if any same-signal view is, the latest seen
        T want = *src;
        bool multi = false;
        for (const T& s : in) multi = multi || s.tuner != in[0].tuner;
        if (multi)
            for (const T& s : in)
                if (R::same_signal(*src, s)) {
                    want.fresh = want.fresh || s.fresh;
                    want.seen_real = std::max(want.seen_real, s.seen_real);
                }
        if (!(want == k)) {
            T a = want, b = k;
            a.fresh = b.fresh, a.seen_real = b.seen_real;
            return a == b ? "a kept view without its signal's freshness (INV-K: fresh / the smallest age)"
                          : "a kept track changed (id " + std::to_string(k.id) + ")";
        }
        if (!ids.insert(k.id).second) return "a track twice";
    }
    for (size_t i = 1; i < out.size(); i++)
        if (out[i].hz < out[i - 1].hz) return "not sorted by hz";
    for (size_t i = 0; i < out.size(); i++)
        for (size_t j = i + 1; j < out.size(); j++)
            if (R::same_signal(out[i], out[j])) return "two kept tracks are one signal";
    std::set<int> tuners;
    for (const T& k : in) tuners.insert(k.tuner);
    for (const T& s : in) {
        if (ids.count(s.id)) continue;
        if (tuners.size() == 1) return "a single tuner's track dropped";
        bool ok = false;
        for (const T& k : out)
            for (const T& ks : in)   // (better() on the kept one's own input values)
                if (ks.id == k.id) ok = ok || (k.tuner != s.tuner && R::same_signal(k, s) && R::better(ks, s));
        if (!ok) return "a dropped track without a better kept view of it on another tuner (id " + std::to_string(s.id) + ")";
    }
    std::vector<T> again = out;
    f(again);
    if (!(again.size() == out.size() && std::equal(again.begin(), again.end(), out.begin()))) return "not idempotent";
    return "";
}

T mk(int id, int tuner, double hz, double bw, float snr, bool fresh) {
    T x;
    x.id = id;
    x.tuner = tuner;
    x.hz = hz;
    x.bw = bw;
    x.snr = snr;
    x.fresh = fresh;
    x.seen_real = 1000;
    x.hits = 3;
    x.cls = "class-" + std::to_string(id);
    x.name = "Class name number " + std::to_string(id);   // (longer than the SSO buffer)
    return x;
}
// directed inputs: each exposes one of the mutants (and the real rule passes them)
std::vector<std::vector<T>> dedupe_directed() {
    return {
        // M1: a kept track in front of the first dropped one (its strings emptied)
        {mk(1, 0, 99e6, 2000, 10, true), mk(2, 0, 100e6, 2000, 10, true), mk(3, 1, 100e6, 2000, 5, false)},
        // M2: a chain a ~ b ~ c (not a ~ c), each better than the one below: the pairwise scan drops a and b
        {mk(1, 0, 100e6, 2000, 10, false), mk(2, 1, 100e6 + 1400, 2000, 20, false), mk(3, 2, 100e6 + 2800, 2000, 30, false)},
        // M3: one tuner's two views of one signal
        {mk(1, 0, 100e6, 2000, 10, true), mk(2, 0, 100e6 + 100, 2000, 12, true)},
        // M4: two tuners' views, one fresh
        {mk(1, 0, 100e6, 2000, 10, true), mk(2, 1, 100e6 + 100, 2000, 10, false)},
    };
}

std::vector<T> random_tracks(std::mt19937_64& rng) {
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const int tuners = 1 + int(rng() % 5);
    const int signals = int(rng() % 25);
    std::vector<T> v;
    int id = 1;
    for (int s = 0; s < signals; s++) {
        // a signal at some frequency (clustered: neighbours and overlaps happen)
        const double hz = 416e6 + std::floor(U(rng) * 400.0) * 1000.0 + (U(rng) < 0.3 ? U(rng) * 3000.0 : 0.0);
        const double bw = std::pow(10.0, 2.0 + 3.5 * U(rng));
        for (int t = 0; t < tuners; t++) {
            if (U(rng) < 0.4) continue;   // this tuner doesn't see it
            const int views = U(rng) < 0.1 ? 2 : 1;   // (a tuner's tracker splits it sometimes)
            for (int k = 0; k < views; k++) {
                T x;
                x.id = id++;
                x.tuner = t;
                x.hz = hz + (U(rng) - 0.5) * 0.4 * bw;
                x.bw = bw * (0.5 + U(rng));
                x.fresh = U(rng) < 0.5;
                x.seen_real = 1000.0 + std::floor(U(rng) * 4.0);   // (ties happen)
                x.hits = 1 + int(rng() % 4);
                x.snr = float(rng() % 3 == 0 ? 10 : rng() % 40);   // (ties happen)
                x.cls = rng() % 8 == 0 ? std::string() : "c" + std::to_string(x.id % 7);   // (sometimes a view without a class)
                x.sent = rng() % 5 == 0;   // (sent in the previous publish - INV-K)
                x.name = "Class name number " + std::to_string(x.id);
                v.push_back(x);
            }
        }
    }
    std::shuffle(v.begin(), v.end(), rng);
    return v;
}

void run_dedupe(int rounds, uint64_t seed) {
    const std::vector<std::tuple<const char*, Dedupe, bool>> cases = {
        {"drop_overlap_duplicates", [](std::vector<T>& v) { R::drop_overlap_duplicates(v); }, false},
        {"mutant: 9751af3's overlap code (self-move)", m1_old, true},
        {"mutant: pairwise scan", m2_pairwise, true},
        {"mutant: no tuner test", m3_no_tuner, true},
        {"mutant: the worse view kept", m4_worse, true},
    };
    const auto dir = dedupe_directed();
    for (const auto& [name, f, mutant] : cases) {
        int db = 0, rb = 0;
        std::string first;
        for (const auto& in : dir) {
            const std::string e = check_dedupe(in, f);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        for (int r = 0; r < rounds; r++) {
            const std::string e = check_dedupe(random_tracks(rng), f);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(name, mutant, db, int(dir.size()), rb, rounds, first);
    }
}

// --- one label per signal (INV-K) ---------------------------------------------------
constexpr double STICKY_TEST_DB = R::STICKY_DB + 0.05;   // (clearly over the margin, float rounding aside)

// mutants: run the real rule on a changed copy, keep the originals of the views it keeps (and give them the
// freshness the real rule gave - only the choice is the mutant's)
Dedupe on_copy(const std::function<void(T&)>& change) {
    return [change](std::vector<T>& pub) {
        std::vector<T> c = pub;
        for (T& k : c) change(k);
        std::vector<T> mine = pub;
        R::drop_overlap_duplicates(mine);
        R::drop_overlap_duplicates(c);
        std::vector<T> out;
        for (const T& k : c)
            for (const T& o : pub)
                if (o.id == k.id) out.push_back(o);
        for (T& k : out)
            for (const T& m : mine)   // (the freshness of k's signal, as the real rule gives it to whichever view it keeps)
                if (R::same_signal(k, m) || m.id == k.id) k.fresh = m.fresh, k.seen_real = m.seen_real;
        // (a view the real rule did not keep: its signal's freshness computed here)
        for (T& k : out) {
            bool kept = false;
            for (const T& m : mine) kept = kept || m.id == k.id || R::same_signal(k, m);
            if (kept) continue;
            for (const T& o : pub)
                if (R::same_signal(k, o)) k.fresh = k.fresh || o.fresh, k.seen_real = std::max(k.seen_real, o.seen_real);
        }
        pub = out;
    };
}
// a greedy with another order (the earlier rules), the freshness carried over as now
template <class Less>
void dedupe_with(std::vector<T>& pub, Less less) {
    std::vector<T> in = pub;
    std::sort(pub.begin(), pub.end(), less);
    std::vector<T> out;
    for (const T& k : pub) {
        bool dup = false;
        for (const T& o : out) dup = dup || R::same_signal(o, k);
        if (!dup) out.push_back(k);
    }
    bool multi = false;
    for (const T& k : in) multi = multi || k.tuner != in[0].tuner;
    if (multi)
        for (T& k : out)
            for (const T& o : in)
                if (R::same_signal(k, o)) k.fresh = k.fresh || o.fresh, k.seen_real = std::max(k.seen_real, o.seen_real);
    std::sort(out.begin(), out.end(), [](const T& a, const T& b) { return a.hz < b.hz; });
    pub = out;
}
bool tail_order(const T& a, const T& b) {
    if (a.seen_real != b.seen_real) return a.seen_real > b.seen_real;
    if (a.hits != b.hits) return a.hits > b.hits;
    if (a.tuner != b.tuner) return a.tuner < b.tuner;
    return a.hz < b.hz;
}
void m_be18a73(std::vector<T>& pub) {   // fresh, classed, SNR - nothing sticky
    dedupe_with(pub, [](const T& a, const T& b) {
        if (a.fresh != b.fresh) return a.fresh;
        if (a.cls.empty() != b.cls.empty()) return !a.cls.empty();
        if (a.snr != b.snr) return a.snr > b.snr;
        return tail_order(a, b);
    });
}
void m_8837d87(std::vector<T>& pub) {   // fresh first, then classed, then the sticky SNR (INV-J)
    dedupe_with(pub, [](const T& a, const T& b) {
        if (a.fresh != b.fresh) return a.fresh;
        if (a.cls.empty() != b.cls.empty()) return !a.cls.empty();
        const double sa = double(a.snr) + (a.sent ? R::STICKY_DB : 0.0), sb = double(b.snr) + (b.sent ? R::STICKY_DB : 0.0);
        if (sa != sb) return sa > sb;
        if (a.sent != b.sent) return !a.sent;
        return tail_order(a, b);
    });
}
void m_own_freshness(std::vector<T>& pub) {   // the choice as now, but each kept view with its own freshness
    std::vector<T> in = pub;
    R::drop_overlap_duplicates(pub);
    for (T& k : pub)
        for (const T& o : in)
            if (o.id == k.id) k.fresh = o.fresh, k.seen_real = o.seen_real;
}
const Dedupe m_no_margin = on_copy([](T& k) { if (k.sent) k.snr += 1000.0f; });                 // the sent view always stays
const Dedupe m_over_class = on_copy([](T& k) { if (k.sent && k.cls.empty()) k.cls = "x"; });   // ... even without a class

std::set<int> ids_of(const std::vector<T>& v) {
    std::set<int> s;
    for (const T& k : v) s.insert(k.id);
    return s;
}
std::vector<T> marked(std::vector<T> in, const std::set<int>& sent) {
    for (T& k : in) k.sent = sent.count(k.id) > 0;
    return in;
}
std::vector<T> run_rule(const Dedupe& f, std::vector<T> in) {
    f(in);
    return in;
}

// x0: views (none marked). Publishes again and again, each with the views fed back as sent, every SNR moved by
// less than 1.5 dB from x0 (pairwise < STICKY_DB) and the freshness at random (whoever looked last): the same
// views every time; the earlier invariants (and the signal's freshness on the kept view) each time
std::string check_sticky_steady(const std::vector<T>& x0_in, const Dedupe& f, std::mt19937_64& rng) {
    std::uniform_real_distribution<double> J(-1.49, 1.49);
    const std::vector<T> x0 = marked(x0_in, {});   // (chosen without marks: the SNRs then are the reference)
    const std::set<int> y0 = ids_of(run_rule(f, x0));
    std::set<int> prev = y0;
    for (int r = 0; r < 8; r++) {
        std::vector<T> x = marked(x0, prev);
        for (T& k : x) {
            k.snr = float(double(k.snr) + J(rng));
            k.fresh = rng() % 2 == 0;
            k.seen_real = 1000.0 + double(rng() % 4);
        }
        const std::string e = check_dedupe(x, f);
        if (!e.empty()) return e;
        prev = ids_of(run_rule(f, x));
        if (prev != y0) return "the view sent changed with the SNRs within the margin (INV-K: who looked last decides nothing)";
    }
    return "";
}

// signals seen by 2-4 tuners (one view each, the same centre), none chained: the sent view S and another O.
// Within the margin S stays, also stale against a fresh O - published fresh; O 3 dB over S, S gone, S without a
// class while O has one: O
std::vector<T> random_multiview(std::mt19937_64& rng) {
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const int signals = 1 + int(rng() % 8), tuners = 2 + int(rng() % 3);
    std::vector<T> v;
    int id = 1;
    for (int s = 0; s < signals; s++) {
        const double hz = 416e6 + s * 100e3, bw = 1000 + 20000 * U(rng);
        const int views = 2 + int(rng() % uint64_t(tuners - 1));
        for (int t = 0; t < views; t++) {
            T x = mk(id++, t, hz, bw, float(5.0 + 30.0 * U(rng)), rng() % 3 != 0);
            x.seen_real = 1000.0 + std::floor(U(rng) * 3.0);
            x.hits = 1 + int(rng() % 4);
            v.push_back(x);
        }
    }
    std::shuffle(v.begin(), v.end(), rng);
    return v;
}
std::string check_takeover(const std::vector<T>& x0_in, const Dedupe& f, std::mt19937_64& rng) {
    const std::vector<T> x0 = marked(x0_in, {});
    const std::set<int> y0 = ids_of(run_rule(f, x0));
    std::map<long long, std::vector<size_t>> by;   // (a signal's views: within 5 kHz - the inputs space signals 100 kHz)
    for (size_t i = 0; i < x0.size(); i++) by[std::llround(x0[i].hz / 10000.0)].push_back(i);
    for (const auto& [hz, ix] : by) {
        size_t s = SIZE_MAX;
        for (size_t i : ix)
            if (y0.count(x0[i].id)) s = i;
        if (s == SIZE_MAX) return "a signal not sent";
        std::vector<size_t> others;
        for (size_t i : ix)
            if (i != s) others.push_back(i);
        if (others.empty()) return "a signal with one view (the test input)";
        const size_t o = others[rng() % others.size()];
        const int sid = x0[s].id, oid = x0[o].id;
        const auto sent_now = [&](const std::vector<T>& x, const T** out) {   // the view of this signal sent now
            static std::vector<T> y;
            y = run_rule(f, marked(x, y0));
            int n = 0, which = -1;
            for (const T& k : y)
                for (size_t i : ix)
                    if (k.id == x0[i].id) n++, which = k.id, *out = &k;
            return n == 1 ? which : -1;
        };
        const T* got = nullptr;
        std::vector<T> x = x0;
        // the others within the margin below or above S, S stale and every other one fresh: S stays, published fresh
        for (size_t i : others) x[i].snr = float(double(x0[s].snr) + 2.9 * (2.0 * (double(rng() % 1000) / 1000.0) - 1.0)), x[i].fresh = true,
                                x[i].seen_real = 1003.0;
        x[s].fresh = false;
        x[s].seen_real = 900.0;
        if (sent_now(x, &got) != sid) return "the sent view lost to a fresh one less than 3 dB stronger (INV-K)";
        if (!got->fresh || got->seen_real != 1003.0) return "the sent view, stale, not published with its signal's freshness (INV-K)";
        // (3) O 3 dB over S, the rest below S
        x = x0;
        for (size_t i : others) x[i].snr = float(double(x0[s].snr) - 1.0);
        x[o].snr = float(double(x0[s].snr) + STICKY_TEST_DB);
        if (sent_now(x, &got) != oid) return "a view 3 dB stronger did not take over (INV-K 3)";
        // (1) S gone: the best other
        x = x0;
        for (size_t i : others) x[i].snr = float(double(x0[s].snr) - 5.0);
        x[o].snr = x0[s].snr - 2.0f;
        std::vector<T> gone;
        for (size_t i = 0; i < x.size(); i++)
            if (i != s) gone.push_back(x[i]);
        {
            const std::set<int> y = ids_of(run_rule(f, marked(gone, y0)));
            if (!y.count(oid)) return "the sent view went, the other not sent (INV-K 1)";
        }
        // (2) S without a class while O has one
        x = x0;
        for (size_t i : others) x[i].snr = x0[s].snr - 2.0f, x[i].cls.clear();
        x[o].cls = "class-o";
        x[s].cls.clear();
        if (sent_now(x, &got) != oid) return "the sent view without a class, a classed one not sent (INV-K 2)";
    }
    return "";
}

// the live case: two tuners on one signal 0.2 dB apart, each band's look in turn (the one that looked last fresh)
std::vector<T> sticky_live() {
    T a = mk(1, 0, 416090000, 6500, 26.6f, true), b = mk(2, 1, 416090050, 6400, 26.4f, false);
    a.cls = "dmr", b.cls = "mpt1327";
    return {a, b};
}

void run_sticky(int rounds, uint64_t seed) {
    const std::vector<std::tuple<const char*, Dedupe, bool>> cases = {
        {"one label per signal (INV-K)", [](std::vector<T>& v) { R::drop_overlap_duplicates(v); }, false},
        {"mutant: be18a73's rule (not sticky)", m_be18a73, true},
        {"mutant: 8837d87's rule (fresh before the sent view)", m_8837d87, true},
        {"mutant: the kept view's own freshness", m_own_freshness, true},
        {"mutant: sticky without the 3 dB margin", m_no_margin, true},
        {"mutant: sticky over a classed view", m_over_class, true},
    };
    for (const auto& [name, f, mutant] : cases) {
        int db = 0, dn = 0, rb = 0;
        std::string first;
        const auto dir = [&](const std::string& e) {
            dn++;
            if (!e.empty() && !db++) first = e;
        };
        {   // directed: the live case - every publish the other tuner looked last (fresh) and the SNRs swap ...
            std::vector<T> x = sticky_live();
            std::set<int> prev = ids_of(run_rule(f, x));
            std::string e;
            for (int r = 0; r < 6 && e.empty(); r++) {
                std::swap(x[0].snr, x[1].snr);
                std::swap(x[0].fresh, x[1].fresh);
                const std::vector<T> y = run_rule(f, marked(x, prev));
                if (ids_of(y) != prev) e = "who looked last changed the id (INV-K: the view sent alternates)";
                else if (y.size() != 1 || !y[0].fresh) e = "the label not fresh while a tuner sees the signal (INV-K)";
                prev = ids_of(y);
            }
            dir(e);
            std::mt19937_64 g(1);
            dir(check_sticky_steady(sticky_live(), f, g));
            // ... and the hand-overs on fixed signals: two and three views, a chain a ~ b ~ c
            std::mt19937_64 g2(2);
            dir(check_takeover(sticky_live(), f, g2));
            std::vector<T> three = {mk(1, 0, 100e6, 5000, 20, true), mk(2, 1, 100e6, 5000, 19, false), mk(3, 2, 100e6, 5000, 18, true)};
            dir(check_takeover(three, f, g2));
            std::vector<T> chain = {mk(1, 0, 100e6, 2000, 20, true), mk(2, 1, 100e6 + 1400, 2000, 21, false), mk(3, 2, 100e6 + 2800, 2000, 20.5f, true)};
            dir(check_sticky_steady(chain, f, g2));
            // a brand-new signal (nothing sent): classed first, then the SNR, then fresh
            std::vector<T> fresh_new = {mk(1, 0, 100e6, 5000, 20, false), mk(2, 1, 100e6, 5000, 20, true)};
            std::vector<T> cls_new = {mk(1, 0, 100e6, 5000, 30, true), mk(2, 1, 100e6, 5000, 10, false)};
            cls_new[0].cls.clear();
            dir(ids_of(run_rule(f, fresh_new)) == std::set<int>{2} && ids_of(run_rule(f, cls_new)) == std::set<int>{2}
                    ? "" : "a new signal: not the classed, then the stronger, then the fresh view");
        }
        std::mt19937_64 rng(seed);
        for (int r = 0; r < rounds / 20; r++) {
            const std::string e = r % 2 ? check_takeover(random_multiview(rng), f, rng) : check_sticky_steady(random_tracks(rng), f, rng);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(name, mutant, db, dn, rb, rounds / 20, first);
    }
}

// --- bands (band_reps) -----------------------------------------------------------
using R::TunerSlot;
uint64_t dist(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
using Reps = std::function<std::vector<int>(const std::vector<TunerSlot>&)>;
std::string check_reps(const std::vector<TunerSlot>& t, const Reps& f) {
    const std::vector<int> rep = f(t);
    if (rep.size() != t.size()) return "size";
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i].hz == 0) {
            if (rep[i] != -1) return "a tuner without a frequency has a band";
            continue;
        }
        const int r = rep[i];
        if (r < 0 || r > int(i)) return "rep out of range";
        if (rep[size_t(r)] != r) return "a representative that stands for another";
        if (dist(t[i].hz, t[size_t(r)].hz) > R::SAME_BAND_HZ) return "a tuner on another band than its representative";
        for (size_t j = 0; j < t.size(); j++)
            if (j != i && rep[i] == int(i) && rep[j] == int(j) && t[j].hz && dist(t[i].hz, t[j].hz) <= R::SAME_BAND_HZ)
                return "two representatives on one band";
    }
    return "";
}
std::vector<int> reps_chain(const std::vector<TunerSlot>& t) {   // mutant: joins any earlier tuner, not its band's representative
    std::vector<int> rep(t.size(), -1);
    for (size_t i = 0; i < t.size(); i++) {
        if (!t[i].hz) continue;
        rep[i] = int(i);
        for (size_t j = 0; j < i; j++)
            if (t[j].hz && dist(t[i].hz, t[j].hz) <= R::SAME_BAND_HZ) {
                rep[i] = int(j);
                break;
            }
    }
    return rep;
}
std::vector<TunerSlot> slots_of(const std::vector<uint64_t>& hz) {
    std::vector<TunerSlot> t(hz.size());
    for (size_t i = 0; i < hz.size(); i++) t[i].hz = hz[i];
    return t;
}
std::vector<TunerSlot> random_slots(std::mt19937_64& rng) {
    const int M = 1 + int(rng() % 8);
    std::vector<TunerSlot> t(static_cast<size_t>(M));
    const uint64_t base[] = {416815000, 416815000, 416815500, 416816200, 416760000, 859440000, 98000000, 0};
    for (auto& s : t) {
        s.hz = base[rng() % 8] + (rng() % 4 == 0 ? rng() % 1500 : 0);
        if (s.hz < 1000000) s.hz = 0;
    }
    return t;
}
void run_reps(int rounds, uint64_t seed) {
    // directed: 800 Hz steps - tuner 2 is within 1 kHz of tuner 1 (on tuner 0's band) but not of tuner 0
    const std::vector<std::vector<TunerSlot>> dir = {slots_of({100000000, 100000800, 100001600}), slots_of({0, 5, 100000000, 100000900})};
    const std::vector<std::pair<const char*, Reps>> rc = {{"band_reps", R::band_reps}, {"mutant: reps chained", reps_chain}};
    for (size_t c = 0; c < rc.size(); c++) {
        int db = 0, rb = 0;
        std::string first;
        for (const auto& in : dir) {
            const std::string e = check_reps(in, rc[c].second);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        for (int r = 0; r < rounds; r++) {
            const std::string e = check_reps(random_slots(rng), rc[c].second);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(rc[c].first, c > 0, db, int(dir.size()), rb, rounds, first);
    }
}

// --- the worker loop: a model on the real rules -----------------------------------
// Faithful to sigclass_service.cpp's worker: a restart (Signal ID switched on, a
// mode change) at its loop top; coherent mode looks at one tuner every period
// (never ahead); with tuners in turn update_bands before each pick, the
// "every band settling" wait, the budget's rest (unless a first look the debt
// allows; a restart event ends it), a capture of 560 ms that a retune of its
// tuner aborts (its settle, update_bands, then the wait for its settle - once,
// L3) or a restart event aborts, the analysis, note_look.
using R::Regroup;
using Pick = std::function<int(const std::vector<TunerSlot>&, const std::vector<int>&, int&, int64_t, bool&)>;
using RegroupFn = std::function<Regroup(const std::vector<uint64_t>&, const std::vector<TunerSlot>&, const std::vector<int>&)>;

// fb5cf77's pick: a band without a look always first, in cursor order, the cursor moved past it
int pick_fb5(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t now, bool& first) {
    const int M = int(t.size());
    first = false;
    if (!M) return -1;
    rr = ((rr % M) + M) % M;
    int pick = -1;
    for (int pass = 0; pass < 2 && pick < 0; pass++)
        for (int k = 0; k < M; k++) {
            const int i = (rr + k) % M;
            if (rep[size_t(i)] != i || now < t[size_t(i)].settle_until_ms) continue;
            if (pass == 0 && t[size_t(i)].looks != 0) continue;
            pick = i;
            first = pass == 0;
            break;
        }
    if (pick >= 0) rr = (pick + 1) % M;
    return pick;
}
int pick_no_token(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t now, bool& first) {
    std::vector<TunerSlot> u = t;
    for (auto& s : u) s.prio_seq = INT64_MIN;
    return R::pick_band(u, rep, rr, now, first);
}
int pick_no_first(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t now, bool& first) {
    std::vector<TunerSlot> u = t;
    for (auto& s : u) s.looks += 1;
    return R::pick_band(u, rep, rr, now, first);
}
// 97f8d78's pick: ties in cursor order only (with the restart that keeps the bands: does the tie rule matter?)
int pick_cursor_ties(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t now_ms, bool& first_look) {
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
    int pick = -1;
    for (int k = 0; k < M; k++) {
        const int i = (rr + k) % M;
        if (!ready(i) || t[size_t(i)].looks != 0 || !token(i)) continue;
        if (pick < 0 || t[size_t(i)].ready_ms < t[size_t(pick)].ready_ms) pick = i;
    }
    if (pick >= 0) {
        first_look = true;
        return pick;
    }
    for (int k = 0; k < M; k++) {
        const int i = (rr + k) % M;
        if (!ready(i)) continue;
        if (pick < 0 || t[size_t(i)].turn_seq < t[size_t(pick)].turn_seq) pick = i;
    }
    if (pick >= 0) rr = (pick + 1) % M;
    return pick;
}
int pick_no_settle(const std::vector<TunerSlot>& t, const std::vector<int>& rep, int& rr, int64_t, bool& first) {
    return R::pick_band(t, rep, rr, INT64_MAX / 2, first);
}
// fb5cf77's trackers: each stays with its tuner (a band's tracks lost when its lead changes)
Regroup regroup_stay(const std::vector<uint64_t>& old_band_hz, const std::vector<TunerSlot>& t, const std::vector<int>& rep) {
    Regroup g{std::vector<int>(t.size(), -1), std::vector<uint8_t>(t.size(), 0)};
    for (size_t r = 0; r < t.size(); r++)
        if (rep[r] == int(r)) {
            g.src[r] = int(r);
            g.same[r] = r < old_band_hz.size() && old_band_hz[r] && dist(old_band_hz[r], t[r].hz) <= R::SAME_BAND_HZ;
        }
    return g;
}

enum EvKind { EV_RETUNE, EV_OFF, EV_COHERENT };
struct Ev {
    int64_t t;
    int kind;
    int tuner;       // EV_RETUNE
    uint64_t hz;     // EV_RETUNE
    int64_t dur;     // EV_OFF: Signal ID off for dur; EV_COHERENT: coherent mode for dur
};
struct Scen {
    std::string name;
    int M = 5;
    double ana_s = 0.3;
    double dur_s = 600;
    std::vector<uint64_t> base;   // the tuners' frequencies at the start
    std::vector<Ev> ev;           // sorted by time
};
struct SimOpt {
    Pick pick = R::pick_band;
    bool reset_debt_on_enable = false;   // mutant of 9751af3..1e8871d
    bool copy_token = false;             // mutant: the token goes with the band
    bool new_band_first = false;         // mutant: a new band's turn from before every look (not from its start)
    bool restart_clears = false;         // mutant: 97f8d78's restart (the slots cleared: tokens, latest looks)
    bool restart_tuner_only = false;     // mutant: a restart that keeps only each tuner's latest look and token (every band new)
    bool retry = true;                   // L3: a capture a retune aborted is tried again once its tuner settled
    // S1 (settled tracks not classified in every look): a band's look costs S1_COST x the analysis except in
    // one of 4 of its looks (its settled tracks' refresh) - the analysis then varies from look to look and
    // band to band; the schedule's rules must hold all the same (they read only the analysis time)
    bool s1 = false;
};
struct SimOut {
    std::string err;
    std::vector<int64_t> looks;   // per tuner (as its band's lead)
    int64_t attempts = 0, aborted = 0, n = 0;
};

constexpr int64_t CAPTURE_MS = 560, SETTLE_MS = 500;
constexpr double S1_COST = 0.35;

SimOut sim(const Scen& sc, const SimOpt& o) {
    SimOut out;
    const int M = sc.M;
    out.looks.assign(size_t(M), 0);
    const int64_t dur = int64_t(sc.dur_s * 1000);
    std::vector<uint64_t> hz = sc.base;
    std::vector<int> epoch(size_t(M), 0);   // retunes per tuner
    size_t ei = 0;
    int64_t off_until = -1, coh_until = -1;
    bool has_retunes = false;
    std::vector<int64_t> wakes;   // when a rest / a capture ends early: Signal ID off, a mode change
    for (const Ev& e : sc.ev) {
        if (e.kind == EV_RETUNE) has_retunes = true;
        if (e.kind != EV_RETUNE) wakes.push_back(e.t);
        if (e.kind == EV_COHERENT) wakes.push_back(e.t + e.dur);
    }
    std::sort(wakes.begin(), wakes.end());
    const auto world = [&](int64_t t) {
        while (ei < sc.ev.size() && sc.ev[ei].t <= t) {
            const Ev& e = sc.ev[ei++];
            if (e.kind == EV_RETUNE) {
                if (hz[size_t(e.tuner)] != e.hz) epoch[size_t(e.tuner)]++;
                hz[size_t(e.tuner)] = e.hz;
            } else if (e.kind == EV_OFF) {
                off_until = std::max(off_until, e.t + e.dur);
            } else {
                coh_until = std::max(coh_until, e.t + e.dur);
            }
        }
    };
    const auto next_wake = [&](int64_t t) {
        const auto it = std::upper_bound(wakes.begin(), wakes.end(), t);
        return it == wakes.end() ? INT64_MAX : *it;
    };
    std::vector<TunerSlot> slots;
    std::vector<uint64_t> band_hz;
    std::vector<int> reps;
    R::Budget budget;
    budget.share = 0.04;
    budget.min_s = 1.0;
    budget.max_s = 10.0;
    double ewma = 0, used = 0, excess = 0, max_cap = 0;
    int64_t now = 0, last_start = -1, seq = 0;
    int rr = 0, last_mode = -1, restarts = 0, retried = -1;
    bool was_off = false;
    struct LookRec {
        int pick;
        std::vector<std::pair<int, uint64_t>> ready;
        std::vector<int> epoch;
    };
    std::vector<LookRec> L;
    // INV-C: overtakes of a waiting band by later-waiting ones
    std::map<std::tuple<int, int, int, int>, int> over;   // (waiting band, its retune epoch, the restart, the later one) -> overtakes
    const auto restart = [&]() {
        restarts++;
        if (o.restart_clears) {
            slots.clear();
            reps.clear();
            band_hz.clear();
        } else if (o.restart_tuner_only) {
            for (TunerSlot& x : slots) {
                const int64_t last = x.last_seq, prio = x.prio_seq;
                x = TunerSlot{};
                x.last_seq = last;
                x.prio_seq = prio;
            }
            reps.clear();
            band_hz.clear();
        } else {
            R::restart_bands(slots, now);
        }
    };
    const auto update = [&]() {
        bool moved = false;
        R::update_bands(slots, band_hz, reps, hz, now, SETTLE_MS, o.new_band_first ? -1 : seq, moved);
        if (o.copy_token)   // (the token goes with the band: a tuner hopping onto one and off again takes it along)
            for (int i = 0; i < M; i++)
                if (reps[size_t(i)] >= 0 && reps[size_t(i)] != i) slots[size_t(i)].prio_seq = slots[size_t(reps[size_t(i)])].prio_seq;
    };
    std::vector<int64_t> band_looks(size_t(M) + 1, 0);   // (S1: the looks per band's tracker; [M] coherent)
    const auto look_done = [&](int64_t cycle0, int band) {   // the budget's side of a look
        if (last_start >= 0) budget.started(double(cycle0 - last_start) / 1000.0, ewma);
        last_start = cycle0;
        const double a = o.s1 && band_looks[size_t(band)]++ % 4 != 0 ? S1_COST * sc.ana_s : sc.ana_s;
        now += int64_t(a * 1000);
        used += a;
        excess += std::max(0.0, a - 10.0 * 0.04);
        ewma = ewma > 0 ? ewma + 0.3 * (a - ewma) : a;
        max_cap = std::max(max_cap, 8.0 * ewma);
        budget.plan(ewma);
        // INV-G: the analysis within the share, the debt's cap, the clamp's excess and the latest look
        if (used > 0.04 * (double(now) / 1000.0) + max_cap + excess + a + 1e-6) out.err = "more analysis than the budget allows (INV-G)";
    };
    while (now < dur && out.err.empty()) {
        world(now);
        if (now < off_until) {   // off: idle until switched on again
            now = off_until;
            was_off = true;
            continue;
        }
        if (was_off) {   // switched on: the bands start again (the budget goes on)
            was_off = false;
            restart();
            if (o.reset_debt_on_enable) {
                budget.debt_s = 0;
                last_start = -1;
            }
        }
        const int mode = now < coh_until ? 0 : 2;
        if (mode != last_mode) {
            last_mode = mode;
            restart();
        }
        if (mode == 0) {   // coherent: one tuner, every period, never ahead
            if (last_start >= 0) {
                const double elapsed = double(now - last_start) / 1000.0;
                if (elapsed < budget.planned_s) {
                    now = std::min(now + std::max<int64_t>(1, int64_t(std::ceil((budget.planned_s - elapsed) * 1000.0))), next_wake(now));
                    continue;
                }
            }
            const int64_t cycle0 = now, w = next_wake(now);
            if (w <= now + CAPTURE_MS) {
                now = w;
                continue;
            }
            now += CAPTURE_MS;
            look_done(cycle0, M);
            continue;
        }
        update();
        int rr_next = rr;
        bool first = false;
        const int ch = o.pick(slots, reps, rr_next, now, first);
        if (ch >= 0 && (reps[size_t(ch)] != ch || slots[size_t(ch)].hz == 0 || now < slots[size_t(ch)].settle_until_ms)) {
            out.err = "picked a tuner that is not a ready band";
            break;
        }
        if (ch < 0) {
            int64_t wait = -1;
            for (int i = 0; i < M; i++)
                if (reps[size_t(i)] == i && slots[size_t(i)].settle_until_ms > now)
                    wait = wait < 0 ? slots[size_t(i)].settle_until_ms - now : std::min(wait, slots[size_t(i)].settle_until_ms - now);
            now = std::min(now + (wait >= 0 ? std::max<int64_t>(wait, 20) : 1000), next_wake(now));
            continue;
        }
        if (last_start >= 0) {
            const double elapsed = double(now - last_start) / 1000.0;
            const bool skip = first && budget.may_skip(elapsed, ewma, 8.0 * ewma);
            if (!skip && elapsed < budget.planned_s) {
                now = std::min(now + std::max<int64_t>(1, int64_t(std::ceil((budget.planned_s - elapsed) * 1000.0))), next_wake(now));
                continue;
            }
        }
        const int64_t cycle0 = now;
        rr = rr_next;
        out.attempts++;
        // the capture: aborted by a retune of its tuner or a restart event
        int64_t abort_t = INT64_MAX;
        {
            uint64_t h = hz[size_t(ch)];
            for (size_t k = ei; k < sc.ev.size() && sc.ev[k].t <= now + CAPTURE_MS; k++) {
                const Ev& e = sc.ev[k];
                if (e.kind == EV_RETUNE && e.tuner == ch && e.hz != h) {
                    abort_t = e.t;
                    break;
                }
            }
        }
        const int64_t w = next_wake(now);
        if (w <= now + CAPTURE_MS && w <= abort_t) {
            now = w;
            continue;
        }
        if (abort_t != INT64_MAX) {
            now = abort_t;
            world(now);
            out.aborted++;
            slots[size_t(ch)].settle_until_ms = now + SETTLE_MS;
            update();   // (age_out)
            if (o.retry && retried != ch) {   // L3: wait for it to settle, then choose again (once)
                retried = ch;
                now = std::min(now + SETTLE_MS, next_wake(now));
            } else {
                retried = -1;
            }
            continue;
        }
        retried = -1;
        // a look: record who was ready at its decision
        LookRec rec{ch, {}, epoch};
        for (int i = 0; i < M; i++)
            if (reps[size_t(i)] == i && slots[size_t(i)].hz && cycle0 >= slots[size_t(i)].settle_until_ms) rec.ready.push_back({i, slots[size_t(i)].hz});
        for (int wb = 0; wb < M; wb++) {   // INV-C: the waiting bands this pick overtakes
            if (wb == ch || reps[size_t(wb)] != wb || !slots[size_t(wb)].hz || cycle0 < slots[size_t(wb)].settle_until_ms || slots[size_t(wb)].looks)
                continue;
            if (slots[size_t(ch)].looks == 0 && slots[size_t(ch)].ready_ms > slots[size_t(wb)].ready_ms &&
                ++over[std::make_tuple(wb, epoch[size_t(wb)], restarts, ch)] > 1) {
                out.err = "a waiting band overtaken twice by one that began waiting later (INV-C)";
                break;
            }
        }
        L.push_back(rec);
        out.looks[size_t(ch)]++;
        now += CAPTURE_MS;
        look_done(cycle0, ch);
        if (g_trace) {
            std::fprintf(g_trace, "look %lld t %lld pick %d first %d restarts %d ready", (long long)seq, (long long)cycle0, ch, int(first), restarts);
            for (const auto& q : rec.ready) std::fprintf(g_trace, " %d", q.first);
            for (int i = 0; i < M; i++)
                std::fprintf(g_trace, " | %d: rep %d looks %llu last %lld turn %lld prio %lld rdy %lld st %lld", i, reps[size_t(i)], (unsigned long long)slots[size_t(i)].looks, (long long)slots[size_t(i)].last_seq, (long long)slots[size_t(i)].turn_seq, (long long)(slots[size_t(i)].prio_seq == INT64_MIN ? -9 : slots[size_t(i)].prio_seq), (long long)slots[size_t(i)].ready_ms, (long long)slots[size_t(i)].settle_until_ms);
            std::fprintf(g_trace, "\n");
        }
        R::note_look(slots, reps, ch, first, seq++);
        for (auto it = over.begin(); it != over.end();) it = std::get<0>(it->first) == ch ? over.erase(it) : std::next(it);
    }
    out.n = int64_t(L.size());
    if (!out.err.empty()) return out;
    // INV-H (nothing retuned; restarts at any rate): in every stretch of >= 4R looks every band gets >= 1 / (2R) of them.
    // Stretches of 4R .. 8R - 1 looks suffice: a longer one splits into such pieces.
    if (!has_retunes && !L.empty()) {
        const size_t Rn = L[0].ready.size();
        std::vector<std::vector<int>> pre(size_t(M), std::vector<int>(L.size() + 1, 0));
        for (size_t j = 0; j < L.size(); j++)
            for (int b = 0; b < M; b++) pre[size_t(b)][j + 1] = pre[size_t(b)][j] + (L[j].pick == b ? 1 : 0);
        for (size_t k = 0; k < L.size(); k++)
            for (size_t len = 4 * Rn; len < 8 * Rn && k + len <= L.size(); len++)
                for (const auto& b : L[k].ready) {
                    const int got = pre[size_t(b.first)][k + len] - pre[size_t(b.first)][k];
                    if (size_t(2 * Rn) * size_t(got) < len) {
                        out.err = "a band with less than 1 / (2R) of a stretch's looks across restarts (INV-H)";
                        return out;
                    }
                }
        // ... and what the rules give: between two looks of a band every other band has one (a round robin of the
        // latest looks - so every R consecutive looks hold every band)
        std::vector<int64_t> last(size_t(M), -1);
        for (size_t j = 0; j < L.size(); j++) {
            const int p = L[j].pick;
            if (last[size_t(p)] >= 0)
                for (const auto& b : L[j].ready)
                    if (b.first != p && last[size_t(b.first)] < last[size_t(p)]) {
                        out.err = "two looks of a band without one of another across restarts (INV-H, the round robin)";
                        return out;
                    }
            last[size_t(p)] = int64_t(j);
        }
    }
    // INV-A: a band ready through 2R consecutive looks (R the tuners standing for a ready band in them) and not retuned gets one
    for (size_t k = 0; k < L.size(); k++) {
        size_t len = 2 * std::max<size_t>(1, L[k].ready.size());
        for (int it = 0; it < 8; it++) {
            std::set<int> who;   // (R: the tuners standing for a ready band at any look in the stretch - each its own token)
            for (size_t j = k; j < std::min(L.size(), k + len); j++)
                for (const auto& q : L[j].ready) who.insert(q.first);
            const size_t Rn = std::max<size_t>(1, who.size());
            if (2 * Rn <= len) break;
            len = 2 * Rn;
        }
        if (k + len > L.size()) break;
        for (const auto& b : L[k].ready) {
            bool through = true, got = false;
            for (size_t j = k; j < k + len && through; j++) {
                through = L[j].epoch[size_t(b.first)] == L[k].epoch[size_t(b.first)] &&
                          std::find(L[j].ready.begin(), L[j].ready.end(), b) != L[j].ready.end();
                got = got || L[j].pick == b.first;
            }
            if (through && !got) {
                out.err = "a ready band without a look in 2R looks (INV-A)";
                if (g_trace) std::fprintf(g_trace, "INV-A: band %d from look %zu, %zu looks\n", b.first, k, len);
                return out;
            }
        }
    }
    return out;
}

// --- scenarios ----------------------------------------------------------------------
std::vector<uint64_t> spaced(int M) {
    std::vector<uint64_t> b(static_cast<size_t>(M));
    for (int i = 0; i < M; i++) b[size_t(i)] = 100000000ull + uint64_t(i) * 5000000ull;
    return b;
}
void sort_ev(Scen& s) {
    std::stable_sort(s.ev.begin(), s.ev.end(), [](const Ev& a, const Ev& b) { return a.t < b.t; });
}
// tuner i stepped every `every` ms by 300 kHz (7 steps), from `t0`
void add_scan(Scen& s, int i, int64_t every, int64_t t0) {
    int k = 0;
    for (int64_t t = t0; t < int64_t(s.dur_s * 1000); t += every) s.ev.push_back({t, EV_RETUNE, i, s.base[size_t(i)] + uint64_t(++k % 7) * 300000ull, 0});
}
Scen sc_scan(double ana) {   // one tuner retuned every 2.8 s (the reviewer's `scan`; fb5cf77 [1, 42, 41, 8, 1])
    Scen s{"scan", 5, ana, 600, spaced(5), {}};
    add_scan(s, 1, 2800, 2800);
    sort_ev(s);
    return s;
}
Scen sc_all() {   // four tuners retuned every 2 s (staggered), one steady
    Scen s{"four scanned", 5, 0.3, 600, spaced(5), {}};
    for (int i = 1; i < 5; i++) add_scan(s, i, 2000, 2000 + 500 * i);
    sort_ev(s);
    return s;
}
Scen sc_swap(double ana, bool jitter) {   // tuners 1 and 2 swap their bands every 2.8 s (+-20 %: a fixed sequence)
    Scen s{jitter ? "swap 2.8 s +-20 %" : "swap 2.8 s", 5, ana, 1200, spaced(5), {}};
    std::mt19937_64 g(7);   // (fixed: the same jitter for every seed)
    uint64_t a = s.base[1], b = s.base[2];
    for (int64_t t = 2800; t < int64_t(s.dur_s * 1000); t += jitter ? int64_t(2240 + g() % 1121) : 2800) {
        std::swap(a, b);
        s.ev.push_back({t, EV_RETUNE, 1, a, 0});
        s.ev.push_back({t, EV_RETUNE, 2, b, 0});
    }
    sort_ev(s);
    return s;
}
Scen sc_toggle(double ana, int64_t every, int M) {   // Signal ID off for `every`, on for `every` (no retunes)
    Scen s{"toggled every " + std::to_string(every) + " ms, M " + std::to_string(M), M, ana, 1200, spaced(M), {}};
    for (int64_t t = every; t < int64_t(s.dur_s * 1000); t += 2 * every) s.ev.push_back({t, EV_OFF, 0, 0, every});
    return s;
}
Scen sc_mode(double ana, int64_t every) {   // independent for `every`, coherent for every / 3 (no retunes)
    Scen s{"mode alternating every " + std::to_string(every) + " ms", 5, ana, 1200, spaced(5), {}};
    for (int64_t t = every; t < int64_t(s.dur_s * 1000); t += every + every / 3) s.ev.push_back({t, EV_COHERENT, 0, 0, every / 3});
    return s;
}
Scen sc_shared_toggle() {   // tuners 1-3 on one band, toggled every 1.1 s
    Scen s = sc_toggle(0.1, 1100, 6);
    s.name = "shared band, toggled every 1100 ms";
    s.base[2] = s.base[1];
    s.base[3] = s.base[1] + 600;
    return s;
}
// The rare mutants' sequences: random runs of the model the mutant failed (seed / run in the name), shrunk
// (fewer events, shorter, the analysis rounded where it still failed) while the mutant fails and the real rules hold. They
// hang on the model's exact timing: a change of the model or of the rules may need them found again
// (a mutant then shows "directed 0": the test fails rather than pass by luck).
// "the token copied with the band": a tuner hopping onto another tuner's band and off again took that
// band's token along and overtook a waiting band twice (INV-C)
Scen sc_copy1() {
    return {"token copy 1 (seed 1 run 90)", 5, 0.3, 40, {100000000ull, 105000000ull, 110000000ull, 115000000ull, 115000000ull}, {
        {1576, EV_RETUNE, 2, 110600000ull, 0},
        {2361, EV_RETUNE, 4, 115300000ull, 0},
        {2781, EV_RETUNE, 2, 110900000ull, 0},
        {3142, EV_RETUNE, 1, 115000000ull, 0},
        {3986, EV_RETUNE, 2, 111200000ull, 0},
        {11383, EV_RETUNE, 4, 206000000ull, 0},
        {13626, EV_RETUNE, 2, 111500000ull, 0},
        {14831, EV_RETUNE, 2, 115000000ull, 0},
        {16036, EV_RETUNE, 2, 110000000ull, 0},
    }};
}
Scen sc_copy2() {
    return {"token copy 2 (seed 2 run 682)", 7, 0.11031007470174936, 135,
            {100000000ull, 105000000ull, 110000000ull, 110000000ull, 110000000ull, 125000000ull, 125000000ull}, {
        {85377, EV_RETUNE, 4, 110600000ull, 0},
        {85526, EV_RETUNE, 6, 125600000ull, 0},
        {95037, EV_RETUNE, 4, 110300000ull, 0},
        {95466, EV_RETUNE, 6, 125900000ull, 0},
        {108011, EV_RETUNE, 2, 110600000ull, 0},
        {109887, EV_RETUNE, 6, 125000000ull, 0},
        {115131, EV_RETUNE, 6, 126200000ull, 0},
        {119064, EV_RETUNE, 6, 125000000ull, 0},
        {119187, EV_RETUNE, 4, 110600000ull, 0},
        {120060, EV_RETUNE, 2, 110900000ull, 0},
        {120375, EV_RETUNE, 6, 125300000ull, 0},
        {126930, EV_RETUNE, 6, 100000000ull, 0},
        {130779, EV_RETUNE, 4, 111500000ull, 0},
        {130863, EV_RETUNE, 6, 125600000ull, 0},
    }};
}
// "a new band first in the turn order": retuned bands queued ahead of a steady one (INV-A)
Scen sc_newfirst1() {
    return {"new band first 1 (seed 1 run 34)", 7, 0.11020039892453273, 230,
            {100000000ull, 105000000ull, 110000000ull, 115000000ull, 120000000ull, 125000000ull, 130000000ull}, {
        {188240, EV_RETUNE, 5, 126200000ull, 0},
        {191323, EV_RETUNE, 4, 221000000ull, 0},
        {192063, EV_RETUNE, 3, 120000000ull, 0},
        {193187, EV_RETUNE, 5, 126500000ull, 0},
        {203081, EV_RETUNE, 5, 125000000ull, 0},
        {206519, EV_RETUNE, 3, 115300000ull, 0},
        {208028, EV_RETUNE, 5, 125300000ull, 0},
        {212975, EV_RETUNE, 5, 125600000ull, 0},
    }};
}
Scen sc_newfirst2() {
    return {"new band first 2 (seed 1 run 64)", 7, 0.125, 445,
            {100000000ull, 100000000ull, 110000000ull, 115000000ull, 120000000ull, 125000000ull, 130000000ull}, {
        {399208, EV_RETUNE, 1, 101200000ull, 0},
        {400784, EV_RETUNE, 5, 125300000ull, 0},
        {405907, EV_RETUNE, 1, 101500000ull, 0},
        {407326, EV_RETUNE, 6, 218000000ull, 0},
        {407919, EV_RETUNE, 5, 125600000ull, 0},
        {422189, EV_RETUNE, 5, 126200000ull, 0},
        {426004, EV_RETUNE, 1, 100300000ull, 0},
        {429324, EV_RETUNE, 5, 126500000ull, 0},
        {432703, EV_RETUNE, 1, 100600000ull, 0},
        {437326, EV_RETUNE, 6, 130000000ull, 0},
        {439402, EV_RETUNE, 1, 100900000ull, 0},
    }};
}
// "ties in cursor order": three restarts, nothing retuned - a band two looks while another has none, below
// 1 / (2R) of a stretch (INV-H)
Scen sc_ties1() {
    return {"ties 1 (seed 1 run 235)", 6, 0.025, 40, {100000000ull, 105000000ull, 110000000ull, 110000000ull, 120000000ull, 125000000ull}, {
        {28916, EV_COHERENT, 0, 0ull, 440},
        {30190, EV_OFF, 0, 0ull, 528},
        {37544, EV_COHERENT, 0, 0ull, 597},
    }};
}
Scen sc_ties2() {
    return {"ties 2 (seed 1 run 11)", 7, 0.05, 450, spaced(7), {
        {15436, EV_OFF, 0, 0ull, 8931},
        {430812, EV_OFF, 0, 0ull, 16214},
    }};
}
// "a restart keeping the tuners' latest looks only" (every band new): a tuner on another's band took its
// lead's latest look at each restart and was "the oldest" again and again (INV-A)
Scen sc_tuneronly() {
    return {"tuner-only restart (seed 12345 run 697)", 4, 0.4, 340, {100000000ull, 100000000ull, 110000000ull, 115000000ull}, {
        {260540, EV_RETUNE, 1, 101500000ull, 0},
        {267904, EV_COHERENT, 0, 0ull, 1346},
        {269625, EV_RETUNE, 2, 111200000ull, 0},
        {270296, EV_RETUNE, 1, 100000000ull, 0},
        {270546, EV_RETUNE, 2, 110000000ull, 0},
        {273289, EV_COHERENT, 0, 0ull, 1346},
        {278674, EV_COHERENT, 0, 0ull, 1346},
        {280063, EV_RETUNE, 2, 110900000ull, 0},
        {280984, EV_RETUNE, 2, 115000000ull, 0},
        {281291, EV_RETUNE, 2, 110000000ull, 0},
        {284059, EV_COHERENT, 0, 0ull, 1346},
        {285282, EV_RETUNE, 2, 115000000ull, 0},
        {291422, EV_RETUNE, 2, 111500000ull, 0},
        {294829, EV_COHERENT, 0, 0ull, 1346},
        {296027, EV_RETUNE, 2, 115000000ull, 0},
        {296334, EV_RETUNE, 2, 110000000ull, 0},
        {305599, EV_COHERENT, 0, 0ull, 1346},
        {306772, EV_RETUNE, 2, 115000000ull, 0},
        {307079, EV_RETUNE, 2, 110000000ull, 0},
        {307386, EV_RETUNE, 2, 110300000ull, 0},
        {307693, EV_RETUNE, 2, 110600000ull, 0},
    }};
}
// five tuners retuned in a burst every 7 s (the "no token" mutant: a retuned band's first looks again and again)
Scen sc_burst() {
    Scen s{"retunes in a burst", 6, 0.1, 300, spaced(6), {}};
    for (int64_t t = 5000; t < int64_t(s.dur_s * 1000); t += 7000)
        for (int i = 1; i < 6; i++) s.ev.push_back({t + 400 * i, EV_RETUNE, i, s.base[size_t(i)] + uint64_t((t / 7000) % 5 + 1) * 200000ull, 0});
    sort_ev(s);
    return s;
}

Scen random_scen(std::mt19937_64& rng, bool retunes) {
    std::uniform_real_distribution<double> U(0.0, 1.0);
    Scen s;
    s.name = "random";
    s.M = 2 + int(rng() % 7);
    s.ana_s = 0.02 + 0.38 * U(rng);
    s.dur_s = 300 + 600 * U(rng);
    const int M = s.M;
    const int64_t dur = int64_t(s.dur_s * 1000);
    // the tuners: own bands, some sharing one; 1-4 retuned periodically (0.3-20 s), hopping among bands - now and
    // then onto another tuner's; random one-off retunes for 30 s
    s.base.resize(size_t(M));
    for (int i = 0; i < M; i++) s.base[size_t(i)] = U(rng) < 0.2 && i ? s.base[size_t(i - 1)] : 100000000ull + uint64_t(i) * 5000000ull;
    if (retunes) {
        std::vector<int64_t> period(size_t(M), 0), phase(size_t(M), 0);
        const int nret = 1 + int(rng() % 4);
        for (int k = 0; k < nret; k++) {
            const int i = int(rng() % uint64_t(M));
            period[size_t(i)] = int64_t(300 + (20000 - 300) * U(rng) * U(rng));
            phase[size_t(i)] = int64_t(U(rng) * double(period[size_t(i)]));
        }
        std::vector<int64_t> x_at;
        std::vector<int> x_tuner;
        std::vector<uint64_t> x_hz;
        if (U(rng) < 0.5)
            for (int k = 0; k < 20; k++) {
                x_at.push_back(int64_t(U(rng) * double(dur)));
                x_tuner.push_back(int(rng() % uint64_t(M)));
                x_hz.push_back(U(rng) < 0.3 ? s.base[rng() % uint64_t(M)] : 200000000ull + (rng() % 9) * 3000000ull);
            }
        const auto hz_at = [&](int i, int64_t t) -> uint64_t {
            uint64_t h = s.base[size_t(i)];
            if (period[size_t(i)]) {
                const int64_t m = ((t + phase[size_t(i)]) / period[size_t(i)]) % 7;
                h = m == 6 ? s.base[size_t((i + 1) % M)] : s.base[size_t(i)] + uint64_t(m) * 300000ull;   // (m 6: onto the next tuner's band)
            }
            for (size_t e = 0; e < x_at.size(); e++)
                if (x_tuner[e] == i && t >= x_at[e] && t < x_at[e] + 30000) h = x_hz[e];
            return h;
        };
        for (int i = 0; i < M; i++) s.base[size_t(i)] = hz_at(i, 0);
        // the change points
        for (int i = 0; i < M; i++) {
            std::set<int64_t> at;
            if (period[size_t(i)])
                for (int64_t t = period[size_t(i)] - phase[size_t(i)]; t < dur; t += period[size_t(i)]) at.insert(t);
            for (size_t e = 0; e < x_at.size(); e++)
                if (x_tuner[e] == i) at.insert(x_at[e]), at.insert(x_at[e] + 30000);
            uint64_t h = s.base[size_t(i)];
            for (int64_t t : at) {
                if (t <= 0 || t >= dur) continue;
                const uint64_t n = hz_at(i, t);
                if (n != h) s.ev.push_back({t, EV_RETUNE, i, n, 0});
                h = n;
            }
        }
    }
    // restarts: none, a few toggles, periodic toggles, periodic mode changes, or a random mix at any rate
    switch (rng() % 5) {
        case 0: break;
        case 1:
            for (int k = 0; k < 6; k++) s.ev.push_back({int64_t(U(rng) * double(dur)), EV_OFF, 0, 0, int64_t(2000 + 18000 * U(rng))});
            break;
        case 2: {
            const int64_t every = int64_t(300 + 9700 * U(rng) * U(rng)), off = int64_t(100 + double(every) * U(rng));
            for (int64_t t = every; t < dur; t += every + off) s.ev.push_back({t, EV_OFF, 0, 0, off});
            break;
        }
        case 3: {
            const int64_t every = int64_t(300 + 9700 * U(rng) * U(rng));
            for (int64_t t = every; t < dur; t += every + every / 3) s.ev.push_back({t, EV_COHERENT, 0, 0, std::max<int64_t>(1, every / 3)});
            break;
        }
        default:
            for (int64_t t = int64_t(200 + 8000 * U(rng)); t < dur; t += int64_t(200 + 8000 * U(rng)))
                s.ev.push_back({t, U(rng) < 0.5 ? EV_OFF : EV_COHERENT, 0, 0, int64_t(50 + 4000 * U(rng) * U(rng))});
            break;
    }
    sort_ev(s);
    return s;
}

std::vector<Scen> directed_scens() {
    return {sc_scan(0.3),       sc_scan(0.1),        sc_all(),           sc_swap(0.1, false), sc_swap(0.1, true),
            sc_swap(0.3, true), sc_toggle(0.1, 3000, 5), sc_toggle(0.3, 3000, 5), sc_toggle(0.4, 3000, 8), sc_toggle(0.1, 700, 5),
            sc_mode(0.1, 4000), sc_mode(0.3, 2000),  sc_shared_toggle(), sc_burst(),
            sc_copy1(),         sc_copy2(),          sc_newfirst1(),     sc_newfirst2(),      sc_ties1(),
            sc_ties2(),         sc_tuneronly()};
}

// L3 (a model check, not an invariant): a band whose tuner is retuned every 2.8 s (+-20 %) gets at least 40 %
// the looks of a steady band - its aborted capture is tried again once the tuner settled
std::string check_l3(const Scen& s, const SimOut& r) {
    if (s.name.rfind("swap", 0) != 0) return "";
    const double steady = double(r.looks[0] + r.looks[3] + r.looks[4]) / 3.0;
    for (int i : {1, 2})
        if (double(r.looks[size_t(i)]) < 0.4 * steady)
            return "a band retuned every 2.8 s got " + std::to_string(r.looks[size_t(i)]) + " looks, a steady one " +
                   std::to_string(int(steady)) + " (L3, " + s.name + ")";
    return "";
}

// ... with S1 the steady bands' periods shrink (their looks cost less) while a swapped band's looks are bound by its
// retunes, so the ratio above is no measure there: a swapped band keeps at least 80 % of the looks it gets in the same
// scenario without S1 (the model: 0.3 s +-20 %: 28 / 24 with S1 against 28 / 26 without - the steady ones 85 against
// 35; 0.1 s: 194 / 116 against 86 / 86). Known edge, not in the directed set: a strictly periodic swap (no jitter)
// can lock in with one analysis time or another, with or without S1 (0.3 s without S1: 1 look; 0.051 s with S1: 6)
std::string check_l3_s1(const Scen& s, const SimOut& r) {
    if (s.name.rfind("swap", 0) != 0) return "";
    const SimOut r0 = sim(s, SimOpt{});
    for (int i : {1, 2})
        if (double(r.looks[size_t(i)]) < 0.8 * double(r0.looks[size_t(i)]))
            return "with S1 a band retuned every 2.8 s got " + std::to_string(r.looks[size_t(i)]) + " looks, without " +
                   std::to_string(r0.looks[size_t(i)]) + " (L3, " + s.name + ")";
    return "";
}

void run_sched(int rounds, uint64_t seed) {
    const std::vector<Scen> dir = directed_scens();
    const int ns = std::max(20, rounds / 200);   // random runs of 300-900 s each
    const auto run = [&](const char* name, bool mutant, const SimOpt& o, bool l3) {
        int db = 0, rb = 0;
        std::string first;
        for (const Scen& s : dir) {
            const SimOut r = sim(s, o);
            const std::string e = !r.err.empty() ? r.err + " [" + s.name + "]" : !l3 ? "" : o.s1 ? check_l3_s1(s, r) : check_l3(s, r);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        const int n = mutant ? ns / 4 : ns;
        for (int k = 0; k < n; k++) {
            const Scen s = random_scen(rng, k % 4 != 3);   // (a quarter without retunes: INV-H)
            const SimOut r = sim(s, o);
            if (!r.err.empty() && !rb++ && first.empty()) first = r.err;
        }
        report(name, mutant, db, int(dir.size()), rb, n, first);
    };
    SimOpt real;
    run("schedule (retunes, restarts; INV-A, C, G, H)", false, real, true);
    real.s1 = true;
    run("schedule with S1's varying analysis (INV-A, C, G, H)", false, real, true);
    SimOpt m;
    m.pick = pick_fb5;
    run("mutant: fb5cf77's pick (first looks always)", true, m, false);
    m.pick = pick_no_token;
    run("mutant: no token", true, m, false);
    m.pick = pick_no_settle;
    run("mutant: no settling", true, m, false);
    m = SimOpt{};
    m.new_band_first = true;
    run("mutant: a new band first in the turn order", true, m, false);
    m = SimOpt{};
    m.copy_token = true;
    run("mutant: the token copied with the band", true, m, false);
    m = SimOpt{};
    m.reset_debt_on_enable = true;
    run("mutant: the debt reset on enable", true, m, false);
    m = SimOpt{};
    m.restart_clears = true;
    run("mutant: 97f8d78's restart (slots cleared)", true, m, false);
    m = SimOpt{};
    m.restart_tuner_only = true;
    run("mutant: a restart keeping the tuners' latest looks only", true, m, false);
    m = SimOpt{};
    m.pick = pick_cursor_ties;
    run("mutant: ties in cursor order (the restart as now)", true, m, false);
    m = SimOpt{};
    m.retry = false;
    run("mutant: 97f8d78's abort (no retry after the settle)", true, m, true);
}

// INV-B: steady bands, then one tuner retuned onto a free band: after its settle its first look
// comes before any other band's next look. INV-D: without retunes the cursor's round robin.
std::string check_single_retune(const Pick& pick, int M, int rounds, int x) {
    std::vector<TunerSlot> slots;
    std::vector<uint64_t> band_hz;
    std::vector<int> reps;
    std::vector<uint64_t> hz = spaced(M);
    int64_t now = 0, seq = 0;
    int rr = 0;
    bool moved = false;
    std::vector<int> order;
    for (int k = 0; k < rounds * M; k++) {
        R::update_bands(slots, band_hz, reps, hz, now, 500, seq, moved);
        bool first = false;
        const int p = pick(slots, reps, rr, now, first);
        if (p < 0) return "no pick";
        order.push_back(p);
        R::note_look(slots, reps, p, first, seq++);
        now += 1000;
    }
    for (size_t k = 0; k < order.size(); k++)
        if (order[k] != int(k % size_t(M))) return "without retunes not the round robin (INV-D)";
    hz[size_t(x)] = 300000000ull;
    R::update_bands(slots, band_hz, reps, hz, now, 500, seq, moved);
    now += 500;
    R::update_bands(slots, band_hz, reps, hz, now, 500, seq, moved);
    bool first = false;
    const int p = pick(slots, reps, rr, now, first);
    if (p != x) return "a single retune's first look not before the others' next (INV-B)";
    return "";
}

// INV-E: a band that stays occupied continues its tracker
std::string check_regroup(const RegroupFn& rg, const std::vector<uint64_t>& hz0, const std::vector<uint64_t>& hz1) {
    const int M = int(hz0.size());
    const std::vector<TunerSlot> t0 = slots_of(hz0), t1 = slots_of(hz1);
    const std::vector<int> r0 = R::band_reps(t0), r1 = R::band_reps(t1);
    std::vector<uint64_t> old_band(size_t(M), 0);
    for (int i = 0; i < M; i++)
        if (r0[size_t(i)] == i) old_band[size_t(i)] = hz0[size_t(i)];
    const Regroup g = rg(old_band, t1, r1);
    std::set<int> used;
    for (int r = 0; r < M; r++) {
        if (r1[size_t(r)] != r) continue;
        int s_band = -1;
        for (int s = 0; s < M; s++)
            if (old_band[size_t(s)] && dist(old_band[size_t(s)], hz1[size_t(r)]) <= R::SAME_BAND_HZ) s_band = s;
        if (s_band >= 0 && (g.src[size_t(r)] != s_band || !g.same[size_t(r)])) return "a band that stays occupied lost its tracker (INV-E)";
        if (g.src[size_t(r)] >= 0 && !used.insert(g.src[size_t(r)]).second) return "a tracker given to two bands";
        if (s_band < 0 && g.src[size_t(r)] >= 0) {   // a new band: a tracker of no band occupied now
            const uint64_t ob = old_band[size_t(g.src[size_t(r)])];
            for (int q = 0; q < M; q++)
                if (r1[size_t(q)] == q && ob && dist(ob, hz1[size_t(q)]) <= R::SAME_BAND_HZ) return "a new band got another occupied band's tracker";
        }
    }
    return "";
}

void run_bands(int rounds, uint64_t seed) {
    // INV-B / INV-D: directed M 2..8, every tuner retuned once; random M, rounds and tuner
    for (int c = 0; c < 2; c++) {
        const Pick pick = c ? Pick(pick_no_first) : Pick(R::pick_band);
        int db = 0, dn = 0, rb = 0;
        std::string first;
        for (int M = 2; M <= 8; M++)
            for (int x = 0; x < M; x++, dn++) {
                const std::string e = check_single_retune(pick, M, 2, x);
                if (!e.empty() && !db++) first = e;
            }
        std::mt19937_64 rng(seed);
        for (int r = 0; r < rounds / 10; r++) {
            const int M = 2 + int(rng() % 7), rd = 2 + int(rng() % 4), x = int(rng() % uint64_t(M));
            const std::string e = check_single_retune(pick, M, rd, x);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(c ? "mutant: no first looks ahead (INV-B)" : "single retune / no retunes (INV-B, INV-D)", c > 0, db, dn, rb, rounds / 10, first);
    }
    // INV-E: directed - the lead leaves a shared band, a lower tuner joins one; random moves
    const uint64_t A = 100000000, B = 105000000, C = 110000000, D = 115000000;
    const std::vector<std::pair<std::vector<uint64_t>, std::vector<uint64_t>>> dir = {
        {{A, B, B, D}, {A, C, B, D}},   // tuner 1 (the lead of B) leaves: tuner 2 continues B
        {{A, B, B, D}, {B, B, B, D}},   // tuner 0 joins B (the lower one leads)
        {{A, B, C, D}, {A, C, B, D}},   // tuners 1 and 2 swap
    };
    const uint64_t pool[] = {100000000, 105000000, 105000400, 110000000, 115000000, 120000000};
    for (int c = 0; c < 2; c++) {
        const RegroupFn rg = c ? RegroupFn(regroup_stay) : RegroupFn(R::regroup);
        int db = 0, rb = 0;
        std::string first;
        for (const auto& d : dir) {
            const std::string e = check_regroup(rg, d.first, d.second);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        for (int r = 0; r < rounds; r++) {
            const int M = 2 + int(rng() % 7);
            std::vector<uint64_t> hz0(static_cast<size_t>(M)), hz1(static_cast<size_t>(M));
            for (int i = 0; i < M; i++) hz0[size_t(i)] = pool[rng() % 6];
            for (int i = 0; i < M; i++) hz1[size_t(i)] = rng() % 3 == 0 ? pool[rng() % 6] : hz0[size_t(i)];
            const std::string e = check_regroup(rg, hz0, hz1);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(c ? "mutant: fb5cf77's trackers stay with the tuner" : "regroup (INV-E)", c > 0, db, int(dir.size()), rb, rounds, first);
    }
}

// --- the published track ids (INV-I) --------------------------------------------------
// A model of the service's trackers: each tracker instance numbers its own tracks from 1 (a new one starts
// at 1 again; clear() keeps the count, as sigclass::Tracker), the trackers move with their bands
// (update_bands' src, as update_slots does), a restart clears them, a look adds and expires tracks.
enum IdMode { ID_REAL, ID_SLOT, ID_PER_TRACKER, ID_BOOK_BY_SLOT };
struct MTrk {
    int64_t uid = 0;
    int next_id = 1;
    std::vector<int> live;
    std::vector<R::TrackPubId> book;
    int64_t own_next = 0;   // (ID_PER_TRACKER: the tracker's own counter)
};
struct IdModel {
    IdMode mode;
    int M;
    std::vector<uint64_t> hz;
    std::vector<TunerSlot> slots;
    std::vector<uint64_t> band_hz;
    std::vector<int> reps;
    std::vector<MTrk> tt;
    std::vector<std::vector<R::TrackPubId>> slot_book;   // (ID_BOOK_BY_SLOT)
    int64_t uids = 0, next_pub = 0, now = 0, seq = 0;
    std::map<int64_t, std::pair<int64_t, int>> owner;   // published id -> (tracker, track): (b)
    std::map<std::pair<int64_t, int>, int64_t> given;   // (tracker, track) -> published id: (c)
    IdModel(IdMode m, std::vector<uint64_t> f) : mode(m), M(int(f.size())), hz(std::move(f)), tt(size_t(M)), slot_book(size_t(M)) {
        for (MTrk& x : tt) x.uid = ++uids;
        regroup_now();
    }
    void regroup_now() {
        bool moved = false;
        const Regroup g = R::update_bands(slots, band_hz, reps, hz, now, 500, seq, moved);
        if (!moved) return;
        std::vector<MTrk> old = tt;
        for (int i = 0; i < M; i++) {
            const int src = g.src[size_t(i)];
            if (src >= 0) tt[size_t(i)] = old[size_t(src)];
            else {
                tt[size_t(i)] = MTrk{};
                tt[size_t(i)].uid = ++uids;
            }
        }
    }
    void restart() {   // (switch-on, mode change: the trackers cleared - Tracker::clear keeps its count)
        for (MTrk& x : tt) x.live.clear(), x.book.clear();
        for (auto& b : slot_book) b.clear();
        R::restart_bands(slots, now);
        regroup_now();
    }
    void look(int r, int add, int drop, std::mt19937_64* rng) {   // a look at band r: some tracks go, some come
        MTrk& x = tt[size_t(r)];
        for (int k = 0; k < drop && !x.live.empty(); k++) x.live.erase(x.live.begin() + long(rng ? (*rng)() % x.live.size() : 0));
        for (int k = 0; k < add; k++) x.live.push_back(x.next_id++);
        if (mode == ID_PER_TRACKER) R::follow_ids(x.book, x.live, x.own_next);
        else if (mode == ID_BOOK_BY_SLOT) R::follow_ids(slot_book[size_t(r)], x.live, next_pub);
        else R::follow_ids(x.book, x.live, next_pub);
        seq++;
    }
    // what the pages get now; "" or the violated part of INV-I
    std::string publish() {
        std::set<int64_t> ids;
        for (int r = 0; r < M; r++) {
            if (reps[size_t(r)] != r) continue;
            const MTrk& x = tt[size_t(r)];
            for (int id : x.live) {
                int64_t pub = -1;
                if (mode == ID_SLOT) pub = int64_t(id) * 8 + r;
                else pub = R::pub_id(mode == ID_BOOK_BY_SLOT ? slot_book[size_t(r)] : x.book, id);
                if (pub < 0) continue;   // (not published: the service skips a track its book has not seen)
                if (pub >= (int64_t(1) << 53)) return "an id beyond 2^53";
                if (!ids.insert(pub).second) return "two tracks with one id at one time (INV-I a)";
                const auto key = std::make_pair(x.uid, id);
                const auto o = owner.find(pub);
                if (o != owner.end() && o->second != key) return "an id published for two tracks (INV-I b)";
                owner[pub] = key;
                const auto gv = given.find(key);
                if (gv != given.end() && gv->second != pub) return "a track's id changed (INV-I c)";
                given[key] = pub;
            }
        }
        return "";
    }
};

// directed: a band's lead leaves and comes back, two tuners swap, a restart, a tuner on a new band
std::string ids_directed(IdMode mode) {
    const uint64_t A = 100000000, B = 105000000, C = 110000000, D = 115000000, E = 120000000;
    IdModel m(mode, {A, B, B, C});
    std::string e;
    const auto step = [&]() {
        if (e.empty()) e = m.publish();
    };
    const auto look_all = [&](int add) {
        for (int r = 0; r < m.M; r++)
            if (m.reps[size_t(r)] == r) m.look(r, add, 0, nullptr);
        step();
    };
    look_all(2);
    m.hz[1] = D;   // the lead of B leaves: tuner 2 continues B (its tracker moves)
    m.regroup_now();
    step();
    look_all(1);
    m.hz[1] = B;   // and comes back (leads B again)
    m.regroup_now();
    step();
    look_all(1);
    std::swap(m.hz[1], m.hz[3]);   // tuners 1 and 3 swap their bands
    m.regroup_now();
    step();
    look_all(1);
    m.hz[0] = E;   // tuner 0 to a band nobody was on (keeps its tracker), tuner 3 onto A: a new tracker there
    m.hz[3] = A;
    m.regroup_now();
    step();
    look_all(2);
    m.restart();
    look_all(2);
    return e;
}

std::string ids_random(IdMode mode, std::mt19937_64& rng) {
    const uint64_t pool[] = {100000000, 105000000, 105000400, 110000000, 115000000, 120000000, 0};
    const int M = 2 + int(rng() % 7);
    std::vector<uint64_t> f(static_cast<size_t>(M));
    for (auto& h : f) h = pool[rng() % 6];
    IdModel m(mode, f);
    for (int step = 0; step < 200; step++) {
        switch (rng() % 8) {
            case 0: case 1: m.hz[rng() % uint64_t(M)] = pool[rng() % 7]; break;               // a retune (0: no frequency)
            case 2: std::swap(m.hz[rng() % uint64_t(M)], m.hz[rng() % uint64_t(M)]); break;  // a swap
            case 3: if (rng() % 8 == 0) m.restart(); break;
            default: break;
        }
        m.now += 100;
        m.regroup_now();
        std::vector<int> r;
        for (int i = 0; i < M; i++)
            if (m.reps[size_t(i)] == i) r.push_back(i);
        if (!r.empty()) m.look(r[rng() % r.size()], int(rng() % 4), int(rng() % 3), &rng);
        const std::string e = m.publish();
        if (!e.empty()) return e;
    }
    return "";
}

void run_ids(int rounds, uint64_t seed) {
    const std::vector<std::pair<const char*, IdMode>> cases = {
        {"published track ids (INV-I)", ID_REAL},
        {"mutant: 97f8d78's id (tracker id x 8 + slot)", ID_SLOT},
        {"mutant: ids counted per tracker", ID_PER_TRACKER},
        {"mutant: the id book stays with the slot", ID_BOOK_BY_SLOT},
    };
    for (size_t c = 0; c < cases.size(); c++) {
        std::string first = ids_directed(cases[c].second);
        const int db = first.empty() ? 0 : 1;
        std::mt19937_64 rng(seed);
        int rb = 0;
        for (int r = 0; r < rounds / 100; r++) {
            const std::string e = ids_random(cases[c].second, rng);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(cases[c].first, c > 0, db, 1, rb, rounds / 100, first);
    }
}

// --- the budget ------------------------------------------------------------------------
struct BudgetLike {   // the interface of rules::Budget, for mutants
    std::function<double(double)> plan;
    std::function<bool(double, double, double)> may_skip;
    std::function<void(double, double)> started;
    std::function<double()> debt;
};
BudgetLike wrap(std::shared_ptr<R::Budget> b) {
    return {[b](double a) { return b->plan(a); }, [b](double e, double a, double c) { return b->may_skip(e, a, c); },
            [b](double e, double a) { b->started(e, a); }, [b]() { return b->debt_s; }};
}

// a run of 400 looks: analysis a per look (changing now and then), capture 0.55 s; first looks where `first(k)`
std::string check_budget(const std::function<BudgetLike()>& make, const std::function<double(int)>& ana,
                         const std::function<bool(int)>& first_at, bool with_first) {
    BudgetLike b = make();
    const double share = 0.04, mn = 1.0, mx = 10.0, cap_looks = 8.0;
    double a = ana(0);
    double t = 0.0, used = 0.0, excess = 0.0, max_cap = 0.0;
    for (int k = 0; k < 400; k++) {
        a = ana(k);
        const double start = t;
        used += a;
        excess += std::max(0.0, a - mx * share);
        const double busy = 0.55 + a;
        const double period = b.plan(a);
        if (period < mn - 1e-9 || period > mx + 1e-9) return "a period outside [min, max]";
        const double cap = cap_looks * a;
        max_cap = std::max(max_cap, cap);
        const bool first = with_first && first_at(k);
        double next;
        if (first && b.may_skip(busy, a, cap)) next = start + busy;
        else next = start + std::max(busy, period);
        if (!with_first && std::abs((next - start) - std::max(busy, std::clamp(a / share, mn, mx))) > 1e-9)
            return "without first looks the period is not the old rule's";
        b.started(next - start, a);
        if (b.debt() < -1e-12) return "negative debt";
        if (b.debt() > max_cap + 1e-9) return "the debt beyond its cap";
        t = next;
        // the analysis so far within the budget (+ the debt's cap, the max clamp's excess, the latest look)
        if (used > share * t + cap_looks * 0.605 + excess + a + 1e-6) return "more analysis than the budget allows";
    }
    // the debt is paid back: normal looks only (each repays up to its own analysis)
    const int need = int(std::ceil(b.debt() / a)) + 2;
    for (int k = 0; k < need; k++) {
        const double period = b.plan(a);
        b.started(std::max(0.55 + a, period), a);
    }
    // (only where the 10 s clamp leaves room for it: an analysis over max_s x share / 2 = 0.2 s
    // cannot pay back - the old rule exceeds the share there too; the debt then just blocks first looks)
    if (a <= 0.5 * mx * share && b.debt() > 1e-9) return "the debt not paid back by normal looks";
    return "";
}

void run_budget(int rounds, uint64_t seed) {
    const auto real = []() { return wrap(std::make_shared<R::Budget>()); };
    // mutants: first looks without a debt; no payback; the cap ignored
    const auto no_debt = []() {
        auto b = std::make_shared<R::Budget>();
        BudgetLike w = wrap(b);
        w.started = [b](double e, double a) {
            if (e >= b->planned_s - 1e-3) b->started(e, a);
        };
        return w;
    };
    const auto no_payback = []() {
        auto b = std::make_shared<R::Budget>();
        BudgetLike w = wrap(b);
        w.plan = [b](double a) {
            b->planned_s = std::clamp(a / b->share, b->min_s, b->max_s);
            return b->planned_s;
        };
        return w;
    };
    const auto no_cap = []() {
        auto b = std::make_shared<R::Budget>();
        BudgetLike w = wrap(b);
        w.may_skip = [](double, double, double) { return true; };
        return w;
    };
    // directed: 0.1 s analysis, every look / every 3rd look a first look; 0.03 s, every look
    const std::vector<std::pair<double, int>> dir = {{0.1, 1}, {0.1, 3}, {0.03, 1}, {0.15, 2}};
    const std::vector<std::tuple<const char*, std::function<BudgetLike()>, bool, bool>> bc = {
        {"Budget (no first looks: the old rule)", real, false, false},
        {"Budget (first looks)", real, true, false},
        {"mutant: first looks without a debt", no_debt, true, true},
        {"mutant: no payback", no_payback, true, true},
        {"mutant: the debt cap ignored", no_cap, true, true},
    };
    for (const auto& [name, mk, wf, mut] : bc) {
        int db = 0, rb = 0;
        std::string first;
        for (const auto& d : dir) {
            const double a = d.first;
            const int every = d.second;
            const std::string e = check_budget(mk, [a](int) { return a; }, [every](int k) { return k % every == 0; }, wf);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        for (int r = 0; r < rounds / 20; r++) {
            std::vector<double> as(400);
            std::vector<uint8_t> fs(400);
            double a = 0.005 + 0.6 * U(rng) * U(rng);
            for (int k = 0; k < 400; k++) {
                if (U(rng) < 0.05) a = 0.005 + 0.6 * U(rng) * U(rng);   // (the load changes)
                as[size_t(k)] = a;
                fs[size_t(k)] = U(rng) < 0.3;
            }
            const std::string e = check_budget(mk, [&](int k) { return as[size_t(k)]; }, [&](int k) { return fs[size_t(k)] != 0; }, wf);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(name, mut, db, int(dir.size()), rb, rounds / 20, first);
    }
}


// --- sweep mode (2026-12-06): R4 choose_round, R6 next_hold_ms, R9 sweep_track_gone, R10 merge_wide,
// R11 cap_tracks, R5 busy_thresholds / hop_busy, and the worker loop's sweep variant ----------------

// the plan's rounds as the contract makes them: H hops, Kp tuners, the k-th tuner's block
// [floor(k H / Kp), floor((k + 1) H / Kp)), round r = every block's hop blo + r below its bhi
std::vector<std::vector<int>> plan_rounds(int H, int Kp) {
    const int R = (H + Kp - 1) / Kp;
    std::vector<std::vector<int>> rounds(static_cast<size_t>(R));
    for (int k = 0; k < Kp; k++) {
        const int lo = int(int64_t(k) * H / Kp), hi = int(int64_t(k + 1) * H / Kp);
        for (int r = 0; r < R; r++)
            if (lo + r < hi) rounds[size_t(r)].push_back(lo + r);
    }
    return rounds;
}

using ChooseFn = std::function<int(const std::vector<R::SweepHop>&, const std::vector<std::vector<int>>&, int64_t, bool&)>;

// mutants of R4
int m4_view_class(const std::vector<R::SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    // tier 3 by "in view" first, then the age (the reading the contract had before: breaks P3)
    const int real = R::choose_round(hop, rounds, holds, rr);
    if (rr) return real;
    int best = -1;
    int64_t best_age = 0;
    bool best_view = false;
    bool tier12 = false;
    for (size_t r = 0; r < rounds.size(); r++)
        for (int h : rounds[r])
            if (hop[size_t(h)].hot && hop[size_t(h)].last_seq < 0) tier12 = true;
    if (tier12) return real;
    for (size_t r = 0; r < rounds.size(); r++) {
        int64_t age = INT64_MAX;
        bool view = false, hot = false;
        for (int h : rounds[r])
            if (hop[size_t(h)].hot) {
                hot = true;
                age = std::min(age, hop[size_t(h)].last_seq);
                view = view || hop[size_t(h)].in_view;
            }
        if (!hot) continue;
        if (best < 0 || (view && !best_view) || (view == best_view && age < best_age)) {
            best = int(r);
            best_age = age;
            best_view = view;
        }
    }
    return best;
}
int m4_no_rr(const std::vector<R::SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    // no round-robin slot while the busy queue has rounds (breaks P1)
    int r = R::choose_round(hop, rounds, 0, rr);
    (void)holds;
    return r;
}
int m4_rr_lowest(const std::vector<R::SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    // the round robin takes the lowest round (not the oldest): breaks P1
    const int r = R::choose_round(hop, rounds, holds, rr);
    if (!rr) return r;
    for (size_t i = 0; i < rounds.size(); i++)
        if (!rounds[i].empty()) return int(i);
    return r;
}
int m4_newest(const std::vector<R::SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    // tier 3 newest first: breaks P3
    std::vector<R::SweepHop> h2 = hop;
    for (auto& s : h2)
        if (s.last_seq >= 0) s.last_seq = 1000000000 - s.last_seq;
    return R::choose_round(h2, rounds, holds, rr);
}
int m4_no_tiers(const std::vector<R::SweepHop>& hop, const std::vector<std::vector<int>>& rounds, int64_t holds, bool& rr) {
    // the busy queue by the lower round only: breaks P2 and P3
    const int r = R::choose_round(hop, rounds, holds, rr);
    if (rr) return r;
    for (size_t i = 0; i < rounds.size(); i++)
        for (int h : rounds[i])
            if (hop[size_t(h)].hot) return int(i);
    return r;
}

// one run of holds: the hot / view maps from `maps(hold)`; checks P1 - P4
std::string check_choose(const ChooseFn& f, int H, int Kp, int nholds, const std::function<void(int, std::vector<R::SweepHop>&)>& maps,
                         bool fixed) {
    const auto rounds = plan_rounds(H, Kp);
    const int Rn = int(rounds.size());
    std::vector<R::SweepHop> hop(static_cast<size_t>(H));
    std::vector<int64_t> round_last(size_t(Rn), -1);
    std::vector<int64_t> hop_last(size_t(H), -1);
    int B = 0;
    for (int k = 0; k < nholds; k++) {
        maps(k, hop);
        for (int h = 0; h < H; h++) hop[size_t(h)].last_seq = hop_last[size_t(h)];
        if (k == 0 || !fixed) {
            B = 0;
            for (const auto& r : rounds) {
                bool hot = false;
                for (int h : r) hot = hot || hop[size_t(h)].hot;
                B += hot;
            }
        }
        bool rr = false;
        const int r = f(hop, rounds, k, rr);
        bool rr2 = false;
        if (f(hop, rounds, k, rr2) != r || rr2 != rr) return "P4: not a function of its arguments";
        {   // P4: shifting every look number by a constant changes nothing
            std::vector<R::SweepHop> sh = hop;
            for (auto& s : sh)
                if (s.last_seq >= 0) s.last_seq += 777;
            bool rr3 = false;
            if (f(sh, rounds, k, rr3) != r) return "P4: depends on the absolute look numbers";
        }
        if (r < 0 || r >= Rn) return "no round picked";
        // P2: a busy-slot pick while a hot never-looked hop exists holds one
        if (k % 4 != 3) {
            bool exists = false, has = false;
            for (int h = 0; h < H; h++) exists = exists || (hop[size_t(h)].hot && hop_last[size_t(h)] < 0);
            for (int h : rounds[size_t(r)]) has = has || (hop[size_t(h)].hot && hop_last[size_t(h)] < 0);
            if (exists && !has) return "P2: a hot hop never looked at waited for one looked at before";
        }
        for (int h : rounds[size_t(r)]) hop_last[size_t(h)] = k;
        round_last[size_t(r)] = k;
        // P1: every round looked at within 4 R holds
        for (int i = 0; i < Rn; i++)
            if (k + 1 >= 4 * Rn && k - round_last[size_t(i)] >= 4 * Rn) return "P1: a round not looked at within 4 R holds";
        // P3 (fixed map): no hot hop waits more than floor(4 B / 3) + 2 holds
        if (fixed)
            for (int h = 0; h < H; h++)
                if (hop[size_t(h)].hot && k - hop_last[size_t(h)] > (4 * B) / 3 + 2)
                    return "P3: a hot hop waited " + std::to_string(k - hop_last[size_t(h)]) + " holds, B " + std::to_string(B);
    }
    return "";
}

void run_choose(int rounds, uint64_t seed) {
    // (R4 alone: the four-argument choose_round - no hop wants a confirming look)
    int (*const choose4)(const std::vector<R::SweepHop>&, const std::vector<std::vector<int>>&, int64_t, bool&) = R::choose_round;
    const std::vector<std::pair<const char*, ChooseFn>> cases = {
        {"R4 choose_round (P1 - P4)", choose4},
        {"mutant: R4 tier 3 in view before the age", m4_view_class},
        {"mutant: R4 no round-robin slot", m4_no_rr},
        {"mutant: R4 round robin takes the lowest round", m4_rr_lowest},
        {"mutant: R4 tier 3 newest first", m4_newest},
        {"mutant: R4 busy queue by the lower round", m4_no_tiers},
    };
    // directed scenes (the same for every seed)
    struct D {
        int H, Kp, n;
        bool fixed;
        std::function<void(int, std::vector<R::SweepHop>&)> m;
    };
    const std::vector<D> dir = {
        // 3 hot rounds of 12 (H 12, 1 tuner): 2 in view, 1 not - the view-class mutant starves the third
        {12, 1, 200, true, [](int, std::vector<R::SweepHop>& h) {
             for (auto& s : h) s = {};
             h[2].hot = h[5].hot = h[9].hot = true;
             h[2].in_view = h[5].in_view = true;
         }},
        // every hop hot: the round robin is the only thing that reaches... and P1 with the busy queue full
        {30, 1, 400, true, [](int, std::vector<R::SweepHop>& h) {
             for (auto& s : h) s = {};
             h[0].hot = h[1].hot = true;
         }},
        // a hot hop appears late in a high round while lower rounds keep being hot (P2)
        {40, 2, 300, false, [](int k, std::vector<R::SweepHop>& h) {
             for (auto& s : h) s = {};
             for (int i = 0; i < 6; i++) h[size_t(i)].hot = true;
             if (k >= 50) h[39].hot = true;
         }},
        // 6 hot rounds, 4 tuners
        {60, 4, 400, true, [](int, std::vector<R::SweepHop>& h) {
             for (auto& s : h) s = {};
             for (int i : {1, 3, 7, 8, 11, 14}) h[size_t(i)].hot = true;
         }},
    };
    for (const auto& [name, f] : cases) {
        const bool mutant = f.target<int (*)(const std::vector<R::SweepHop>&, const std::vector<std::vector<int>>&, int64_t, bool&)>() &&
                            *f.target<int (*)(const std::vector<R::SweepHop>&, const std::vector<std::vector<int>>&, int64_t, bool&)>() != choose4;
        int db = 0, rb = 0;
        std::string first;
        for (const D& d : dir) {
            const std::string e = check_choose(f, d.H, d.Kp, d.n, d.m, d.fixed);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = rounds / 200;
        for (int i = 0; i < nr; i++) {
            const int H = 1 + int(U(rng) * 120), Kp = 1 + int(U(rng) * std::min(8, H));
            const bool fixed = U(rng) < 0.5;
            const double p_hot = U(rng) * 0.5, p_view = U(rng);
            std::vector<uint8_t> hot0(static_cast<size_t>(H)), view0(static_cast<size_t>(H));
            for (int h = 0; h < H; h++) {
                hot0[size_t(h)] = U(rng) < p_hot;
                view0[size_t(h)] = U(rng) < p_view;
            }
            std::mt19937_64 r2(rng());
            const auto m = [&](int, std::vector<R::SweepHop>& hop) {
                for (int h = 0; h < H; h++) {
                    if (fixed) {
                        hop[size_t(h)].hot = hot0[size_t(h)];
                        hop[size_t(h)].in_view = view0[size_t(h)];
                    } else {
                        std::uniform_real_distribution<double> u(0.0, 1.0);
                        hop[size_t(h)].hot = u(r2) < p_hot;
                        hop[size_t(h)].in_view = u(r2) < p_view;
                    }
                }
            };
            const std::string e = check_choose(f, H, Kp, 8 * ((H + Kp - 1) / Kp) + 40, m, fixed);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(name, mutant, db, int(dir.size()), rb, nr, first);
    }
}

// R6 + the budget in a model of the sweep loop: holds asked when the pace and the CPU budget allow,
// each held when the sweep next comes to its round (a random wait up to a sweep), its n snapshots
// analysed one look at a time with the budget's floor. Checks: hold starts >= hold / share apart; the
// time held over any window <= share x W + hold; the analysis <= 4 % x the time + the debt's cap
// (INV-G: a hold with n snapshots is n looks); every round looked at (R4's round robin).
struct SweepSimOpt {
    bool pace_from_ask = false;   // mutant: the pace counted from the ask, not the hold's start
    bool one_look_per_hold = false;   // mutant: a hold's n snapshots spend one budget period
    bool floor_per_look = false;      // mutant: the other modes' 1 s floor per snapshot in sweep mode too
    bool const_hold = false;          // mutant: R6 from the snapshot's 519 ms, not the time the hold took
};
// (2026-12-06, R6 as amended: the sweep budget - SWEEP_CPU_SHARE 15 %, no floor per snapshot. Checks the
// share, and that the pace is no slower than R6 / the share demand: a hold starts within max(hold / 0.15,
// the hold + its snapshots' analysis / 0.15) + a sweep of the one before)
std::string sweep_sim(uint64_t seed, int H, int Kp, double ana_s, double sweep_s, const SweepSimOpt& o) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const auto rounds = plan_rounds(H, Kp);
    const int Rn = int(rounds.size());
    const int64_t HOLD = 519;
    // (R2b: a request asks a dwell's packets more, and is cancelled once its snapshots are full - each hold takes its
    // own time, 519 ms up to the request's MAXH; R6 paces from the time the one before really took)
    const int dwells[] = {5, 100, 1000, 5000};
    const int dwell = dwells[rng() % 4];
    const int64_t MAXH = R::packets_ms(R::look_request_packets(76, dwell, 733));
    const double share = 0.15, cpu_share = 0.15;
    R::Budget budget;
    budget.share = cpu_share;
    budget.min_s = o.floor_per_look ? 1.0 : 0.0;
    budget.max_s = 10.0;
    std::vector<R::SweepHop> hop(static_cast<size_t>(H));
    std::vector<int64_t> starts;   // hold starts, ms
    int64_t now = 0, last_hold = INT64_MIN, last_ask = INT64_MIN, last_look = -1, last_held = HOLD;
    std::vector<int64_t> helds;   // each hold's time
    double used = 0, ewma = ana_s;
    const double cap = 8.0 * ana_s;
    std::vector<int64_t> round_last(size_t(Rn), -1);
    int64_t holds = 0;
    int prev_n = 0;
    const int64_t T = 1800 * 1000;
    while (now < T) {
        // the pace (R6) and the budget (the next look's start)
        int64_t ok = now;
        const int64_t pace_ref = o.pace_from_ask ? last_ask : last_hold;
        if (pace_ref != INT64_MIN) ok = std::max(ok, R::next_hold_ms(pace_ref, o.const_hold ? HOLD : last_held, share));
        if (last_look >= 0) ok = std::max(ok, last_look + int64_t(std::ceil(budget.planned_s * 1000)));
        now = ok;
        bool rr = false;
        for (int h = 0; h < H; h++) hop[size_t(h)].hot = (h % 7) == 0;
        const int r = R::choose_round(hop, rounds, holds, rr);
        holds++;
        last_ask = now;
        // the sweep comes to round r after a random wait (up to a sweep)
        const int64_t start = now + int64_t(U(rng) * sweep_s * 1000);
        const int64_t held = HOLD + int64_t(U(rng) * double(MAXH - HOLD));
        starts.push_back(start);
        helds.push_back(held);
        last_hold = start;
        last_held = held;
        for (int h : rounds[size_t(r)]) hop[size_t(h)].last_seq = holds;
        round_last[size_t(r)] = holds;
        // its snapshots: one look each (the first at the hold's start), the budget's floor between
        const int n = int(rounds[size_t(r)].size());
        int64_t t = start + held;
        for (int i = 0; i < n; i++) {
            const int64_t look_start = i == 0 ? now : std::max(t, last_look + int64_t(std::ceil(budget.planned_s * 1000)));
            if (!(o.one_look_per_hold && i > 0)) {
                if (last_look >= 0) budget.started(double(look_start - last_look) / 1000.0, ewma);
                last_look = look_start;
            }
            const double a = ana_s * (0.8 + 0.4 * U(rng));
            used += a;
            ewma = a;
            budget.plan(a);
            t = std::max(t, look_start) + int64_t(a * 1000);
        }
        now = t;
        // checks
        if (starts.size() >= 2) {
            const int64_t gap = starts.back() - starts[starts.size() - 2];
            const int64_t hp = helds[helds.size() - 2];
            if (gap < int64_t(std::ceil(double(hp) / share)))
                return "two holds " + std::to_string(gap) + " ms apart, the first held " + std::to_string(hp) + " ms";
            // the pace: R6, or the analysis the previous hold's snapshots need at the share - nothing more
            const double need = std::max(double(hp) / share, double(hp) + double(prev_n) * 1.2 * ana_s * 1000.0 * (1.0 + 1.0 / cpu_share));
            if (double(gap) > need + sweep_s * 1000.0 + 2.0)
                return "a hold " + std::to_string(gap) + " ms after the one before (the share and R6 allow " + std::to_string(int64_t(need)) + " + a sweep)";
        }
        prev_n = n;
        if (used > cpu_share * (double(now) / 1000.0) + cap + 2 * ana_s + 1e-6) return "more analysis than 15 % + the cap";
        for (int i = 0; i < Rn; i++)
            if (holds >= 4 * Rn && holds - round_last[size_t(i)] > 4 * Rn) return "a round not looked at within 4 R holds";
    }
    // the time held over windows of 30 s
    for (size_t i = 0; i < starts.size(); i++) {
        int64_t held = 0;
        for (size_t j = i; j < starts.size() && starts[j] < starts[i] + 30000; j++) held += helds[j];
        if (double(held) > share * 30000 + double(MAXH))
            return "held " + std::to_string(held) + " ms of a 30 s window (dwell " + std::to_string(dwell) + " ms)";
    }
    return "";
}

void run_sweep_sim(int rounds, uint64_t seed) {
    const std::vector<std::pair<const char*, SweepSimOpt>> cases = {
        {"R6 + budget: the sweep loop's model", {}},
        {"mutant: R6 pace counted from the ask", {true, false, false, false}},
        {"mutant: a hold's snapshots spend one period", {false, true, false, false}},
        {"mutant: R6 the 1 s floor per snapshot in sweep mode", {false, false, true, false}},
        {"mutant: R6 from 519 ms, not the time the hold took", {false, false, false, true}},
    };
    struct D {
        int H, Kp;
        double ana, sweep;
    };
    const std::vector<D> dir = {{6, 5, 0.03, 4.0}, {6, 1, 0.03, 4.0}, {471, 5, 0.1, 30.0}, {50, 3, 0.02, 2.0}, {12, 5, 0.1, 0.5},
                                {12, 5, 0.3, 0.5},   // (a hold's five snapshots need more than R6's 3.46 s at 15 %)
                                {471, 5, 0.03, 1.3}};   // (scene_wide on the PC: R6 + the wait rule, not a floor per snapshot)
    for (size_t c = 0; c < cases.size(); c++) {
        int db = 0, rb = 0;
        std::string first;
        for (const D& d : dir) {
            const std::string e = sweep_sim(4242, d.H, d.Kp, d.ana, d.sweep, cases[c].second);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = std::max(4, rounds / 20000);
        for (int i = 0; i < nr; i++) {
            const int H = 1 + int(U(rng) * 300), Kp = 1 + int(U(rng) * std::min(8, H));
            const std::string e = sweep_sim(rng(), H, Kp, 0.01 + 0.4 * U(rng), 0.2 + 20 * U(rng), cases[c].second);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(cases[c].first, c > 0, db, int(dir.size()), rb, nr, first);
    }
}

// --- R4b, the confirming look (2026-12-06) -------------------------------------------------------------
// choose_round with `confirm`. The harness plays the service: after a hold of round r every hop of r gets
// last_seq = the hold, confirmed = the hold was a confirming one, one_hit = the look's outcome (a policy:
// never, at random, or ALWAYS - every ordinary look leaves a one-hit track, the adversary of P3).
using Choose5 = std::function<int(const std::vector<R::SweepHop>&, const std::vector<std::vector<int>>&, int64_t, bool&, bool&)>;
int c_real(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    return R::choose_round(h, r, k, rr, c);
}
// mutants
int c_rr_slot(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    // a confirming look also in the round-robin slot
    const int x = R::choose_round(h, r, k % 4 == 3 ? 0 : k, rr, c);
    if (k % 4 == 3 && !c) return R::choose_round(h, r, k, rr, c);
    return x;
}
int c_twice(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    // `confirmed` ignored: a hop with a one-hit track in every look is confirmed after every look
    std::vector<R::SweepHop> h2 = h;
    for (auto& s : h2) s.confirmed = false;
    return R::choose_round(h2, r, k, rr, c);
}
int c_after_new(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    // the confirming look only after the busy hops never looked at (below tiers 1 / 2)
    bool fresh = false;
    for (const auto& s : h) fresh = fresh || (s.hot && s.last_seq < 0);
    if (!fresh) return R::choose_round(h, r, k, rr, c);
    std::vector<R::SweepHop> h2 = h;
    for (auto& s : h2) s.one_hit = false;
    return R::choose_round(h2, r, k, rr, c);
}
int c_newest(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    // among the rounds that want one, the newest one-hit first
    std::vector<R::SweepHop> h2 = h;
    for (auto& s : h2)
        if (s.last_seq >= 0) s.last_seq = 1000000000 - s.last_seq;
    return R::choose_round(h2, r, k, rr, c);
}
int c_none(const std::vector<R::SweepHop>& h, const std::vector<std::vector<int>>& r, int64_t k, bool& rr, bool& c) {
    // no confirming look (R4 alone)
    c = false;
    return R::choose_round(h, r, k, rr);
}

// one run: checks P1, P2 (R4b form), P3 (4 B + 2, fixed hot map), P4, P5, P6, never in the round-robin slot.
// policy: 0 no one-hit, 1 at random (p), 2 every ordinary look. mates_unmarked: the harness marks only the
// hops that wanted the look as confirmed (the service's mutant: round-mates take turns for ever)
std::string check_confirm(const Choose5& f, int H, int Kp, int nholds, const std::function<void(int, std::vector<R::SweepHop>&)>& maps,
                          bool fixed, int policy, double p, uint64_t seed, bool mates_unmarked, int* max_wait_over_b = nullptr) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const auto rounds = plan_rounds(H, Kp);
    const int Rn = int(rounds.size());
    std::vector<R::SweepHop> hop(static_cast<size_t>(H));
    std::vector<int64_t> round_last(size_t(Rn), -1);
    std::vector<int64_t> hop_last(size_t(H), -1);
    std::vector<uint8_t> one(size_t(H), 0), conf(size_t(H), 0);
    int B = 0;
    for (int k = 0; k < nholds; k++) {
        maps(k, hop);
        for (int h = 0; h < H; h++) {
            hop[size_t(h)].last_seq = hop_last[size_t(h)];
            hop[size_t(h)].one_hit = one[size_t(h)] != 0;
            hop[size_t(h)].confirmed = conf[size_t(h)] != 0;
            // (the service also counts a hop holding a track as hot; here the hot map is the input, so P3's
            // "fixed" stays fixed - tier 0 takes a wanting hop whether hot or not)
        }
        if (k == 0 || !fixed) {
            B = 0;
            for (const auto& r : rounds) {
                bool hot = false;
                for (int h : r) hot = hot || hop[size_t(h)].hot;
                B += hot;
            }
        }
        bool rr = false, c = false;
        const int r = f(hop, rounds, k, rr, c);
        {
            bool rr2 = false, c2 = false;
            if (f(hop, rounds, k, rr2, c2) != r || rr2 != rr || c2 != c) return "P4: not a function of its arguments";
            std::vector<R::SweepHop> sh = hop;
            for (auto& s : sh)
                if (s.last_seq >= 0) s.last_seq += 777;
            if (f(sh, rounds, k, rr2, c2) != r || c2 != c) return "P4: depends on the absolute look numbers";
        }
        if (r < 0 || r >= Rn) return "no round picked";
        // which hops want a confirming look now, the earliest-looked of them
        int64_t oldest_want = INT64_MAX;
        bool any_want = false;
        for (int h = 0; h < H; h++)
            if (R::sweep_wants_confirm(hop[size_t(h)])) {
                any_want = true;
                oldest_want = std::min(oldest_want, hop_last[size_t(h)]);
            }
        if (c && k % 4 == 3) return "R4b: a confirming look in the round-robin slot";
        if (k % 4 != 3) {
            // P5: a wanted confirming look goes first, and a confirming pick holds the earliest-looked wanting hop
            if (any_want && !c) return "P5: a hop wanted a confirming look, the busy slot went elsewhere";
            if (c) {
                bool has = false;
                for (int h : rounds[size_t(r)]) has = has || (R::sweep_wants_confirm(hop[size_t(h)]) && hop_last[size_t(h)] == oldest_want);
                if (!has) return "P5: a confirming pick without the earliest-looked hop that wants one";
            }
            // P2: a busy pick that is not a confirming look holds a hot hop never looked at, while one exists
            if (!c) {
                bool exists = false, has = false;
                for (int h = 0; h < H; h++) exists = exists || (hop[size_t(h)].hot && hop_last[size_t(h)] < 0);
                for (int h : rounds[size_t(r)]) has = has || (hop[size_t(h)].hot && hop_last[size_t(h)] < 0);
                if (exists && !has) return "P2: a hot hop never looked at waited for one looked at before";
            }
        }
        // P6: no hop gets two confirming looks in a row
        if (c)
            for (int h : rounds[size_t(r)])
                if (conf[size_t(h)]) return "P6: a hop got two confirming looks in a row";
        // the looks: the service's bookkeeping
        for (int h : rounds[size_t(r)]) {
            const bool wanted = R::sweep_wants_confirm(hop[size_t(h)]);
            hop_last[size_t(h)] = k;
            conf[size_t(h)] = c && (!mates_unmarked || wanted);
            one[size_t(h)] = policy == 2 ? 1 : policy == 1 ? (U(rng) < p) : 0;
        }
        round_last[size_t(r)] = k;
        for (int i = 0; i < Rn; i++)
            if (k + 1 >= 4 * Rn && k - round_last[size_t(i)] >= 4 * Rn) return "P1: a round not looked at within 4 R holds";
        if (fixed)
            for (int h = 0; h < H; h++)
                if (hop[size_t(h)].hot) {
                    const int64_t w = k - hop_last[size_t(h)];
                    if (max_wait_over_b && B > 0) *max_wait_over_b = std::max<int>(*max_wait_over_b, int(w - 4 * B));
                    if (w > 4 * B + 2)
                        return "P3: a hot hop waited " + std::to_string(w) + " holds, B " + std::to_string(B) + " (bound 4 B + 2)";
                }
    }
    return "";
}

void run_confirm(int rounds, uint64_t seed) {
    struct C {
        const char* name;
        Choose5 f;
        bool mates_unmarked, mutant;
    };
    const std::vector<C> cases = {
        {"R4b choose_round with confirming looks (P1 - P6)", c_real, false, false},
        {"mutant: R4b a confirming look in the round-robin slot", c_rr_slot, false, true},
        {"mutant: R4b confirmed ignored (two in a row)", c_twice, false, true},
        {"mutant: R4b round-mates not marked confirmed", c_real, true, true},
        {"mutant: R4b below the busy hops never looked at", c_after_new, false, true},
        {"mutant: R4b the newest one-hit first", c_newest, false, true},
        {"mutant: R4b no confirming look", c_none, false, true},
    };
    struct D {
        int H, Kp, n;
        bool fixed;
        int policy;
        double p;
        std::function<void(int, std::vector<R::SweepHop>&)> m;
    };
    const auto hot_set = [](std::vector<int> hs) {
        return [hs](int, std::vector<R::SweepHop>& h) {
            for (auto& s : h) s = {};
            for (int i : hs) h[size_t(i)].hot = true;
        };
    };
    const std::vector<D> dir = {
        // the adversary: every ordinary look leaves a one-hit track, 6 hot rounds of 15 (1 tuner) - the busy slots go
        // confirm, confirm, ordinary; P3's bound 4 B + 2
        {15, 1, 400, true, 2, 0.0, hot_set({1, 3, 5, 7, 9, 11})},
        // two hops of one round (2 tuners) taking turns with one-hit tracks: the round-mates' mark keeps them from
        // monopolising the busy slots
        {20, 2, 400, true, 1, 0.5, hot_set({0, 2, 4, 6, 8, 10, 12})},
        // a new busy hop appears late while one-hit tracks are being confirmed (P2 in its R4b form, P5)
        {40, 2, 300, false, 1, 0.4, [](int k, std::vector<R::SweepHop>& h) {
             for (auto& s : h) s = {};
             for (int i = 0; i < 6; i++) h[size_t(i)].hot = true;
             if (k >= 50) h[39].hot = true;
         }},
        // one hop making a one-hit track in every look, the others none: it cannot starve them
        {30, 3, 400, true, 2, 0.0, hot_set({0, 4, 7, 12, 15, 18, 21})},
        // two rounds want a confirming look at once: the earlier one-hit first (P5)
        {12, 1, 200, true, 1, 0.7, hot_set({0, 1, 2, 3, 4, 5})},
    };
    for (const C& cs : cases) {
        int db = 0, rb = 0;
        std::string first;
        for (size_t i = 0; i < dir.size(); i++) {
            const D& d = dir[i];
            const std::string e = check_confirm(cs.f, d.H, d.Kp, d.n, d.m, d.fixed, d.policy, d.p, 1000 + i, cs.mates_unmarked);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = rounds / 200;
        int worst = -1000;
        for (int i = 0; i < nr; i++) {
            const int H = 1 + int(U(rng) * 120), Kp = 1 + int(U(rng) * std::min(8, H));
            const bool fixed = U(rng) < 0.5;
            const int policy = int(U(rng) * 3);
            const double p = U(rng), p_hot = U(rng) * 0.5, p_view = U(rng);
            std::vector<uint8_t> hot0(static_cast<size_t>(H)), view0(static_cast<size_t>(H));
            for (int h = 0; h < H; h++) {
                hot0[size_t(h)] = U(rng) < p_hot;
                view0[size_t(h)] = U(rng) < p_view;
            }
            std::mt19937_64 r2(rng());
            const auto m = [&](int, std::vector<R::SweepHop>& hop) {
                for (int h = 0; h < H; h++) {
                    hop[size_t(h)] = {};
                    if (fixed) {
                        hop[size_t(h)].hot = hot0[size_t(h)];
                        hop[size_t(h)].in_view = view0[size_t(h)];
                    } else {
                        std::uniform_real_distribution<double> u(0.0, 1.0);
                        hop[size_t(h)].hot = u(r2) < p_hot;
                        hop[size_t(h)].in_view = u(r2) < p_view;
                    }
                }
            };
            const std::string e = check_confirm(cs.f, H, Kp, 8 * ((H + Kp - 1) / Kp) + 40, m, fixed, policy, p, rng(), cs.mates_unmarked,
                                                cs.mutant ? nullptr : &worst);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        if (!cs.mutant) std::printf("  (R4b: the longest wait of a hot hop over the random runs: 4 B %+d holds)\n", worst);
        report(cs.name, cs.mutant, db, int(dir.size()), rb, nr, first);
    }
}

// --- R6's budgets across modes (rules::ModeBudgets): one clock, two debts ---------------------------------
// A model of the worker's looks over a schedule of stretches: the mode (0 the other modes, 1 sweep mode) or
// Signal ID off. A look: wait the latest look's planned period unless a first look may skip it; the mode at the
// start decides (a rest that ends in another mode chooses again); a capture (0.55 s; sweep mode 0 - its
// snapshots are captured already, or 0.52 s for R3's) then the analysis. Mutants: 1 one shared debt, 2 a
// first-look skip across a change of mode, 3 the floor per look dropped in every mode.
struct MBT {
    int mut = 0;
    R::ModeBudgets mb;
    R::Budget plain;      // (mut 4: the old single budget, class ignored - the reference for invariant (a))
    MBT() {
        mb.b[0].share = 0.04, mb.b[0].min_s = 1.0, mb.b[0].max_s = 10.0;
        mb.b[1].share = 0.15, mb.b[1].min_s = 0.0, mb.b[1].max_s = 10.0;
    }
    void fix() {
        if (mut == 3) mb.b[0].min_s = 0.0;
    }
    double planned() const { return mut == 4 ? plain.planned_s : mb.planned_s(); }
    bool may_skip(int m, double e, double a, double c) const {
        if (mut == 4) return plain.may_skip(e, a, c);
        if (mut == 2) return mb.b[m].may_skip(e, a, c);
        return mb.may_skip(m, e, a, c);
    }
    void started(int m, double e, double a) {
        if (mut == 4) return plain.started(e, a);
        mb.started(m, e, a);
        if (mut == 1) mb.b[0].debt_s = mb.b[1].debt_s = std::max(mb.b[0].debt_s, mb.b[1].debt_s);   // (one debt)
    }
    double plan(int m, double a) { return mut == 4 ? plain.plan(a) : mb.plan(m, a); }
    double debt(int m) const { return mut == 4 ? plain.debt_s : mb.b[m].debt_s; }
};
struct MBLook {
    int m;
    double start, a, planned, est;   // est: the analysis time the look's period was planned from
};
// sched: (until_s, mode: 0 / 1, or -1 off); first(k): the k-th look is a first look; ana(k)
std::string mode_budget_sim(MBT& b, const std::vector<std::pair<double, int>>& sched, const std::function<bool(int)>& first,
                            const std::function<double(int)>& ana, bool r3, std::vector<MBLook>* out) {
    b.fix();
    const auto stretch_of = [&](double t) {   // (the stretch holding t; sched.size() past the end)
        return size_t(std::upper_bound(sched.begin(), sched.end(), t, [](double v, const std::pair<double, int>& s) { return v < s.first; }) -
                      sched.begin());
    };
    const auto mode_at = [&](double t) {
        const size_t i = stretch_of(t);
        return i < sched.size() ? sched[i].second : -1;
    };
    const double W = sched.empty() ? 0.0 : sched.back().first;
    double t = 0, last = -1, ewma = 0;
    double cap_max[2] = {0, 0};
    std::vector<MBLook> looks;
    int k = 0;
    while (t < W) {
        const int m = mode_at(t);
        if (m < 0) {   // off: to the next stretch
            const size_t i = stretch_of(t);
            if (i >= sched.size()) break;
            t = sched[i].first;
            continue;
        }
        const double a_est = ewma;
        const double cap = 8.0 * a_est;
        cap_max[m] = std::max(cap_max[m], cap);
        const bool fl = first(k);
        double start = t;
        if (last >= 0) {
            const double el = t - last;
            const bool skip = fl && b.may_skip(m, el, a_est, cap);
            if (!skip && el < b.planned()) {
                t = last + b.planned();   // the rest; then everything again (the mode may have changed)
                if (mode_at(t) != m) continue;
                start = t;
            }
        }
        // (c) no look before the latest look's period across a change of mode
        if (!looks.empty() && looks.back().m != m && start - last < looks.back().planned - 1e-6)
            return "(c) a look started inside the latest look's period across a change of mode";
        const double d0 = b.debt(0), d1 = b.debt(1);
        if (last >= 0) b.started(m, start - last, a_est);
        if (b.mut != 4 && !looks.empty()) {
            // (b) each debt run up only by its own mode's looks, paid only by a period its own looks planned
            for (int c = 0; c < 2; c++) {
                const double before = c == 0 ? d0 : d1, after = b.debt(c);
                if (after > before + 1e-12 && m != c) return "(b) a look of the other mode ran up this mode's debt";
                if (after < before - 1e-12 && looks.back().m != c) return "(b) a period of the other mode paid this mode's debt";
            }
        }
        last = start;
        const double cap_t = m == 1 ? (r3 ? 0.52 : 0.0) : 0.55;
        const double a = ana(k);
        ewma = ewma > 0 ? ewma + 0.3 * (a - ewma) : a;
        // (the service: the other modes plan from the EWMA - the old rule; sweep mode from max(EWMA, the look's own))
        const double est = m == 1 && b.mut != 5 ? std::max(ewma, a) : ewma;
        const double p = b.plan(m, est);
        looks.push_back({m, start, a, p, est});
        t = start + cap_t + a;
        k++;
    }
    // (d) per mode: analysis <= share x the time its looks own + its cap + one look + what the estimate read
    // under the looks' own analysis (the other modes plan from the EWMA - the old rule, kept exactly; sweep mode
    // from max(EWMA, the look's own), so there it is 0); the total <= 15 % x W + both caps + one look + that
    // (+ the 10 s ceiling's excess, as the old rule: an estimate over max_s x share - 0.4 s at 4 % - cannot be paid)
    double used[2] = {0, 0}, own[2] = {0, 0}, under[2] = {0, 0}, ceil_x[2] = {0, 0}, amax = 0;
    const double sh[2] = {0.04, 0.15};
    for (size_t i = 0; i < looks.size(); i++) {
        const double next = i + 1 < looks.size() ? looks[i + 1].start : std::max(W, looks[i].start);
        const int c = looks[i].m;
        used[c] += looks[i].a;
        own[c] += next - looks[i].start;
        under[c] += std::max(0.0, looks[i].a - looks[i].est);
        ceil_x[c] += std::max(0.0, looks[i].est - 10.0 * sh[c]);   // (what the 10 s period cannot pay at the share)
        amax = std::max(amax, looks[i].a);
    }
    if (under[1] > 1e-12) return "(d) a sweep-mode look planned from less than its own analysis";
    for (int c = 0; c < 2; c++)
        if (used[c] > sh[c] * own[c] + cap_max[c] + under[c] + ceil_x[c] + 2 * amax + 1e-6) {
            char e[200];
            std::snprintf(e, sizeof e, "(d) mode %d: %.2f s analysis in %.1f s it owns (share %.2f, cap %.2f, under-read %.2f)", c, used[c], own[c],
                          sh[c], cap_max[c], under[c]);
            return e;
        }
    if (used[0] + used[1] > 0.15 * W + cap_max[0] + cap_max[1] + under[0] + 2 * amax + 1e-6) return "(d) the total over 15 % x W + both caps";
    if (out) *out = looks;
    return "";
}

void run_mode_budget(int rounds, uint64_t seed) {
    // directed schedules (s): the mode toggled every 2 / 5 s between sweep and the others, Signal ID toggled,
    // long stretches; first looks every look in sweep mode (a hold's new hops), every 3rd in the others
    using S = std::vector<std::pair<double, int>>;
    std::vector<S> dsched;
    {
        S a, b, c, d;
        for (int i = 1; i <= 300; i++) a.push_back({2.0 * i, i % 2});
        for (int i = 1; i <= 120; i++) b.push_back({5.0 * i, i % 3 == 0 ? -1 : i % 2});
        c = {{300, 0}, {600, 1}, {610, -1}, {900, 1}, {1200, 0}};
        for (int i = 1; i <= 400; i++) d.push_back({1.5 * i, (i % 4 == 1) ? 1 : (i % 4 == 3 ? -1 : 0)});
        dsched = {a, b, c, d};
    }
    const std::vector<double> dana = {0.03, 0.1, 0.3};
    struct C {
        const char* name;
        int mut;
    };
    const std::vector<C> cases = {{"R6 budgets across modes (a) - (d)", 0},
                                  {"mutant: R6 one shared debt", 1},
                                  {"mutant: R6 a first-look skip across a change of mode", 2},
                                  {"mutant: R6 no floor per look in every mode", 3},
                                  {"mutant: R6 sweep mode planned from the EWMA alone", 5}};
    for (const C& cs : cases) {
        int db = 0, rb = 0, dn = 0;
        std::string first;
        const auto run1 = [&](const S& s, const std::function<bool(int)>& fl, const std::function<double(int)>& an, bool r3) {
            MBT b;
            b.mut = cs.mut;
            std::vector<MBLook> L;
            std::string e = mode_budget_sim(b, s, fl, an, r3, &L);
            if (e.empty()) {
                // (a) without sweep-mode looks the starts are exactly the old single budget's
                S only0 = s;
                for (auto& x : only0)
                    if (x.second == 1) x.second = 0;
                MBT b1, b2;
                b1.mut = cs.mut == 3 ? 3 : 0;
                b2.mut = 4;
                std::vector<MBLook> L1, L2;
                mode_budget_sim(b1, only0, fl, an, r3, &L1);
                mode_budget_sim(b2, only0, fl, an, r3, &L2);
                if (L1.size() != L2.size()) e = "(a) without sweep mode: another number of looks than the old rule's";
                else
                    for (size_t i = 0; i < L1.size() && e.empty(); i++)
                        if (L1[i].start != L2[i].start || L1[i].planned != L2[i].planned) e = "(a) without sweep mode: a period other than the old rule's";
            }
            return e;
        };
        for (const S& s : dsched)
            for (double a : dana)
                for (int fm = 0; fm < 3; fm++) {
                    // (fm 2: the sweep paused - R3's captures, none of them a first look: C3, its hop was looked at)
                    const std::function<bool(int)> fl = fm == 1   ? std::function<bool(int)>([](int) { return true; })
                                                        : fm == 2 ? std::function<bool(int)>([](int) { return false; })
                                                                  : std::function<bool(int)>([](int k) { return k % 3 == 0; });
                    const std::string e = run1(s, fl, [a](int k) { return a * (k % 5 == 4 ? 0.2 : 1.0); }, fm >= 1);
                    dn++;
                    if (!e.empty() && std::getenv("MB_DEBUG")) std::printf("  [debug] sched %d a %.2f fm %d: %s\n", int(&s - &dsched[0]), a, fm, e.c_str());
                    if (!e.empty() && !db++) first = e;
                }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = std::max(20, rounds / 2000);
        for (int i = 0; i < nr; i++) {
            S s;
            double t = 0;
            while (t < 1800) {
                t += 0.5 + 60 * U(rng) * U(rng) * U(rng);
                const double u = U(rng);
                s.push_back({t, u < 0.15 ? -1 : (u < 0.6 ? 1 : 0)});
            }
            std::vector<double> as(20000);
            std::vector<uint8_t> fs(20000);
            double a = 0.005 + 0.6 * U(rng) * U(rng);
            const bool paused = U(rng) < 0.2;   // (the sweep paused: R3's captures, no first look - C3)
            const double pf = paused ? 0.0 : U(rng);
            for (size_t k = 0; k < as.size(); k++) {
                if (U(rng) < 0.05) a = 0.005 + 0.6 * U(rng) * U(rng);
                as[k] = a;
                fs[k] = U(rng) < pf;
            }
            const std::string e = run1(s, [&](int k) { return fs[size_t(k) % fs.size()] != 0; }, [&](int k) { return as[size_t(k) % as.size()]; },
                                       paused || U(rng) < 0.3);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(cs.name, cs.mut != 0, db, dn, rb, nr, first);
    }
}

// R9: a tracker's tracks over looks; seen[look] = the ids its detections hit
std::string check_expiry(const std::function<bool(double, double)>& gone, bool expire_before_update) {
    struct K {
        int sig, id;
        double last;
    };
    std::vector<K> tr;
    int next_id = 1;
    // directed: signal 1 seen at looks 0, 3 (2 missed - kept), then never: its track must go after
    // look 6 exactly; signal 2 seen at 0, 3, 6, 8: goes after look 11. A track that went and comes back is a
    // new track (a new id, no evidence) - the core's tracker numbers them
    const std::vector<std::vector<int>> seen = {{1, 2}, {}, {}, {1, 2}, {}, {}, {2}, {}, {2}, {}, {}, {}};
    int id1 = -1, id2 = -1;
    for (int look = 0; look < int(seen.size()); look++) {
        if (expire_before_update)
            tr.erase(std::remove_if(tr.begin(), tr.end(), [&](const K& k) { return gone(look, k.last); }), tr.end());
        for (int sg : seen[size_t(look)]) {
            bool had = false;
            for (K& k : tr)
                if (k.sig == sg) k.last = look, had = true;
            if (!had) tr.push_back({sg, next_id++, double(look)});
        }
        if (!expire_before_update)
            tr.erase(std::remove_if(tr.begin(), tr.end(), [&](const K& k) { return gone(look, k.last); }), tr.end());
        for (int sg : seen[size_t(look)]) {
            bool have = false;
            for (const K& k : tr) have = have || k.sig == sg;
            if (!have) return "a track seen in a look went in that look";
        }
        int i1 = -1, i2 = -1;
        for (const K& k : tr) {
            if (k.sig == 1) i1 = k.id;
            if (k.sig == 2) i2 = k.id;
        }
        if (look == 0) id1 = i1, id2 = i2;
        if (look <= 5 && i1 != id1) return "signal 1's track went before 3 missed looks (a new id)";
        if (look >= 6 && i1 >= 0) return "signal 1's track kept after 3 missed looks";
        if (look <= 10 && i2 != id2) return "signal 2's track went though it was never missed 3 times";
        if (look >= 11 && i2 >= 0) return "signal 2's track kept after 3 missed looks";
    }
    return "";
}

void run_expiry() {
    const auto pre_update = [](double now, double last) { return now - last > 2.5; };   // (a track seen now is gone before it is matched)
    const auto four = [](double now, double last) { return now - last >= 4; };
    const std::vector<std::tuple<const char*, std::function<bool(double, double)>, bool, bool>> cases = {
        {"R9 sweep_track_gone (after the update)", R::sweep_track_gone, false, false},
        {"mutant: R9 expiry before the update", pre_update, true, true},
        {"mutant: R9 4 missed looks", four, false, true},
    };
    for (const auto& [name, f, before, mutant] : cases) {
        const std::string e = check_expiry(f, before);
        report(name, mutant, e.empty() ? 0 : 1, 1, 0, 0, e);
    }
}

// R10: merge_wide - "whatever the grid" (2026-12-06): members, pieces, straddlers
struct WT {
    int hop = 0, tuner = 0, hits = 3;
    int64_t id = 0;
    std::string cls, name;
    double lo = 0, hi = 0, hz = 0, bw = 0, band_lo = 0, band_hi = 0, seen_real = 0;
    float p = 0, snr = 0;
    double age = 0;
    bool fill = false, fresh = false, sent = false;
};
constexpr double WSTEP = 1912500.0;
constexpr double WTOUCH = 2000.0;   // (the test's touch_hz)
WT wt(int hop, int64_t id, const char* cls, double lo_frac, double hi_frac, bool fill, float p = 0.8f, float snr = 10.0f) {
    WT t;
    t.hop = t.tuner = hop;
    t.id = id;
    t.cls = cls;
    t.name = std::string(cls) + "#" + std::to_string(id);   // (shows whose class fields a joined track carries)
    t.band_lo = hop * WSTEP;
    t.band_hi = (hop + 1) * WSTEP;
    t.lo = t.band_lo + lo_frac * WSTEP;
    t.hi = t.band_lo + hi_frac * WSTEP;
    t.hz = 0.5 * (t.lo + t.hi);
    t.bw = t.hi - t.lo;
    t.fill = fill;
    t.p = p;
    t.snr = snr;
    t.age = 1.0 * double(id % 5);
    t.fresh = id % 3 == 0;
    t.seen_real = 100.0 - double(id);
    return t;
}
using MergeFn = std::function<void(std::vector<WT>&, double)>;

// The REFERENCE: R10's three sentences by brute force (label propagation over all pairs), with
// one switch per sentence for the reference mutants (each changes one sentence; they show that
// the directed inputs exercise every sentence the real rule is compared on).
enum RefMut {
    RM_NONE,
    RM_P_MIN,            // (1) p = the members' smallest (the rule before "whatever the grid")
    RM_CLASS_LOWEST,     // (1) the class of the lowest-id member, no vote
    RM_P_WINNERS,        // (1) p = the sum / the winning class's members only
    RM_TIE_HIGH,         // (1) a tie of the vote: the highest id's class
    RM_TIE_EMPTY,        // (1) a tie: "" not put after a class
    RM_FIELDS_LOWEST,    // (1) the class fields (name ...) from the lowest-id member, not of the winning class
    RM_PIECE_HIGH,       // (2) of several neighbours: the highest id's group
    RM_PIECE_UPPER,      // (2) both edges: the upper edge's
    RM_STRAD_LOWEST,     // (3) the rest from the lowest id, not the wider bracket
    RM_STRAD_ONE,        // (3) one crossing the edge is enough
    RM_STRAD_CLASS,      // (3) only of one class
    RM_STRAD_FIRST,      // (2) / (3) a piece can be a straddler too (straddlers first)
};
struct Roles {
    std::vector<int> grp;     // the group (a root index); -1 for a piece
    std::vector<int> into;    // a piece: the band-filling track whose group takes it
    std::vector<uint8_t> member, strad;
};
Roles ref_roles(const std::vector<WT>& in, double touch, double S, RefMut mut = RM_NONE) {
    const size_t n = in.size();
    Roles r;
    r.grp.assign(n, 0);
    r.into.assign(n, -1);
    r.member.assign(n, 0);
    r.strad.assign(n, 0);
    for (size_t i = 0; i < n; i++) r.grp[i] = int(i);
    const auto mlink = [&](const WT& a, const WT& b) {
        if (!a.fill || !b.fill) return false;
        const WT &l = a.hop < b.hop ? a : b, &h = a.hop < b.hop ? b : a;
        return h.hop == l.hop + 1 && l.hi >= l.band_hi - touch && h.lo <= l.band_hi + touch;
    };
    const auto slink = [&](const WT& a, const WT& b) {
        if (a.fill || b.fill) return false;
        if (mut == RM_STRAD_CLASS && a.cls != b.cls) return false;
        const WT &l = a.hop < b.hop ? a : b, &h = a.hop < b.hop ? b : a;
        if (h.hop != l.hop + 1) return false;
        const bool cl = l.hi >= l.band_hi + S, ch = h.lo <= l.band_hi - S;
        if (mut == RM_STRAD_ONE) return (cl || ch) && l.hi >= l.band_hi - touch && h.lo <= l.band_hi + touch;
        return cl && ch;
    };
    const auto piece_of = [&](size_t i) {
        const WT& s = in[i];
        if (s.fill) return -1;
        for (int k = 0; k < 2; k++) {
            const int side = mut == RM_PIECE_UPPER ? 1 - k : k;
            const double edge = side ? s.band_hi : s.band_lo;
            if (side ? s.hi < edge - touch : s.lo > edge + touch) continue;
            int best = -1;
            for (size_t j = 0; j < n; j++) {
                const WT& b = in[j];
                if (j == i || !b.fill || b.hop != s.hop + (side ? 1 : -1)) continue;
                if (side ? b.lo > edge + touch : b.hi < edge - touch) continue;
                if (best < 0 || (mut == RM_PIECE_HIGH ? b.id > in[size_t(best)].id : b.id < in[size_t(best)].id)) best = int(j);
            }
            if (best >= 0) return best;
        }
        return -1;
    };
    for (size_t i = 0; i < n; i++) r.into[i] = piece_of(i);
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++) {
            if (i == j) continue;
            if (mlink(in[i], in[j])) r.member[i] = 1;
            const bool free_i = r.into[i] < 0 || mut == RM_STRAD_FIRST, free_j = r.into[j] < 0 || mut == RM_STRAD_FIRST;
            if (free_i && free_j && slink(in[i], in[j])) r.strad[i] = 1;
        }
    if (mut == RM_STRAD_FIRST)
        for (size_t i = 0; i < n; i++)
            if (r.strad[i]) r.into[i] = -1;
    for (bool ch = true; ch;) {
        ch = false;
        for (size_t i = 0; i < n; i++)
            for (size_t j = 0; j < n; j++) {
                if (i == j || r.grp[i] == r.grp[j]) continue;
                const bool fi = r.into[i] < 0, fj = r.into[j] < 0;
                if (!(fi && fj)) continue;
                if (mlink(in[i], in[j]) || (r.strad[i] && r.strad[j] && slink(in[i], in[j]))) {
                    const int m = std::min(r.grp[i], r.grp[j]);
                    for (size_t k = 0; k < n; k++)
                        if (r.grp[k] == r.grp[i] || r.grp[k] == r.grp[j]) r.grp[k] = m;
                    ch = true;
                }
            }
    }
    for (size_t i = 0; i < n; i++)
        if (r.into[i] >= 0) r.grp[i] = -1;
    return r;
}
std::vector<WT> ref_merge(const std::vector<WT>& in, double touch, double S, RefMut mut = RM_NONE) {
    const Roles r = ref_roles(in, touch, S, mut);
    const size_t n = in.size();
    std::map<int, std::vector<size_t>> groups, pieces;
    for (size_t i = 0; i < n; i++) {
        if (r.into[i] >= 0) pieces[r.grp[size_t(r.into[i])]].push_back(i);
        else groups[r.grp[i]].push_back(i);
    }
    std::vector<WT> out;
    for (const auto& [g, mem] : groups) {
        const auto pit = pieces.find(g);
        if (mem.size() == 1 && pit == pieces.end()) {
            out.push_back(in[mem[0]]);
            continue;
        }
        size_t low = mem[0];
        for (size_t i : mem)
            if (in[i].id < in[low].id) low = i;
        double lo = 1e300, hi = -1e300;
        for (size_t i : mem) lo = std::min(lo, in[i].lo), hi = std::max(hi, in[i].hi);
        if (pit != pieces.end())
            for (size_t i : pit->second) lo = std::min(lo, in[i].lo), hi = std::max(hi, in[i].hi);
        WT m;
        if (mem.size() == 1) {   // one member + pieces: the member, the union
            m = in[mem[0]];
        } else if (r.member[mem[0]]) {   // (1)
            std::map<std::string, double> sum;
            std::map<std::string, size_t> cnt;
            for (size_t i : mem) sum[in[i].cls] += double(in[i].p), cnt[in[i].cls]++;
            // the winner: the largest sum; a tie: a class before "", then the lowest-id member's class
            std::string win;
            bool have = false;
            const auto low_of = [&](const std::string& c) {
                int64_t b = INT64_MAX;
                for (size_t i : mem)
                    if (in[i].cls == c) b = std::min(b, in[i].id);
                return b;
            };
            const auto high_of = [&](const std::string& c) {
                int64_t b = INT64_MIN;
                for (size_t i : mem)
                    if (in[i].cls == c) b = std::max(b, in[i].id);
                return b;
            };
            for (const auto& [c, s] : sum) {
                if (!have) {
                    win = c, have = true;
                    continue;
                }
                const double sw = sum[win];
                bool better = s > sw;
                if (s == sw) {
                    if (mut != RM_TIE_EMPTY && c.empty() != win.empty()) better = win.empty();
                    else better = mut == RM_TIE_HIGH ? high_of(c) > high_of(win) : low_of(c) < low_of(win);
                }
                if (better) win = c;
            }
            if (mut == RM_CLASS_LOWEST) win = in[low].cls;
            size_t lead = low;
            if (mut != RM_FIELDS_LOWEST) {
                lead = SIZE_MAX;
                for (size_t i : mem)
                    if (in[i].cls == win && (lead == SIZE_MAX || in[i].id < in[lead].id)) lead = i;
            }
            m = in[lead];
            m.cls = win;
            m.p = float(sum[win] / double(mem.size()));
            if (mut == RM_P_WINNERS) m.p = float(sum[win] / double(cnt[win]));
            if (mut == RM_P_MIN) {
                m.p = 1e9f;
                for (size_t i : mem) m.p = std::min(m.p, in[i].p);
            }
            m.snr = -1e9f, m.age = 1e300, m.fresh = false, m.seen_real = -1e300;
            for (size_t i : mem) {
                m.snr = std::max(m.snr, in[i].snr);
                m.age = std::min(m.age, in[i].age);
                m.fresh = m.fresh || in[i].fresh;
                m.seen_real = std::max(m.seen_real, in[i].seen_real);
            }
        } else {   // (3)
            size_t lead = mem[0];
            for (size_t i : mem) {
                const double wi = in[i].hi - in[i].lo, wl = in[lead].hi - in[lead].lo;
                if (mut == RM_STRAD_LOWEST ? in[i].id < in[lead].id : (wi > wl || (wi == wl && in[i].id < in[lead].id))) lead = i;
            }
            m = in[lead];
        }
        m.id = in[low].id;
        m.lo = lo, m.hi = hi, m.hz = 0.5 * (lo + hi), m.bw = hi - lo;
        out.push_back(m);
    }
    return out;
}

// the reference mutants and the real rule's own: wrappers around R::merge_wide
MergeFn ref_mutant(RefMut m) {
    return [m](std::vector<WT>& v, double t) { v = ref_merge(v, t, R::SWEEP_STRADDLE_HZ, m); };
}
void mm_same_class(std::vector<WT>& v, double t) {   // the rule before: members (and pieces) of one class only
    std::map<std::string, std::vector<WT>> by;
    for (const WT& x : v) by[x.cls].push_back(x);
    v.clear();
    for (auto& [c, s] : by) {
        R::merge_wide(s, t);
        v.insert(v.end(), s.begin(), s.end());
    }
}
void mm_skip_hop(std::vector<WT>& v, double t) {   // neighbours two hops apart too
    std::vector<WT> c = v;
    for (auto& x : c) x.hop = x.hop / 2, x.band_lo = x.hop * WSTEP, x.band_hi = (x.hop + 1) * WSTEP;
    R::merge_wide(c, t);
    for (auto& x : c)
        for (const auto& y : v)
            if (y.id == x.id) x.hop = y.hop, x.band_lo = y.band_lo, x.band_hi = y.band_hi;
    v = c;
}
void mm_first_id(std::vector<WT>& v, double t) {   // the joined id: the first member met, not the lowest
    std::vector<WT> c = v;
    std::reverse(c.begin(), c.end());
    for (auto& x : c) x.id = -x.id;
    R::merge_wide(c, t);
    for (auto& x : c) x.id = -x.id;
    v = c;
}
void mm_strad_zero(std::vector<WT>& v, double t) { R::merge_wide(v, t, 0.0); }      // (3) any track at the edge straddles
void mm_no_strad(std::vector<WT>& v, double t) { R::merge_wide(v, t, 1e18); }       // (3) no straddlers
void mm_piece_member(std::vector<WT>& v, double t) {   // (2) a piece joins as a member (its class and p vote)
    const Roles r = ref_roles(v, t, R::SWEEP_STRADDLE_HZ);
    std::vector<WT> c = v;
    for (size_t i = 0; i < c.size(); i++)
        if (r.into[i] >= 0) c[i].fill = true;
    R::merge_wide(c, t);
    for (auto& x : c)
        for (const auto& y : v)
            if (y.id == x.id && c.size() == v.size()) x.fill = y.fill;
    v = c;
}
void mm_piece_quarter(std::vector<WT>& v, double t) {   // (2) the old quarter limit: a piece of 1/4 or more is not one
    std::vector<WT> c = v;
    for (auto& x : c) {
        if (x.fill) continue;
        const double cov = std::min(x.hi, x.band_hi) - std::max(x.lo, x.band_lo);
        if (cov < 0.25 * (x.band_hi - x.band_lo)) continue;
        if (x.lo <= x.band_lo + t) x.lo = x.band_lo + 3 * t;          // (moved off the edge: not a piece)
        if (x.hi >= x.band_hi - t && x.hi < x.band_hi + R::SWEEP_STRADDLE_HZ) x.hi = x.band_hi - 3 * t;
    }
    R::merge_wide(c, t);
    v = c;
}
void mm_piece_no_edge(std::vector<WT>& v, double t) {   // (2) a piece needn't reach the edge (stretched to the nearer one)
    std::vector<WT> c = v;
    for (auto& x : c)
        if (!x.fill && x.lo > x.band_lo + t && x.hi < x.band_hi - t) {
            if (x.lo - x.band_lo < x.band_hi - x.hi) x.lo = x.band_lo;
            else x.hi = x.band_hi;
        }
    R::merge_wide(c, t);
    v = c;
}
void mm_piece_non_fill(std::vector<WT>& v, double t) {   // (2) a piece beside a neighbour that is not band-filling too
    std::vector<WT> c = v;
    for (size_t i = 0; i < c.size(); i++) {
        if (c[i].fill) continue;
        for (size_t j = 0; j < c.size(); j++) {   // a non-band-filling neighbour across an edge both reach: made band-filling
            const WT &a = v[i], &b = v[j];
            if (b.fill || b.hop != a.hop + 1 || a.hi < a.band_hi - t || b.lo > a.band_hi + t) continue;
            if (a.hi >= a.band_hi + R::SWEEP_STRADDLE_HZ && b.lo <= a.band_hi - R::SWEEP_STRADDLE_HZ) continue;   // (straddlers)
            c[j].fill = true;
        }
    }
    R::merge_wide(c, t);
    v = c;
}

// the comparison: the real rule (f) against the reference, field by field, plus the invariants
// that do not lean on the reference: (b) order, (c) who is joined from geometry only, (f) no hop
// in a union without a contributor, (g) straddlers overlap by >= 2 S
std::string wt_key(std::vector<WT> v, bool all) {
    std::sort(v.begin(), v.end(), [](const WT& a, const WT& b) { return a.id < b.id; });
    std::string s;
    char b[400];
    for (const WT& x : v) {
        if (all)
            std::snprintf(b, sizeof b, "%lld:%.3f:%.3f:%.3f:%.3f|%s|%s|p%.6f|s%.3f|a%.3f|f%d|r%.3f|h%d|F%d;", (long long)x.id, x.lo, x.hi, x.hz, x.bw,
                          x.cls.c_str(), x.name.c_str(), x.p, x.snr, x.age, int(x.fresh), x.seen_real, x.hop, int(x.fill));
        else
            std::snprintf(b, sizeof b, "%lld:%.3f:%.3f;", (long long)x.id, x.lo, x.hi);
        s += b;
    }
    return s;
}
std::string check_merge(const MergeFn& f, const std::vector<WT>& in, std::mt19937_64& rng) {
    std::vector<WT> out = in;
    f(out, WTOUCH);
    const std::vector<WT> ref = ref_merge(in, WTOUCH, R::SWEEP_STRADDLE_HZ);
    if (out.size() != ref.size()) return std::to_string(out.size()) + " tracks out, " + std::to_string(ref.size()) + " expected";
    const std::string ko = wt_key(out, true), kr = wt_key(ref, true);
    if (ko != kr) {
        // name the first field that differs
        size_t d = 0;
        while (d < ko.size() && d < kr.size() && ko[d] == kr[d]) d++;
        const size_t a = ko.rfind(';', d) == std::string::npos ? 0 : ko.rfind(';', d) + 1;
        return "differs from the reference: got " + ko.substr(a, 120) + " want " + kr.substr(a, 120);
    }
    // (b) any input order gives the same result
    std::vector<WT> sh = in;
    std::shuffle(sh.begin(), sh.end(), rng);
    f(sh, WTOUCH);
    if (wt_key(sh, true) != ko) return "(b) the result depends on the order";
    // (c) who is joined does not depend on cls / p / snr / age / fresh
    std::vector<WT> cc = in;
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const char* cls[] = {"a", "b", "c", ""};
    for (WT& x : cc) {
        x.cls = cls[int(U(rng) * 4)];
        x.p = float(U(rng)), x.snr = float(30 * U(rng)), x.age = 10 * U(rng), x.fresh = U(rng) < 0.5;
    }
    f(cc, WTOUCH);
    if (wt_key(cc, false) != wt_key(out, false)) return "(c) who is joined depends on the class / p / snr / age";
    // (f) the union covers no hop without a contributor (inputs within their bands +- 0.2 band)
    const Roles r = ref_roles(in, WTOUCH, R::SWEEP_STRADDLE_HZ);
    for (const WT& o : out) {
        std::set<int> hops;
        int g = -1;
        for (size_t i = 0; i < in.size(); i++)
            if (r.into[i] < 0 && in[i].id == o.id) g = r.grp[i];
        for (size_t i = 0; i < in.size(); i++)
            if ((r.into[i] < 0 && r.grp[i] == g) || (r.into[i] >= 0 && r.grp[size_t(r.into[i])] == g)) hops.insert(in[i].hop);
        for (int h = int(std::floor(o.lo / WSTEP + 0.2)); h * WSTEP < o.hi - 0.2 * WSTEP; h++)
            if (!hops.count(h)) return "(f) the union covers hop " + std::to_string(h) + " that has no contributor";
    }
    // (g) two straddlers joined overlap by >= 2 S
    for (size_t i = 0; i < in.size(); i++)
        for (size_t j = 0; j < in.size(); j++)
            if (r.strad[i] && r.strad[j] && in[j].hop == in[i].hop + 1 && r.grp[i] == r.grp[j] && in[i].band_hi + R::SWEEP_STRADDLE_HZ <= in[i].hi &&
                in[j].lo <= in[i].band_hi - R::SWEEP_STRADDLE_HZ && std::min(in[i].hi, in[j].hi) - std::max(in[i].lo, in[j].lo) < 2 * R::SWEEP_STRADDLE_HZ - 1e-6)
                return "(g) straddlers overlapping by less than 2 S";
    return "";
}

void run_merge(int rounds, uint64_t seed) {
    const std::vector<std::pair<const char*, MergeFn>> cases = {
        {"R10 merge_wide (whatever the grid)", [](std::vector<WT>& v, double t) { R::merge_wide(v, t); }},
        {"mutant: R10(1) members of one class only (before)", mm_same_class},
        {"mutant: R10(1) hops two apart", mm_skip_hop},
        {"mutant: R10(1) the first member's id", mm_first_id},
        {"mutant: R10(1) p the members' smallest (before)", ref_mutant(RM_P_MIN)},
        {"mutant: R10(1) the lowest id's class, no vote", ref_mutant(RM_CLASS_LOWEST)},
        {"mutant: R10(1) p over the winning class only", ref_mutant(RM_P_WINNERS)},
        {"mutant: R10(1) a tie: the highest id's class", ref_mutant(RM_TIE_HIGH)},
        {"mutant: R10(1) a tie: \"\" not after a class", ref_mutant(RM_TIE_EMPTY)},
        {"mutant: R10(1) class fields of the lowest id", ref_mutant(RM_FIELDS_LOWEST)},
        {"mutant: R10(2) a piece votes as a member", mm_piece_member},
        {"mutant: R10(2) the quarter limit (before)", mm_piece_quarter},
        {"mutant: R10(2) a piece needn't reach the edge", mm_piece_no_edge},
        {"mutant: R10(2) a piece beside a non-band-filling one", mm_piece_non_fill},
        {"mutant: R10(2) several neighbours: the highest id", ref_mutant(RM_PIECE_HIGH)},
        {"mutant: R10(2) both edges: the upper one", ref_mutant(RM_PIECE_UPPER)},
        {"mutant: R10(3) no straddlers", mm_no_strad},
        {"mutant: R10(3) straddle_hz 0 (touching the edge)", mm_strad_zero},
        {"mutant: R10(3) one crossing is enough", ref_mutant(RM_STRAD_ONE)},
        {"mutant: R10(3) straddlers of one class only", ref_mutant(RM_STRAD_CLASS)},
        {"mutant: R10(3) the rest from the lowest id", ref_mutant(RM_STRAD_LOWEST)},
        {"mutant: R10(2)/(3) straddlers before pieces", ref_mutant(RM_STRAD_FIRST)},
    };
    // hop band fractions: 1 / WSTEP = 0.523 per MHz; 50 kHz = 0.0261, 172 kHz = 0.090
    const std::vector<std::vector<WT>> dir = {
        // the orchestrator's run (430 - 464 MHz, hop k = 430 + k x 1.9125): hop 12 a 43 % piece "unk_ofdm" 0.44
        // reaching up, hops 13 - 15 lte band-filling, hop 16 a 62 % lte 0.28 piece reaching down: ONE, lte, p 0.813
        {wt(12, 4, "unk_ofdm", 0.655, 1.085, false, 0.44f, 20.0f), wt(13, 6, "lte", 0.0, 1.0, true, 0.76f), wt(14, 2, "lte", 0.0, 1.0, true, 0.78f),
         wt(15, 9, "lte", 0.0, 1.0, true, 0.9f, 14.0f), wt(16, 5, "lte", -0.083, 0.623, false, 0.28f, 30.0f)},
        // members of two classes: lte 0.5 + 0.6 against dvbt 0.9 - lte (1.1), p 1.1 / 3, the fields of lte's lowest id (8)
        {wt(3, 9, "lte", 0.0, 1.0, true, 0.5f), wt(4, 2, "dvbt", 0.0, 1.0, true, 0.9f), wt(5, 8, "lte", 0.0, 1.0, true, 0.6f)},
        // a tie (0.5 / 0.5): the lowest id's class (b, id 3); a tie with "": the class
        {wt(3, 7, "a", 0.0, 1.0, true, 0.5f), wt(4, 3, "b", 0.0, 1.0, true, 0.5f)},
        {wt(3, 1, "", 0.0, 1.0, true, 0.0f), wt(4, 5, "a", 0.0, 1.0, true, 0.0f)},
        // a DAB over an edge (straddlers): hop 4's 0.34-band piece crossing up by 172 kHz, hop 5's wider one crossing down
        {wt(4, 2, "unk_psk", 0.75, 1.09, false, 0.3f, 25.0f), wt(5, 8, "dab", -0.09, 0.66, false, 0.9f, 12.0f)},
        // two narrow signals either side of an edge: crossing by 38 kHz (< 50): two; by 57 kHz: one
        {wt(4, 2, "nfm", 0.97, 1.02, false), wt(5, 8, "nfm", -0.02, 0.03, false)},
        {wt(4, 2, "nfm", 0.90, 1.03, false), wt(5, 8, "nfm", -0.03, 0.10, false)},
        // one crossing by 172 kHz, the other only touching the edge (a signal that ends there): two
        {wt(4, 2, "a", 0.6, 1.09, false), wt(5, 8, "b", 0.0, 0.4, false)},
        // a non-band-filling track beside a non-band-filling one at the edge (no crossing): two; one not reaching the
        // edge beside a band-filling one: two; a 60 % piece at a lower edge: absorbed
        {wt(3, 3, "x", 0.5, 1.0, false), wt(4, 4, "y", 0.0, 0.5, false)},
        {wt(3, 3, "x", 0.5, 0.99, false), wt(4, 4, "lte", 0.0, 1.0, true)},
        {wt(3, 3, "lte", 0.0, 1.0, true), wt(4, 4, "x", 0.0, 0.6, false, 0.95f, 40.0f)},
        // a piece with band-filling neighbours on both edges (the lower edge's), and with two below it (the lowest id)
        {wt(3, 3, "a", 0.0, 1.0, true), wt(4, 9, "x", 0.0, 1.0, false), wt(5, 1, "b", 0.0, 1.0, true)},
        {wt(3, 7, "a", 0.0, 1.0, true), wt(3, 4, "a", 0.0, 1.0, true), wt(4, 9, "x", 0.0, 0.4, false)},
        // a piece and a straddler at one edge: hop 3's track reaches the band-filling hop 4 (a piece) and crosses by
        // 96 kHz; hop 4's non-band-filling one crosses down - it is not joined (pieces first)
        {wt(3, 3, "x", 0.6, 1.05, false), wt(4, 9, "lte", 0.0, 1.0, true), wt(4, 4, "y", -0.05, 0.3, false)},
        // straddlers in a chain over three hops (the widest bracket's rest)
        {wt(2, 5, "a", 0.8, 1.1, false), wt(3, 6, "b", -0.1, 1.1, false, 0.2f), wt(4, 2, "c", -0.1, 0.4, false)},
        // the rig's 7.61 MHz OFDM on worker R's grid (452 - 464): lte over hops 1 - 4 (1 partial), the top 13 % in hop 5
        {wt(1, 6, "lte", 0.18, 1.0, false), wt(2, 3, "lte", 0.0, 1.0, true), wt(3, 4, "lte", 0.0, 1.0, true),
         wt(4, 5, "lte", 0.0, 1.0, true), wt(5, 9, "unk_psk", 0.0, 0.13, false, 0.26f, 40.0f)},
        // members with a gap (hop 9 missing): two groups; a carrier inside a member's hop: alone
        {wt(7, 4, "dvbt", 0.0, 1.0, true), wt(8, 5, "dvbt", 0.0, 1.0, true), wt(10, 2, "dvbt", 0.0, 1.0, true), wt(11, 7, "dvbt", 0.0, 1.0, true),
         wt(8, 11, "carrier", 0.2, 0.21, false)},
        // a piece alone (its neighbour not looked at yet / gone): its own label, unchanged
        {wt(5, 9, "unk_psk", 0.0, 0.13, false, 0.26f, 40.0f)},
    };
    std::mt19937_64 drng(7);
    for (size_t c = 0; c < cases.size(); c++) {
        int db = 0, rb = 0;
        std::string first;
        for (const auto& d : dir) {
            const std::string e = check_merge(cases[c].second, d, drng);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = rounds / 50;
        const char* cls[] = {"a", "b", ""};
        const float pq[] = {0.2f, 0.4f, 0.6f, 0.8f};
        for (int i = 0; i < nr; i++) {
            std::vector<WT> v;
            const int n = 1 + int(U(rng) * 14);
            const bool ties = U(rng) < 0.3;   // (p from 4 values: ties in the vote)
            for (int k = 0; k < n; k++) {
                const int hop = int(U(rng) * 8);
                const bool fill = U(rng) < 0.45;
                double a = fill ? 0.0 : U(rng), b = fill ? 1.0 : U(rng);
                if (a > b) std::swap(a, b);
                const double u = U(rng);
                if (!fill && u < 0.25) {   // a piece (or nearly one) at an edge
                    const double w = 0.7 * U(rng);
                    a = U(rng) < 0.5 ? 0.0 : 1.0 - w;
                    b = a + w;
                    if (U(rng) < 0.2) a += 0.003, b = std::min(1.0, b + 0.003);
                } else if (!fill && u < 0.5) {   // a straddler (or nearly one): crossing an edge by 0 - 0.1 band
                    const double x = 0.1 * U(rng), w = 0.05 + 0.6 * U(rng);
                    if (U(rng) < 0.5) a = 1.0 - w, b = 1.0 + x;
                    else a = -x, b = w;
                }
                if (fill && U(rng) < 0.1) a = 0.002;   // (a band-filling one not quite at its edge)
                const float p = ties ? pq[int(U(rng) * 4)] : float(U(rng));
                v.push_back(wt(hop, 1 + int64_t(U(rng) * 1000) * 16 + k, cls[int(U(rng) * 3)], a, b, fill, p, float(30 * U(rng))));
            }
            const std::string e = check_merge(cases[c].second, v, rng);
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(cases[c].first, c > 0, db, int(dir.size()), rb, nr, first);
    }
}

// R10 on the tracker's OWN tracks, in the publish order (sigclass_service.cpp sweep_publish): a
// signal [A, B] under a sweep (hops of WSTEP, the range [start, stop]); per hop LOOKS snapshots of
// the detector's report as the core makes it - a band-filling detection where [A, B] covers the
// capture's detection band (+-0.47 fs, the default edge guards), else the part of [A, B] inside
// it, its 98 %-power edges in by 1 % of the part's width, each edge jittered by up to min(10 kHz,
// 5 % of the part) a look - into a real sigclass::Tracker per hop (src/sigclass/tracker.cpp),
// then the list's steps: sweep_hop_bounds, sweep_hop_band, sweep_hop_owns, merge_wide, `sent`
// marked, drop_overlap_duplicates. Classes are drawn at random (a member 70 % "dvbt", 20 % "lte",
// 10 % "unk"; a piece under 1/4 of its band "unk", else as a member), p in 0.3 - 1: the joining
// must not depend on them. Claim: every signal whose part inside the range is >= 100 kHz is ONE
// track, inside the range, lo within [A' - 15 kHz, A' + 210 kHz] of A' = max(A, start) (the trim,
// the jitter, and a piece whose centroid falls past its hop's edge - not owned there, while the
// neighbour's band-filling track stops at the edge: < 172 kHz), hi alike; two signals with a
// gap of 60 kHz - 1 MHz between them are TWO tracks. Directed cases state their own count and a
// 25 kHz tolerance on both ends.
struct PubOps {
    std::function<void(double, double, int, double, double, double&, double&)> bounds = [](double f0, double st, int h, double a, double b,
                                                                                           double& lo, double& hi) {
        R::sweep_hop_bounds(f0, st, h, a, b, lo, hi);
    };
    std::function<bool(double, double, bool, double, double, double, double, double&, double&)> band = R::sweep_hop_band;
    std::function<bool(double, double, double, bool, double, double, double, double)> owns = R::sweep_hop_owns;
    // the publish order: merge_wide, then INV-K's dedupe (sent: none - a first publish)
    std::function<void(std::vector<WT>&, double)> merge = [](std::vector<WT>& v, double t) {
        R::merge_wide(v, t);
        R::drop_overlap_duplicates(v);
    };
};
constexpr double CAP_HALF = 0.47 * 2.4e6;
struct Sig {
    double A, B;
};
// the list for the signals sigs under the sweep [start, stop]
std::vector<WT> sim_publish(const PubOps& ops, double start, double stop, const std::vector<Sig>& sigs, std::mt19937_64& rng) {
    const double f0 = start + 0.5 * WSTEP;
    const int H = std::max(1, int(std::ceil((stop - start) / WSTEP - 1e-9)));
    std::uniform_real_distribution<double> J(-1.0, 1.0), U(0.0, 1.0);
    std::vector<WT> pub;
    const int LOOKS = 3;
    for (int h = 0; h < H; h++) {
        const double c = f0 + h * WSTEP;
        sigclass::TrackerConfig cfg;
        cfg.expire_s = 1e9;
        sigclass::Tracker trk(cfg);
        for (int l = 0; l < LOOKS; l++) {
            std::vector<sigclass::Scored> res;
            for (const Sig& s : sigs) {
                const double a = std::max(s.A, c - CAP_HALF), b = std::min(s.B, c + CAP_HALF);
                if (!(b - a > 1e3)) continue;
                sigclass::Scored sc;
                if (s.A <= c - CAP_HALF && s.B >= c + CAP_HALF) {
                    sc.det.fills_band = true;
                    sc.det.offset_hz = J(rng) * 1e3;
                    sc.det.bw_hz = 0.98 * 2.0 * CAP_HALF;
                } else {
                    const double trim = 0.01 * (b - a), jit = std::min(10e3, 0.05 * (b - a));
                    const double lo = a + trim + jit * J(rng), hi = b - trim + jit * J(rng);
                    sc.det.offset_hz = 0.5 * (lo + hi) - c;
                    sc.det.bw_hz = hi - lo;
                }
                sc.det.snr_db = 12.0f;
                sc.det.duty = 1.0f;
                sc.det.view = 3;
                res.push_back(sc);
            }
            trk.update(res, c, double(l));
        }
        double blo = 0, bhi = 0;
        ops.bounds(f0, WSTEP, h, start, stop, blo, bhi);
        for (const sigclass::Track& k : trk.tracks()) {
            double qlo = 0, qhi = 0;
            const bool fill = ops.band(k.lo_hz, k.hi_hz, k.fills_band, start, stop, blo, bhi, qlo, qhi);
            if (!ops.owns(k.centre_hz, k.lo_hz, k.hi_hz, fill, start, stop, blo, bhi)) continue;
            WT q;
            q.hop = q.tuner = h;
            q.id = 1000 * h + k.id;
            q.band_lo = blo;
            q.band_hi = bhi;
            q.fill = fill;
            q.lo = qlo;
            q.hi = qhi;
            const double u = U(rng);
            q.cls = std::min(qhi, bhi) - std::max(qlo, blo) < 0.25 * (bhi - blo) ? "unk" : u < 0.7 ? "dvbt" : u < 0.9 ? "lte" : "unk";
            q.name = q.cls;
            q.hz = 0.5 * (q.lo + q.hi);
            q.bw = q.hi - q.lo;
            q.p = float(0.3 + 0.7 * U(rng));
            q.snr = k.snr_db;
            q.hits = k.hits;
            pub.push_back(q);
        }
    }
    ops.merge(pub, 1000.0);
    return pub;
}
// one signal: its track(s) checked; expect_n 0: the random claim (one track where >= 100 kHz is in the range)
std::string check_tracker_merge(const PubOps& ops, double start, double stop, double A, double B, std::mt19937_64& rng, bool* counted,
                                int expect_n = 0, double tol_dir = 25e3) {
    const std::vector<WT> pub = sim_publish(ops, start, stop, {{A, B}}, rng);
    const double a1 = std::max(A, start), b1 = std::min(B, stop);
    char buf[240];
    double tol_in = 210e3, tol_out = 15e3;
    if (expect_n > 0) {
        tol_in = std::max(tol_dir, 25e3);
        tol_out = 25e3;
    } else if (b1 - a1 < 100e3) {
        return "";
    }
    if (counted) *counted = true;
    const int want = expect_n > 0 ? expect_n : 1;
    if (int(pub.size()) != want) {
        std::snprintf(buf, sizeof buf, "%zu tracks for one signal %.4f - %.4f MHz (range %.4f - %.4f), %d expected", pub.size(), A / 1e6, B / 1e6,
                      start / 1e6, stop / 1e6, want);
        return buf;
    }
    if (want > 1) return "";
    const WT& m = pub[0];
    if (m.lo < start || m.hi > stop) {
        std::snprintf(buf, sizeof buf, "outside the range: %.4f - %.4f MHz (range %.4f - %.4f)", m.lo / 1e6, m.hi / 1e6, start / 1e6, stop / 1e6);
        return buf;
    }
    if (m.lo < a1 - tol_out || m.lo > a1 + tol_in || m.hi > b1 + tol_out || m.hi < b1 - tol_in) {
        std::snprintf(buf, sizeof buf, "band %.4f - %.4f MHz for %.4f - %.4f (range %.4f - %.4f)", m.lo / 1e6, m.hi / 1e6, a1 / 1e6, b1 / 1e6,
                      start / 1e6, stop / 1e6);
        return buf;
    }
    return "";
}
// two signals with a gap: two tracks, each over its own signal
std::string check_two(const PubOps& ops, double start, double stop, Sig x, Sig y, std::mt19937_64& rng, bool* counted) {
    const double xa = std::max(x.A, start), xb = std::min(x.B, stop), ya = std::max(y.A, start), yb = std::min(y.B, stop);
    if (xb - xa < 200e3 || yb - ya < 200e3) return "";
    if (counted) *counted = true;
    const std::vector<WT> pub = sim_publish(ops, start, stop, {x, y}, rng);
    char buf[240];
    if (pub.size() != 2) {
        std::snprintf(buf, sizeof buf, "%zu tracks for two signals %.4f - %.4f and %.4f - %.4f MHz (range %.4f - %.4f)", pub.size(), x.A / 1e6,
                      x.B / 1e6, y.A / 1e6, y.B / 1e6, start / 1e6, stop / 1e6);
        return buf;
    }
    return "";
}

void run_merge_tracker(int rounds, uint64_t seed) {
    PubOps real, core_only, no_range, no_clamp, by_centre, past_fill_only, all_clamped, no_pieces, no_strad, dedupe_first;
    core_only.band = [](double klo, double khi, bool f, double a, double b, double blo, double bhi, double& lo, double& hi) {
        R::sweep_hop_band(klo, khi, false, a, b, blo, bhi, lo, hi);
        return f;
    };
    no_range.bounds = [](double f0, double st, int h, double, double, double& lo, double& hi) {
        R::sweep_hop_bounds(f0, st, h, -1e300, 1e300, lo, hi);
    };
    no_clamp.band = [](double klo, double khi, bool f, double a, double b, double blo, double bhi, double& lo, double& hi) {
        const bool r = R::sweep_hop_band(klo, khi, f, a, b, blo, bhi, lo, hi);
        lo = klo, hi = khi;
        return r;
    };
    by_centre.owns = [](double c, double, double, bool, double, double, double blo, double bhi) { return c >= blo && c < bhi; };
    past_fill_only.owns = [](double c, double lo, double hi, bool f, double a, double b, double blo, double bhi) {   // (before)
        return (c >= blo && c < bhi) || (f && R::sweep_hop_owns(c, lo, hi, f, a, b, blo, bhi));
    };
    all_clamped.band = [](double klo, double khi, bool f, double a, double b, double blo, double bhi, double& lo, double& hi) {
        const bool r = R::sweep_hop_band(klo, khi, f, a, b, blo, bhi, lo, hi);
        lo = std::clamp(klo, blo, bhi), hi = std::clamp(khi, blo, bhi);
        return r;
    };
    no_pieces.merge = [](std::vector<WT>& v, double t) {   // pieces left out of the merge
        std::vector<WT> sl, rest;
        const Roles r = ref_roles(v, t, R::SWEEP_STRADDLE_HZ);
        for (size_t i = 0; i < v.size(); i++) (r.into[i] >= 0 ? sl : rest).push_back(v[i]);
        R::merge_wide(rest, t);
        rest.insert(rest.end(), sl.begin(), sl.end());
        R::drop_overlap_duplicates(rest);
        v = rest;
    };
    no_strad.merge = [](std::vector<WT>& v, double t) {
        R::merge_wide(v, t, 1e18);
        R::drop_overlap_duplicates(v);
    };
    dedupe_first.merge = [](std::vector<WT>& v, double t) {   // the order before (INV-K's dedupe, then R10)
        R::drop_overlap_duplicates(v);
        R::merge_wide(v, t);
    };
    const std::vector<std::pair<const char*, PubOps>> cases = {
        {"R10 on the tracker's tracks: one per signal, any grid", real},
        {"mutant: R10 band-filling from the core only", core_only},
        {"mutant: R8 the hop's band not limited to the range", no_range},
        {"mutant: R8 band-filling lo / hi not limited to the hop", no_clamp},
        {"mutant: R8 a track owned by its centre alone", by_centre},
        {"mutant: R8 past the range only band-filling ones", past_fill_only},
        {"mutant: R10 every track limited to its hop (not D2)", all_clamped},
        {"mutant: R10(2) pieces not absorbed", no_pieces},
        {"mutant: R10(3) no straddlers", no_strad},
        {"mutant: R10 INV-K's dedupe before the merge", dedupe_first},
    };
    struct D {
        double start, stop, A, B;
        int n;
        double tol = 210e3;   // (inward; 25 kHz where no edge can fall on an unowned piece)
    };
    // directed: the rig's 8 MHz band (442 - 450 MHz in 430 - 452), a band over the range's start, one over its
    // top (a range not on the hop grid), a 3.4 MHz band with one hop >= 90 % covered and no core fill, the rig's
    // 7.61 MHz OFDM on worker R's grid (452 - 464) and on the orchestrator's (430 - 464), the rig's 1.536 MHz
    // OFDM at 482 MHz (one hop's track, its top past the hop's edge: D2), a DAB 0.3 MHz above a hop edge (the
    // straddlers whose views INV-K's same_signal also pairs: E - 0.468 .. E + 1.068 MHz), two narrow signals
    // either side of an edge (two); then the grid table's signals - 1.536, 5, 7.61 and 10 MHz around 458 MHz -
    // under sweeps from 430 MHz + k x 239 kHz (k 0 - 7) to 470 MHz: one track each
    std::vector<D> dir = {{430e6, 452e6, 442e6, 450e6, 1},
                          {430e6, 452e6, 425e6, 436e6, 1},
                          {430e6, 441e6, 436e6, 446e6, 1},
                          {430e6, 441e6, 440.5e6, 446e6, 1},   // (500 kHz in the range, its end hop's piece centred past it)
                          {430e6, 440e6, 434e6, 446e6, 1},
                          {430e6, 452e6, 430e6 + 3 * WSTEP + 0.1e6, 430e6 + 3 * WSTEP + 3.5e6, 1},
                          {452e6, 464e6, 454.195e6, 461.805e6, 1},
                          {430e6, 464e6, 454.195e6, 461.805e6, 1},
                          {452e6, 490e6, 481.232e6, 482.768e6, 1, 25e3},
                          {430e6, 452e6, 430e6 + 5 * WSTEP + 0.3e6 - 0.768e6, 430e6 + 5 * WSTEP + 0.3e6 + 0.768e6, 1, 25e3}};
    for (int k = 0; k < 8; k++)
        for (double w : {1.536e6, 5e6, 7.61e6, 10e6}) dir.push_back({430e6 + k * 239e3, 470e6, 458e6 - 0.5 * w, 458e6 + 0.5 * w, 1});
    const double E = 430e6 + 6 * WSTEP;
    for (size_t c = 0; c < cases.size(); c++) {
        int db = 0, rb = 0, nr = 0, nd = 0;
        std::string first;
        std::mt19937_64 drng(11);
        for (const D& d : dir) {
            bool cnt = false;
            const std::string e = check_tracker_merge(cases[c].second, d.start, d.stop, d.A, d.B, drng, &cnt, d.n, d.tol);
            nd++;
            if ((!e.empty() || !cnt) && !db++ && first.empty()) first = e.empty() ? "a directed case not counted" : e;
        }
        {   // two narrow signals either side of an edge (80 kHz each, a 40 kHz gap at the edge): two
            const std::vector<WT> p2 = sim_publish(cases[c].second, 430e6, 452e6, {{E - 100e3, E - 20e3}, {E + 20e3, E + 100e3}}, drng);
            nd++;
            if (p2.size() != 2 && !db++ && first.empty()) first = std::to_string(p2.size()) + " tracks for two narrow signals beside an edge";
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int tries = std::max(50, rounds / 400);
        for (int i = 0; i < tries; i++) {
            const double start = 100e6 + std::floor(U(rng) * 1e6) * 1e3;
            const double stop = start + 4e6 + U(rng) * 30e6;
            // widths 100 kHz - 16 MHz, log-uniform (as many narrow straddlers as wide groups)
            const double w = 100e3 * std::pow(160.0, U(rng));
            const double A = start - 6e6 + U(rng) * (stop - start + 6e6);
            bool cnt = false;
            const std::string e = check_tracker_merge(cases[c].second, start, stop, A, A + w, rng, &cnt);
            nr += cnt ? 1 : 0;
            if (!e.empty() && !rb++ && first.empty()) first = e;
            // two signals, a gap of 60 kHz - 1 MHz
            const double w2 = 100e3 * std::pow(160.0, U(rng)), gap = 60e3 + U(rng) * 940e3;
            cnt = false;
            const std::string e2 = check_two(cases[c].second, start, stop, {A, A + w}, {A + w + gap, A + w + gap + w2}, rng, &cnt);
            nr += cnt ? 1 : 0;
            if (!e2.empty() && !rb++ && first.empty()) first = e2;
        }
        report(cases[c].first, c > 0, db, nd, rb, nr, first);
    }
}

// R11: cap_tracks
void run_cap(int rounds, uint64_t seed) {
    using CapFn = std::function<std::vector<size_t>(const std::vector<uint8_t>&, const std::vector<double>&, const std::vector<double>&,
                                                    const std::vector<size_t>&, size_t, size_t)>;
    const CapFn skip_big = [](const std::vector<uint8_t>& v, const std::vector<double>& s, const std::vector<double>& hz,
                              const std::vector<size_t>& b, size_t mn, size_t mb) {   // a track too big is skipped, the next taken
        std::vector<size_t> all = R::cap_tracks(v, s, hz, b, v.size(), SIZE_MAX), out;
        size_t used = 0;
        for (size_t i : all)
            if (out.size() < mn && used + b[i] <= mb) used += b[i], out.push_back(i);
        return out;
    };
    const CapFn view_ignored = [](const std::vector<uint8_t>& v, const std::vector<double>& s, const std::vector<double>& hz,
                                  const std::vector<size_t>& b, size_t mn, size_t mb) {
        return R::cap_tracks(std::vector<uint8_t>(v.size(), 0), s, hz, b, mn, mb);
    };
    const CapFn none = [](const std::vector<uint8_t>&, const std::vector<double>&, const std::vector<double>&, const std::vector<size_t>&,
                          size_t, size_t) { return std::vector<size_t>(); };   // (the review's C7: nothing sent)
    const CapFn one_short = [](const std::vector<uint8_t>& v, const std::vector<double>& s, const std::vector<double>& hz,
                               const std::vector<size_t>& b, size_t mn, size_t mb) {   // (C7: stops one track early)
        std::vector<size_t> out = R::cap_tracks(v, s, hz, b, mn, mb);
        if (!out.empty()) out.pop_back();
        return out;
    };
    const std::vector<std::pair<const char*, CapFn>> cases = {{"R11 cap_tracks", R::cap_tracks},
                                                              {"mutant: R11 a too-big track skipped", skip_big},
                                                              {"mutant: R11 in view ignored", view_ignored},
                                                              {"mutant: R11 nothing sent", none},
                                                              {"mutant: R11 one track short", one_short}};
    const auto check = [](const CapFn& f, const std::vector<uint8_t>& v, const std::vector<double>& s, const std::vector<double>& hz,
                          const std::vector<size_t>& b, size_t mn, size_t mb) -> std::string {
        const std::vector<size_t> out = f(v, s, hz, b, mn, mb);
        if (out.size() > mn) return "more than the cap";
        size_t used = 0;
        for (size_t i : out) used += b[i];
        if (used > mb) return "over the byte limit";
        // the order: in view, the most recent, the lower frequency; out = a prefix of it
        std::vector<size_t> ord(v.size());
        for (size_t i = 0; i < ord.size(); i++) ord[i] = i;
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t c) {
            if (v[a] != v[c]) return v[a] > v[c];
            if (s[a] != s[c]) return s[a] > s[c];
            if (hz[a] != hz[c]) return hz[a] < hz[c];
            return a < c;
        });
        for (size_t k = 0; k < out.size(); k++)
            if (out[k] != ord[k]) return "not a prefix of the order";
        // the prefix is maximal (C7, 2026-12-06): it stops only at the cap, at the end, or where the next
        // track in the order would break the byte limit
        if (out.size() < mn && out.size() < ord.size() && used + b[ord[out.size()]] <= mb) return "stops early (the next track fits)";
        return "";
    };
    for (size_t c = 0; c < cases.size(); c++) {
        int db = 0, rb = 0;
        std::string first;
        {   // directed: 3 in view (old), 5 out of view (new); byte limit hit by a big track at place 4
            const std::vector<uint8_t> v = {0, 1, 0, 1, 0, 1, 0, 0};
            const std::vector<double> s = {9, 1, 8, 2, 7, 3, 6, 5}, hz = {1, 2, 3, 4, 5, 6, 7, 8};
            const std::vector<size_t> b = {300, 300, 300, 300, 900, 300, 300, 300};
            const std::string e = check(cases[c].second, v, s, hz, b, 7, 1800);
            if (!e.empty() && !db++) first = e;
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = rounds / 50;
        for (int i = 0; i < nr; i++) {
            const size_t n = size_t(U(rng) * 30);
            std::vector<uint8_t> v(n);
            std::vector<double> s(n), hz(n);
            std::vector<size_t> b(n);
            for (size_t k = 0; k < n; k++) {
                v[k] = U(rng) < 0.3;
                s[k] = std::floor(U(rng) * 10);
                hz[k] = std::floor(U(rng) * 5);
                b[k] = 200 + size_t(U(rng) * 400);
            }
            const std::string e = check(cases[c].second, v, s, hz, b, size_t(U(rng) * 20), size_t(U(rng) * 6000));
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        report(cases[c].first, c > 0, db, 1, rb, nr, first);
    }
}

// R5: the busy tests on simulated hops - complex white noise (and signals) through the sweep
// engine's own steps: Hann frames (50 % overlap where a hop gives fewer than 16), |X|^2 summed,
// the DC bins replaced by their neighbours' mean, the hop's centre U = N * 51 / 64 bins, the hop's
// noise mean from its 10th percentile (the engine's estimate), then hop_busy. The hop's response
// is not flat (what the rig showed after the engine's shape correction): a tilt of +-1.5 dB
// across the hop and a 0.5 dB ripple of three periods at a random phase, on noise and signals.
void fft_inplace(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = -2 * M_PI / double(len);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1);
            for (size_t j = 0; j < len / 2; j++) {
                const std::complex<double> u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}
enum SigKind { SIG_NONE, SIG_CARRIER15, SIG_FM12, SIG_FILL, SIG_SPREAD };
// R5's rates: hops per dwell, whatever the rounds, and the mutant's step. Measured (seed 12345, 6000 noise /
// 3000 signal hops a dwell; worker R3 2026-12-06): noise 0.8 - 6.7 % (the highest N 128 / 3 packets), every
// signal 98.1 - 100 % but the spread one at N 16384 / 1 packet, 95.0 %. At 2000 / 1000 hops the nearest
// rate is ~6 sd inside its bound (noise 6.7 +- 0.56 % against 10 %, spread 95.0 +- 0.69 % against 90 %),
// a chance under 1e-8 a dwell, and every threshold 0.1 dB lower takes N 128 / 3 and N 4096 / 3 to ~14 % of noise
// hops, ~5 sd over the 10 % (the mutant). (-D..._SET: the probes' builds)
#ifndef BUSY_NOISE_HOPS_SET
constexpr int BUSY_NOISE_HOPS = 2000;
#else
constexpr int BUSY_NOISE_HOPS = BUSY_NOISE_HOPS_SET;
#endif
#ifndef BUSY_SIGNAL_HOPS_SET
constexpr int BUSY_SIGNAL_HOPS = 1000;
#else
constexpr int BUSY_SIGNAL_HOPS = BUSY_SIGNAL_HOPS_SET;
#endif
#ifndef BUSY_LOWER_DB_SET
constexpr double BUSY_LOWER_DB = 0.1;
#else
constexpr double BUSY_LOWER_DB = BUSY_LOWER_DB_SET;
#endif
// one hop: returns hop_busy's bits; thr made by `thr_for`
int sim_hop(std::mt19937_64& rng, int N, int packets, SigKind sig, const std::function<R::BusyThresholds(int, bool, int, double)>& thr_for) {
    const int64_t S = int64_t(packets) * 16384;
    const bool ov = S / N < 16;
    const int K = ov ? int(2 * S / N - 1) : int(S / N);
    std::normal_distribution<double> g(0.0, std::sqrt(0.5));
    std::uniform_real_distribution<double> U(0.0, 1.0);
    std::vector<std::complex<double>> x(static_cast<size_t>(S));
    for (auto& v : x) v = {g(rng), g(rng)};   // unit power per sample
    const double fs = 2.4e6;
    if (sig == SIG_CARRIER15) {   // 15 dB over the per-bin noise (bin noise = 3N/8 of a Hann frame; a tone A gives (A N / 2)^2)
        const double A = std::sqrt(std::pow(10.0, 1.5) * 3.0 / (2.0 * N));
        const double f = (U(rng) - 0.5) * 0.6 * fs, ph = U(rng) * 2 * M_PI;
        for (int64_t i = 0; i < S; i++) x[size_t(i)] += std::polar(A, ph + 2 * M_PI * f * double(i) / fs);
    } else if (sig == SIG_FM12) {   // FM, 12.5 kHz channel, 12 dB over the noise in 12.5 kHz; random audio (3 kHz), 2.5 kHz peak-ish deviation
        const double P = std::pow(10.0, 1.2) * 12500.0 / fs, A = std::sqrt(P);
        const double fc = (U(rng) - 0.5) * 0.6 * fs;
        double ph = 0, a1 = 0, a2 = 0;
        const double k = 2 * M_PI * 3000.0 / fs;
        for (int64_t i = 0; i < S; i++) {
            a1 += k * (g(rng) * 3.0 - a1);
            a2 += k * (a1 - a2);
            const double dev = std::clamp(a2 * 15000.0, -2500.0, 2500.0);
            ph += 2 * M_PI * (fc + dev) / fs;
            x[size_t(i)] += std::polar(A, ph);
        }
    } else if (sig == SIG_FILL) {   // noise 15 dB over the floor filling the band (a DVB-T in the hop)
        const double a = std::sqrt(std::pow(10.0, 1.5));
        for (auto& v : x) v += std::complex<double>(g(rng) * a, g(rng) * a);
    } else if (sig == SIG_SPREAD) {
        // flat noise 12.5 kHz wide, its density 3 dB over the noise's (a digital channel): below test
        // (1)'s threshold in most bins at a few frames, what test (2) is for. Made in the frequency
        // domain over the next power of two (periodic there; the first S samples taken)
        size_t P2 = 1;
        while (P2 < size_t(S)) P2 <<= 1;
        const double nb_f = 12500.0 / (fs / double(P2));
        const int nb = std::max(1, int(std::lround(nb_f)));
        const double fc = (U(rng) - 0.5) * 0.6 * fs;
        const long kc = std::lround(fc / (fs / double(P2)));
        const double sig2 = std::pow(10.0, 0.3) * 12500.0 / fs / nb;   // per frequency line (sum = the band's power)
        std::normal_distribution<double> gs(0.0, std::sqrt(0.5 * sig2));
        std::vector<std::complex<double>> X(P2, 0.0);
        for (int k = 0; k < nb; k++) {
            const long b = kc - nb / 2 + k;
            X[size_t((b % long(P2) + long(P2)) % long(P2))] = {gs(rng), gs(rng)};
        }
        for (auto& v : X) v = std::conj(v);   // (the inverse transform by the forward one: conj, fft, conj)
        fft_inplace(X);
        for (int64_t i = 0; i < S; i++) x[size_t(i)] += std::conj(X[size_t(i)]);
    }
    std::vector<double> pw(size_t(N), 0.0), win(static_cast<size_t>(N));
    for (int i = 0; i < N; i++) win[size_t(i)] = 0.5 - 0.5 * std::cos(2 * M_PI * i / N);
    std::vector<std::complex<double>> fr(static_cast<size_t>(N));
    const int64_t hopn = ov ? N / 2 : N;
    for (int f = 0; f < K; f++) {
        for (int i = 0; i < N; i++) fr[size_t(i)] = x[size_t(f * hopn + i)] * win[size_t(i)];
        fft_inplace(fr);
        for (int j = 0; j < N; j++) pw[size_t((j + N / 2) % N)] += std::norm(fr[size_t(j)]);
    }
    const int c = N / 2;
    if (N >= 8) pw[size_t(c - 1)] = pw[size_t(c)] = pw[size_t(c + 1)] = 0.5 * (pw[size_t(c - 2)] + pw[size_t(c + 2)]);
    const int Uc = N * 51 / 64, k0 = (N - Uc) / 2;
    {
        const double ph = U(rng) * 2 * M_PI;
        for (int i = 0; i < N; i++) {
            const double u = double(i) / N;
            pw[size_t(i)] *= std::pow(10.0, 0.1 * (1.5 * (1.0 - 2.0 * u) + 0.5 * std::sin(2 * M_PI * 3.0 * u + ph)));
        }
    }
    std::vector<double> lin(static_cast<size_t>(Uc));
    for (int i = 0; i < Uc; i++) lin[size_t(i)] = pw[size_t(k0 + i)] / K;
    std::vector<double> tmp = lin;
    const size_t q = std::min(size_t(Uc - 1), size_t(0.1 * Uc));
    std::nth_element(tmp.begin(), tmp.begin() + long(q), tmp.end());
    const double p10 = tmp[q];
    const double mean_est = p10 * K / R::gamma_upper_inv(K, 0.9);
    const double true_mean = 3.0 * N / 8.0;   // the noise's per-bin mean (unit noise, Hann)
    std::vector<float> xs(static_cast<size_t>(Uc));
    for (int i = 0; i < Uc; i++) xs[size_t(i)] = float(lin[size_t(i)] / mean_est);
    const R::BusyThresholds t = thr_for(K, ov, Uc, fs / N);
    static thread_local R::BusyScratch sc;
    return R::hop_busy(xs.data(), Uc, t, 10.0 * std::log10(mean_est / true_mean), sc);
}

void run_busy(int rounds, uint64_t seed, FILE* table) {
    const auto real = [](int K, bool ov, int U, double bin) { return R::busy_thresholds(K, ov, U, bin); };
    const auto per_bin = [](int K, bool ov, int U, double bin) {   // the per-bin rate, not the hop's maximum
        R::BusyThresholds t = R::busy_thresholds(K, ov, 1, bin);
        t.bins = U;
        return t;
    };
    const auto no_window = [](int K, bool ov, int U, double bin) {
        R::BusyThresholds t = R::busy_thresholds(K, ov, U, bin);
        t.w = 0;
        return t;
    };
    const auto one_mean = [](int K, bool ov, int U, double bin) {   // one noise mean for the whole hop
        R::BusyThresholds t = R::busy_thresholds(K, ov, U, bin);
        t.wb = U;
        return t;
    };
    const auto no_floor = [](int K, bool ov, int U, double bin) {
        R::BusyThresholds t = R::busy_thresholds(K, ov, U, bin);
        t.t_floor_db = 1e9;
        return t;
    };
    const auto lower = [](int K, bool ov, int U, double bin) {   // every threshold one step (BUSY_LOWER_DB) lower
        R::BusyThresholds t = R::busy_thresholds(K, ov, U, bin);
        const double s = std::pow(10.0, -BUSY_LOWER_DB / 10.0);
        t.t_bin *= s;
        t.t_win *= s;
        t.t_floor_db -= BUSY_LOWER_DB;
        return t;
    };
    struct Cfg {
        int N, packets;
    };
    // N 128 / 4096 / 16384 at 5 ms (1 packet) and 20 ms (3 packets); 65536 needs >= 21 ms (4 packets)
    const std::vector<Cfg> cfg = {{128, 1}, {128, 3}, {4096, 1}, {4096, 3}, {16384, 1}, {16384, 3}, {65536, 4}};
    // (the last field: the noise check over BUSY_NOISE_HOPS hops - the real thresholds and the mutant that must
    // fail by it alone; the other mutants fail by far on `trials`)
    const std::vector<std::tuple<const char*, std::function<R::BusyThresholds(int, bool, int, double)>, bool, bool>> cases = {
        {"R5 busy: noise < 10 %, signals > 90 %", real, false, true},
        {"mutant: R5 the per-bin rate", per_bin, true, false},
        {"mutant: R5 no window test", no_window, true, false},
        {"mutant: R5 no floor test", no_floor, true, false},
        {"mutant: R5 one noise mean per hop", one_mean, true, false},
        {"mutant: R5 the thresholds one step lower", lower, true, true},
    };
    const int trials = std::max(60, std::min(400, rounds / 500));
    for (size_t ci = 0; ci < cases.size(); ci++) {
        const auto& [name, thr, mutant, noise_full] = cases[ci];
        int db = 0, dn = 0;
        std::string first, worst_line, per_dwell;
        double worst_z = 1e9;
        // the hops, in parallel: per dwell and kind in chunks of BUSY_CHUNK hops, each with its own generator
        // (seeded by the seed, the dwell, the kind and the chunk: the counts do not depend on the threads). The
        // full cases' counts are fixed, whatever `rounds` is (BUSY_NOISE_HOPS, BUSY_SIGNAL_HOPS) - 60 hops flaked:
        // 6 of 60 noise hops at a true rate of ~7 % is 1 in 5, 27 of 30 carriers at N 65536 likewise
        struct Cnt {
            int hops = 0, n = 0, bits[3] = {0, 0, 0};
        };
        const auto run_hops = [&thr](uint64_t s, int N, int packets, SigKind k, int hops) {
            std::mt19937_64 rng(s);
            Cnt r;
            r.hops = hops;
            for (int i = 0; i < hops; i++) {
                const int b = sim_hop(rng, N, packets, k, thr);
                r.n += b != 0;
                for (int j = 0; j < 3; j++) r.bits[j] += (b >> j) & 1;
            }
            return r;
        };
        constexpr int BUSY_CHUNK = 125;
        struct Task {
            size_t ic;
            int k;
            uint64_t s;
            int hops;
            Cnt r;
        };
        std::vector<Task> tasks;
        for (size_t ic = 0; ic < cfg.size(); ic++) {
            const Cfg c = cfg[ic];
            const int tr = c.N >= 16384 ? trials / 2 : trials;
            const uint64_t base = seed + uint64_t(c.N) * 7 + uint64_t(c.packets);
            for (int k = SIG_NONE; k <= SIG_SPREAD; k++) {
                const int hops = !noise_full ? tr : k == SIG_NONE ? BUSY_NOISE_HOPS : BUSY_SIGNAL_HOPS;
                for (int done = 0, j = 0; done < hops; done += BUSY_CHUNK, j++)
                    tasks.push_back({ic, k, (base * 131 + uint64_t(k)) * 4099 + uint64_t(j), std::min(BUSY_CHUNK, hops - done), {}});
            }
        }
        {   // a pool of the machine's threads takes the tasks in turn
            std::atomic<size_t> next{0};
            const unsigned nt = std::max(1u, std::min(std::thread::hardware_concurrency(), unsigned(tasks.size())));
            std::vector<std::thread> pool;
            for (unsigned i = 0; i < nt; i++)
                pool.emplace_back([&] {
                    for (size_t t; (t = next.fetch_add(1)) < tasks.size();)
                        tasks[t].r = run_hops(tasks[t].s, cfg[tasks[t].ic].N, cfg[tasks[t].ic].packets, SigKind(tasks[t].k), tasks[t].hops);
                });
            for (std::thread& th : pool) th.join();
        }
        for (size_t ic = 0; ic < cfg.size(); ic++) {
            const Cfg c = cfg[ic];
            Cnt cnt[5];   // by SigKind
            for (const Task& tk : tasks) {
                if (tk.ic != ic) continue;
                const Cnt& r = tk.r;
                Cnt& to = cnt[tk.k];
                to.hops += r.hops;
                to.n += r.n;
                for (int b = 0; b < 3; b++) to.bits[b] += r.bits[b];
            }
            const Cnt &noise = cnt[SIG_NONE], *sig = cnt + 1;
            const int tr = sig[0].hops, nn = noise.hops, n_noise = noise.n, n_car = sig[0].n, n_fm = sig[1].n, n_fill = sig[2].n,
                      n_spr = sig[3].n;
            const int *bits_noise = noise.bits, *bits_car = sig[0].bits, *bits_fm = sig[1].bits, *bits_fill = sig[2].bits,
                      *bits_spr = sig[3].bits;
            const double fn = double(n_noise) / nn, fc = double(n_car) / tr, ff = double(n_fm) / tr, fl = double(n_fill) / tr,
                         fs2 = double(n_spr) / tr;
            // noise: the contract's < 10 % over BUSY_NOISE_HOPS hops (the thresholds aim at 1 / 20; the margin
            // in the measured rate's standard deviations is printed); signals: > 90 % (the spread signal - test
            // (2)'s case - where the real thresholds have a window test: at N 128 a 12.5 kHz channel is inside
            // one 18.75 kHz bin, test (1)'s)
            const double noise_max = 0.10;
            const int Kc = c.packets * 16384 / c.N < 16 ? int(2 * c.packets * 16384 / c.N - 1) : c.packets * 16384 / c.N;
            const bool has_win = real(Kc, c.packets * 16384 / c.N < 16, c.N * 51 / 64, 2.4e6 / c.N).w >= 2;
            if (noise_full) {
                char b[160];
                std::snprintf(b, sizeof b, "\n       %5d/%d noise %5.2f (b/w/f %d/%d/%d) carrier %6.2f fm %6.2f fill %6.2f spread %6.2f%s", c.N,
                              c.packets, 100.0 * fn, bits_noise[0], bits_noise[1], bits_noise[2], 100.0 * fc, 100.0 * ff, 100.0 * fl, 100.0 * fs2,
                              has_win ? "" : " (spread not checked)");
                per_dwell += b;
                // the margins in the measured rates' standard deviations: noise under 10 %, each signal over 90 %
                const auto margin = [&](const char* what, double f, int n, double bound, bool under) {
                    const double sd = std::sqrt(std::max(f * (1.0 - f), 1e-12) / n), z = (under ? bound - f : f - bound) / sd;
                    if (z >= worst_z) return;
                    worst_z = z;
                    char w[200];
                    std::snprintf(w, sizeof w, "N %d / %d packets %s: %.2f %% +- %.2f %% of %d hops, the bound %.0f %% %.1f sd %s", c.N, c.packets,
                                  what, 100.0 * f, 100.0 * sd, n, 100.0 * bound, std::fabs(z), z > 0 ? "away (inside)" : "OUTSIDE");
                    worst_line = w;
                };
                margin("noise", fn, nn, noise_max, true);
                margin("carrier", fc, tr, 0.90, false);
                margin("fm", ff, tr, 0.90, false);
                margin("fill", fl, tr, 0.90, false);
                if (has_win) margin("spread", fs2, tr, 0.90, false);
            }
            const bool bad = fn >= noise_max || fc <= 0.90 || ff <= 0.90 || fl <= 0.90 || (has_win && fs2 <= 0.90);
            dn++;
            if (bad && !db++) {
                char b[240];
                std::snprintf(b, sizeof b, "N %d, %d packets: noise %.3f (max %.3f, %d hops) carrier %.3f fm %.3f fill %.3f spread %.3f", c.N,
                              c.packets, fn, noise_max, nn, fc, ff, fl, fs2);
                first = b;
            }
            if (table && ci == 0) {
                const R::BusyThresholds t = real(c.packets * 16384 / c.N < 16 ? int(2 * c.packets * 16384 / c.N - 1) : c.packets * 16384 / c.N,
                                                 c.packets * 16384 / c.N < 16, c.N * 51 / 64, 2.4e6 / c.N);
                std::fprintf(table,
                             "N %6d packets %d frames %4d m_eff %7.2f U %6d | t_bin %6.2f w %3d windows %5d t_win %5.2f t_floor %5.2f dB | %d hops each: "
                             "noise %.3f (bin/win/floor %d/%d/%d)  carrier+15 %.3f (%d/%d/%d)  fm 12 dB %.3f (%d/%d/%d)  fill +15 %.3f (%d/%d/%d)"
                             "  spread 12.5k +3 %.3f (%d/%d/%d) | wb %d sigma_mean %.4f | noise over %d hops\n",
                             c.N, c.packets, t.frames, t.m_eff, t.bins, t.t_bin, t.w, t.windows, t.t_win, t.t_floor_db, tr, fn, bits_noise[0],
                             bits_noise[1], bits_noise[2], fc, bits_car[0], bits_car[1], bits_car[2], ff, bits_fm[0], bits_fm[1], bits_fm[2], fl,
                             bits_fill[0], bits_fill[1], bits_fill[2], fs2, bits_spr[0], bits_spr[1], bits_spr[2], t.wb, t.sigma_mean, nn);
            }
        }
        report(name, mutant, db, dn, 0, 0, first);
        if (noise_full)
            std::printf("     R5 %% flagged per dwell (N/packets; noise flagged by bin / window / floor):%s\n     R5 the rate nearest its bound: %s\n",
                        per_dwell.c_str(), worst_line.c_str());
    }
}

// --- the look's end and the pace after it (R2b, R12b, R1b; 2026-12-06, worker R4 after the independent review) ---
// A model of the sweep branch's look against a model heimdall, one step per 8091 packet (16384 samples =
// 6.83 ms). heimdall: R rounds of K tuners (hop of tuner k in round r: k R + r), each visit `ov` settling
// packets then hop_packets valid ones (max(P, hop_packets) when a request is attached - attached at the
// visit's first packet or, arriving inside a running visit of its round, at once; counted from the visit's
// clear), a request at a time, ended done / by a cancel (the visit ends at once) / dropped by a plan change,
// a mode change or a restart. One tuner may fail on one round (frequency 0: never on its hop - A1). The
// receiver: the tap counts a tuner's run of packets on its hop seen after its arming (the pipe's latency Lp),
// commands reach heimdall after Lc, heimdall's replies and its 2 Hz status come back after Lc, in order. It
// does what sweep_step does: R4 (choose_round), R6 (next_hold_ms over hold_span), the request's packets
// (look_request_packets), the wait ended by look_end, look_after's cancel / analysis / count, R12's misses,
// R3 when paused. Random events: Signal ID off / on, pause / resume, a mode change away and back, a dwell
// change (a plan change), heimdall restarted (2 s without data or status), a noise packet, a layout change,
// a refusal.
// Invariants checked:
//  I1 heimdall holds no request of ours longer than Lc + 1 packets after the receiver stopped waiting (its
//     cancel's way), none outside sweep mode, none with Signal ID off;
//  I2 heimdall's holds (attach to end) start no closer than held / 0.15 apart, less the pipeline's latency the
//     receiver cannot see ((Lp + Lc + 1) packets: the tap sees a hold's first packet Lp after heimdall attached
//     it, heimdall sees the cancel Lc after it was sent) - in every state;
//  I3 with a failing tuner every round is looked at within 4 R holds (R4's P1), and the failing round's
//     other hops are analysed;
//  I4 a look counts as a miss only when no waited tuner could deliver (all failing, heimdall down, a
//     refusal), so the park "no data from the receiver" comes only then;
//  B1 (R2b) a held look whose tuners all deliver and that nothing disturbs ends with every snapshot full;
//  C3 a look counts as a first look only when one of its hops had no look since the restart.
struct LkOpt {
    bool reask_same = false;        // mutant (A1): a timeout asks for the same round again at once; a look ends only when all are full
    bool miss_any = false;          // mutant: a miss when ANY tuner's snapshot is missing
    bool no_cancel_fault = false;   // mutant (C1): noise / layout end the look without a cancel
    bool const_hold = false;        // mutant: R6 from the snapshot's 519 ms, not the time really held
    bool unseen_from_ask = false;   // mutant: a hold the tap did not see starts at the ask, held the minimum
    bool packets_no_dwell = false;  // mutant (B1): P = the snapshot's packets only
    bool resume_kept = false;       // mutant (C2): a paused capture runs on after the resume
    bool paused_first = false;      // mutant (C3): every paused capture is a first look
    bool gone_at_once = false;      // mutant: heimdall's "over" ends the look at once (the last packets still in the pipeline)
};
constexpr double LK_TICK_MS = 16384.0 * 1000.0 / 2.4e6;
constexpr int LK_NEED = 74;   // packets of a snapshot (1.2 M samples)
int64_t lk_ms(int64_t ticks) { return static_cast<int64_t>(std::llround(double(ticks) * LK_TICK_MS)); }
int64_t lk_ticks(int64_t ms) { return static_cast<int64_t>(std::ceil(double(ms) / LK_TICK_MS)); }

std::string look_sim(uint64_t seed, int Rn, int K, int hp0, int fail_k, int fail_r, int Lc, int Lp, bool events, int64_t T, const LkOpt& o,
                     int* n_holds = nullptr) {
    if (n_holds) *n_holds = 0;
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const int H = Rn * K, ov = 1;
    int hp = hp0;
    std::vector<std::vector<int>> rounds(static_cast<size_t>(Rn));
    for (int r = 0; r < Rn; r++)
        for (int k = 0; k < K; k++) rounds[size_t(r)].push_back(k * Rn + r);
    // heimdall
    int cur = 0, vpos = 0, vvalid = 0;
    bool h_paused = false, h_mode = true;
    int64_t down_until = -1;
    struct Req {
        bool on = false;
        int round = 0, P = 0;
        int64_t id = 0;
    } req;
    int64_t att = 0, att_t = 0, ids = 0;
    bool released = false;
    struct Hold {
        int64_t s, e;
    };
    std::vector<Hold> holds;
    // the wire: commands to heimdall, lines to the receiver (arrival tick, kind, a, b)
    struct Msg {
        int64_t t;
        int kind, a, b;
    };
    std::vector<Msg> to_h, to_r;   // kind to_h: 0 ask (round a, P b), 1 cancel; to_r: 0 taken, 1 refused, 2 status (a = request stands)
    // the packets on their way to the tap: per tick, tuner k on hop (bit k) and that hop's round
    struct Pkt {
        int64_t t;
        uint32_t on;
        int round;
        bool paused, noise;
    };
    std::vector<Pkt> pipe;
    // the receiver
    bool enabled = true, r_mode = true, r_paused = false;
    bool waiting = false, r3 = false, paused0 = false;
    int w_round = 0, w_P = 0;
    int64_t ask_t = 0, deadline = 0, last_start = INT64_MIN, last_held = 519, last_end = -1000000, sw_holds = 0, seq = 0;
    int hm = 0;   // 0 none, 1 asked, 2 taken, 3 gone, 4 refused
    int64_t gone_t = 0;
    std::vector<int> run(size_t(K), 0), cur_hop(size_t(K), -1);
    std::vector<uint8_t> full(size_t(K), 0);
    std::vector<int64_t> run_t(size_t(K), -1);
    bool layout_ev = false, noise_seen = false, refuse_next = false, plan_ev = false;
    std::vector<R::SweepHop> hop(static_cast<size_t>(H));
    std::vector<uint8_t> first_done(size_t(H), 0);
    for (int h = 0; h < H; h++) hop[size_t(h)].hot = (h * 7 + int(seed % 5)) % 5 == 0;
    std::vector<int64_t> round_last(size_t(Rn), -1);
    std::vector<int> analysed(size_t(H), 0);
    int misses = 0;
    bool w_could = false, w_down = false, w_disturbed = false, w_first = false, w_first_ok = true;
    int64_t counted = 0;
    const auto fails = [&](int k, int r) { return k == fail_k && r == fail_r; };
    for (int64_t t = 0; t < T; t++) {
        // --- events
        if (events) {
            const double e = U(rng);
            if (e < 0.0004) {                       // Signal ID off / on
                enabled = !enabled;
                if (!enabled && waiting) {           // set_enabled(false): the capture and a request cancelled (in sweep mode)
                    waiting = false;
                    if (!r3 && r_mode) to_h.push_back({t + Lc, 1, 0, 0});
                    last_end = t;
                    const R::HoldSpan hs = R::hold_span(lk_ms(ask_t), lk_ms(t), -1, lk_ms(w_P), 519);
                    if (!r3) last_start = hs.start, last_held = hs.held;
                    if (!r3 && o.const_hold) last_held = 519;
                }
                if (enabled) std::fill(first_done.begin(), first_done.end(), 0);
            } else if (e < 0.0008) {                // pause / resume (SWEEP_RUN: a pause cancels first - on_sweep_run)
                r_paused = !r_paused;
                if (r_paused && waiting && !r3) to_h.push_back({t + Lc, 1, 0, 0});
                to_h.push_back({t + Lc, r_paused ? 2 : 3, 0, 0});
            } else if (e < 0.0010) {                // a mode change away and back (heimdall drops the request; nothing sent out of the mode)
                r_mode = !r_mode;
                if (!r_mode && waiting && !r3) to_h.push_back({t + Lc, 1, 0, 0});   // (before_mode_command: the cancel before the mode command)
                to_h.push_back({t + Lc, r_mode ? 4 : 5, 0, 0});
                if (r_mode) std::fill(first_done.begin(), first_done.end(), 0);
            } else if (e < 0.0012) {                // a dwell change: a plan change (heimdall drops the request; the receiver's
                hp = 1 + int(U(rng) * 20);          // plan moves first - the wait is abandoned, a cancel anyway)
                to_h.push_back({t + Lc, 6, hp, 0});
                plan_ev = true;
            } else if (e < 0.00125) {               // heimdall restarted: 2 s without data or status, the request gone
                down_until = t + lk_ticks(2000);
                req.on = false;
                if (att) holds.push_back({att_t, t}), att = 0;
            } else if (e < 0.0014) {
                noise_seen = true;                   // a noise packet reaches the tap
            } else if (e < 0.0015) {
                layout_ev = true;                    // the channel count changes in the stream
            } else if (e < 0.0017) {
                refuse_next = true;                  // heimdall refuses the next ask
            }
        }
        const bool up = t >= down_until;
        if (t == down_until) h_paused = r_paused, h_mode = r_mode;   // (back up: the receiver's settings replayed - run, mode)
        // --- heimdall: commands
        for (size_t i = 0; i < to_h.size();) {
            if (to_h[i].t > t) {
                i++;
                continue;
            }
            const Msg m = to_h[i];
            to_h.erase(to_h.begin() + long(i));
            if (!up) continue;
            if (m.kind == 0) {
                if (!h_mode || refuse_next) {
                    refuse_next = false;
                    to_r.push_back({t + Lc, 1, 0, 0});
                    continue;
                }
                if (att) holds.push_back({att_t, t}), att = 0, released = true;   // replaced: its dwell ends at once
                req = {true, m.a, m.b, ++ids};
                to_r.push_back({t + Lc, 0, 0, 0});
            } else if (m.kind == 1) {
                if (!h_mode) continue;                                       // (refused out of the mode: nothing changes)
                req.on = false;
                if (att) holds.push_back({att_t, t}), att = 0, released = true, vvalid = 1 << 20;   // the dwell ends at once
            } else if (m.kind == 2 || m.kind == 3) {
                h_paused = m.kind == 2;
                if (h_paused && att) holds.push_back({att_t, t}), att = 0;   // the dwell ends unserved, the request stands
            } else if (m.kind == 4 || m.kind == 5) {
                h_mode = m.kind == 4;
                req.on = false;
                if (att) holds.push_back({att_t, t}), att = 0;
                cur = 0, vpos = 0, vvalid = 0;
                w_down = true;   // (the tuners jumped: a look waiting now got no fair chance - the ground truth of I4)
            } else if (m.kind == 6) {
                req.on = false;
                if (att) holds.push_back({att_t, t}), att = 0;
                cur = 0, vpos = 0, vvalid = 0;
                w_down = true;
            }
        }
        // --- heimdall: this packet
        uint32_t on = 0;
        if (up && h_mode) {
            if (!h_paused && vpos == 0) released = false;
            const bool valid = h_paused || vpos >= ov;
            // (attached in the dwell - after the retune's settle and the flag's clear, as wait_dwell does)
            if (!h_paused && valid && req.on && !att && !released && req.round == cur) att = req.id, att_t = t;
            if (valid)
                for (int k = 0; k < K; k++)
                    if (!fails(k, cur)) on |= 1u << k;
            if (!h_paused) {
                vpos++;
                if (valid) vvalid++;
                const int want = att ? std::max(req.P, hp) : hp;
                if (vvalid >= want) {
                    if (att) {
                        holds.push_back({att_t, t + 1});
                        if (req.on && req.id == att) req.on = false;   // done
                        att = 0;
                    }
                    cur = (cur + 1) % Rn, vpos = 0, vvalid = 0;
                }
            }
            if (int64_t(t) % 73 == 0) to_r.push_back({t + Lc, 2, req.on ? 1 : 0, 0});
        }
        pipe.push_back({t + Lp, up && h_mode ? on : 0u, cur, h_paused, false});
        // I1: nothing of ours stands at heimdall once the receiver stopped waiting (its cancel's way apart)
        if (!waiting && (req.on || att) && t > last_end + Lc + 1) {
            char b[160];
            std::snprintf(b, sizeof b, "I1: a request stands at heimdall %.0f ms after the receiver stopped waiting", double(lk_ms(t - last_end)));
            return b;
        }
        // --- the receiver: lines from heimdall
        for (size_t i = 0; i < to_r.size();) {
            if (to_r[i].t > t) {
                i++;
                continue;
            }
            const Msg m = to_r[i];
            to_r.erase(to_r.begin() + long(i));
            if (m.kind == 0 && hm == 1) hm = 2;
            else if (m.kind == 1 && hm == 1) hm = 4;
            else if (m.kind == 2 && hm == 2 && m.a == 0) hm = 3, gone_t = t;
        }
        // --- the tap: the packets arriving now
        while (!pipe.empty() && pipe.front().t <= t) {
            const Pkt p = pipe.front();
            pipe.erase(pipe.begin());
            if (!waiting) continue;
            // (R3: data made after the ask came for a waited tuner while heimdall stood - or after the receiver resumed -, heimdall
            // not down nor jumped in the wait)
            if (r3 && p.on && !w_down && p.t - Lp >= ask_t && (p.paused || !r_paused)) w_could = true;
            for (int k = 0; k < K; k++) {
                if (full[size_t(k)]) continue;
                const int want_hop = r3 ? -1 : k * Rn + w_round;
                const int at = (p.on >> k) & 1 ? k * Rn + p.round : -1;
                const bool ok = at >= 0 && (r3 ? true : at == want_hop);
                if (r3 && ok && at != cur_hop[size_t(k)]) cur_hop[size_t(k)] = at, run[size_t(k)] = 0;
                if (!ok) {
                    run[size_t(k)] = 0;
                    continue;
                }
                if (run[size_t(k)] == 0) run_t[size_t(k)] = t;
                if (++run[size_t(k)] >= LK_NEED) full[size_t(k)] = 1;
            }
        }
        // --- the receiver: the wait
        if (waiting) {
            R::LookWait w;
            const bool resumed = paused0 && !r_paused;
            w.abandon = !enabled || !r_mode || plan_ev || (!r3 && r_paused) || (resumed && !o.resume_kept);
            w.noise = noise_seen;
            w.layout = layout_ev;
            bool all = true, any = false;
            for (int k = 0; k < K; k++) all = all && full[size_t(k)], any = any || full[size_t(k)];
            w.full = all;
            w.gone = !r3 && hm == 3 && !o.reask_same && (o.gone_at_once || R::look_gone(lk_ms(gone_t), lk_ms(t)));
            w.refused = !r3 && hm == 4;
            w.timed_out = t > deadline;
            if (!up || hm == 4 || w_down) w_could = false, w_down = true;
            if (w.noise || w.layout || !up || (r3 && resumed)) w_disturbed = true;
            R::LookEnd end = R::look_end(w);
            if (end == R::LookEnd::TIMEOUT && o.reask_same && !r3) {   // the old machine: the same round asked again, no pace
                to_h.push_back({t + Lc, 0, w_round, w_P});
                hm = 1;
                deadline = t + lk_ticks(int64_t(2 * Rn * (hp + ov) * LK_TICK_MS) + 2000 + lk_ms(w_P));
                misses++;
                end = R::LookEnd::WAIT;
            }
            if (end != R::LookEnd::WAIT) {
                noise_seen = layout_ev = false;
                waiting = false;
                R::LookAfter a = R::look_after(end);
                if (o.no_cancel_fault && (end == R::LookEnd::NOISE || end == R::LookEnd::LAYOUT)) a.cancel = false;
                if (!r3 && a.cancel && r_mode) to_h.push_back({t + Lc, 1, 0, 0});
                last_end = t;
                int nfull = 0;
                int64_t tap_start = -1;
                for (int k = 0; k < K; k++)
                    if (full[size_t(k)]) nfull++, tap_start = std::max(tap_start, lk_ms(run_t[size_t(k)]));
                if (!r3) {
                    const R::HoldSpan hs = o.unseen_from_ask && tap_start < 0 ? R::HoldSpan{lk_ms(ask_t), 519}
                                                                              : R::hold_span(lk_ms(ask_t), lk_ms(t), tap_start, lk_ms(w_P), 519);
                    last_start = hs.start;
                    last_held = o.const_hold ? 519 : hs.held;
                }
                // B1 (R2b): a held look nothing disturbed, every tuner delivering, ends full
                bool all_deliver = true;
                for (int k = 0; k < K; k++) all_deliver = all_deliver && !fails(k, w_round);
                if (!r3 && all_deliver && !w_disturbed && end != R::LookEnd::FULL && end != R::LookEnd::ABANDON && end != R::LookEnd::REFUSED)
                    return std::string("B1: an undisturbed hold ended ") + R::look_end_name(end) + " without every snapshot";
                if (a.counts) {
                    const bool miss = o.miss_any ? nfull < K : R::look_missed(a, nfull);
                    if (miss) {   // (the park comes at 3 in a row - so a miss must never be one where data came)
                        misses++;
                        if (w_could) {
                            std::string d;
                            for (int k = 0; k < K; k++) d += " " + std::to_string(run[size_t(k)]) + "@" + std::to_string(cur_hop[size_t(k)]);
                            return "I4: a miss (towards the park \"no data\") with a tuner that could deliver (" + std::string(R::look_end_name(end)) +
                                   (r3 ? ", R3" : "") + "; heimdall paused " + std::to_string(h_paused) + " mode " + std::to_string(h_mode) +
                                   ", runs" + d + ", waited " + std::to_string(lk_ms(t - ask_t)) + " ms)";
                        }
                    } else {
                        misses = 0;
                    }
                    if (!r3) {
                        sw_holds++;
                        counted++;
                        round_last[size_t(w_round)] = counted;
                        seq++;
                        for (int h : rounds[size_t(w_round)]) hop[size_t(h)].last_seq = seq;
                    }
                    if (a.analyse)
                        for (int k = 0; k < K; k++)
                            if (full[size_t(k)]) {
                                const int h = r3 ? cur_hop[size_t(k)] : k * Rn + w_round;
                                analysed[size_t(h)]++;
                                first_done[size_t(h)] = 1;
                            }
                    if (w_first && !w_first_ok) return "C3: a first look whose hops had all been looked at since the restart";
                }
            }
        }
        // --- the receiver: the next look
        if (!waiting && enabled && r_mode && up) {
            r3 = r_paused;
            if (!r3 && last_start != INT64_MIN && lk_ms(t) < R::next_hold_ms(last_start, last_held, 0.15)) continue;
            if (!r3 && t < last_end + 1) continue;
            bool rr = false;
            const int r = r3 ? cur : R::choose_round(hop, rounds, sw_holds, rr);
            if (r < 0) continue;
            // C3: the first-look flag as the service computes it
            w_first = false, w_first_ok = false;
            for (int k = 0; k < K; k++) {
                const int h = k * Rn + (r3 ? cur : r);   // (paused: the hop the tuner stands on, from its header)
                if (!first_done[size_t(h)]) w_first = true, w_first_ok = true;
            }
            if (r3 && o.paused_first) w_first = true;
            waiting = true;
            paused0 = r3;
            w_round = r;
            w_P = o.packets_no_dwell ? 76 : R::look_request_packets(76, int(std::llround(hp * LK_TICK_MS)), 733);
            ask_t = t;
            std::fill(run.begin(), run.end(), 0);
            std::fill(full.begin(), full.end(), 0);
            std::fill(cur_hop.begin(), cur_hop.end(), -1);
            noise_seen = layout_ev = false;
            w_disturbed = false;
            w_could = false, w_down = false;
            plan_ev = false;
            if (!r3)   // (held: a tuner of the round that delivers; R3: data seen by the tap - above)
                for (int k = 0; k < K; k++) w_could = w_could || !fails(k, r);
            if (!r3) {
                to_h.push_back({t + Lc, 0, r, w_P});
                hm = 1;
            } else {
                hm = 0;
            }
            const int64_t sweep_ms = int64_t(Rn * (hp + ov) * LK_TICK_MS);
            deadline = t + lk_ticks(r3 ? 2000 + 519 : 2 * sweep_ms + 2000 + lk_ms(w_P));
        }
        // I3: every round within 4 R counted holds
        for (int r = 0; r < Rn; r++)
            if (counted >= 4 * Rn && round_last[size_t(r)] >= 0 && counted - round_last[size_t(r)] > 4 * Rn)
                return "I3: round " + std::to_string(r) + " not looked at within 4 R holds";
        if (counted >= 4 * Rn && !events)
            for (int r = 0; r < Rn; r++)
                if (round_last[size_t(r)] < 0) return "I3: round " + std::to_string(r) + " never looked at";
    }
    // I3: the failing round's other hops analysed
    if (fail_k >= 0 && counted >= 8 * Rn)
        for (int k = 0; k < K; k++)
            if (k != fail_k && analysed[size_t(k * Rn + fail_r)] == 0)
                return "I3: the failing round's hop " + std::to_string(k * Rn + fail_r) + " never analysed";
    // I2: heimdall's holds, start to start, against held / 0.15 (less the latency the receiver cannot see)
    std::sort(holds.begin(), holds.end(), [](const Hold& a, const Hold& b) { return a.s < b.s; });
    if (n_holds) *n_holds = int(holds.size());
    for (size_t i = 1; i < holds.size(); i++) {
        const double held = double(lk_ms(holds[i - 1].e - holds[i - 1].s - (Lp + Lc + 1)));
        const double gap = double(lk_ms(holds[i].s - holds[i - 1].s));
        if (gap + 1.0 < std::max(held, 0.0) / 0.15 - double(lk_ms(Lp + 1))) {
            char b[200];
            std::snprintf(b, sizeof b, "I2: holds %.0f ms apart, the first held %.0f ms (R6 wants %.0f)", gap, double(lk_ms(holds[i - 1].e - holds[i - 1].s)),
                          std::max(held, 0.0) / 0.15);
            return b;
        }
    }
    return "";
}

void run_look_end(int rounds, uint64_t seed) {
    // which of heimdall's control lines says it took our ask (round 8, 79 packets): only set_sweep_look's own
    // reply for it. The mutant is the match before 2026-12-06 (any success reply with a "look" whose packets
    // were not a final 0): a set_sweep's reply - the whole sweep status - counted as taken, and the next
    // status's "none" (made before our ask) ended the look while heimdall still held it (the rig, seed 202)
    {
        const auto old_match = [](const std::string& line, int, int) {
            if (line.find("\"status\":\"success\"") == std::string::npos) return false;
            const size_t lk = line.find("\"look\":{");
            return lk != std::string::npos && line.find("\"packets\":0}", lk) == std::string::npos;
        };
        struct Case {
            const char* line;
            bool taken;
        };
        const std::vector<Case> cases = {
            {"{\"status\":\"success\",\"look\":{\"round\":8,\"packets\":79}}", true},
            {"{\"status\":\"success\",\"look\":{\"round\":-1,\"packets\":0}}", false},   // a cancel's reply
            {"{\"status\":\"success\",\"look\":{\"round\":7,\"packets\":79}}", false},   // another ask's
            {"{\"status\":\"success\",\"look\":{\"round\":8,\"packets\":77}}", false},
            {"{\"status\":\"success\",\"sweep\":{\"first_center_hz\":430956250,\"step_hz\":1912500,\"steps\":19,\"tuners\":[1],"
             "\"dwell_ms\":20,\"settle_ms\":5,\"run\":true,\"round\":3,\"rounds\":19,\"sweeps\":12,\"round_ms\":31,\"retuning\":false,"
             "\"look\":{\"round\":-1,\"packets\":0,\"holding\":false,\"done\":1,\"short\":0,\"held\":25,\"held_ms\":12900}}}",
             false},   // a set_sweep's reply
            {"{\"status\":\"success\",\"sweep\":{\"look\":{\"round\":8,\"packets\":79,\"holding\":true,\"done\":1,\"short\":0,"
             "\"held\":26,\"held_ms\":13000}}}",
             false},   // (also one showing our request: the status lines say that, in order)
            {"{\"status\":\"error\",\"message\":\"set_sweep_look: round must be a whole number 0-2 (the plan's rounds)\"}", false},
        };
        for (int mut = 0; mut < 2; mut++) {
            int bad = 0;
            std::string first;
            for (const Case& c : cases) {
                const bool got = mut ? old_match(c.line, 8, 79) : R::look_reply_taken(c.line, 8, 79);
                if (got != c.taken && !bad++) first = std::string(got ? "taken: " : "not taken: ") + std::string(c.line).substr(0, 90);
            }
            report(mut ? "mutant: R12b taken on any reply with a look" : "R12b taken only on set_sweep_look's reply to our ask", mut,
                   bad, int(cases.size()), 0, 0, first);
        }
    }
    // the pure functions: look_request_packets leaves a whole snapshot after the arming whatever the dwell (B1),
    // hold_span's bound, look_end's order, look_after's rules
    {
        int bad = 0, n = 0;
        std::string first;
        std::mt19937_64 rng(seed);
        for (int dwell = 5; dwell <= 5000; dwell += (dwell < 200 ? 5 : 50)) {
            n++;
            const int64_t hop = (int64_t(dwell) * 2400000 + 16384000 - 1) / 16384000;
            const int P = R::look_request_packets(76, dwell, 733);
            // a request landing with hop - 1 of the dwell's packets out: P - (hop - 1) left after the arming
            const bool ok = P <= 733 && (P - (hop - 1) >= LK_NEED || P == 733) && P >= 76;
            if (!ok && !bad++) first = "look_request_packets at dwell " + std::to_string(dwell) + ": " + std::to_string(P);
        }
        for (int i = 0; i < rounds; i++) {
            n++;
            const int64_t ask = int64_t(rng() % 100000), end = ask + int64_t(rng() % 20000), maxh = 500 + int64_t(rng() % 5000), minh = 519;
            const bool seen = rng() % 2;
            const int64_t tap = seen ? ask - 50 + int64_t(rng() % uint64_t(end - ask + 100)) : -1;
            const R::HoldSpan s = R::hold_span(ask, end, tap, maxh, minh);
            bool ok = s.held >= std::min(minh, maxh) && s.held <= maxh;
            if (!seen) {
                ok = ok && s.start >= ask;
                // every hold heimdall could have made inside [ask, end] is paced at least as long
                for (int j = 0; j < 20 && ok; j++) {
                    const int64_t st = ask + int64_t(rng() % uint64_t(end - ask + 1));
                    const int64_t d = std::min(end - st, maxh);
                    ok = double(s.start) + double(s.held) / 0.15 + 1e-6 >= double(st) + double(d) / 0.15;
                }
            }
            if (!ok && !bad++) first = "hold_span(" + std::to_string(ask) + ", " + std::to_string(end) + ", " + std::to_string(tap) + ")";
        }
        for (int m = 0; m < 256; m++) {
            n++;
            R::LookWait w;
            w.abandon = m & 1, w.noise = m & 2, w.layout = m & 4, w.old_heimdall = m & 8, w.full = m & 16, w.gone = m & 32, w.refused = m & 64,
            w.timed_out = m & 128;
            const R::LookEnd e = R::look_end(w);
            const R::LookAfter a = R::look_after(e);
            bool ok = (e == R::LookEnd::WAIT) == (m == 0);
            if (w.abandon) ok = ok && e == R::LookEnd::ABANDON && !a.analyse && !a.counts;
            if (!w.abandon && (w.noise || w.layout)) ok = ok && !a.analyse && !a.counts && a.cancel;
            if (e == R::LookEnd::FULL || e == R::LookEnd::TIMEOUT || e == R::LookEnd::REFUSED) ok = ok && a.cancel && a.analyse;
            if (e == R::LookEnd::GONE) ok = ok && !a.cancel && a.analyse;
            if (!ok && !bad++) first = "look_end / look_after on flags " + std::to_string(m);
        }
        report("R2b / R12b: look_request_packets, hold_span, look_end", false, bad, n, 0, 0, first);
    }
    // the model: directed cases (the same for every seed) and random ones
    struct D {
        int R, K, hp, fk, fr, Lc, Lp;
        bool ev;
    };
    const std::vector<D> dir = {
        {3, 5, 1, 1, 0, 1, 2, false},     // A1 (rev1 t2_fail): 430 - 450 MHz, 5 tuners, tuner 1 failing in round 0, dwell 5
        {3, 5, 15, -1, 0, 1, 2, false},   // B1 (rev1 t1_d100): dwell 100, nothing failing
        {3, 5, 15, 1, 0, 1, 2, false},    // both: a failing tuner at dwell 100 (the hold ends by heimdall: P packets)
        {4, 1, 15, 0, 2, 1, 3, false},    // one tuner failing a round of its own (an unseen hold)
        {6, 2, 3, 0, 1, 1, 2, true},      // events
        {3, 5, 1, 1, 0, 2, 4, true},
        {8, 3, 15, 2, 5, 1, 2, true},
        {5, 2, 7, -1, 0, 0, 1, true},
        {3, 5, 15, -1, 0, 1, 30, false},  // a slow stream (205 ms from heimdall to the tap): the status "over" before the last packets
        {4, 3, 2, -1, 0, 0, 20, true},
    };
    struct C {
        const char* name;
        LkOpt o;
        bool mutant;
    };
    std::vector<C> cases;
    cases.push_back({"look end + pace: the sweep branch's model (I1-I4, B1, C3)", {}, false});
    {
        LkOpt o;
        o.reask_same = true;
        cases.push_back({"mutant: A1 the same round again on a timeout", o, true});
    }
    {
        LkOpt o;
        o.miss_any = true;
        cases.push_back({"mutant: a miss when any tuner's snapshot is missing", o, true});
    }
    {
        LkOpt o;
        o.no_cancel_fault = true;
        cases.push_back({"mutant: C1 no cancel on noise / layout", o, true});
    }
    {
        LkOpt o;
        o.const_hold = true;
        cases.push_back({"mutant: R6 from 519 ms, not the time held", o, true});
    }
    {
        LkOpt o;
        o.unseen_from_ask = true;
        cases.push_back({"mutant: an unseen hold from the ask, 519 ms", o, true});
    }
    {
        LkOpt o;
        o.packets_no_dwell = true;
        cases.push_back({"mutant: B1 P without the dwell's packets", o, true});
    }
    {
        LkOpt o;
        o.resume_kept = true;
        cases.push_back({"mutant: C2 a paused capture runs on after the resume", o, true});
    }
    {
        LkOpt o;
        o.paused_first = true;
        cases.push_back({"mutant: C3 every paused capture a first look", o, true});
    }
    {
        LkOpt o;
        o.gone_at_once = true;
        cases.push_back({"mutant: heimdall's \"over\" ends the look at once", o, true});
    }
    const int64_t T = lk_ticks(1200 * 1000);   // 20 minutes of each
    for (const C& c : cases) {
        int db = 0, rb = 0, nh = 0, h = 0;
        std::string first;
        for (size_t i = 0; i < dir.size(); i++) {
            const D& d = dir[i];
            for (uint64_t s = 1; s <= 3; s++) {
                const std::string e = look_sim(4242 + s * 101 + i, d.R, d.K, d.hp, d.fk, d.fr, d.Lc, d.Lp, d.ev, T, c.o, &h);
                nh += h;
                if (!e.empty() && !db++) first = e;
            }
        }
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        const int nr = std::max(6, rounds / 2000);
        for (int i = 0; i < nr; i++) {
            const int Rn = 2 + int(U(rng) * 10), K = 1 + int(U(rng) * 5), hp = 1 + int(U(rng) * 30);
            const int fk = U(rng) < 0.7 ? int(U(rng) * K) : -1, fr = int(U(rng) * Rn);
            const std::string e = look_sim(rng(), Rn, K, hp, fk, fr, int(U(rng) * 4), int(U(rng) * 6), U(rng) < 0.7, T / 2, c.o, &h);
            nh += h;
            if (!e.empty() && !rb++ && first.empty()) first = e;
        }
        if (!c.mutant) std::printf("  (the model: %d heimdall holds checked over %d runs of 10 - 20 minutes)\n", nh, int(dir.size()) * 3 + nr);
        report(c.name, c.mutant, db, int(dir.size()) * 3, rb, nr, first);
    }
}

// R5b: the busy test's pace (busy_pace_due / busy_pace_spent) on a simulated sweep - hops committed
// in turn by K tuners, a dwell with jitter, test costs that jitter and jump (spikes), a stall (no
// commit for seconds, the gate open), a reset (the gate closed and opened) - against P1 - P4
// (sigclass_rules.hpp). Mutants: no credit (the turn alone), no turn (the credit alone), no cap,
// the cost not spent
struct PaceScn {
    int H = 100, K = 5;
    double d_s = 0.01, c_s = 1e-3, jit = 0.3, dur_s = 60;
    double stall_at = -1, stall_len = 0, reset_at = -1;
    int spike_every = 0;
    double spike_x = 1;
};
enum PaceMut { PM_NONE, PM_NO_CREDIT, PM_NO_TURN, PM_NO_CAP, PM_NO_SPEND };
bool pace_due_mut(R::BusyPace& b, int h, int64_t now, double share, double cap, PaceMut m) {
    if (m == PM_NONE) return R::busy_pace_due(b, h, now, share, cap);
    if (h < 0 || size_t(h) >= b.tested_ns.size()) return false;
    const int64_t none = std::numeric_limits<int64_t>::min();
    if (b.last_ns != none && now > b.last_ns) {
        b.credit_s += share * double(now - b.last_ns) * 1e-9;
        if (m != PM_NO_CAP) b.credit_s = std::min(cap, b.credit_s);
    }
    if (b.last_ns == none || now > b.last_ns) b.last_ns = now;
    if (m != PM_NO_CREDIT && !(b.credit_s > 0.0)) return false;
    if (m == PM_NO_TURN) return true;
    const int64_t t = b.tested_ns[size_t(h)];
    return t == none || double(now - t) * 1e-9 >= R::busy_pace_gap_s(b, share);
}
// one scenario: "" or the first violation; *ratio: the longest interval between a hop's tests (less a stall) over
// (gap + T), gap = the largest of its segment (P3's)
std::string pace_sim(const PaceScn& s, PaceMut m, uint64_t seed, double* ratio, std::vector<int>* decisions) {
    const double share = R::SWEEP_BUSY_SHARE, cap = 0.05;
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    R::BusyPace b;
    b.reset(s.H);
    const double T = double(s.H) * s.d_s / s.K * (1 + 0.5 * s.jit);
    std::vector<double> last(size_t(s.H), -1);
    double seg0 = 0, gapmax = 0, S = 0, M = -1e300;
    long tests = 0;
    bool reset_done = s.reset_at < 0;
    double t = 0;
    if (ratio) *ratio = 0;
    for (long step = 0;; step++) {
        t += s.d_s / s.K * (1 + s.jit * (U(rng) - 0.5));
        if (s.stall_at >= 0 && t >= s.stall_at && t < s.stall_at + s.stall_len) t = s.stall_at + s.stall_len;
        if (t > s.dur_s) break;
        if (!reset_done && t >= s.reset_at) {
            reset_done = true;
            b.reset(s.H);   // (the gate: closed and opened - every hop due, no credit; the cost estimate stays)
            std::fill(last.begin(), last.end(), -1);
            seg0 = t;
            gapmax = R::busy_pace_gap_s(b, share);
        }
        const int h = int(step % s.H);
        const int64_t ns = int64_t(std::llround(t * 1e9));
        // (P3) the hop's wait since its last test (or the segment's start), a stall between counted
        const double since = last[size_t(h)] >= 0 ? last[size_t(h)] : seg0;
        const double stall = s.stall_at >= since && s.stall_at < t ? s.stall_len : 0;
        if (t - since > 2 * gapmax + 2 * T + stall + 1e-9)
            return "P3: hop " + std::to_string(h) + " waited " + std::to_string(t - since) + " s (gap " + std::to_string(gapmax) + ", T " +
                   std::to_string(T) + ")";
        // (P1) a window may start at ANY commit (not only at a test: then a burst after a stall would be
        // paid for by the stall's time - the cap is what forbids that)
        M = std::max(M, share * t - S);
        const bool due = pace_due_mut(b, h, ns, share, cap, m);
        if (decisions) decisions->push_back(due);
        if (!due) continue;
        const double gap = R::busy_pace_gap_s(b, share);
        gapmax = std::max(gapmax, gap);
        // (P2) not twice within the gap
        if (last[size_t(h)] >= 0 && t - last[size_t(h)] < gap - 1e-9)
            return "P2: hop " + std::to_string(h) + " tested again after " + std::to_string(t - last[size_t(h)]) + " s, gap " + std::to_string(gap);
        if (ratio && last[size_t(h)] >= 0) *ratio = std::max(*ratio, (t - last[size_t(h)] - stall) / (gapmax + T));   // (P3's own gap)
        double cost = s.c_s * std::exp(0.35 * (U(rng) - 0.5) * 2);
        if (s.spike_every > 0 && ++tests % s.spike_every == 0) cost *= s.spike_x;
        // (P1) the tests started from any commit up to this one cost at most share x the time + cap + this one's
        S += cost;
        // (S_j - S_a) - share (t_j - t_a) = (S_j - share t_j) + (share t_a - S_a), its worst a: M
        if (S - share * t + M > cap + cost + 1e-9)
            return "P1: " + std::to_string(S - share * t + M) + " s of tests over share x time (cap " + std::to_string(cap) + ")";
        last[size_t(h)] = t;
        if (m == PM_NO_SPEND) {
            const double c0 = b.credit_s;
            R::busy_pace_spent(b, h, ns, cost);
            b.credit_s = c0;
        } else {
            R::busy_pace_spent(b, h, ns, cost);
        }
    }
    // (P3) at the end: nobody starved since its last test
    for (int h = 0; h < s.H; h++) {
        const double since = last[size_t(h)] >= 0 ? last[size_t(h)] : seg0;
        const double stall = s.stall_at >= since && s.stall_at < t ? s.stall_len : 0;
        if (s.dur_s - since > 2 * gapmax + 2 * T + stall + 1e-9) return "P3: hop " + std::to_string(h) + " not tested again by the end";
    }
    return "";
}
void run_busy_pace(int rounds, uint64_t seed) {
    std::vector<PaceScn> dir;
    {   // a stall and a reset; costs steady
        PaceScn s;
        s.H = 200, s.K = 5, s.d_s = 0.01, s.c_s = 1e-3, s.dur_s = 240, s.stall_at = 60, s.stall_len = 20, s.reset_at = 150;
        dir.push_back(s);
    }
    {   // a 911-hop plan at 65536 / 30 ms (1.5 ms a test: the review's A/B)
        PaceScn s;
        s.H = 911, s.K = 5, s.d_s = 0.03, s.c_s = 1.5e-3, s.dur_s = 400;
        dir.push_back(s);
    }
    {   // a short plan, fast hops, a 10x cost spike every 100th test
        PaceScn s;
        s.H = 50, s.K = 1, s.d_s = 0.005, s.c_s = 3e-4, s.dur_s = 60, s.spike_every = 100, s.spike_x = 10;
        dir.push_back(s);
    }
    {   // one tuner, a slow sweep: every hop tested every sweep (T > gap)
        PaceScn s;
        s.H = 20, s.K = 1, s.d_s = 0.1, s.c_s = 2e-4, s.dur_s = 60, s.stall_at = 10, s.stall_len = 30;
        dir.push_back(s);
    }
    std::mt19937_64 rng(seed ^ 0x5b5b);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    std::vector<PaceScn> rnd;
    for (int i = 0; i < std::max(2, rounds / 20000); i++) {
        PaceScn s;
        s.H = 1 + int(U(rng) * 1000);
        s.K = 1 + int(U(rng) * 5);
        s.d_s = 0.002 + U(rng) * 0.05;
        s.c_s = 1e-4 + U(rng) * 3e-3;
        s.jit = U(rng) * 0.8;
        const double gap = R::SWEEP_BUSY_TURN * s.H * s.c_s / R::SWEEP_BUSY_SHARE, T = s.H * s.d_s / s.K;
        s.dur_s = 4 * gap + 4 * T;
        if (s.dur_s * s.K / s.d_s > 1e6) s.d_s = s.dur_s * s.K / 1e6;   // (at most ~1M commits)
        if (U(rng) < 0.5) s.stall_at = U(rng) * s.dur_s, s.stall_len = U(rng) * 30;
        if (U(rng) < 0.3) s.reset_at = U(rng) * s.dur_s;
        if (U(rng) < 0.3) s.spike_every = 20 + int(U(rng) * 200), s.spike_x = 2 + U(rng) * 10;
        rnd.push_back(s);
    }
    const std::vector<std::pair<const char*, PaceMut>> cases = {{"R5b busy_pace", PM_NONE},
                                                                {"mutant: R5b no credit (the turn alone)", PM_NO_CREDIT},
                                                                {"mutant: R5b no turn (the credit alone)", PM_NO_TURN},
                                                                {"mutant: R5b no cap on the credit", PM_NO_CAP},
                                                                {"mutant: R5b the cost not spent", PM_NO_SPEND}};
    for (const auto& c : cases) {
        int db = 0, rb = 0;
        std::string first;
        double worst = 0;
        for (size_t k = 0; k < dir.size(); k++) {
            double r = 0;
            const std::string e = pace_sim(dir[k], c.second, seed + k, &r, nullptr);
            worst = std::max(worst, r);
            if (!e.empty() && !db++) first = "directed " + std::to_string(k) + ": " + e;
        }
        if (c.second == PM_NONE) {   // (P4) the same inputs, the same decisions
            std::vector<int> a, b2;
            pace_sim(dir[0], PM_NONE, seed, nullptr, &a);
            pace_sim(dir[0], PM_NONE, seed, nullptr, &b2);
            if (a != b2 && !db++) first = "P4: the decisions differ on the same inputs";
        }
        for (size_t k = 0; k < rnd.size(); k++) {
            double r = 0;
            const std::string e = pace_sim(rnd[k], c.second, seed + 100 + k, &r, nullptr);
            if (c.second == PM_NONE) worst = std::max(worst, r);
            if (!e.empty() && !rb++ && first.empty()) first = "random " + std::to_string(k) + ": " + e;
        }
        report(c.first, c.second != PM_NONE, db, int(dir.size()) + (c.second == PM_NONE), rb, int(rnd.size()), first);
        if (c.second == PM_NONE) std::printf("     R5b: a hop's longest interval between tests = %.2f x (gap + T) (directed + random)\n", worst);
    }
}

void run_sweep(int rounds, uint64_t seed) {
    FILE* t = std::getenv("SIGCLASS_BUSY_TABLE") ? std::fopen(std::getenv("SIGCLASS_BUSY_TABLE"), "w") : nullptr;
    if (std::getenv("SIGCLASS_ONLY_BUSY")) {   // (=1: R5's busy test only - with SIGCLASS_ONLY_SWEEP)
        run_busy(rounds, seed, t);
        if (t) std::fclose(t);
        return;
    }
    run_look_end(rounds, seed);
    if (std::getenv("SIGCLASS_ONLY_LOOK")) return;   // (=1: the look's end and pace only - with SIGCLASS_ONLY_SWEEP)
    run_busy_pace(rounds, seed);
    run_choose(rounds, seed);
    run_sweep_sim(rounds, seed);
    run_confirm(rounds, seed);
    run_mode_budget(rounds, seed);
    run_expiry();
    run_merge(rounds, seed);
    run_merge_tracker(rounds, seed);
    run_cap(rounds, seed);
    if (!std::getenv("SIGCLASS_NO_BUSY")) run_busy(rounds, seed, t);   // (=1: without R5's Monte Carlo, minutes on every core)
    if (t) std::fclose(t);
}

}  // namespace

int main(int argc, char** argv) {
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 200000;
    const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 12345;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::printf("rounds %d, seed %llu\n", rounds, static_cast<unsigned long long>(seed));
    if (!std::getenv("SIGCLASS_ONLY_SWEEP")) {   // (=1: the sweep-mode rules only - a quicker loop while working on them)
        run_dedupe(rounds, seed);
        run_sticky(rounds, seed);
        run_reps(rounds, seed);
        run_bands(rounds, seed);
        run_sched(rounds, seed);
        run_ids(rounds, seed);
        run_budget(rounds, seed);
    }
    run_sweep(rounds, seed);
    std::printf("%s\n", g_fails ? "FAILED" : "all passed");
    return g_fails ? 1 : 0;
}
