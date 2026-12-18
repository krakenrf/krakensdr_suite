// Auto detect's lead rule (include/digital/auto_lead.hpp) - its tests: the
// committed dig::auto_lead() against a verbatim copy of the rule every host
// used before 2026-12-17 (old_rule below), properties P1-P9 over randomized
// streams of valid() frames with their arrival times (2-6 plugins, steps of
// 250-750 ms, plugins claiming and going silent, strays, held and presence
// sets; "heal" scenes: one presence claim running on after a few checked
// frames; "reply" scenes: a checked over, then a presence claim beginning
// 0-5 s after its last frame, sometimes with a false claim over the checked
// one), and ten mutants of the function that the properties must kill.
// Fixed seed: the same numbers every run.
//   A presence claim COEXISTED when it began (its oldest frame since its
//   count was last 0) at or before the newest frame of a checked plugin
//   with standing at a step with standing; t_std = the last such step.
//   P1 no presence plugin: the old rule at every step
//   P2 only presence plugins: the old rule at every step
//   P3 a checked plugin has standing: the lead is no presence plugin
//   P4 ... and it is the old rule over the checked plugins (a presence lead
//      taken as none)
//   P6 a claim that coexisted, with no 0 count since, does not lead before
//      t_std + PRESENCE_HOLDOFF_MS
//   P7 such a claim going on alone (2+ frames every step, nothing else)
//      leads at most one step after t_std + PRESENCE_HOLDOFF_MS (it heals)
//   P8 no standing and no coexisted claim still waiting: the old rule
//   P9 a claim that never coexisted is never set aside, and at a step
//      without standing it leads whenever the old rule over the candidates
//      (checked plugins + presence claims not waiting) picks it
// Mutants: 1 standing from 1 frame, 2 from 3, 3 no "1+ while it leads" arm,
// 4 presence plugins in the best, 5 yield only once the presence lead is
// silent, 6 the old rule, 7 no holdoff (a set-aside claim never heals),
// 8 a set-aside claim stays so after a 0 count, 9 holdoff from the yield,
// not t_std, 10 set aside by step overlap (every claim at a step with
// standing - the rule of 2f24abfc).
// Exit status 0 only when the function holds every property and each mutant
// fails one. A few seconds (60 000 steps a run; the steps as an argument).
// Build and run (from kraken_doa_v2):
//   g++ -std=c++20 -O2 -Iinclude -o /tmp/auto_lead_test tools/auto_lead_test.cpp && /tmp/auto_lead_test
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "digital/auto_lead.hpp"

using Cnt = std::map<std::string, int>;
using Win = std::map<std::string, dig::WindowFrames>;
using Pred = std::function<bool(const std::string&)>;
using dig::PRESENCE_HOLDOFF_MS;
constexpr int64_t WINDOW_MS = 4000;   // DETECT_WINDOW_MS
constexpr int64_t NONE = std::numeric_limits<int64_t>::min();

// ---- the OLD rule, verbatim from 2ff11dea's housekeeping() (detected_ -> d; the map by value: operator[]
// inserts as there)
static std::string old_rule(std::string d, Cnt cnt, const Pred& held) {
    std::string best;
    int bc = 0;
    for (const auto& kv : cnt)
        if (kv.second > bc) { bc = kv.second; best = kv.first; }
    if (!d.empty() && cnt[d] > 0 && cnt[d] * 2 >= bc) {
        // keep
    } else if (bc >= 2) {
        d = best;
    } else if (d.empty() || !held(d)) {
        d = "";
    }
    return d;
}

// ---- mutants: a copy of dig::auto_lead with one change each
static int MUT = 0;
static std::string mutant(dig::AutoLeadState& st, int64_t t, const std::string& prev, const Win& win, const Pred& held,
                          const Pred& presence) {
    auto count = [&](const std::string& id) { const auto it = win.find(id); return it == win.end() ? 0 : it->second.count; };
    for (auto it = st.claim_start.begin(); it != st.claim_start.end();)
        if (count(it->first) == 0) it = st.claim_start.erase(it);
        else ++it;
    for (const auto& kv : win)
        if (presence(kv.first) && kv.second.count > 0) st.claim_start.emplace(kv.first, kv.second.oldest);
    const int thr = MUT == 1 ? 1 : MUT == 2 ? 3 : 2;
    bool standing = false;
    int64_t t_chk = NONE;
    for (const auto& kv : win)
        if (!presence(kv.first) && (kv.second.count >= thr || (MUT != 3 && kv.second.count >= 1 && kv.first == prev))) {
            standing = true;
            t_chk = std::max(t_chk, kv.second.newest);
        }
    if (MUT == 5 && presence(prev) && count(prev) > 0) standing = false;   // yield only when silent
    if (MUT != 8) {
        for (auto it = st.set_aside.begin(); it != st.set_aside.end();)
            if (count(*it) == 0) it = st.set_aside.erase(it);
            else ++it;
    }
    if (standing) {
        if (MUT != 9 || presence(prev) || st.t_std == NONE) st.t_std = t;   // 9: from the yield
        for (const auto& kv : st.claim_start)
            if (MUT == 10 || kv.second <= t_chk) st.set_aside.insert(kv.first);   // 10: by step overlap
    } else if (MUT != 7 && !st.set_aside.empty() && t - st.t_std >= PRESENCE_HOLDOFF_MS) {   // 7: never heals
        st.set_aside.clear();
    }
    Cnt cand;
    for (const auto& kv : win)
        if (MUT == 4 || (presence(kv.first) ? !standing && !st.set_aside.count(kv.first) : true)) cand.emplace(kv.first, kv.second.count);
    const bool prev_out = !prev.empty() && presence(prev) && (standing || st.set_aside.count(prev));
    return dig::auto_lead_among(prev_out && MUT != 4 ? std::string() : prev, cand, held);
}

static long run(long steps, int mut) {
    MUT = mut;
    std::mt19937_64 rng(4242);
    long fails[10] = {0}, checks[10] = {0}, yields = 0, standing_steps = 0, heals = 0, replies = 0;
    long step = 0;
    while (step < steps) {
        const int n = 2 + rng() % 5;
        std::vector<std::string> ids;
        for (int i = 0; i < n; i++) ids.push_back(std::string(1, 'a' + (rng() % 26)) + std::to_string(i));
        // 0: no presence plugin, 1: only presence, 2/3: mixed, 4: heal scene, 5: reply scene
        const int kind = rng() % 6;
        std::set<std::string> pres, hold;
        for (const auto& id : ids) {
            if (kind >= 4 ? id == ids[0] || (kind == 5 && n > 2 && id == ids[1] && rng() % 2) : (kind == 1 || (kind >= 2 && rng() % 3 == 0)))
                pres.insert(id);
            if (kind < 4 && rng() % 4 == 0) hold.insert(id);
        }
        Pred presence = [&](const std::string& id) { return pres.count(id) > 0; };
        Pred held = [&](const std::string& id) { return hold.count(id) > 0; };
        std::vector<int> on(n, 0), rate(n);
        for (int i = 0; i < n; i++) rate[i] = pres.count(ids[i]) ? 5 + rng() % 50 : rng() % 5 == 0 ? 15 : 1 + rng() % 3;
        const int burst = 2 + rng() % 11;                       // checked frames for the first steps (4, 5)
        const int64_t reply_gap = static_cast<int64_t>(rng() % 5000);   // 5: the claim's start after the over
        int64_t over_end = NONE;
        std::vector<std::deque<int64_t>> frames(n);
        dig::AutoLeadState st;
        std::string lead;
        int64_t t = 0, t_std = NONE;
        std::map<std::string, int64_t> cstart;      // the test's own: when each presence claim began
        std::map<std::string, bool> coexisted, ended_since, never_coexisted, lone;
        int lone_ok_since = -1;
        const int len = 30 + rng() % 150;
        for (int k = 0; k < len && step < steps; k++, step++) {
            const int64_t t0 = t;
            t += 250 + rng() % 501;
            for (int i = 0; i < n; i++) {
                const bool p = pres.count(ids[i]) > 0;
                if (kind == 4) on[i] = p ? 1 : k < burst;
                else if (kind == 5) on[i] = p ? (ids[i] == ids[0] ? over_end != NONE && t - over_end > reply_gap : k < burst + 2) : k < burst;
                else if (rng() % (p ? 25 : 8) == 0) on[i] = !on[i];
                int c = on[i] ? (p ? rate[i] - static_cast<int>(rng() % 5) : static_cast<int>(rng() % (rate[i] + 1))) : 0;
                if ((kind == 4 || kind == 5) && on[i] && !p) c = 1 + rng() % 3;
                if (kind < 4 && rng() % 40 == 0) c = rng() % 3;   // strays
                std::vector<int64_t> ts;
                for (int j = 0; j < c; j++) ts.push_back(t0 + 1 + static_cast<int64_t>(rng() % (t - t0)));
                std::sort(ts.begin(), ts.end());
                for (const auto x : ts) frames[i].push_back(x);
                if (kind == 5 && !p && c > 0) over_end = std::max(over_end == NONE ? 0 : over_end, ts.back());
                while (!frames[i].empty() && t - frames[i].front() > WINDOW_MS) frames[i].pop_front();
            }
            Win win;
            Cnt cnt;
            for (int i = 0; i < n; i++) {
                if (frames[i].empty() && rng() % 3) continue;   // a plugin with no frame is often absent
                dig::WindowFrames w;
                w.count = static_cast<int>(frames[i].size());
                if (w.count) { w.oldest = frames[i].front(); w.newest = frames[i].back(); }
                win[ids[i]] = w;
                cnt[ids[i]] = w.count;
            }
            auto c_of = [&](const std::string& id) { auto it = cnt.find(id); return it == cnt.end() ? 0 : it->second; };
            if (!lead.empty() && kind < 4 && rng() % 50 == 0) hold.insert(lead);
            const std::string prev = lead;
            const std::string nw = MUT == 6 ? old_rule(prev, cnt, held)
                                   : MUT ? mutant(st, t, prev, win, held, presence)
                                         : dig::auto_lead(st, t, prev, win, held, presence);
            const std::string od = old_rule(prev, cnt, held);
            // the test's own bookkeeping, from the definitions above
            bool sd = false;
            int64_t t_chk = NONE;
            Cnt filt;
            for (const auto& kv : cnt)
                if (!presence(kv.first)) {
                    filt.insert(kv);
                    if (kv.second >= 2 || (kv.second >= 1 && kv.first == prev)) { sd = true; t_chk = std::max(t_chk, win[kv.first].newest); }
                }
            for (const auto& p : pres) {
                if (c_of(p) == 0) {
                    if (cstart.erase(p)) never_coexisted.erase(p);
                    ended_since[p] = true;
                } else if (!cstart.count(p)) {
                    cstart[p] = win[p].oldest;
                    never_coexisted[p] = true;
                }
            }
            if (sd) {
                t_std = t;
                for (const auto& [p, cs] : cstart)
                    if (cs <= t_chk) { coexisted[p] = true; ended_since[p] = false; never_coexisted[p] = false; lone[p] = true; }
                lone_ok_since = -1;
            }
            const bool have_std = t_std != NONE;
            auto waiting = [&](const std::string& p) {   // a coexisted claim, not ended, inside the holdoff
                return coexisted[p] && !ended_since[p] && have_std && t - t_std < PRESENCE_HOLDOFF_MS;
            };
            if (!sd && have_std)
                for (const auto& p : pres) {
                    if (c_of(p) < 2) lone[p] = false;
                    for (const auto& kv : cnt)
                        if (kv.first != p && kv.second > 0) lone[p] = false;
                }
            standing_steps += sd;
            if (sd && presence(prev) && !nw.empty() && !presence(nw)) yields++;
            // P1 / P2
            if (pres.empty()) { checks[1]++; if (nw != od) fails[1]++; }
            if (pres.size() == ids.size()) { checks[2]++; if (nw != od) fails[2]++; }
            // P3 / P4
            if (sd) { checks[3]++; if (presence(nw)) fails[3]++; }
            if (sd) { checks[4]++; if (nw != old_rule(presence(prev) ? std::string() : prev, filt, held)) fails[4]++; }
            // P6
            if (!sd && have_std && t - t_std < PRESENCE_HOLDOFF_MS) {
                checks[6]++;
                if (presence(nw) && waiting(nw)) fails[6]++;
            }
            // P7
            if (!sd && have_std)
                for (const auto& p : pres)
                    if (coexisted[p] && !ended_since[p] && lone[p] && t - t_std >= PRESENCE_HOLDOFF_MS) {
                        if (lone_ok_since < 0) lone_ok_since = k;
                        else if (k > lone_ok_since) { checks[7]++; if (nw != p) fails[7]++; else heals++; }
                    }
            // P8
            if (!sd) {
                bool any = false;
                for (const auto& p : pres) any = any || waiting(p);
                if (!any) { checks[8]++; if (nw != od) fails[8]++; }
            }
            // P9
            for (const auto& p : pres)
                if (cstart.count(p) && never_coexisted[p]) {
                    checks[9]++;
                    bool bad = st.set_aside.count(p) > 0 && MUT == 0;   // (the mutants' state is their own)
                    if (!sd) {
                        Cnt cand;
                        for (const auto& kv : cnt)
                            if (!presence(kv.first) || !waiting(kv.first)) cand.insert(kv);
                        const bool out = presence(prev) && waiting(prev);
                        if (old_rule(out ? std::string() : prev, cand, held) == p && nw != p) bad = true;
                        if (kind == 5 && p == ids[0] && nw == p) replies++;
                    }
                    if (bad) fails[9]++;
                }
            lead = nw;
        }
    }
    long total = 0;
    std::string failed;
    for (int p = 1; p <= 9; p++) {
        if (p == 5) continue;
        total += fails[p];
        if (fails[p]) failed += " P" + std::to_string(p) + " " + std::to_string(fails[p]) + "/" + std::to_string(checks[p]);
    }
    if (MUT == 0) {
        printf("auto_lead: %ld steps, %ld with standing, %ld presence leads yielded, %ld heal checks, %ld steps a reply claim led; "
               "P1 %ld P2 %ld P3 %ld P4 %ld P6 %ld P7 %ld P8 %ld P9 %ld checks: %s\n",
               steps, standing_steps, yields, heals, replies, checks[1], checks[2], checks[3], checks[4], checks[6], checks[7],
               checks[8], checks[9], total ? ("FAILED" + failed).c_str() : "all hold");
    } else {
        printf("mutant %d: %s\n", MUT, total ? ("killed by" + failed).c_str() : "NOT KILLED");
    }
    return total;
}

int main(int argc, char** argv) {
    const long steps = argc > 1 ? atol(argv[1]) : 60000;
    bool ok = run(steps, 0) == 0;
    for (int m = 1; m <= 10; m++) ok = run(steps, m) > 0 && ok;
    printf("%s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}
