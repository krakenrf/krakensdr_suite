#pragma once

#include <cstddef>
#include <string>

// Load saving (docs/dev/load-saving.md): when the computer can't keep up, what
// nobody would lose data by - the pages' frame rate, Signal ID, heat maps, live
// text - is slowed down, so that heimdall's sample threads get the time (and the
// memory) they need. Never touched: the samples' path, DoA, audio, decoders,
// recordings.
namespace loadguard {

void start();
void stop();

// LOAD_SAVE:0|1 (saved; off by default)
void set_enabled(bool on);
bool enabled();

// 0 = everything at full rate, 1 .. 3 = more and more slowed down. One relaxed load
int level();
// a consumer's value for the level now
template <class T>
T pick(T l0, T l1, T l2, T l3) {
    const int l = level();
    return l <= 0 ? l0 : l == 1 ? l1 : l == 2 ? l2 : l3;
}

// from the receive thread: heimdall's header says it is behind (bit 0x8000)
void note_heimdall_behind();
// from the decimation thread: packets still waiting for it
void note_backlog(size_t packets);

// {"on":true,"level":0,"why":""} - why: "behind", "cpu", "memory"
std::string state_json();

}  // namespace loadguard
