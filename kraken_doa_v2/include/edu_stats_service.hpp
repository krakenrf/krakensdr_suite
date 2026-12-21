#pragma once
// Educational mode's receiver statistics (part C of docs/dev/educational-doa.md):
// while a page asks (EDU_STATS:1, renewed every few seconds while its
// Receivers card is open), a block of heimdall's raw 8091 samples is copied
// 10 times a second and handed to a worker thread, which runs
// edu_stats::compute: every time {"edu_xc"} (each channel's cross-correlation
// with CH0 near its peak - the lag graphs, from 8192 samples), once a second
// also {"edu_stats"} (histograms, moments, the peaks, from 65536 samples), to
// every page. Nothing is kept or sent anywhere else; a playback's samples
// count too.
#include <cstdint>
#include <string_view>

namespace edustats {

// The ingest thread, per packet (one relaxed load while nobody asks):
// data = the packet's IQ payload (channel-major, I/Q interleaved uint8)
void on_packet(const uint8_t* data, uint32_t channels, uint32_t samples, bool noise, bool retuning);

// "EDU_STATS:1" (a page wants the statistics for the next 10 s); "EDU_STATS:0" is accepted (a no-op)
bool is_command(std::string_view m);
void handle_command(std::string_view m);   // throws std::invalid_argument on a bad value

// Stops the worker (shutdown)
void stop();

}  // namespace edustats
