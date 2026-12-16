#pragma once

// Auto detect: which plugin leads a VFO (Engine::housekeeping(),
// digital_decoder.cpp), as a pure function of its inputs and a small state,
// so it can be tested without processes (docs/dev/digital-decoders.md
// *Who leads*; tests: tools/auto_lead_test.cpp).
//
// Input: the previous lead ("" = none), per plugin its valid() calls in the
// detection window (DETECT_WINDOW_MS: count, oldest and newest arrival
// time), the time, held(id) - a plugin whose frames come further apart than
// the window stays detected for its squelch hold - and presence(id) -
// kp::Info::presence_only: its valid() marks a signal's presence (a tone, a
// carrier with an ID), not frames that passed a check.
//
// The rule among a set of candidates (the rule of every host before
// 2026-12-17): keep the lead while it has frames and at least half the
// best's; else the best with 2+ frames; else nobody - unless the lead is
// held. Ties: the first id in order.
//
// A plugin without presence_only is "checked". A checked plugin has
// STANDING when it is the lead with 1+ frames in the window, or has 2+.
// While one has standing, the presence plugins are no candidates (a
// presence lead yields at once). A presence claim that COEXISTED with
// checked frames - it began (its oldest frame since its count was last 0)
// at or before the newest frame of a checked plugin with standing - is set
// aside: the same signal, a false claim (analog_id taking a digital radio's
// preamble for a tone burst). It is a candidate again once its count has
// been 0 (it ended; what follows is a new claim) or PRESENCE_HOLDOFF_MS after
// the last step with standing (it heals). A claim that began after the last
// checked frame - an FM over right after a D-STAR over - is not set aside:
// it waits only while the old lead's standing lasts (its frames' 4 s in the
// window), then counts as before. So a false claim neither holds the VFO
// nor takes it back when the decoder's valid() pauses or ends, and two
// stray checked frames hide a real analog claim for at most the holdoff.
// Frame times are arrival times: a claim beginning within a plugin's report
// delay of the last checked frame can still count as coexisting.

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>

namespace dig {

// > the 4 s window + analog_id's end lag after carrier off + the longest
// valid() gap inside a transmission of the checked voice decoders
// (digital-decoders.md *Who leads*: the table)
constexpr int64_t PRESENCE_HOLDOFF_MS = 12000;

// a plugin's valid() calls in the detection window
struct WindowFrames {
    int count = 0;
    int64_t oldest = 0, newest = 0;   // arrival times (ms) of its oldest / newest frame there
};

struct AutoLeadState {
    int64_t t_std = std::numeric_limits<int64_t>::min();   // the last step a checked plugin had standing
    std::set<std::string> set_aside;            // presence claims that coexisted with checked frames
    std::map<std::string, int64_t> claim_start;   // presence plugins: when the running claim began
};

template <class Held>
std::string auto_lead_among(const std::string& prev, const std::map<std::string, int>& cnt, Held&& held) {
    std::string best;
    int bc = 0;
    for (const auto& kv : cnt)
        if (kv.second > bc) {
            bc = kv.second;
            best = kv.first;
        }
    const auto p = prev.empty() ? cnt.end() : cnt.find(prev);
    const int pc = p == cnt.end() ? 0 : p->second;
    if (!prev.empty() && pc > 0 && pc * 2 >= bc) return prev;   // keep
    if (bc >= 2) return best;
    if (prev.empty() || !held(prev)) return "";
    return prev;
}

template <class Held, class Presence>
std::string auto_lead(AutoLeadState& st, int64_t t_ms, const std::string& prev,
                      const std::map<std::string, WindowFrames>& win, Held&& held, Presence&& presence) {
    auto count = [&](const std::string& id) {
        const auto it = win.find(id);
        return it == win.end() ? 0 : it->second.count;
    };
    // presence claims: when each began (kept while its count stays above 0)
    for (auto it = st.claim_start.begin(); it != st.claim_start.end();)
        if (count(it->first) == 0) it = st.claim_start.erase(it);
        else ++it;
    for (const auto& kv : win)
        if (presence(kv.first) && kv.second.count > 0) st.claim_start.emplace(kv.first, kv.second.oldest);
    bool standing = false;
    int64_t t_chk = std::numeric_limits<int64_t>::min();   // the newest frame of a checked plugin with standing
    for (const auto& kv : win)
        if (!presence(kv.first) && (kv.second.count >= 2 || (kv.second.count >= 1 && kv.first == prev))) {
            standing = true;
            if (kv.second.newest > t_chk) t_chk = kv.second.newest;
        }
    for (auto it = st.set_aside.begin(); it != st.set_aside.end();)   // a claim that ended
        if (count(*it) == 0) it = st.set_aside.erase(it);
        else ++it;
    if (standing) {
        st.t_std = t_ms;
        for (const auto& kv : st.claim_start)
            if (kv.second <= t_chk) st.set_aside.insert(kv.first);
    } else if (!st.set_aside.empty() && t_ms - st.t_std >= PRESENCE_HOLDOFF_MS) {
        st.set_aside.clear();   // healed
    }
    std::map<std::string, int> cand;
    for (const auto& kv : win)
        if (presence(kv.first) ? !standing && !st.set_aside.count(kv.first) : true) cand.emplace(kv.first, kv.second.count);
    // a lead that is no candidate yields (and is not kept by held())
    const bool prev_out = !prev.empty() && presence(prev) && (standing || st.set_aside.count(prev));
    return auto_lead_among(prev_out ? std::string() : prev, cand, held);
}

}  // namespace dig
