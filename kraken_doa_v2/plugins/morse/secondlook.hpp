#pragma once

// The second look (docs/dev/plugin-morse.md, "The second look"): once a
// whole word read on an FM transmitter is in, its START is decided again over
// the kept signal with the word's OWN values frozen - its pitch, its mark /
// gap levels, its dot length -, walking back from its last mark. An earlier
// mark is the word's only at the word's pitch and level, a dot or a dash
// long, after a gap of the code, with the carrier up; the walk must END on
// evidence (a word gap, carrier-up, a mark that is not the word's), never for
// lack of history; every mark of the new reading is the word's own (its last
// too); and the new reading is taken only where the rest of the word reads as
// the stream read it. Nothing adapts inside it.
//
// It runs outside the receiver (rx.cpp is the build's without it but for
// Receiver::sl_view, which only reads): any code added to rx.cpp changed
// which of its functions the compiler inlined, and with that how it
// contracted their floating-point sums - with the look switched off 4 of 300
// foxes read otherwise than the build without it. MORSE_NOSECOND: off, the
// receiver called as before.
#include "rx.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace morse {

// MORSE_NOSECOND: no second look (the output is the build's without it)
bool second_off();

class SecondLook;

class SlRunner {
public:
    SlRunner();
    ~SlRunner();
    // the receiver run over the host's block, the words it gave looked at;
    // the reports appended to out, the second look's readings in them
    void process(Receiver& rx, const kp::cf* x, size_t n, std::vector<ChanReport>* out);
    // a word of the last process() the second look read anew (channel, its first mark)
    bool relooked(int chan, int64_t a) const { return relooked_.count({chan, a}) > 0; }
    // ... and that word as the stream gave it (nullptr: not read anew)
    const Word* stream_word(int chan, int64_t a) const {
        auto it = relooked_.find({chan, a});
        return it == relooked_.end() ? nullptr : &it->second;
    }
    void reset();

private:
    std::map<int, std::unique_ptr<SecondLook>> ch_;
    std::map<int, SlView> views_;
    std::map<std::pair<int, int64_t>, Word> relooked_;
    void refresh(const Receiver& rx);
    void look(std::vector<ChanReport>* out, size_t from);
};

}  // namespace morse
