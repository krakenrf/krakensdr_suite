#pragma once
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 KrakenRF Inc. - the plugin SDK (plugins/sdk/LICENSE)

// KrakenSDR decoder plugin API.
//
// A plugin is ONE directory under kraken_doa_v2/plugins/<id>/ holding C++
// source (decoder.cpp plus any other .cpp/.hpp files). `make` (or
// `make -C plugins PLUGIN=<id>`) links it with plugin_host.cpp into a small
// executable, plugins/<id>/build/decoder, which kraken_doa starts as a child
// process for every VFO that selects the plugin in its Digital Decoder. The
// same executable decodes recordings offline (`decoder --file x.cf32`), so a
// decoder is tested exactly as it runs live. Running out of process means a
// crashing or hanging plugin cannot take the receiver down.
//
// A decoder implements kp::Decoder and registers itself with KRAKEN_PLUGIN:
//
//   #include "kraken_plugin.hpp"
//   class MyDecoder : public kp::Decoder {
//   public:
//       using Decoder::Decoder;
//       void process(const kp::cf* x, size_t n) override { ... }
//   };
//   KRAKEN_PLUGIN(MyDecoder, {.id = "mydec", .name = "My decoder",
//                             .description = "...", .sample_rate = 48000})
//
// process() receives the VFO's complex baseband (centred on the VFO,
// resampled to Info::sample_rate) in blocks of a few ms. Everything a decoder
// learns goes out through `host` (kp::Host): facts (a key/value table shown
// in the sidebar), events (a timestamped log), valid() for every frame that
// passed its checks (drives the "receiving" state), optional 8 kHz audio, and
// map points (positions) for the web UI's 🗺 Map.
//
// ARRAY plugins (Info::array) get every antenna instead: process_array()
// with each antenna's samples at the VFO's own rate, in bursts - for
// measuring things per antenna (a channel impulse response per antenna...).
// What they find about a transmitter's direction goes back as its spatial
// covariance (Host::spatial); kraken_doa runs MUSIC on it with the
// receiver's array settings and shows it as a talker of its own on the 🗺
// Map's 📡 DF panel. Host::plot() shows a line plot (e.g. the impulse
// response) in the decoder's tab.
//
// SECRET options (Option::secret): named secrets the user enters on the
// receiver (a private channel's key) arrive through Decoder::secrets(), and
// output decoded with them goes inside a kp::PrivateScope - kraken_doa then
// shows it live and keeps it only where the user allowed it.
//
// TRUNKED systems (Info::trunking): a plugin that reads a control channel
// reports the system, its channels and every grant it hears (Host::
// trunk_system, trunk_channel, control_channel, grant, grant_end), and on a
// traffic channel the call it carries (Host::call); kraken_doa then follows
// the calls with voice VFOs of their own (see TrunkChannel below).
// See plugins/SDK.md for the full guide and kraken_dsp.hpp for DSP helpers.

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace kp {

using cf = std::complex<float>;

// How long kraken_doa keeps a VFO's stream (every antenna's samples) for the
// PACKETS its decoder reports (Talker::packet): STREAM_DEFAULT_S, unless the
// plugin asked for more (Host::keep_stream) and the host granted it. A packet
// is cut from that stream when its report arrives, so its start must still be
// in it then. The plugin's Host::time() trails the host's newest sample by the
// samples queued for it - up to ~1 s in the host's queue plus ~1 s in the
// pipe - so a packet may start at most stream_reach() before Host::time():
// STREAM_DEFAULT_REACH_S of the default stream (1.25 s: what plugins have
// always used), a grant less STREAM_MARGIN_S.
constexpr double STREAM_DEFAULT_S = 1.5;
constexpr double STREAM_DEFAULT_REACH_S = 1.25;
constexpr double STREAM_MARGIN_S = 2.0;   // (the receiver's lead: its queue for the plugin, the pipe, the channel filter)
// What the host grants (both kraken_doa and the offline host use this rule):
// at most STREAM_KEEP_MAX_S, within STREAM_KEEP_BYTES per VFO - the stream is
// kept as 16-bit I/Q, 4 bytes per sample and antenna: 30 s at 24 kHz with 5
// antennas is 14.4 MB -, nothing above STREAM_KEEP_MAX_RATE (a wider VFO keeps
// its default stream). 0 = no grant: the default stream.
constexpr double STREAM_KEEP_MAX_S = 30;
constexpr double STREAM_KEEP_BYTES = 24.0 * 1048576;
constexpr double STREAM_KEEP_MAX_RATE = 500e3;
inline double stream_grant(double want_s, double rate_hz, int antennas, double bytes = STREAM_KEEP_BYTES) {
    if (!(want_s > STREAM_DEFAULT_S) || !(rate_hz > 0) || rate_hz > STREAM_KEEP_MAX_RATE || antennas < 1) return 0;
    const double fit = bytes / (4.0 * rate_hz * antennas);
    const double g = std::min(std::min(want_s, STREAM_KEEP_MAX_S), std::floor(fit * 10) / 10);   // 0.1 s steps
    return g > STREAM_DEFAULT_S ? g : 0;
}
// How far back from Host::time() a packet may start, the stream kept being
// kept_s (0 / <= STREAM_DEFAULT_S = the default stream)
inline double stream_reach(double kept_s) {
    return kept_s > STREAM_DEFAULT_S ? std::max(STREAM_DEFAULT_REACH_S, kept_s - STREAM_MARGIN_S) : STREAM_DEFAULT_REACH_S;
}

// A setting the panel shows for this decoder (sent with Decoder::option()).
// choices "" = free text, else "value=Label|value=Label|..." (a list).
// The value "" means "default" (the user cleared it). A list only known at
// run time (the services of a DAB ensemble) comes from
// Host::option_choices instead. hidden: the panel draws no control for it -
// it is set by clicking a table row whose key is one of its run-time choices
// (dab: a programme's row), a saved setting or DIGITAL_OPT; kraken_doa from
// before it shows the control as usual.
// secret: a list of named SECRETS the user enters (a private channel's key):
// the value never arrives through Decoder::option() but through
// Decoder::secrets() - the whole list -, kraken_doa keeps it in a store of its
// own (never in the VFO's settings, a recording or anything a browser or the
// AI assistant gets back) and the panel shows only the entries' labels. def
// and choices are ignored. Output decoded with an entry goes inside a
// PrivateScope (below). plugins/SDK.md "Secret options and private output".
// group, advanced, when: how the panel arranges the options (plugins/SDK.md
// "Option groups, the Settings panel, live option state"). group: a heading
// (<= 32 bytes of text, "" = none) - options with the same group are drawn
// together, where the group's first option is; on / off options ("0=Off|1=On")
// of a group that is not advanced become one strip of chips labelled with the
// group's name. advanced: drawn in the decoder's Settings panel instead of the
// row, under its group's heading. when: "key=value[|value...]" (key = another
// of this plugin's options): the control is drawn only while that option's
// value (its default when unset) is one of the values ("" = always). A
// kraken_doa or page from before them draws the option in the row as usual.
struct Option {
    const char* key = "";           // [a-z0-9_], <= 32 chars
    const char* label = "";
    const char* def = "";           // default value
    const char* choices = "";
    const char* help = "";
    bool hidden = false;            // (last: existing {key, label, def, choices, help} still compile)
    bool secret = false;            // (after hidden: {..., help, hidden} still compiles)
    const char* group = "";         // (after secret: every older initializer still compiles)
    bool advanced = false;
    const char* when = "";
};

// What an option's control shows right now (Host::option_state): set at run
// time by the plugin, kept by the host per option, drawn by the page over the
// declaration. state "" = normal, "inactive" = set but without effect now
// (drawn dimmed, still clickable), "hidden" = not drawn now (any other text =
// ""); badge: a short count / word shown on the control ("6"); note: added to
// the control's tip ("on the G1 band"). Limits in kp::wire (OPTION_BADGE_MAX,
// OPTION_NOTE_MAX); text is kept as kp::wire::clean_text leaves it
struct OptionState {
    std::string state;
    std::string badge;
    std::string note;
};

// One entry of a secret option (Decoder::secrets): the name the user gave it
// (1-64 bytes of UTF-8 without control characters - may be shown, e.g. a
// channel name) and the secret itself (1-1024 bytes of printable ASCII -
// NEVER print, log, show or send it anywhere: not in a fact, an event, a
// table, Host::log or an exception's text)
struct Secret {
    std::string label;
    std::string value;
};

// A position for the web UI's map (Host::map_point). Sending the same id again
// moves / updates the marker; it disappears after ttl_s without an update, or
// on Host::map_remove(id).
struct MapPoint {
    std::string id;                 // stable key within this decoder (ICAO address, callsign...), <= 32 chars
    double lat = NAN, lon = NAN;    // degrees, WGS84
    std::string label;              // short text next to the marker ("" = the id)
    std::string kind = "point";     // marker: "aircraft", "vehicle", "ship", "person", "station", "balloon" or "point"
    float heading = NAN;            // degrees true (rotates the marker), NAN = unknown
    float altitude_m = NAN;         // NAN = unknown
    float speed_kmh = NAN;          // NAN = unknown
    std::string info;               // details shown when the marker is clicked, lines separated by '\n'
    double ttl_s = 300;             // seconds without an update before it is removed (10 s .. 24 h)
};

// Who is transmitting right now (Host::talker) - e.g. the P25 unit ID from
// the link control. kraken_doa cuts the VFO's signal at these boundaries and
// runs the DoA on each talker's own samples, so every radio gets its own
// bearing (and its own heat map while driving) on the 🗺 Map.
struct Talker {
    std::string id;                 // unit / radio ID, stable per radio, <= 32 chars
    std::string label;              // shown next to it ("TG 1201", talker alias...), <= 64 chars
    // Host::time() where the transmission began (e.g. the call header) and
    // up to where it is CONFIRMED (the end of the last frame that passed its
    // checks). NAN = now. Only the samples in between are used, so report the
    // frame boundaries - not the moment the frame was decoded, which is later.
    double start_s = NAN;
    double end_s = NAN;
    // For protocols that carry several transmissions on one frequency at once
    // (DMR's two timeslots): each channel 0..7 has a talker of its own. Frames
    // that hold two talkers' signals are never used for either's DoA.
    int channel = 0;
    // One short PACKET (an ADS-B / Mode S message) instead of a transmission
    // in progress: kraken_doa computes the DoA from exactly the samples
    // start_s .. end_s - so give them to the sample (Host::time() of the
    // packet's first sample + its length) - and averages each talker's
    // packets over the last seconds. One call per packet that passed its
    // checks, no talker_end; channel is ignored. For moving talkers whose
    // packets are far shorter than a MUSIC frame (many aircraft at once).
    bool packet = false;
    // Packets only, optional: where the packet is in the VFO's band - its
    // centre in Hz from the frequency the plugin receives at 0 Hz, and its
    // width. kraken_doa then filters exactly that channel out of every
    // antenna before the DoA, so a packet on one channel isn't mixed with
    // another talker on a neighbouring channel of the same VFO (AIS:
    // 161.975 / 162.025 MHz in one 100 kHz VFO). NAN / 0 = the whole VFO.
    double freq_hz = NAN;
    double bw_hz = 0;
    // Packets only: average each talker's packets over about this many
    // seconds (0 = the host's 1.5 s, for fast movers sending often - ADS-B).
    // Slow movers that send every few seconds want more (AIS: 20 s).
    double avg_s = 0;
    // Packets only, optional: where the talker WAS when it sent this packet
    // (WGS84 degrees, altitude in metres above mean sea level) - its last
    // reported position moved on to the packet's time, NAN = unknown. With
    // it kraken_doa can calibrate the antenna array against the known
    // bearings (✈ array calibration from ADS-B aircraft). Only give a
    // position that is accurate to some tens of metres at that moment.
    double lat = NAN, lon = NAN, alt_m = NAN;
    // Packets only: how long kraken_doa keeps the talker (its bearing, its
    // history, its row in the 🗺 Map's 📡 DF list) after its last packet,
    // in seconds (0 = the host's: 2 min, or 30 x avg_s). Fixed transmitters
    // that send rarely want long (ISM devices: 24 h by default).
    double keep_s = 0;
    // Packets only, optional (multichannel plugins, Info::multichannel): the
    // packet's OWN spatial covariance over the m antennas of process_multi()
    // (m x m, row-major, Hermitian, any scale), measured from this
    // transmitter's signal alone - e.g. the lora plugin de-spreads every
    // decoded symbol with its own chirp on each antenna, so other
    // transmitters in the same samples stay spread out ("separation by
    // code"). kraken_doa then runs MUSIC (one source) on it instead of cutting
    // the packet out of its stream: no channel filter, no stream kept for it,
    // and it is NOT dropped for overlapping another talker's packet. m = 0 =
    // none (the host takes the packet's samples, as without it).
    int m = 0;
    std::vector<cf> cov;
};

// A transmitter whose direction an ARRAY plugin measured itself: its
// spatial covariance over the antennas (e.g. one transmitter of a single
// frequency network, told apart by its delay in every antenna's channel
// impulse response - the antennas' values at its tap, summed as v v^H over
// the snapshots). kraken_doa runs MUSIC with ONE source on it, with the
// receiver's array settings (and calibration), and makes it a talker of
// the VFO: its own lobe, bearing history and heat map while driving on the
// 🗺 Map's 📡 DF panel. Report each transmitter once per measurement (a
// burst); the host averages over avg_s and takes each report as a mobile DF
// record. Ids are the plugin's own (stable while it tracks the transmitter).
struct Spatial {
    std::string id;                 // <= 32 chars
    std::string label;              // <= 64 chars (e.g. "+12.4 us · -3 dB")
    double start_s = NAN;           // Host::time() of the samples it comes from (NAN = now)
    double end_s = NAN;
    int m = 0;                      // antennas (ArrayBlock::m)
    std::vector<cf> cov;            // m x m, row-major, Hermitian; any scale
    double delay_us = NAN;          // after the earliest transmitter of its group
    double power_db = NAN;          // relative to the strongest
    double snr_db = NAN;            // its peak above the estimation floor
    bool ref = false;               // the plugin's timing reference (strongest / first)
    double avg_s = 0;               // average over about this long (0 = the host's 3 s)
};

// A line plot in the decoder's tab (and in the 📡 DF panel of the map for
// array plugins): x0 + i dx against y[i]. Markers can name a talker / spatial
// id: clicking one shows that talker alone on the map. The latest plot
// replaces the previous one; send at most a few per second.
//
// Several plots, beside the video, a click that sets an option: give the plot
// an id (each id is its own plot; the latest with that id replaces it), place
// it beside the video display (Info::video plugins) and name the option a
// click sets - the page then shows the value under the pointer and a click
// sends it through the decoder-option path (saved per VFO, every browser
// sees it), as if typed into the option's field. Such a plot goes on the wire
// as PLOT_EX; a kraken_doa older than these fields ignores it (it shows
// nothing), while a plot without them is sent as before (PLOT).
struct PlotMarker {
    double x = 0;
    std::string label;              // short, e.g. "#2"
    std::string talker;             // a Talker / Spatial id ("" = none)
};
enum PlotPlace : int {
    PLOT_TAB = 0,                   // the decoder tab's row of plots (the default)
    PLOT_BESIDE_VIDEO = 1,          // right of the video display, one column per VFO
};
struct Plot {
    std::string title;              // "Channel impulse response"
    std::string x_unit, y_unit;     // "us", "dB"
    double x0 = 0, dx = 1;
    std::vector<float> y;           // <= 1000 points
    double y_min = NAN, y_max = NAN;   // NAN = from the data
    double threshold = NAN;         // a dashed horizontal line (NAN = none)
    std::vector<PlotMarker> markers;
    // --- PLOT_EX (any of these set; older hosts ignore such a plot) ---
    std::string id;                 // [A-Za-z0-9_.-], <= 32 chars; "" = the plugin's one plot. Shown in id order
    int place = PLOT_TAB;           // PlotPlace
    std::string click_option;       // a click sets this option (an Info::options key) to the x clicked
    std::string click_also;         // "key=value": a click also sets this option, when it isn't so already
                                    // (e.g. "mode=manual", so the clicked value takes effect)
    double click_snap = 0;          // > 0: the value snaps to the curve's highest point within +- this many
                                    // x units of the pointer (the page widens it to a few screen pixels)
    double click_step = 0;          // > 0: the value is rounded to a multiple of this (1 = whole numbers)
};

// A reconstructed picture for the decoder's tab (Host::video_frame): a
// width x height raster of pixels, drawn on a <canvas> in the panel and
// replaced by the next one. For decoders that rebuild an image from the
// signal - analog TV (PAL/NTSC luma) and screen-leakage reconstruction
// (TEMPEST). Send a few per second at most. The pixel buffer is row-major,
// top-left first; format picks the bytes per pixel. Keep width*height*bpp
// under kp::wire::MAX_PAYLOAD (1 MB) - downscale a bigger raster first (a
// GRAY8 frame may be up to ~1000x1000, an RGB24 one ~590x590); a frame over
// the limit is dropped, not truncated. Set Info::video so the panel shows
// the display.
struct VideoFrame {
    int width = 0;
    int height = 0;
    // 0 = GRAY8 (1 byte/pixel, 0 black .. 255 white),
    // 1 = RGB24 (3 bytes/pixel: R, G, B)
    int format = 0;
    const uint8_t* pixels = nullptr;   // width*height*bpp bytes, row-major
    std::string label;                 // caption overlaid on the frame, e.g. "1024x768 @ 60 Hz" ("" = none)
    // Encoding hints (the host compresses to JPEG before the wire; see the
    // VIDEO wire note). quality: JPEG quality 1..100 for a lossy encode, -1 =
    // host default (~60). lossless: encode this frame at max quality (JPEG has
    // no true lossless mode) - for a frozen / heavily averaged still. Both are
    // ignored when the host can't compress (it then sends raw pixels). You
    // always pass raw pixels here regardless.
    int quality = -1;
    bool lossless = false;
};

// Array plugins: one block of every antenna's samples (process_array)
struct ArrayBlock {
    int m = 0;                      // antennas: the array's elements in coherent mode, else 1 (the VFO's tuner)
    size_t n = 0;                   // samples per antenna
    double rate = 0;                // sample rate (Hz) - the VFO's (no resampling, no AFC)
    double t0 = 0;                  // Host::time() of the first sample (also time() during the call)
    bool gap = false;               // not contiguous with the previous block (a new burst, a retune, a drop)
    const cf* ch[8] = {};           // antenna k's n samples
};

struct Info {
    const char* id = "";            // directory name: [a-z0-9_-], <= 32 chars
    const char* name = "";          // shown in the mode list, e.g. "POCSAG"
    // the mode list's group heading, e.g. "Aviation" (case doesn't matter;
    // "" = "Other"). The shipped plugins use Two-way radio, Aviation, Marine
    // & distress, Paging & packet, ISM & IoT, Telemetry & tracking,
    // Broadcast & cellular - plugins/SDK.md
    const char* category = "";
    const char* description = "";   // one line (the panel's help text)
    const char* version = "1.0";
    // complex input rate process() gets (Hz). 0 = the VFO's own rate, whatever
    // the user set (no resampling - a decoder of carriers / pulses anywhere in
    // a narrow or a 2.4 MHz VFO: wildlife): Host::sample_rate() says which; a
    // change of the VFO's bandwidth restarts the plugin at the new rate (in
    // Auto detect on a narrower VFO: the rate of the stream it runs on, below)
    double sample_rate = 48000;
    // VFO bandwidth the signal needs (Hz). A plugin set on a VFO by hand: the
    // panel warns below it and offers to widen the VFO. In Auto detect on a
    // narrower VFO the host decodes the VFO's centre at the narrowest
    // efficient width >= this for the plugin (an internal stream - what it
    // would get from a VFO that wide); an older host left it out of Auto
    // detect below half of it
    double min_vfo_rate = 12500;
    const char* author = "";
    // Deprecated and ignored: which decoders run in the Digital Decoder's
    // "Auto detect" is the user's choice (the Auto detect ticks in the
    // sidebar's plugin list; every plugin takes part by default). Kept so
    // plugins that set it still compile.
    bool auto_detect = false;
    std::vector<Option> options;    // settings shown in the panel
    bool map = false;               // sends map points (Host::map_point): the panel offers "Plot on map"
    bool manual_only = false;       // never runs in Auto detect (no Auto detect tick in the plugin list)
    // > 0: picking the plugin for a VFO tunes the VFO (offset 0) and its tuner
    // to this frequency with the narrowest bandwidth >= min_vfo_rate; the VFO
    // is then drawn as a single line and can't be dragged (e.g. ADS-B 1090 MHz)
    double fixed_freq_hz = 0;
    bool voice = false;             // decodes voice (Host::audio): played with Demod "Digital"
    bool messages = false;          // sends free-text messages (Host::message): addresses in them become incidents
    bool talkers = false;           // reports who transmits (Host::talker): the DoA can be split per radio
    // true: like fixed_freq_hz, but the tuner stays where the user put it -
    // picking the plugin puts the VFO on its tuner's centre (offset 0) with
    // the narrowest bandwidth >= min_vfo_rate, drawn as a single line that
    // can't be dragged or resized; you move it by tuning the receiver (a
    // decoder of the whole band: ism, cells, dtv)
    bool lock_vfo = false;
    // "key=value" of one of your own options (e.g. "mode=all"): the same lock
    // as lock_vfo, but only while that option has that value on the VFO -
    // the tuner's whole 2.4 MHz on its centre (whatever min_vfo_rate says),
    // drawn as a line, the tuner left alone; with any other value the VFO is
    // an ordinary one (inmarsat_aero: "All channels in the spectrum"). "" =
    // none. A host from before it ignores it (the VFO is never locked)
    const char* lock_vfo_opt = "";
    // true: takes every antenna of a coherent array (Decoder::process_multi)
    // when kraken_doa has them - coherent mode with DoA on; otherwise (an
    // independent / wideband tuner, DoA off, an offline test of one channel)
    // it gets process() as usual
    bool multichannel = false;
    // ARRAY plugin: process_array() with every antenna's samples instead of
    // process() (sample_rate is then ignored: the VFO's rate). They come in
    // bursts of array_burst_s every array_period_s (contiguous inside a
    // burst; equal = all of them) - a 2.4 MHz VFO with 5 antennas is 48
    // MB/s on the pipe. Sends spatial covariances (Host::spatial)
    bool array = false;
    double array_burst_s = 0.25;
    double array_period_s = 1.0;
    // true: rebuilds a picture and sends it with Host::video_frame - the panel
    // shows a video display canvas (analog TV, screen-leakage reconstruction)
    bool video = false;
    // May ask the host to retune (Host::tune) - e.g. to search for a carrier
    // the VFO doesn't see yet. kraken_doa honours tune() only from plugins
    // that declare it
    bool tunes = false;
    // How long the VFO's Digital squelch stays open after the last valid
    // frame, in seconds (0 = the host's 1.5 s, for frames a few hundred ms
    // apart). A decoder that reports valid(start, end) for short pieces of a
    // continuous signal (analog_id: every 50 ms while the tone is there) sets it
    // shorter, so the squelch closes soon after the signal ends instead of
    // passing 1.5 s of noise after every transmission
    double squelch_hold_s = 0;
    // Reports a TRUNKED system (Host::trunk_system / grant / call, below):
    // kraken_doa can follow its calls - a temporary voice VFO with the right
    // decoder on each granted channel for the length of the call. Shown in
    // the plugin list; set it when the plugin sends grants or calls
    bool trunking = false;
    // true: Decoder::gap() tells the plugin of the samples the host dropped before a block (its
    // pipe was full: the plugin fell behind). A host from before it never calls gap(); so does a
    // host for a plugin that leaves this false (it never sees the message)
    bool gaps = false;
    // true: valid() marks that a signal is there - a tone, a carrier with an
    // ID, a pattern - not frames that passed a check code (CRC / FEC). In
    // Auto detect such a plugin yields to a checked one with two frames in
    // the window (or one, if that one already leads): a false claim can't
    // hold the VFO. Nothing else changes (squelch, DoA spans, talkers, the
    // plugin chosen by hand). An older host ignores it (analog_id)
    bool presence_only = false;
};

// --- Trunked systems ------------------------------------------------------
// A trunked radio system hands out traffic channels call by call on a
// control channel. A plugin that reads one reports what it hears there in a
// structured form (Host::trunk_system, trunk_channel, control_channel,
// grant, grant_end) and, running on a traffic channel, what that channel
// carries (Host::call); kraken_doa's trunk following then puts a voice VFO
// on each granted channel inside the receiver's 2.4 MHz for the length of
// the call. Every text below is cut to its limit (bytes, at a character
// boundary) and loses its control characters, on both ends of the pipe.

// A channel of a trunked system, as its signalling names it
struct TrunkChannel {
    // The channel as the system numbers it ("1-0412", "LCN 5", "412") - the
    // SAME text every time for the same physical channel: kraken_doa keys
    // the channel on it (and looks its frequency up in the user's channel
    // table by it). Always fill it; <= 32 bytes. A message whose channel has
    // no name is dropped
    std::string name;
    // The channel number alone when the system has one (for a "base + n x
    // step" plan the user enters), -1 = none
    long long number = -1;
    // The DOWNLINK frequency (Hz): what a receiver near the site hears - the
    // repeater's / base station's output. Give it whenever the signalling or
    // a standard band plan determines it (P25 identifier updates, TETRA
    // carrier numbers, DMR absolute parameters); NAN = the signalling doesn't
    // say and the plugin has no plan for it (the user's channel table then
    // decides). Never a guess. Resolution 1 Hz; <= 0 or > 6 GHz = NAN
    double freq_hz = NAN;
    // The channel's UPLINK frequency (Hz): what the radios transmit on - the
    // repeater's input. A DF receiver gets the site's bearing on the
    // downlink and the radio's own bearing here. Give it only when the
    // signalling or a standard plan gives it (P25 IDEN tx offset, TETRA
    // duplex spacing, DMR absolute parameters); NAN = not known, or the same
    // frequency (simplex, direct mode). freq_hz stays the downlink
    double uplink_hz = NAN;
    // TDMA timeslot on that frequency, 0-based (DMR timeslot 1 = 0, TETRA
    // timeslot 1 = 0, P25 Phase 2 slot 0 / 1), -1 = the whole channel (FDMA).
    // Outside -1..15 = -1
    int slot = -1;
};

// The system the plugin hears (Host::trunk_system). Send it when it becomes
// known or changes, and again now and then (every few seconds is fine - the
// host keeps the latest)
struct TrunkSystem {
    // The NETWORK's identity (not the site's), stable over restarts and the
    // same on every site of the network: [A-Za-z0-9._-], <= 48 bytes (other
    // characters become '_'), e.g. "BEE00.14C" (P25 WACN.system), "228-8889"
    // (TETRA MCC-MNC). "" = not known yet. kraken_doa prefixes your plugin id
    // and keeps under it what the user knows about the system (channel
    // frequencies, talkgroup names), so never put anything in it that
    // changes from site to site or from day to day
    std::string key;
    std::string name;        // how to show it ("P25 BEE00.14C"), <= 64 bytes
    std::string site;        // this site within it ("RFSS 5 site 9"), <= 64 bytes, "" = none
    bool control = false;    // this VFO is on a CONTROL channel (grants come from here)
};

// A channel assignment (Host::grant), as heard on the control channel - or
// on a traffic channel that carries them (late-entry / grant-update
// messages on a TDMA traffic channel)
struct Grant {
    TrunkChannel channel;    // where the call goes (name always; freq_hz when known)
    // Who is called: the talkgroup, or the called unit, as the system
    // writes it (decimal, or "32-1201"); <= 32 bytes
    std::string target;
    bool group = true;       // target is a talkgroup (false: one unit - a private call)
    std::string source;      // the calling unit, <= 32 bytes, "" = not in the message
    bool encrypted = false;  // the grant says the call is encrypted
    bool emergency = false;
    bool data = false;       // a data channel grant (the host does not follow these)
    // the repeat of a call in progress (grant update, late entry) rather
    // than its start - repeats are expected, see Host::grant
    bool update = false;
    // The plugin that decodes the traffic channel ("" = this one); a plugin
    // id ([a-z0-9_-], <= 32 bytes)
    std::string decoder;
    // How the traffic channel is heard: "" = the decoder's own voice (Demod
    // Digital); "nfm" = analogue FM speech (MPT1327). [a-z0-9_], <= 16 bytes
    std::string demod;
    // The traffic channel's width (Hz), 0 = the decoder's min_vfo_rate
    double bw_hz = 0;
    // Options for the traffic channel's decoder, by ITS Info::options keys:
    // the timeslot, the colour code / NAC / scrambling identity it needs
    // before it has heard them itself. Keys [a-z0-9_]{1,32} (not the host's
    // own wire::HOST_OPTIONS), values <= 100 bytes of wire::clean_text (valid
    // UTF-8 without control characters), at most 16 (others are dropped)
    std::vector<std::pair<std::string, std::string>> options;
};

// What a TRAFFIC channel carries right now, from its own signalling
// (Host::call) - the plugin running on a channel kraken_doa put there
struct Call {
    enum State : int { ENDED = 0, ACTIVE = 1, RELEASED = 2 };
    // ACTIVE: a transmission is on; ENDED: this transmission is over (the
    // terminator, or frames stopped), the channel may stay assigned (hang
    // time); RELEASED: the system cleared the channel (clear-down, call
    // termination / release)
    int state = ACTIVE;
    std::string target;      // as Grant::target; "" = not known (yet)
    bool group = true;       // as Grant::group
    std::string source;      // the transmitting unit, "" = not known (yet)
    int slot = -1;           // the TDMA slot of this call (TrunkChannel::slot), -1 = the whole channel
    bool encrypted = false, emergency = false;
};

class Host {
public:
    virtual ~Host() = default;
    // Channel fact (sidebar table): set or update a value; "" removes the key
    virtual void fact(const std::string& key, const std::string& value) = 0;
    // Log line. Identical texts within dedup_s seconds are dropped.
    virtual void event(const std::string& text, double dedup_s = 2.0) = 0;
    // A frame/message passed its checks (sync + FEC/CRC). Drives the
    // "receiving" state and the frame counter - call it ONLY for frames you
    // are confident in, never for every sync candidate.
    virtual void valid() = 0;
    // The same, also saying WHERE the frame was: Host::time() of its first
    // sample and of its end (like Talker::start_s / end_s). Prefer it: the
    // VFO's "Digital" squelch opens only on confirmed frames and takes the
    // DoA from exactly these samples (nothing before, between or after the
    // frames - noise, other signals). Counts as one valid frame. The default
    // (an older host) just counts it.
    virtual void valid(double start_s, double end_s) { (void)start_s; (void)end_s; valid(); }
    // Decoded audio, 8 kHz mono, nominal +-1. Only played while the user
    // listens to this VFO with Demod "Digital"; cheap to skip otherwise
    // (see voice_wanted()).
    virtual void audio(const float* pcm8k, size_t n) = 0;
    // The talker channel (Talker::channel - the DMR timeslot) the following
    // audio() belongs to, for protocols that carry several transmissions at
    // once but play one: kraken_doa's Voice to Text then names the radio on
    // THAT channel. Call it before audio() when it changes; -1 = unknown
    // (the default: the host guesses). Optional.
    virtual void audio_channel(int channel) { (void)channel; }
    // Short voice/call status for the UI ("" = none), e.g. "Call from 1234"
    virtual void voice_state(const std::string& s) = 0;
    // Measured carrier offset (Hz, + = signal above the VFO centre). The host
    // slowly steers its frequency correction from it. Optional.
    virtual void freq_error(float hz) = 0;
    // also report the messages a control channel repeats constantly: the
    // decoder tab's "Show all messages", or its Logging at "Log All"
    virtual bool verbose() const = 0;
    virtual bool voice_wanted() const = 0;   // someone is listening
    // Seconds of input processed so far (sample clock - deterministic in
    // offline tests, unlike the wall clock)
    virtual double time() const = 0;
    // true while the samples process() / process_multi() get are heimdall's
    // noise source (a calibration burst: the antennas are switched off), or
    // the moments right after a retune - broadband noise that is no signal.
    // A decoder that measures the band itself (the gnss plugin's jamming
    // monitor) ignores them. Always false offline and in an older host
    virtual bool calibrating() const { return false; }
    // true when the input arrives in real time - the live host, kraken_doa's debug playback, the
    // offline host's --realtime / --cpu-pace; false for a file read as fast as the plugin takes it
    // (the offline host without those, kraken_doa's offline engine - digi_test - wire REALTIME 0):
    // there is nothing to keep up with, and a plugin that sheds work under CPU load (the gnss
    // plugin's governor) stays off - an offline result must not depend on what else the machine
    // runs. True in an older host
    virtual bool realtime() const { return true; }
    // The rate process() / process_multi() get (Hz): Info::sample_rate, or
    // the VFO's rate for a plugin that declares 0 - known from the
    // constructor on. NAN = an older host
    virtual double sample_rate() const { return NAN; }
    // A position for the web UI's 🗺 Map (see MapPoint). Cheap to call often:
    // updates are sent to the browsers about once a second.
    virtual void map_point(const MapPoint& p) { (void)p; }
    // Takes the point off the map (e.g. the aircraft is out of range)
    virtual void map_remove(const std::string& id) { (void)id; }
    // A free-text message the decoder received (a pager text...). kraken_doa
    // looks for a street address in it (OpenStreetMap streets around the
    // station) and puts the incident on the 🗺 Map. from = who sent / was
    // paged ("RIC 1234567"). Set Info::messages.
    virtual void message(const std::string& from, const std::string& text) { (void)from; (void)text; }
    // A raw frame for the decoder data log (the VFO's Logging set to "Log
    // All", logging to disk allowed): one line of text - e.g. a Mode S message in hex, an APRS
    // packet in TNC2 format. Only while raw_wanted() (it costs CPU / disk).
    virtual bool raw_wanted() const { return false; }
    virtual void raw(const std::string& data) { (void)data; }
    // A live table in the panel (e.g. the aircraft ADS-B hears): the column
    // headings once, then rows by key (the same key again = update). A row
    // not updated for 10 minutes (or table_keep()) is dropped; table_remove()
    // drops it now. No columns (and no rows left) = no table shown.
    virtual void table_columns(const std::vector<std::string>& cols) { (void)cols; }
    virtual void table_row(const std::string& key, const std::vector<std::string>& cells) { (void)key; (void)cells; }
    virtual void table_remove(const std::string& key) { (void)key; }
    // How long a row stays without an update, in seconds (60 s .. 7 days;
    // default 10 min) - devices that report rarely want long (ism: 24 h)
    virtual void table_keep(double seconds) { (void)seconds; }
    // The details of a table row (key as in table_row): label / value lines
    // the panel shows when the user opens the row (▸) - everything known
    // about it that doesn't fit the columns. Send again when they change
    // (replaces them; at most 200 lines); they go with the row.
    virtual void table_detail(const std::string& key, const std::vector<std::pair<std::string, std::string>>& lines) {
        (void)key;
        (void)lines;
    }
    // The talker of the transmission in progress (see Talker). Call it again
    // with the same id as frames keep passing (end_s moves on); a different id
    // on the same channel ends the previous talker where the new one starts.
    // Cheap - once per frame is fine. Set Info::talkers.
    virtual void talker(const Talker& t) { (void)t; }
    // The channel's transmission ended at Host::time() at_s (NAN = now): e.g.
    // on the terminator frame, or when frames stopped coming without one
    virtual void talker_end(double at_s = NAN, int channel = 0) { (void)at_s; (void)channel; }
    // Forget a talker now (its bearing, history and row in the 📡 DF list) -
    // e.g. ism drops its unknown devices when the user turns them off
    virtual void talker_forget(const std::string& id) { (void)id; }
    // Ask the host to keep the VFO's stream about `seconds` long for your
    // packets (Talker::packet) instead of STREAM_DEFAULT_S: for a decoder that
    // learns WHO sent a long signal only at its end (an FM fox's callsign after
    // a 15 s tune) and then reports packets for all of it. Once is enough (the
    // constructor is fine); it stands until the process ends; <= 1.5 withdraws
    // it. The host grants what stream_grant() allows for the VFO's rate and
    // antennas (and its memory) and tells the plugin: stream_reach_s() follows
    // the grant. Costs memory (14.4 MB for 30 s at 24 kHz, 5 antennas) and is
    // kept for as long as the request stands - ask only if you use it. An older
    // host ignores the request: stream_reach_s() stays at the default.
    virtual void keep_stream(double seconds) { (void)seconds; }
    // How far before Host::time() a packet you report now may start (seconds):
    // STREAM_DEFAULT_REACH_S (1.25) until the host granted a longer stream,
    // then stream_reach(grant) - the grant less the samples queued for you.
    // A packet starting further back is dropped by the host (too late, its
    // samples gone). It can change at any time (a new VFO rate or antenna
    // count, a restart): read it when you send, don't cache it.
    virtual double stream_reach_s() const { return STREAM_DEFAULT_REACH_S; }
    // The receiver's location (sidebar → Station Information), if it has one:
    // a reference for local position decoding, distances, range checks
    virtual bool station(double* lat, double* lon) const { (void)lat; (void)lon; return false; }
    // The radio frequency (Hz) at 0 Hz of process()'s input: the VFO's centre
    // plus the host's frequency correction. NAN = unknown (an older host, or
    // an offline test of a file without --rf / an "rf_hz" sidecar). It can
    // change between process() calls; a retune also calls reset(). Lets a
    // decoder name the channel it receives (a DME channel from its reply
    // frequency) or find the channels inside a wide VFO.
    virtual double rf_hz() const { return NAN; }
    // Always false: the input is never mirrored (a signal at +f Hz in
    // process()'s input is on rf_hz() + f). It was the decoders' "invert"
    // option, removed 2026-11-19; kept so plugin sources that call it build
    virtual bool rf_inverted() const { return false; }
    // Array plugins: a transmitter's spatial covariance (see Spatial)
    virtual void spatial(const Spatial& s) { (void)s; }
    // ... and that transmitter is gone (lost, or the plugin stopped
    // separating): the host forgets the talker at once - its bearing, the
    // 📡 DF panel's entry - instead of 2 minutes after its last report.
    // id "" = every spatial talker of this plugin
    virtual void spatial_remove(const std::string& id) { (void)id; }
    // A line plot for the decoder's tab, or beside the video display (see Plot)
    virtual void plot(const Plot& p) { (void)p; }
    // A reconstructed picture for the decoder's tab (see VideoFrame): the
    // latest frame is drawn on a canvas and replaces the previous one. Set
    // Info::video. The default (an older host) drops it.
    virtual void video_frame(const VideoFrame& f) { (void)f; }
    // Someone is watching the picture (a browser shows the video display):
    // while false, video_frame() drops frames at once, so a decoder can skip
    // the render / scaling that only feeds it (keep reconstructing, so the
    // picture is ready when a viewer opens the panel). true on a host that
    // doesn't say (older hosts, offline tests).
    virtual bool video_wanted() const { return true; }
    // The choices of one of Info::options, known only at run time (the
    // services a DAB ensemble carries): the panel shows the option as a list
    // of these (value, label) pairs instead of its declared choices / text
    // field; a pick arrives through Decoder::option() as usual. Replaces the
    // previous list; {} = none (back to the declaration). Pairs, not the
    // "value=Label|..." text: a label from the air can't add entries. At
    // most 100 choices, value <= 100 bytes without control characters
    // (others are dropped), label <= 80 bytes (longer is cut; "" = the
    // value), 32 KB for all of a decoder's lists. The setting stays free
    // text: one that is none of the values gets an entry of its own in the
    // panel - better, list it yourself saying what it selects. Values should
    // stay valid (an ID, not a position). Send it when the list changes, not
    // on every update. The host
    // forgets it when the plugin restarts and on reset() (a retune) - send
    // it again then. An older host ignores it (the text field / declared
    // list stays).
    virtual void option_choices(const std::string& key, const std::vector<std::pair<std::string, std::string>>& choices) {
        (void)key;
        (void)choices;
    }
    // What one of Info::options' controls shows right now (see OptionState):
    // dimmed while it has no effect ("inactive" + a note saying why), not drawn
    // ("hidden"), a badge with a live count. key = one of your declared, non-secret
    // options (others are dropped, by both ends). Replaces the option's previous
    // state; an all-empty OptionState = back to normal. Call it whenever you like:
    // the SDK sends only a change (an identical repeat is dropped) - but not more
    // than about once per option per second. The host forgets every state when
    // the plugin restarts and on reset() (a retune) - set them again then. An
    // older host ignores it (the controls stay as declared)
    virtual void option_state(const std::string& key, const OptionState& s) {
        (void)key;
        (void)s;
    }
    // Ask the host to retune so that rf_hz is at 0 Hz of the input (Info::tunes
    // plugins only): in coherent mode the receiver retunes - every VFO on it
    // moves along -, in independent mode the VFO's own tuner. Fire and
    // forget: done, the plugin gets reset() and a new rf_hz(); refused (out
    // of the tuner range, wideband scan mode ...), nothing changes and the
    // decoder's event log says why. false = this host can't (offline tests).
    // Each retune makes heimdall recalibrate for a few seconds - search a
    // band step by step, not continuously.
    virtual bool tune(double rf_hz) { (void)rf_hz; return false; }
    // --- Trunked systems (see TrunkChannel ...; set Info::trunking) ---
    // An older host ignores all six (the defaults do nothing): keep the
    // events / facts you show anyway - these are for the host's trunk
    // following, not a replacement of the panel's text.
    // The system this VFO hears: its network identity, the site, whether
    // this is a control channel
    virtual void trunk_system(const TrunkSystem& s) { (void)s; }
    // The system announced where a channel is (a band-plan entry, a channel
    // list): the host keeps it in the system's channel table
    virtual void trunk_channel(const TrunkChannel& c) { (void)c; }
    // The system's control channel is (now) HERE - a rest channel that
    // moved, an announced control channel change: the host moves this VFO
    // there when it can (inside the receiver's 2.4 MHz)
    virtual void control_channel(const TrunkChannel& c) { (void)c; }
    // A channel grant: once per grant message HEARD - repeats (grant
    // updates, a grant sent twice) are fine and expected: the host
    // de-duplicates them and takes them as the call's keep-alive. Fill
    // channel.name always, channel.freq_hz whenever the signalling or a
    // standard plan determines it (else NAN - the user's channel table
    // decides), the traffic decoder's options it needs to start
    virtual void grant(const Grant& g) { (void)g; }
    // The system took the channel back, as heard on the control channel (a
    // channel release / deassignment); same name as in the grant
    virtual void grant_end(const TrunkChannel& c) { (void)c; }
    // On a TRAFFIC channel: what it carries - when a call starts, when its
    // target / source / encryption become known or change, and when it ends
    // (Call::ENDED: the transmission is over; Call::RELEASED: the system
    // cleared the channel). Repeats are fine (once per superframe is plenty).
    // talker() / valid() stay as they are (the DoA per radio, the Digital
    // squelch): call() doesn't replace them
    virtual void call(const Call& c) { (void)c; }
    // --- Private output (secret options) ---
    // Everything sent from now until the next private_scope() call (events,
    // table rows and details, map points, talkers, messages, raw frames) was
    // decoded with these secret entries (their Secret::label). {} ends the
    // scope. kraken_doa shows such output live, and keeps it (the decoder
    // log, the AI assistant, array calibration, forwarding) only when the
    // user turned Keep on for EVERY label's entry. Use PrivateScope (below)
    // rather than calling it by hand. Facts, valid(), audio and Host::log are
    // not scoped. An older host ignores it.
    virtual void private_scope(const std::vector<std::string>& labels) { (void)labels; }
    // Debug output (stderr; shown in the plugin's log tail). Do NOT print to
    // stdout: in live mode it carries the binary protocol (the host redirects
    // printf/std::cout to stderr anyway).
    virtual void log(const std::string& text) = 0;
};

class Decoder {
public:
    explicit Decoder(Host& h) : host(h) {}
    virtual ~Decoder() = default;
    // n complex samples at Info::sample_rate
    virtual void process(const cf* x, size_t n) = 0;
    // Every antenna of a coherent array (Info::multichannel): x[k][i] =
    // antenna k's sample i, m antennas (2..8), n samples each, at
    // Info::sample_rate - sample-synchronous and on one frequency (gains and
    // phases need not be calibrated). The default decodes antenna 0
    virtual void process_multi(const cf* const* x, int m, size_t n) {
        (void)m;
        process(x[0], n);
    }
    // Array plugins (Info::array): every antenna's samples in bursts, at the
    // VFO's rate (process() is then not called)
    virtual void process_array(const ArrayBlock& b) { (void)b; }
    // Drop all state (VFO retuned / decoder restarted)
    virtual void reset() {}
    // Info::gaps plugins: n samples (per antenna, at Info::sample_rate) were dropped between the
    // last block and the next one - the host's pipe to the plugin was full, its queue dropped a
    // block, kraken_doa dropped packets before the decimation, or heimdall told sets missing
    // (8091 phase_state bits 16-31: its conversion fell behind, a flush, a slow connection).
    // Called before the first block after the cut; several cuts in a row may come as one count,
    // or as calls one after another with no block between them (add them up). host.time()
    // doesn't count them (it is the input processed). Not covered: a heimdall before 2026-12-16
    // (it tells nothing), the packets kraken_doa skips while heimdall retunes, the part of a
    // heimdall L1 flush that never became a set
    virtual void gap(uint64_t n) { (void)n; }
    // An option: "verbose" = "0"|"1", or one of Info::options ("" = default)
    virtual void option(const std::string& key, const std::string& value) { (void)key; (void)value; }
    // The entries of one of Info::options with secret = true: all of them,
    // each time the list changes, and once at start (possibly empty). A
    // secret option's value never arrives through option(). Keep the values
    // in memory only and never print them (see Secret)
    virtual void secrets(const std::string& key, const std::vector<Secret>& entries) {
        (void)key;
        (void)entries;
    }
protected:
    Host& host;
};

// Host::private_scope for a block: everything sent while it lives is private
// to these entries' labels. Don't nest them (the inner one's end ends the
// scope): give one scope every label that contributed
//   { kp::PrivateScope ps(host, {entry.label}); host.event(...); host.table_row(...); }
struct PrivateScope {
    Host& h;
    PrivateScope(Host& h, const std::vector<std::string>& labels) : h(h) { h.private_scope(labels); }
    ~PrivateScope() { h.private_scope({}); }
    PrivateScope(const PrivateScope&) = delete;
    PrivateScope& operator=(const PrivateScope&) = delete;
};

}  // namespace kp

// Defined by KRAKEN_PLUGIN in the plugin's source
kp::Info kp_plugin_info();
std::unique_ptr<kp::Decoder> kp_plugin_create(kp::Host& host);

#define KRAKEN_PLUGIN(CLASS, ...)                                                          \
    kp::Info kp_plugin_info() { return kp::Info __VA_ARGS__; }                             \
    std::unique_ptr<kp::Decoder> kp_plugin_create(kp::Host& host) {                        \
        return std::make_unique<CLASS>(host);                                              \
    }

// ---------------------------------------------------------------------------
// Wire protocol between kraken_doa and a plugin process (--serve mode).
// Not needed by plugin authors - plugin_host.cpp and kraken_doa implement it.
// Every message: uint32 type, uint32 payload length (little-endian), payload.
// ---------------------------------------------------------------------------
namespace kp::wire {
constexpr uint32_t MAX_PAYLOAD = 1u << 20;
// kraken_doa -> plugin
constexpr uint32_t SAMPLES = 1;        // complex float32 pairs at Info::sample_rate
constexpr uint32_t OPTION = 2;         // "key=value"
constexpr uint32_t RESET = 3;          // empty
constexpr uint32_t VOICE_WANTED = 4;   // 1 byte, 0/1
constexpr uint32_t SYNC = 5;           // uint32 id: answered with SYNC_DONE once everything before it is processed
constexpr uint32_t STATION = 6;        // "lat,lon" (degrees) of the receiver, "" = unknown
constexpr uint32_t RF = 7;             // "rf_hz": RF at the input's 0 Hz, "" = unknown (an older host may add ",0" / ",1")
// uint32 m (2..8 antennas), then n x m complex int16 (I, Q) - sample by
// sample, antenna 0 first; value = int16 / MC_SCALE (Info::multichannel)
constexpr uint32_t SAMPLES_MC = 8;
constexpr float MC_SCALE = 8192.0f;
// array plugins: uint32 m, uint32 n, uint32 flags (1 = gap), float32 scale,
// float64 rate, float64 t0, then n x m int16 I/Q pairs (sample-major:
// sample 0 of antenna 0..m-1, sample 1...); value = int16 * scale
constexpr uint32_t SAMPLES_ARRAY = 9;
// Decoder::secrets: key '\0' then label '\0' value '\0' per entry - the
// option's whole list (only the key = none). Entries outside the limits below
// are dropped (both ends check). Never sent to a plugin the AI assistant
// changed and the user has not trusted
constexpr uint32_t SECRETS = 10;
// 1 byte 0 / 1: the samples that follow are calibration noise (Host::calibrating);
// sent when it changes. Plugins of an older SDK ignore it. (10 on the gnss
// branch until main took 10 for SECRETS, 2026-12-14)
constexpr uint32_t CAL = 11;
// uint64 n: the samples (per antenna, at the plugin's input rate) the host dropped before the
// next SAMPLES / SAMPLES_MC block (Decoder::gap). Sent only to a plugin whose --info says
// "gaps":true; SAMPLES_ARRAY keeps its own gap flag. Taken host -> plugin numbers: 1-13
// (SAMPLES 1 .. RF 7, SAMPLES_MC 8, SAMPLES_ARRAY 9, SECRETS 10, CAL 11, GAP 12, REALTIME 13);
// 14-15 free; plugin -> host from 16
constexpr uint32_t GAP = 12;
// 1 byte 0 / 1: the samples arrive in real time (Host::realtime). A host that feeds them as fast
// as the plugin reads (kraken_doa's offline engine, digi_test) sends 0 after the start; the live
// host sends nothing (no message = 1). Plugins of an older SDK ignore it
constexpr uint32_t REALTIME = 13;
// plugin -> kraken_doa
constexpr uint32_t FACT = 16;          // key '\0' value ("" value = remove)
constexpr uint32_t EVENT = 17;         // float32 dedup_s, text
constexpr uint32_t VALID = 18;         // empty, or start_s '\0' end_s (decimal text, Host::valid(start, end))
constexpr uint32_t AUDIO = 19;         // float32 samples, 8 kHz
constexpr uint32_t VOICE_STATE = 20;   // text
constexpr uint32_t FREQ_ERROR = 21;    // float32 Hz
constexpr uint32_t SYNC_DONE = 22;     // uint32 id of the SYNC
// fields separated by '\0': id, lat, lon, label, kind, heading, altitude_m,
// speed_kmh, ttl_s, info (numbers as decimal text, "" = unknown)
constexpr uint32_t MAP_POINT = 23;
constexpr uint32_t MAP_REMOVE = 24;    // id
constexpr uint32_t TABLE_COLUMNS = 25; // column headings, '\0'-separated
constexpr uint32_t TABLE_ROW = 26;     // key '\0' cell '\0' cell ...
constexpr uint32_t TABLE_REMOVE = 27;  // key
constexpr uint32_t MESSAGE = 28;       // from '\0' text
constexpr uint32_t RAW = 29;           // one raw frame (text) for the decoder data log
// id '\0' label '\0' start_s '\0' end_s ['\0' channel ['\0' flags ['\0'
// freq_hz '\0' bw_hz '\0' avg_s ['\0' lat '\0' lon '\0' alt_m ['\0'
// keep_s ['\0' m '\0' cov]]]]]]: Host::time() seconds as decimal text (7
// decimals: a sample at 2.4 MHz is 0.4 us); no channel field = channel 0;
// flags "p" = Talker::packet; freq_hz "" = NAN; the position fields only on
// packets that have one (empty when keep_s follows without a position; keep_s
// "0" when the covariance follows without it); cov = Talker::cov, m*m
// "re,im" pairs comma-separated, row-major (as SPATIAL's)
constexpr uint32_t TALKER = 30;
constexpr uint32_t TALKER_END = 31;    // at_s ['\0' channel] (decimal text)
constexpr uint32_t TABLE_KEEP = 32;    // seconds (decimal text): Host::table_keep
constexpr uint32_t TALKER_FORGET = 33; // id: Host::talker_forget
constexpr uint32_t AUDIO_CHANNEL = 34; // int32 channel (-1 = unknown): Host::audio_channel
// id '\0' label '\0' start_s '\0' end_s '\0' delay_us '\0' power_db '\0'
// snr_db '\0' ref (0/1) '\0' avg_s '\0' m '\0' cov: m*m "re,im" pairs
// comma-separated, row-major (decimal text, "" = NAN)
constexpr uint32_t SPATIAL = 35;
// title '\0' x_unit '\0' y_unit '\0' x0 '\0' dx '\0' y_min '\0' y_max '\0'
// threshold '\0' y (comma-separated) then per marker '\0' x '\0' label
// '\0' talker
constexpr uint32_t PLOT = 36;
constexpr uint32_t TUNE = 37;          // rf_hz (decimal text): Host::tune
constexpr uint32_t TABLE_DETAIL = 38;  // key '\0' label '\0' value '\0' label '\0' value ...
constexpr uint32_t SPATIAL_REMOVE = 39;  // id ("" = all of this plugin's): Host::spatial_remove
// A reconstructed picture (Host::video_frame). Payload, little-endian:
// uint16 width, uint16 height, uint8 format (0 GRAY8, 1 RGB24), uint8 encoding
// (0 = raw pixels, 2 = JPEG bitstream), uint16 label_len, label_len bytes
// (UTF-8, no NUL), then the image data: for encoding 0, width*height*bpp raw
// pixel bytes row-major (bpp = 1 GRAY8 / 3 RGB24); for encoding 2, a JPEG
// bitstream of the width x height frame (the browser decodes it natively;
// GRAY8 is a native grayscale JPEG, format still says whether the source was
// gray or colour). The host encodes to JPEG when it was built with
// libjpeg-turbo (and the result is smaller), otherwise it sends raw; either
// way the payload stays under MAX_PAYLOAD and a frame that still would not fit
// is dropped, never truncated. width/height are the frame's own size (not
// downscaled for the wire once compressed).
constexpr uint32_t VIDEO = 40;
// A plot with any of Plot's PLOT_EX fields (id, place, click_*): E (the count
// of extension fields that follow, decimal text) '\0' id '\0' place '\0'
// click_option '\0' click_also '\0' click_snap '\0' click_step, then '\0' and
// the PLOT payload as above. A reader takes the extension fields it knows
// and skips the rest of the E (later SDKs may add some); older kraken_doa
// builds ignore the message.
constexpr uint32_t PLOT_EX = 41;
// key '\0' value '\0' label '\0' value '\0' label ... (only the key = no
// choices): Host::option_choices. Hosts before it ignore the type (as every
// unknown type)
constexpr uint32_t OPTION_CHOICES = 42;
// Host::option_choices limits (both ends enforce them)
constexpr size_t CHOICES_MAX = 100, CHOICE_VALUE_MAX = 100, CHOICE_LABEL_MAX = 80;
// Trunked systems (Host::trunk_system ... call). Text fields '\0'-separated,
// numbers as decimal text ("" = unknown: NAN, -1), frequencies to 1 Hz
// ("%.1f"). A channel (CH below) is: name '\0' number '\0' freq_hz '\0' slot
// '\0' uplink_hz (a reader given four fields takes uplink_hz NAN). Every
// reader ignores extra trailing fields. Older hosts ignore the types
// key '\0' name '\0' site '\0' control (0/1)
constexpr uint32_t TRUNK_SYSTEM = 43;
constexpr uint32_t TRUNK_CHANNEL = 44;     // CH: Host::trunk_channel
constexpr uint32_t CONTROL_CHANNEL = 45;   // CH: Host::control_channel
// E (the count of fixed fields that follow, decimal text, < 100: a host
// rejects a GRANT whose E has more than two digits) '\0' name '\0'
// number '\0' freq_hz '\0' slot '\0' target '\0' group (0/1) '\0' source
// '\0' flags (letters: e encrypted, m emergency, d data, u update) '\0'
// decoder '\0' demod '\0' bw_hz '\0' uplink_hz, then option key '\0' value
// '\0' key '\0' value ... A reader takes the fixed fields it knows (a
// missing one = its default) and skips the rest of the E, so later SDKs
// can add fixed fields (as PLOT_EX)
constexpr uint32_t GRANT = 46;
constexpr uint32_t GRANT_FIXED = 12;       // the fixed fields this SDK writes
constexpr uint32_t GRANT_END = 47;         // CH: Host::grant_end
// state (0 ENDED, 1 ACTIVE, 2 RELEASED) '\0' target '\0' group (0/1) '\0'
// source '\0' slot '\0' flags (e encrypted, m emergency)
constexpr uint32_t CALL = 48;
// Host::private_scope: the labels joined by '\n' ("" = the scope ends). Every
// message after it until the next PRIVATE belongs to the scope. Older hosts
// ignore the type
constexpr uint32_t PRIVATE = 49;
// secret entries (Secret, SECRETS; both ends enforce them)
constexpr size_t SECRET_LABEL_MAX = 64;     // bytes, valid UTF-8 without control characters (clean_text)
constexpr size_t SECRET_VALUE_MAX = 1024;   // bytes, printable ASCII (0x20..0x7E)
constexpr size_t SECRETS_MAX = 16;          // entries per secret option
// seconds wanted (decimal text, "0" = withdrawn): Host::keep_stream. kraken_doa
// answers with the OPTION "stream_kept=S" (seconds of stream it keeps for the
// VFO's packets now, 0 = none yet / the default) - again whenever it changes.
// Hosts before it ignore the type and answer nothing: the plugin keeps the
// default reach
constexpr uint32_t STREAM_KEEP = 50;
// key '\0' state '\0' badge '\0' note: Host::option_state (a reader ignores
// fields after these). Only for a declared, non-secret option; sent on change.
// Hosts before it ignore the type
constexpr uint32_t OPTION_STATE = 51;
// Host::option_state limits (both ends enforce them: option_state_clean)
constexpr size_t OPTION_BADGE_MAX = 12;     // bytes of clean_text
constexpr size_t OPTION_NOTE_MAX = 160;     // bytes of clean_text
// kp::Option: the options of a plugin kraken_doa takes (the rest are dropped),
// a group's bytes of clean_text, a when's bytes (else "" = always)
constexpr size_t OPTIONS_MAX = 48;
constexpr size_t OPTION_GROUP_MAX = 32;
constexpr size_t OPTION_WHEN_MAX = 256;
// limits (both ends enforce them: the plugin side cuts / drops, kraken_doa
// checks everything again): bytes, cut at a character boundary
constexpr size_t TRUNK_KEY_MAX = 48;      // TrunkSystem::key ([A-Za-z0-9._-], others -> '_')
constexpr size_t TRUNK_TEXT_MAX = 64;      // TrunkSystem::name / site
constexpr size_t TRUNK_NAME_MAX = 32;      // TrunkChannel::name
constexpr size_t TRUNK_ID_MAX = 32;        // Grant / Call target, source; Grant::decoder
constexpr size_t TRUNK_DEMOD_MAX = 16;     // Grant::demod ([a-z0-9_])
constexpr size_t TRUNK_OPTIONS_MAX = 16;   // Grant::options (key [a-z0-9_]{1,32})
constexpr size_t TRUNK_OPTION_VALUE_MAX = 100;   // no control characters
constexpr int TRUNK_SLOT_MAX = 15;         // slot -1..15
constexpr double TRUNK_FREQ_MAX_HZ = 6e9;  // freq_hz / uplink_hz in (0, 6 GHz] as sent ("%.1f"), else NAN
// (raw_wanted() is the OPTION "log_raw=0|1" kraken_doa sends; video_wanted()
// the OPTION "video_wanted=0|1" it sends to Info::video plugins - 1 until then;
// stream_reach_s() follows the OPTION "stream_kept=S", the answer to STREAM_KEEP)

// The OPTION keys the host sends itself (Host::verbose, raw_wanted,
// video_wanted, stream_reach_s): never a plugin's own option - a Grant's
// options drop them (both ends)
inline constexpr const char* HOST_OPTIONS[] = {"verbose", "log_raw", "video_wanted", "stream_kept"};
inline bool host_option(const std::string& key) {
    for (const char* k : HOST_OPTIONS)
        if (key == k) return true;
    return false;
}

// The text of the trunk messages as both ends keep it (the plugin side
// before sending, kraken_doa again on receipt), so a name is the same bytes
// everywhere: valid UTF-8 (malformed sequences, overlong forms, surrogates
// and code points past U+10FFFF dropped), without C0 controls, DEL and C1
// controls (U+0080..U+009F), cut to at most max bytes at a character boundary
inline std::string clean_text(const std::string& in, size_t max) {
    std::string s;
    s.reserve(in.size() < max ? in.size() : max);
    const auto* p = reinterpret_cast<const unsigned char*>(in.data());
    const size_t n = in.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = p[i];
        size_t len = 0;   // the sequence's length, 0 = drop this byte
        if (c < 0x80) {
            len = c >= 0x20 && c != 0x7F ? 1 : 0;
        } else if (c >= 0xC2 && c <= 0xF4) {
            len = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            // the second byte's range excludes overlongs, surrogates and > U+10FFFF
            const unsigned char lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
            const unsigned char hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
            if (i + len > n || p[i + 1] < lo || p[i + 1] > hi) len = 0;
            for (size_t k = 2; len && k < len; k++)
                if ((p[i + k] & 0xC0) != 0x80) len = 0;
            if (len == 2 && c == 0xC2 && p[i + 1] < 0xA0) len = 0;   // U+0080..U+009F (C1)
        }
        if (!len) {
            i++;
            continue;
        }
        if (s.size() + len > max) break;   // cut at this character's start
        s.append(in, i, len);
        i += len;
    }
    return s;
}

// A secret entry within the limits: label 1..SECRET_LABEL_MAX bytes that
// clean_text leaves as they are, value 1..SECRET_VALUE_MAX printable ASCII
inline bool secret_label_ok(const std::string& label) {
    return !label.empty() && label.size() <= SECRET_LABEL_MAX && clean_text(label, SECRET_LABEL_MAX) == label;
}
inline bool secret_value_ok(const std::string& value) {
    if (value.empty() || value.size() > SECRET_VALUE_MAX) return false;
    for (unsigned char c : value)
        if (c < 0x20 || c > 0x7E) return false;
    return true;
}

// An OptionState within the limits, as both ends keep it: a state other than
// "inactive" / "hidden" is "", badge and note through clean_text (control
// characters dropped, cut at a character boundary)
inline OptionState option_state_clean(const OptionState& in) {
    OptionState s;
    s.state = in.state == "inactive" || in.state == "hidden" ? in.state : "";
    s.badge = clean_text(in.badge, OPTION_BADGE_MAX);
    s.note = clean_text(in.note, OPTION_NOTE_MAX);
    return s;
}

// kp::Option::key's rule: [a-z0-9_], 1..32
inline bool option_key_ok(const std::string& k) {
    if (k.empty() || k.size() > 32) return false;
    for (char c : k)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

// kp::Option::when as kraken_doa takes it: "key=value[|value...]", key by
// option_key_ok, at least one value, no control characters, at most
// OPTION_WHEN_MAX bytes - else "" (always drawn). (kraken_doa also drops one
// whose key is none of the plugin's options)
inline std::string option_when_clean(const std::string& w) {
    const size_t eq = w.find('=');
    if (w.size() > OPTION_WHEN_MAX || eq == std::string::npos || eq + 1 >= w.size() || !option_key_ok(w.substr(0, eq)) ||
        clean_text(w, w.size()) != w)
        return "";
    return w;
}
}  // namespace kp::wire
