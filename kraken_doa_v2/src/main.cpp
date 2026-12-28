#include "globals.hpp"
#include "load_guard.hpp"
#include "config.hpp"
#include "net_ports.hpp"
#include "utils/log_sanitize.hpp"
#include "signal_processing/fft_processor.hpp"
#include "signal_processing/noise_floor.hpp"
#include "signal_processing/fm_demodulator.hpp"
#include "signal_processing/audio_mixer.hpp"
#include "signal_processing/beamformer.hpp"
#include "decimator_manager.hpp"
#include "scanner_manager.hpp"
#include "continuous_scanner.hpp"
#include "sf_scanner.hpp"
#include "edu_cal.hpp"
#include "edu_stats_service.hpp"
#include "trunk_follow.hpp"
#include "networking/websocket_server.hpp"
#include "networking/data_receiver.hpp"
#include "networking/tcp_client.hpp"
#include "networking/gpsd_client.hpp"
#include "networking/web_mapper.hpp"
#include "station_info.hpp"
#include "utils/ring_buffer.hpp"
#include "utils/system_stats.hpp"
#include "utils/status_dashboard.hpp"
#include "utils/platform.hpp"
#include "utils/version_info.hpp"
#include "app_version.hpp"
#include "channel_manager.hpp"
#include "settings_store.hpp"
#include "utils/parse_num.hpp"
#include "doa_logger.hpp"
#include "ai_manager.hpp"
#include "incidents.hpp"
#include "saved_freqs.hpp"
#include "voice2text.hpp"
#include "decoder_log.hpp"
#include "decoder_secrets.hpp"
#include "rdf_mapper.hpp"
#include "bearing_history.hpp"
#include "bearing_audio.hpp"
#include "timeline_spectrum.hpp"
#include "bearing_recs.hpp"
#include "vfo_level.hpp"
#include "array_cal.hpp"
#include "recorder.hpp"
#include "sweep.hpp"
#include "power.hpp"
#include "wifi_country.hpp"
#include "updater.hpp"
#include "submit.hpp"
#include "offline_maps.hpp"
#include "roads_import.hpp"
#include "nav_guide.hpp"
#include "roads_store.hpp"
#include "sigclass_service.hpp"
#include "wb_board.hpp"
#include "digital/dig_plugin.hpp"
#include <iostream>
#include <thread>
#include <chrono>
#include <iomanip>
#ifndef __APPLE__
#include <malloc.h>   // mallopt (glibc); macOS has <malloc/malloc.h>
#endif
#include <cstring>
#include <cstdlib>
#include <csignal>
#include <unistd.h>

using namespace std;
using namespace chrono;

// Global state definitions
atomic<bool> running{true};
mutex fft_mutex;
vector<vector<float>> fft_magnitudes(MAX_CHANNELS);
vector<vector<float>> fft_averaged(MAX_CHANNELS);
atomic<float> averaging_alpha{0.15f};  // 15% weight on new data (85% averaging on slider)
atomic<int> num_channels{0};
atomic<int> active_num_elements{DOA_DEFAULT_ELEMENTS};  // Synced from the server's packet header once data flows

// KerberosSDR support mode (synced from the packet header's high bits)
atomic<bool> server_kerberos_mode{false};
atomic<bool> server_cal_stale{false};
atomic<bool> server_manual_cal{false};
// heimdall runs generic RTL-SDRs, no KrakenSDR (header flag 0x1000)
atomic<bool> server_generic_rtlsdr{false};
atomic<int> active_channel{0};

atomic<bool> data_ready{false};
atomic<bool> fm_enabled{true};
atomic<bool> doa_enabled{true};
atomic<bool> doa_educational{false};   // EDU_DOA: (edu_doa.hpp)
atomic<bool> beamforming_enabled{false};
atomic<int> ws_client_count{0};  // live browser WebSocket client count (dashboard)

// Beamformed FFT data is per-decimator now (DecimatorInstance::beamformed_fft).

// Wideband scan mode
atomic<bool> wideband_mode_enabled{false};
atomic<bool> independent_mode_enabled{false};
atomic<bool> sweep_mode_enabled{false};
atomic<bool> doa_enabled_before_wideband{false};  // DoA state before leaving coherent mode
atomic<double> indep_tuner_freq_hz[8] = {};
atomic<uint64_t> requested_freq_hz{0};
atomic<float> indep_tuner_gain_db[8] = {-999.0f, -999.0f, -999.0f, -999.0f, -999.0f, -999.0f, -999.0f, -999.0f};
static_assert(MAX_CHANNELS <= 8, "indep_tuner_* hold 8 tuners");
atomic<bool> fm_enabled_before_scanner{false};     // Store FM state before discrete scanner
atomic<uint32_t> fft_reset_generation{0};          // Generation counter for FFT reset (scanner retune)
atomic<bool> fft_data_valid{true};                 // False after reset until first valid FFT frame
std::array<std::atomic<uint64_t>, MAX_CHANNELS> fft_frame_hz{};
std::array<std::atomic<uint64_t>, MAX_CHANNELS> fft_frames_here{};
atomic<bool> server_retuning{false};               // heimdall's header: retuning (packets skipped)
array<atomic<uint64_t>, MAX_CHANNELS> tuner_frequencies;

// KrakenSDR Wideband (downconverter) variant - set by --wideband at startup
atomic<bool> wb_variant_enabled{false};
atomic<int> wb_variant_mixer_side{WB_SIDE_HIGH};
atomic<int> wb_variant_array{0};
atomic<int> wb_variant_lo_current{3};
atomic<bool> wb_topology_active{false};

TCPClient data_client, control_client;

moodycamel::ConcurrentQueue<FFTWorkItem> fft_work_queue;
mutex fft_queue_mutex;
condition_variable fft_work_available;

SystemStats global_stats;

AudioMixer audio_mixer;

ScannerManager scanner_manager;

// GPS/gpsd client: background thread streams location/heading from gpsd into a
// thread-safe snapshot consumed by the API status and DOA_value.html.
GpsdClient gps_client;

// Station identity + location source (callsign, mobile/static/gps). Resolves
// the effective location reported on the API and DOA_value.html.
StationInfo station_info;

// Beamformers are per-decimator now (DecimatorInstance::beamformer), created
// lazily as decimators are added.

// FFT management - per-channel contexts for true parallel processing
std::array<ChannelFFTContext, MAX_CHANNELS> channel_fft_contexts;

// Dynamic FFT settings
std::atomic<int> current_fft_size{FFT_SIZE};
std::atomic<float> current_edge_clip{0.8f};  // Edge clip percentage (0.0-1.0, default 80%)

// FFT resize synchronization
// When resizing, we must drain all in-flight FFT operations before destroying contexts
std::atomic<bool> fft_resize_in_progress{false};
std::atomic<int> fft_workers_active{0};
std::mutex fft_resize_mutex;
std::condition_variable fft_resize_complete;

// Squelch settings
// Default squelch level is 15dB above normalized noise floor (0dB)
std::atomic<bool> squelch_enabled{false};
std::atomic<float> squelch_level_db{15.0f};
std::atomic<bool> squelch_open{false};

// Manual steering angle override for beamforming diagnostics
std::atomic<bool> manual_steering_enabled{false};      // When true, use manual angle instead of DoA
std::atomic<float> manual_steering_angle{0.0f};        // Manual steering angle in degrees (0-360)

// uWS globals
PublishedPtr<uWS::Loop> loop;
struct us_timer_t* broadcast_timer = nullptr;
struct us_timer_t* audio_timer = nullptr;
struct us_timer_t* doa_timer = nullptr;
PublishedPtr<uWS::SSLApp> global_ssl_app;

// SIGINT/SIGTERM/SIGHUP → clear `running`; worker loops poll it (the data receiver's
// recv has a 500 ms timeout for exactly this) and main's joins then complete.
// Windows: Ctrl+C, the console window closing, logoff / shutdown, taskkill and
// the launcher's stop event (platform::install_stop_handler) end up here the
// same way.
static void handle_shutdown_signal(int) {
    running.store(false);
}

int main(int argc, char* argv[]) {
    // The road-data importer (docs/dev/navigation.md rule I1): another mode
    // of this executable, taken before anything of the receiver runs - no
    // settings, no socket, no thread, no chdir, nothing printed but its own
    // lines.
    if (argc > 1 && std::strcmp(argv[1], "--roads-import") == 0) return roads_import_main(argc, argv);

    // Windows: UTF-8 console output (the log lines carry °, →, emoji) and
    // QuickEdit off - a click in the console window otherwise froze every
    // thread that logs. No-op on Linux. platform::fast_exit puts the console
    // back at the end; the atexit covers the returns of the option parsing.
    platform::console_init();
#ifdef _WIN32
    std::atexit(platform::console_restore);
#endif
    // Windows: started from another folder (a shell, a shortcut), make the
    // exe's folder the cwd - every runtime file of the client is cwd-relative
    // (kraken_doa.html, server.crt, doa_settings.json, plugins/ ...). No-op on
    // Linux, where run.sh / the Docker entrypoint set the cwd.
    platform::chdir_to_exe_dir_if_missing("kraken_doa.html");
    // The version indicator (docs/dev/version.md) asks git through kproc
    app_version_init();

    // Parse command line arguments
    // Pre-connect default only: once data flows, the element count follows
    // the server's packet header (see data_receiver.cpp).
    int num_elements = DOA_DEFAULT_ELEMENTS;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--num-elements") == 0) && i + 1 < argc) {
            char* end = nullptr;
            const long n = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || n < 2 || n > DOA_NUM_ELEMENTS) {
                cerr << "Error: -n must be between 2 and " << DOA_NUM_ELEMENTS << endl;
                return 1;
            }
            num_elements = static_cast<int>(n);
        } else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--wideband") == 0) {
            wb_variant_enabled = true;
        } else if (strcmp(argv[i], "--version") == 0) {
            // the suite's version (git of the work tree, ./VERSION or the
            // compiled-in one) - the text the web UI's sidebar shows
            appver::resolve_now();
            cout << appver::describe() << flush;
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            cout << "Usage: " << argv[0] << " [options]\n"
                 << "Options:\n"
                 << "  -n, --num-elements <N>  Pre-connect element count (2-" << DOA_NUM_ELEMENTS << ", default: " << DOA_DEFAULT_ELEMENTS << ");\n"
                 << "                          overridden by the server's channel count once data arrives\n"
                 << "  -w, --wideband          KrakenSDR Wideband variant: web UI gains RF tuning across the\n"
                 << "                          downconverter range plus high/low/below mixing-side control\n"
                 << "                          (IF " << WB_VARIANT_IF_HZ / 1e6 << " MHz; start heimdall with --wideband too)\n"
                 << "  --version               Print the version (e.g. r294 \xC2\xB7 63a4917) and exit\n"
                 << "  -h, --help              Show this help message\n";
            return 0;
        } else {
            // A misspelt flag used to be ignored silently (e.g. a typo of
            // --wideband ran the standard UI against a Wideband heimdall)
            cerr << "Error: unknown or incomplete option '" << argv[i]
                 << "' (see " << argv[0] << " --help)" << endl;
            return 1;
        }
    }

    // Errors-only file logging: when stdout is NOT a terminal (output captured
    // to a logfile / journal), discard cout entirely so a deployment that runs
    // for years accumulates only stderr (errors) in its log - no routine
    // status dumps or connection chatter. Interactive runs (TTY) are
    // unaffected, and KRAKEN_DOA_VERBOSE_LOG=1 restores full output to files
    // for debugging. Windows: mintty (MSYS2 / Git Bash) hands programs a pipe,
    // not a console - it counts as interactive (StdoutKind::Pty) and keeps
    // the output; NUL, which _isatty() calls a terminal, counts as redirected.
    if (platform::stdout_kind() == platform::StdoutKind::Redirected && !getenv("KRAKEN_DOA_VERBOSE_LOG")) {
        static struct : streambuf {
            int overflow(int c) override { return traits_type::not_eof(c); }
            streamsize xsputn(const char*, streamsize n) override { return n; }
        } null_buf;
        cout.rdbuf(&null_buf);
    }
    // Everything logged from here on is terminal-safe: log lines carry
    // client-chosen strings (see utils/log_sanitize.hpp).
    static SanitizingBuf san_out(cout.rdbuf(), 0), san_err(cerr.rdbuf(), 1);
    cout.rdbuf(&san_out);
    cerr.rdbuf(&san_err);

    // Port overrides (include/net_ports.hpp): one that is not a port stops
    // the start - a fallback to 8091 / 8092 would reach the live heimdall
    if (const std::string bad = net_ports::check(); !bad.empty()) {
        cerr << "Error: " << bad << " is not a port number (1-65535)" << endl;
        return 1;
    }

    // Store in global for use by other modules (MUSIC processor, beamformer, UI)
    active_num_elements.store(num_elements);

    // Ctrl+C / kill must trigger the orderly shutdown below instead of
    // hard-killing the process. Linux: SIGINT, SIGTERM and SIGHUP (tmux
    // kill-session - run.sh stop / systemd stop - and a closed terminal send
    // SIGHUP; without a handler it killed the process mid-write). Windows has
    // no SIGHUP / external SIGTERM: a console control handler (Ctrl+C, the
    // window closing), a hidden window (logoff / shutdown, taskkill) and the
    // named stop event krakensdr.exe sets.
    platform::install_stop_handler(handle_shutdown_signal);

    // FIX: Increase malloc arena count to reduce contention with many threads
    // With 2 decimators × 5 channels = 10 threads, default arenas (8) cause lock contention
    // (glibc only - the Windows C runtime's heap has no arenas to tune)
#ifdef __GLIBC__
    mallopt(M_ARENA_MAX, 32);  // Allow up to 32 malloc arenas
    // Big blocks (a packet's antenna is 128 KB) get their own pages, given back when freed.
    // Unset, glibc raises this limit with every big block freed, and a decoder's backlog
    // (67 MB for a second of 2.4 MHz and five antennas) stays in the threads' arenas for good:
    // 464 MB held for nothing after hours on a Pi 4, malloc_trim hardly returns any
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    mallopt(M_TRIM_THRESHOLD, 1024 * 1024);
#endif

    // Take over the terminal for the live dashboard BEFORE the heavy init below,
    // so every startup message (FFT setup, channels, server connect, ...) is
    // captured and shown live on the "startup" screen — i.e. WHAT is loading —
    // instead of a static "Loading...". No-op on a non-TTY (piped/redirected),
    // where the plain scrolling text path is used instead.
    StatusDashboard::begin();

    cout << "KrakenSDR DoA for Heimdall - Raw Data Buffering Mode" << endl;
    cout << "=======================================================================" << endl;
    cout << "Active Elements: " << num_elements << " (of " << DOA_NUM_ELEMENTS << " max)" << endl;
    cout << "Web UI: https://krakensdr:" << net_ports::web() << " (HTTPS required)" << endl;
    if (wb_variant_enabled.load()) {
        cout << "Mode: KrakenSDR WIDEBAND variant (IF " << WB_VARIANT_IF_HZ / 1e6
             << " MHz, high/low mixing-side control in web UI)" << endl;
    }
    cout << "=======================================================================" << endl;

    // The version: resolved and logged ("Version: ...") by a background
    // thread, which keeps it current for the web UI (git can take a second
    // on a Pi's SD card - never on the startup path or the uWS loop)
    appver::start();

    // Initialize components
    FFTProcessor::initialize();  // per-channel FFT contexts (pffft)

    // Beamformers are created per-decimator (DecimatorManager::initialize, run
    // from the data receiver thread).

    ChannelManager::initialize();

    // Start the gpsd client (reads location/heading in the background; harmless
    // no-op if gpsd is down or no receiver is attached).
    gps_client.start();

    // Decimator manager initialized in data_receiver_thread


    // Load the settings file (created with all defaults on first run), then
    // start the debounced writer. The settings are replayed by the data
    // receiver once it connects (decimators exist, server reachable).
    SettingsStore::load();
    SettingsStore::start();

    // ⏻ / ↻ the page's Shut down / Restart: which this installation offers
    // (the reboot / shutdown check runs on a worker thread)
    power::init();
    // a Raspberry Pi's WiFi country (Setup Settings → System; a worker thread)
    wificc::init();
    // ⬇ Setup Settings → Update: the checkout and its upstream (a worker thread)
    updater::init();

    // Decoder plugins (plugins/<id>/build/decoder) - before the settings
    // replay, which may select one on a VFO - and the AI assistant
    dig::PluginRegistry::instance().scan();
    // the plugins' secret options' entries (secrets/decoder_secrets.json, owner-only)
    decsecret::load();
    {
        auto pl = dig::PluginRegistry::instance().list();
        if (!pl.empty()) {
            cout << "Decoder plugins:";
            for (const auto& p : pl) cout << " " << p.id << (p.built ? "" : " (" + p.error + ")");
            cout << endl;
        }
    }
    AiManager::instance().init();

    // Web mapper output worker (idle until enabled; config arrives with the
    // settings replay / from the web UI sidebar).
    web_mapper.start();

    // Incident map: addresses in decoder text messages (POCSAG / FLEX pages), looked up
    // online (OpenStreetMap Nominatim) -> 🗺 Map
    incidents::start();

    // 📻 Saved frequencies + the map markers (saved_frequencies.json)
    savedfreq::load();
    trunk::load();   // trunk_systems.json (trunk following)

    // The receivers' own noise floors (noise_floors.json) - the spectrum's 0 dB
    // while a signal fills the band
    nfloor::load();

    // Decoder data log (off until enabled in the sidebar; settings replay)
    declog::start();

    // 🗣 Voice to Text (transcripts of the VFOs with "Transcribe" on; the
    // whisper helper only runs while one does)
    v2t::start();

    // 📏 Each VFO's received level (dBFS + the gain), every mode: the page's
    // hover readout on a VFO and the range estimate (rdf_mapper reads it)
    vlvl::start();
    loadguard::start();

    // Mobile DF on the map: DoA lobes + the transmitter heat map (coherent mode)
    rdfmap::start();

    // Bearing history: every VFO's bearings over hours to days (bearing_history.sqlite).
    // Its persisted size limit, on / off and row interval first: the settings
    // replay runs only once heimdall answers, and the size check must never
    // trim with the default limit what a larger saved one keeps
    for (const auto& c : SettingsStore::apply_commands()) {
        if (c.rfind("BRG_HIST_MB:", 0) == 0) {
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 12, &end);
            if (end == c.c_str() + 12 || *end != 0 || !bhist::set_max_mb(v)) bhist::set_max_mb(bhist::DEFAULT_MB);
        } else if (c.rfind("BRG_ARCH_MB:", 0) == 0) {
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 12, &end);
            if (end == c.c_str() + 12 || *end != 0 || !bhist::set_arch_mb(v, false)) bhist::set_arch_mb(bhist::ARCH_DEFAULT_MB, false);
        } else if (c.rfind("BRG_ARCH_DAYS:", 0) == 0) {
            char* end = nullptr;
            const long v = std::strtol(c.c_str() + 14, &end, 10);
            if (end == c.c_str() + 14 || *end != 0 || !bhist::set_arch_days(static_cast<int>(v), false)) bhist::set_arch_days(0, false);
        } else if (c.rfind("BRG_KEEP_H:", 0) == 0) {
            // (W24: By time known before the first pass - and the audio's size limit not applied before it)
            char* end = nullptr;
            const long long v = std::strtoll(c.c_str() + 11, &end, 10);
            if (end == c.c_str() + 11 || *end != 0 || !bhist::set_keep_h(v, false)) bhist::set_keep_h(0, false);
            // (by size the one total limit, by time the hours: neither store has a size limit of its own - 2026-12-28)
            baud::set_time_rule(true, 0);
            tspec::set_time_rule(true, 0);
        } else if (c.rfind("BRG_TOTAL_MB:", 0) == 0) {
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 13, &end);
            if (end == c.c_str() + 13 || *end != 0 || !bhist::set_total_mb(v, false)) bhist::set_total_mb(bhist::TOTAL_DEFAULT_MB, false);
        } else if (c.rfind("BRG_HIST_IDS:", 0) == 0) {
            bhist::set_ids_enabled(std::atoi(c.c_str() + 13) != 0);
        } else if (c.rfind("BRG_AUD_MB:", 0) == 0) {
            // (the bearing audio's on / off and limit: known before its first chunk and its first trim;
            // a value outside the range clamped as the command would)
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 11, &end);
            if (end == c.c_str() + 11 || *end != 0 || !is_finite_value(v)) baud::set_max_mb(baud::DEFAULT_MB);
            else baud::set_max_mb(std::clamp(v, baud::MIN_MB, baud::MAX_MB));
        } else if (c.rfind("BRG_AUD:", 0) == 0) {
            baud::set_enabled(std::atoi(c.c_str() + 8) != 0);
        } else if (c.rfind("BRG_SPEC_MB:", 0) == 0) {
            // (the Timeline's spectrum: the same - known before its first line and its first trim)
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 12, &end);
            if (end == c.c_str() + 12 || *end != 0 || !is_finite_value(v)) tspec::set_max_mb(tspec::DEFAULT_MB);
            else tspec::set_max_mb(std::clamp(v, tspec::MIN_MB, tspec::MAX_MB));
        } else if (c.rfind("BRG_SPEC_RATE:", 0) == 0) {
            char* end = nullptr;
            const long v = std::strtol(c.c_str() + 14, &end, 10);
            if (end == c.c_str() + 14 || *end != 0 || v < 1 || v > 1000 || !tspec::set_rate(static_cast<int>(v))) tspec::set_rate(tspec::DEFAULT_RATE);
        } else if (c.rfind("BRG_SPEC_RAM:", 0) == 0) {
            tspec::set_ram(std::atoi(c.c_str() + 13) != 0);
        } else if (c.rfind("BRG_SPEC:", 0) == 0) {
            tspec::set_enabled(std::atoi(c.c_str() + 9) != 0);
        } else if (c.rfind("LOG_INTERVAL:", 0) == 0) {
            // missing, damaged (the settings file writes a non-number as 0) or
            // non-positive: the 1 s default, not every frame
            char* end = nullptr;
            const double v = std::strtod(c.c_str() + 13, &end);
            doa_logger.setIntervalSeconds(end != c.c_str() + 13 && *end == 0 && is_finite_value(v) && v > 0 ? v : 1.0);
        }
    }
    bhist::start();
    // its audio (bearing_audio.hpp): the store opens once the bearing store's id is known
    baud::start();
    // the Timeline's spectrum (timeline_spectrum.hpp): its store too
    tspec::start();
    // its recordings (bearing_recs.hpp): the marks of the store's recordings, a save's leftovers removed
    brec::start();

    // ✈ Array calibration from ADS-B aircraft (array_cal.json + the fit worker)
    array_cal::start();

    // Ensure the recordings folder exists so the UI can list/download from it.
    cout << "DoA recordings folder: " << doa_recordings_dir() << endl;

    // 📼 IQ & audio recorder (recordings folder; nothing runs until asked)
    rec::start();

    // Sweep mode's engine (sweep.hpp): idle until the mode is entered
    sweep::start();

    // Signal ID: the classifier's worker (idle until SIGCLASS:1; parked in sweep mode)
    sigsvc::start();

    // Offline maps (offline_maps.hpp): the saved map areas / MBTiles files in
    // offline_maps/ - the folder looked at, the store's threads
    offmap::start();

    // Road data for directions (roads_store.hpp): roads/ looked at, an extract left
    // waiting is prepared again, the store's thread
    roads::start();
    // Directions (nav_guide.hpp): the ready regions from the store, its release
    // hook (rule G18), the tick and the route worker
    nav::set_region_source([] {
        std::vector<nav::Region> out;
        for (const auto& r : roads::ready()) out.push_back({r.id, r.path, r.generation});
        return out;
    });
    roads::set_release_hook(nav::release_region);
    nav::start();

    // Start worker threads
    thread data_worker(DataReceiver::data_receiver_thread);
    thread decimation_worker(DataReceiver::decimation_processor_thread);

    // Create multiple FFT processor threads for parallel processing
    // This is critical for wideband mode where all channels need processing
    const int NUM_FFT_THREADS = 8;  // One per channel for true parallelism
    vector<thread> fft_workers;
    for (int i = 0; i < NUM_FFT_THREADS; i++) {
        fft_workers.emplace_back(DataReceiver::fft_processor_thread);
    }
    cout << "Started " << NUM_FFT_THREADS << " FFT processor threads for parallel channel processing" << endl;

    thread fm_worker(DataReceiver::fm_processor_thread);
    thread web_worker(WebSocketServer::web_server_main);
    thread doa_http_worker(WebSocketServer::doa_http_server_thread);
    
    // Status monitoring thread. On an interactive terminal this drives the live
    // in-place dashboard (StatusDashboard); otherwise it falls back to the 30s
    // scrolling text dump. With output redirected to a file the dump lands on
    // the discarded cout (errors-only logging, see main) unless
    // KRAKEN_DOA_VERBOSE_LOG=1 re-enables it.
    thread status_worker([&]() {
        // begin() was already called on the main thread (before init) so startup
        // logs are captured; it is idempotent, so this thread just renders.
        const bool tui = StatusDashboard::active();

        while (running) {
            // Heimdall answers every control command and broadcasts status at
            // 2 Hz; nothing in this process consumes either. Leaving the socket
            // unread fills its receive buffer and back-pressures heimdall's
            // control server until it stalls on a blocking send, killing
            // frequency/gain control (see DataReceiver::drain_control_socket).
            DataReceiver::drain_control_socket();

            if (tui) {
                StatusDashboard::render();
                // Fast refresh for a live feel; poll `running` between slices.
                for (int i = 0; i < 4 && running; i++)
                    this_thread::sleep_for(milliseconds(250));
                continue;
            }

            // ---- legacy plain-text status (non-TTY / opted out) ----
            for (int i = 0; i < 30 && running; i++) {
                this_thread::sleep_for(seconds(1));
                DataReceiver::drain_control_socket();
            }
            if (!running) break;

            int current_active = active_channel.load();

            cout << "\n=== RAW DATA BUFFER STATUS ===" << endl;
            DataReceiver::print_raw_buffer_status();

            if (fm_enabled.load() && audio_mixer.is_processing_enabled()) {
                const auto ast = audio_mixer.stats();

                float active_freq_mhz = ChannelManager::get_frequency(current_active) / 1e6f;
                float active_gain_db = ChannelManager::get_gain(current_active);

                cout << "\n=== FM SYSTEM STATUS ===" << endl;
                cout << "Active_Ch=" << current_active << ", "
                     << "Freq=" << active_freq_mhz << "MHz, "
                     << "Gain=" << (active_gain_db < 0 ? "Auto" : to_string(active_gain_db) + "dB") << ", "
                     << "Audio=" << (ast.modes.empty() ? "none" : ast.modes) << ", "
                     << "FM_fill=" << ast.fill << "%, "
                     << "Overruns=" << ast.over << ", Signal=" << ast.signal << endl;
            }

            if (doa_enabled.load()) {
                cout << "\n=== DOA SYSTEM STATUS ===" << endl;
                cout << "Decimators: " << decimator_manager.getDecimatorCount() << endl;
            }

            cout << "\n=== THREAD STATISTICS ===" << endl;
            global_stats.print_summary();
        }

        StatusDashboard::end();  // restore terminal + flush captured log tail
    });
    
    // Block until shutdown: the data receiver exits when `running` is
    // cleared by the signal handler (its recv has a 500 ms timeout), or when
    // it terminates on its own.
    if (data_worker.joinable()) data_worker.join();

    running = false;
    cout << "\nShutting down..." << endl;

    // Windows: the console window was closed (or logoff / shutdown, or the
    // launcher's urgent stop event) - the process is ended ~4.5 s from now
    // (the launcher waits that long; 10 s at a logoff) or ~5 s (Windows),
    // whatever it is doing. What is cheap to save goes first,
    // before the waits below (gpsd's read, the recorder's writer); each is
    // called again in its usual place, where it saves only what came since
    // (SettingsStore::stop writes a later change). Never on Linux.
    if (platform::stop_is_urgent()) {
        SettingsStore::flush();   // a change still in the 1 s debounce
        incidents::save_now();
        nfloor::save_now();
        declog::stop();
        doa_logger.stopAndWait(2000);   // the DoA Recording's last rows (bearing_history.hpp)
        rec::stop();              // the writer drops its backlog at once, then the final metadata
    }

    // Stop the continuous scanner first: its thread drives decimators, the
    // FFT processor and the websocket broadcast path, all torn down below.
    // stop() joins the scanner thread and is a no-op if it never ran.
    // (The saved-frequency scan the same - its thread only: the tuning it
    // left isn't saved, the settings file keeps the user's)
    sfscan::shutdown();
    educal::stop();      // the Calibration lab's connection
    edustats::stop();    // Educational statistics' worker (broadcasts)
    trunk::save_now();   // the systems file's last unsaved change (trunk following)
    continuous_scanner.stop();

    // Stop the gpsd client thread (its socket read has a 2s timeout so the
    // join completes promptly).
    gps_client.stop();

    // A DoA Recording session: its last rows into its file, the file closed
    // (the bearing history writes it; bhist::stop() below would finish it too)
    doa_logger.stopAndWait(10000);

    // 📼 an IQ / audio recording is finished (its metadata written)
    rec::stop();
    // Send IQ to KrakenRF: an upload is cancelled (its thread joined)
    submit::shutdown();
    // Offline maps: what is queued answered, every file closed clean (no -wal left)
    offmap::stop();
    // Directions: a search cancelled, the threads ended (nothing is kept) - before
    // the road store, whose files it has open
    nav::stop();
    // Road data: a running importer told to stop (killed after 3 s); its extract stays
    roads::stop();

    // Stop the web mapper worker (reads the same decimator/station state).
    web_mapper.stop();
    incidents::save_now();
    nfloor::save_now();
    v2t::stop();       // before the decoder log's last write
    declog::stop();
    brec::stop();      // a recording being saved: cancelled (its temporary file removed)
    baud::stop();      // its last chunks written (before the bearing history: its tracks pair them)
    tspec::stop();     // its last lines written
    bhist::stop();     // its last rows written (frame() ignores what rdfmap still sends)
    rdfmap::stop();
    loadguard::stop();
    vlvl::stop();
    array_cal::stop();
    sigsvc::stop();

    // Signal all condition variables for shutdown
    {
        lock_guard<mutex> lock(fft_queue_mutex);
        fft_work_available.notify_all();
    }

    // Join the processing threads (all poll `running`)
    if (decimation_worker.joinable()) decimation_worker.join();
    if (fm_worker.joinable()) fm_worker.join();
    sweep::stop();

    for (auto& fft_thread : fft_workers) {
        if (fft_thread.joinable()) fft_thread.join();
    }

    if (status_worker.joinable()) status_worker.join();

    // The uWS event loops (web UI + DoA HTTP) block in run() with no clean
    // stop mechanism - detach them and exit without running static
    // destructors, which those threads could otherwise race against.
    web_worker.detach();
    doa_http_worker.detach();

    SettingsStore::stop();    // Joins the writer thread, flushing any last change
    host_log_stop();          // the host log's queued rows written (its writer thread joined)

    FFTProcessor::cleanup();

    // ↻ Restart from the page: the status the supervisor restarts on (power.hpp)
    const int exit_status = power::exit_code();
    cout << "Shutdown complete" << (exit_status ? " - restarting (exit status " + to_string(exit_status) + ")" : "")
         << endl;
    cout.flush();
    // _Exit on Linux; Windows: TerminateProcess, after putting the console's
    // code page / modes back (see platform.hpp)
    platform::fast_exit(exit_status);
}