#pragma once
// Educational mode's receiver statistics (part C of docs/dev/educational-doa.md):
// about once a second, while a page asks (EDU_STATS:1, renewed every few
// seconds while its Receivers card is open), one block of heimdall's raw 8091
// samples is copied and handed to a worker thread, which computes
// edu_stats::compute (histograms, moments, autocorrelation, cross-correlation
// against CH0, the alignment windows) and sends {"edu_stats":{...}} to every
// page. Nothing is kept or sent anywhere else; a playback's samples count too.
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
