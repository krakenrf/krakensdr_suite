#pragma once

// Auto detect: which plugin leads a VFO (Engine::housekeeping(),
// digital_decoder.cpp), as a pure function so it can be tested without
// processes (docs/dev/digital-decoders.md *Auto detect: who leads*).
//
// Input: the previous lead ("" = none), each plugin's valid() calls in the
// detection window (DETECT_WINDOW_MS), held(id) - a plugin whose frames come
// further apart than the window stays detected for its squelch hold - and
// presence(id) - kp::Info::presence_only: its valid() marks a signal's
// presence (a tone, a carrier with an ID), not frames that passed a check.
//
// The rule among a set of plugins (the rule of every host before
// 2026-12-17): keep the lead while it has frames and at least half the
// best's; else the best with 2+ frames; else nobody - unless the lead is
// held. Ties: the first id in order.
//
// A plugin without presence_only is "checked". A checked plugin has
// STANDING when it is the lead with 1+ frames in the window, or has 2+.
// While one has standing, the presence plugins are no candidates (a
// presence lead yields at once): the rule among the checked plugins. While
// none has, the rule among all - a presence plugin leads an analog channel
// as before. So a false presence claim (analog_id taking a digital radio's
// preamble for a tone burst) holds the VFO only until the decoder's second
// frame, and packets under a CTCSS tone are the packet decoder's once it
// has two frames in the window.

#include <map>
#include <string>

namespace dig {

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
std::string auto_lead(const std::string& prev, const std::map<std::string, int>& cnt, Held&& held,
                      Presence&& presence) {
    std::map<std::string, int> checked;
    bool standing = false;
    for (const auto& kv : cnt) {
        if (presence(kv.first)) continue;
        checked.insert(kv);
        if (kv.second >= 2 || (kv.second >= 1 && kv.first == prev)) standing = true;
    }
    // (a presence lead is not among the checked: it has no frames there, and
    // standing means a best with 2+ - it yields)
    return auto_lead_among(prev, standing ? checked : cnt, held);
}

}  // namespace dig
