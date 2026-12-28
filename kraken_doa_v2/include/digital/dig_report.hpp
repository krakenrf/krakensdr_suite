#pragma once

// Decoded-information store of one digital decoder: a small table of
// "channel facts" per decoder plugin (colour code, NAC, MCC/MNC, current
// call...) plus an event log. Written by the decoder thread, read by the uWS
// loop when it builds the status JSON - everything is behind one mutex (a
// few hundred updates per second at most).

#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace dig {

// OFF, AUTO (every plugin that declares auto_detect runs and the one whose
// frames pass their checks wins) or one fixed PLUGIN (plugins/<id>/; the
// built-in protocols are plugins too: p25, dmr, tetra, dstar, nxdn, ysf,
// mpt1327)
enum class Mode : int { OFF = 0, AUTO = 1, PLUGIN = 2 };
const char* mode_name(Mode m);     // "OFF", "AUTO", "PLUGIN"
// Wire / persisted form: "OFF", "AUTO" or "PLUGIN:<id>"
std::string mode_string(Mode m, const std::string& plugin_id);
// Parses mode_string(); also the old protocol names ("P25", "DSTAR", ...),
// which become the matching plugin. false for an unknown mode or bad id.
bool parse_mode_string(const std::string& s, Mode* m, std::string* plugin_id);
bool valid_plugin_id(const std::string& id);   // [a-z0-9_-]{1,32}, not "sdk"
// A plugin's id now when it was renamed (saved settings name the old one:
// "sfn" -> "dtv", "ctcss" -> "analog_id", "pocsag" -> "pagers", "gps" -> "gnss"),
// else the id itself
std::string renamed_plugin(const std::string& id);

// The VFO decoder's logging mode (the decoder tab's "Logging"): what it writes
// to the decoder data log while "Allow logging to disk" is on (decoder_log.cpp)
enum : int {
    LOG_OFF = 0,   // nothing
    LOG_ON = 1,    // "Log": events, text messages, positions, incidents
    LOG_ALL = 2,   // "Log All": Log + the repeated control-channel messages (the plugin's verbose) + raw frames
};

constexpr int POS_S_DEFAULT = 10, POS_S_MIN = 1, POS_S_MAX = 3600;

// Options of one VFO's decoder (the decoder tab's settings)
struct Options {
    // "Show all messages" (the "Log all" tick until 2026-11-19): the plugin
    // also reports the messages a control channel repeats constantly. The
    // plugin's kp::Host::verbose() = this OR (log == LOG_ALL and logging to
    // disk allowed)
    bool verbose = false;
    // logging mode (LOG_*); a new VFO / decoder starts at Off
    int log = LOG_OFF;
    // "Positions every" (2026-11-19; the global DECODER_LOG_POS_S before): the
    // decoder log keeps at most one position per object in this many seconds,
    // 1 .. 3600 (POS_S_*). Only the log - the map gets every point
    int pos_s = POS_S_DEFAULT;
    bool map = false;          // plot the decoder's map points on the web UI's 🗺 Map (the decoder tab's "Plot on map")
    // the plugins' own options, "<plugin id>.<key>" -> value
    std::map<std::string, std::string> plugin;
};
// Persisted form "v=1&l=2&ps=10&dmr.slot=1" (values percent-encoded; an
// older kraken_doa ignores "l" and "ps"). Also reads the old
// "verbose/slot/nac/invert" form; the removed Invert option ("i", the old
// form's 4th field; 2026-11-19) is ignored. Options stored before the logging mode
// existed (no "l") get Log, and *no_log_key is set (the caller migrates: Log
// All where the old log types had raw frames); stored before the per-VFO
// "Positions every" (no "ps"): *no_pos_key is set and pos_s is the default -
// the caller gives it the old global DECODER_LOG_POS_S
std::string options_to_string(const Options& o);
Options options_from_string(const std::string& s, bool* no_log_key = nullptr, bool* no_pos_key = nullptr);
// "1" .. "3600" (whole seconds) -> the interval; -1 = not one
int parse_pos_s(const std::string& v);
// "0" | "1" | "2" | "off" | "log" | "all" | "log all" | "log_all" (any case) -> LOG_*; -1 = not a mode
int parse_log_mode(const std::string& v);
bool valid_option_key(const std::string& k);   // "<plugin id>.<[a-z0-9_]{1,32}>"

int64_t now_ms();

// The receiver's location (Station Information), passed on to the plugins
// (kp::Host::station). valid = false: unknown.
void set_station_location(bool valid, double lat, double lon);

// A position a plugin put on the map (kp::MapPoint)
struct MapPoint {
    std::string plugin, id, label, kind, info;
    double lat = 0, lon = 0;
    float heading = NAN, alt_m = NAN, speed_kmh = NAN;
    double ttl_s = 300;
    int64_t updated_ms = 0;
    uint64_t seq = 0;
    // sent inside a plugin's private scope whose entries aren't all Keep
    // (kp::Host::private_scope): shown on the page, withheld from the AI
    // assistant (map_json withhold)
    bool priv = false;
};

class Report {
public:
    struct Event {
        uint64_t seq;
        int64_t time_ms;       // wall clock (ms since epoch)
        std::string source;    // plugin id, "" = the decoder itself
        std::string text;
        bool priv = false;     // private, not kept (MapPoint::priv)
    };

    // Channel fact of a plugin. Kept in first-seen order; age shown in the UI.
    void set(const std::string& plugin, const std::string& key, const std::string& value);
    void erase(const std::string& plugin, const std::string& key);
    void clear(const std::string& plugin);
    void clear_all();
    // Log an event. A text identical to one logged by the same plugin within
    // dedup_s seconds is dropped (control channels repeat their broadcasts).
    // returns false if it was a repeat (not logged)
    // priv: private output not kept (MapPoint::priv)
    bool event(const std::string& plugin, const std::string& text, double dedup_s = 2.0, bool priv = false);
    // Display name of a plugin id (events carry it)
    void set_label(const std::string& plugin, const std::string& name);

    // JSON fragments for the status message
    std::string info_json() const;                  // {"<id>":[["key","value",age_s],...],...}
    // Events with seq > after (at most max), oldest first; withhold: without
    // the private ones (the AI assistant's view)
    std::string events_json(uint64_t after, size_t max, bool withhold = false) const;
    uint64_t last_seq() const;

    // --- Map points (🗺 Map) ---
    void map_set(MapPoint p);   // same plugin + id = update
    void map_remove(const std::string& plugin, const std::string& id);
    void map_clear();
    size_t map_size() const;
    // For the map message: appends the points updated after seq `after` (all
    // for 0) to pts and the key of every live point ("vfo|plugin|id") to
    // keys, as comma-separated JSON items tagged with the VFO id. Drops
    // expired points first. Returns the newest map seq.
    // withhold: without the private points (the AI assistant's view)
    uint64_t map_json(int vfo, uint64_t after, std::string& pts, std::string& keys, bool withhold = false);

    // --- Tables (kp::Host::table_*: e.g. the aircraft ADS-B hears) ---
    void table_columns(const std::string& plugin, std::vector<std::string> cols);
    // priv: sent in a private scope not kept (MapPoint::priv) - the row's
    // latest update decides; private details make the row private
    void table_row(const std::string& plugin, const std::string& key, std::vector<std::string> cells, bool priv = false);
    void table_remove(const std::string& plugin, const std::string& key);
    // how long a row of the plugin's table stays without an update
    // (kp::Host::table_keep; 60 s .. 7 days, default TABLE_ROW_TTL_MS)
    void table_keep(const std::string& plugin, int64_t ms);
    // a row's details (kp::Host::table_detail): label / value lines; they go with the row
    void table_detail(const std::string& plugin, const std::string& key, std::vector<std::pair<std::string, std::string>> lines,
                      bool priv = false);
    void table_clear();   // the rows (VFO retuned / decoder switched); the headings stay
    // {"<plugin>":{"cols":[..],"rows":[[key, age_s, cell, ...],...],
    // "det":{"<key>":[[label, value],...]}}} - rows not updated for the
    // table's keep time left out (with their details)
    // withhold: without the private rows (the AI assistant's view)
    std::string tables_json(bool withhold = false) const;

    // --- Plots (kp::Host::plot): the latest per plugin and plot id, as JSON ---
    // key: "<plugin>" (the plugin's one plot) or "<plugin>/<id>" (a named one,
    // kp::Plot::id); a new named key past max_named of the plugin's is dropped
    void plot_set(const std::string& plugin, const std::string& key, std::string json, size_t max_named = 0);
    void plot_clear();
    // {"<key>":{t, xu, yu, x0, dx, ymin, ymax, thr, y:[..], mk:[[x, label, talker]..],
    //  [id, pos, opt, also, snap, step,] age}}
    std::string plots_json() const;

    // --- An option's choices sent at run time (kp::Host::option_choices) ---
    // (checked by the caller); an empty list removes them. Run-time state
    // only: cleared with clear_all() (retune, decoder switched) and per
    // plugin when its process starts or crashes; never persisted
    void choices_set(const std::string& plugin, const std::string& key, std::vector<std::pair<std::string, std::string>> list);
    void choices_clear(const std::string& plugin);
    // {"<plugin>.<key>":[[value, label],...]} (the keys as in the status's opts.plugin)
    std::string choices_json() const;

    // --- An option's live state (kp::Host::option_state), checked and cleaned by
    // the caller; all three "" removes it. Run-time state only, NOT cleared by
    // clear_all() (a cleared log must not lose it: the plugin sends a state only
    // when it changes) - per plugin when its process starts, stops, crashes or
    // gets a RESET (opt_state_clear), all with the decoder switched; never persisted
    void opt_state_set(const std::string& plugin, const std::string& key, const std::string& state, const std::string& badge,
                       const std::string& note);
    void opt_state_clear(const std::string& plugin);
    void opt_state_clear_all();
    // {"<plugin>.<key>":{"state":..,"badge":..,"note":..}} - empty fields left out
    std::string opt_state_json() const;

private:
    struct OptState { std::string state, badge, note; };
    std::map<std::string, OptState> opt_state_;   // "<plugin>.<key>"
    // "<plugin>.<key>" -> (value, label) pairs
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> choices_;
    static constexpr size_t MAX_CHOICES_BYTES = 32768;   // values + labels of all lists
    struct PlotEntry { std::string json; int64_t updated_ms; };
    std::map<std::string, PlotEntry> plots_;
    struct Fact { std::string key, value; int64_t updated_ms; };
    mutable std::mutex mu_;
    std::map<std::string, std::vector<Fact>> facts_;
    std::map<std::string, std::string> labels_;
    std::deque<Event> events_;
    std::map<std::string, int64_t> recent_;   // id|text -> last time (dedup)
    uint64_t seq_ = 0;
    static constexpr size_t MAX_EVENTS = 400;
    std::map<std::string, MapPoint> map_;   // "plugin|id"
    uint64_t map_seq_ = 0;
    static constexpr size_t MAX_MAP_POINTS = 2000;
    void map_expire(int64_t t);
    static constexpr size_t MAX_TABLE_ROWS = 1000;
    static constexpr int64_t TABLE_ROW_TTL_MS = 600000;
    struct TableRow {
        std::vector<std::string> cells;
        int64_t updated_ms;
        std::vector<std::pair<std::string, std::string>> detail;
        bool priv = false, detail_priv = false;
    };
    struct Table {
        std::vector<std::string> cols;
        std::map<std::string, TableRow> rows;
        int64_t keep_ms = TABLE_ROW_TTL_MS;
    };
    std::map<std::string, Table> tables_;
};

}  // namespace dig
