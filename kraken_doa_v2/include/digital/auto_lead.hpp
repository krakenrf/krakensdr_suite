#pragma once

// Auto detect: which plugin leads a VFO (Engine::housekeeping(),
// digital_decoder.cpp), as a pure function of its inputs and a small state,
// so it can be tested without processes (docs/dev/digital-decoders.md
// *Who leads*).
//
// Input: the previous lead ("" = none), each plugin's valid() calls in the
// detection window (DETECT_WINDOW_MS), the time, held(id) - a plugin whose
// frames come further apart than the window stays detected for its squelch
// hold - and presence(id) - kp::Info::presence_only: its valid() marks a
// signal's presence (a tone, a carrier with an ID), not frames that passed
// a check.
//
// The rule among a set of candidates (the rule of every host before
// 2026-12-17): keep the lead while it has frames and at least half the
// best's; else the best with 2+ frames; else nobody - unless the lead is
// held. Ties: the first id in order.
//
// A plugin without presence_only is "checked". A checked plugin has
// STANDING when it is the lead with 1+ frames in the window, or has 2+.
// While one has standing, the presence plugins are no candidates (a
// presence lead yields at once). After the last step with standing (t_std)
// a presence plugin is a candidate again when its count has been 0 at some
// step since (a NEW claim: at once - an FM over after a D-STAR over), or
// PRESENCE_HOLDOFF_MS after t_std (the same claim, set aside: it heals). So
// a false presence claim (analog_id taking a digital radio's preamble for a
// tone burst) neither holds the VFO nor takes it back when the decoder's
// valid() pauses or ends, and two stray checked frames hide a real analog
// claim for at most the holdoff.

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

struct AutoLeadState {
    int64_t t_std = std::numeric_limits<int64_t>::min();   // the last step a checked plugin had standing
    std::set<std::string> set_aside;   // presence plugins claiming since t_std without a 0 count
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
std::string auto_lead(AutoLeadState& st, int64_t t_ms, const std::string& prev, const std::map<std::string, int>& cnt,
                      Held&& held, Presence&& presence) {
    bool standing = false;
    for (const auto& kv : cnt)
        if (!presence(kv.first) && (kv.second >= 2 || (kv.second >= 1 && kv.first == prev))) standing = true;
    if (standing) {
        st.t_std = t_ms;
        st.set_aside.clear();
        for (const auto& kv : cnt)
            if (presence(kv.first) && kv.second > 0) st.set_aside.insert(kv.first);
    } else {
        // a 0 count since t_std: any claim from here on is a new one
        for (auto it = st.set_aside.begin(); it != st.set_aside.end();) {
            const auto c = cnt.find(*it);
            if (c == cnt.end() || c->second == 0) it = st.set_aside.erase(it);
            else ++it;
        }
        if (!st.set_aside.empty() && t_ms - st.t_std >= PRESENCE_HOLDOFF_MS) st.set_aside.clear();   // healed
    }
    std::map<std::string, int> cand;
    for (const auto& kv : cnt)
        if (presence(kv.first) ? !standing && !st.set_aside.count(kv.first) : true) cand.insert(kv);
    // a lead that is no candidate yields (and is not kept by held())
    const bool prev_out = !prev.empty() && presence(prev) && (standing || st.set_aside.count(prev));
    return auto_lead_among(prev_out ? std::string() : prev, cand, held);
}

}  // namespace dig
