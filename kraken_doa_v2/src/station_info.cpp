#include "station_info.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include "globals.hpp"
#include "playback.hpp"
#include "networking/data_receiver.hpp"
#include "networking/gpsd_client.hpp"
#include "mobile_pos.hpp"
#include "utils/json_escape.hpp"
#include "utils/parse_num.hpp"

void StationInfo::setId(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    id_ = id;
}

std::string StationInfo::getId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return id_;
}

void StationInfo::setColor(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    color_ = station_color_valid(id) ? id : std::string("none");
}

std::string StationInfo::getColor() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return color_;
}

// The ids STATION_COLOR: takes - the page's STN_SWATCHES (scripts/station-identity.js)
// in its order, no colour first. The one list in kraken_doa: node
// scripts/check-station-identity.js compares it with the page's. Never rename
// or reuse an id (it is saved); a new one goes at the end, in both places.
// STATION_SWATCH_IDS BEGIN
static const char* const STATION_SWATCH_IDS[] = {
    "none",
    "red", "orange", "yellow", "lime", "green", "teal", "sky", "blue", "purple", "magenta",
    "hazard", "candy", "checker", "dots", "bars", "grid",
};
// STATION_SWATCH_IDS END

bool station_color_valid(std::string_view id) {
    for (const char* s : STATION_SWATCH_IDS)
        if (id == s) return true;
    return false;
}

namespace stnident {
namespace {
std::mutex mu;
bool ready = false;              // the startup replay is done (settings_ready)
std::string last_sent;           // the command last sent ...
uint64_t last_conn = 0;          // ... on this control connection (0 = not sent)
// an older heimdall's "Unknown command": noted once per connection
std::atomic<uint64_t> asked_conn{0};    // a push went out on this connection
std::atomic<uint64_t> noted_conn{0};    // the line was written for this one
std::string pending;                    // ingest: the line being received
}  // namespace

std::string command_json(std::string_view callsign, std::string_view color) {
    std::string cs;
    const unsigned char c0 = callsign.empty() ? 0 : static_cast<unsigned char>(callsign[0]);
    if (c0 >= 0x20 && c0 < 0x7f) {
        // (a quote or a backslash too: " / \ are the same string)
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", c0);
        cs = buf + json_escape(callsign.substr(1));
    } else {
        cs = json_escape(callsign);
    }
    std::string col = station_color_valid(color) ? std::string(color) : std::string("none");
    return "{\"command\":\"set_station_identity\",\"callsign\":\"" + cs + "\",\"color\":\"" + col + "\"}";
}

void settings_ready() {
    {
        std::lock_guard<std::mutex> lk(mu);
        ready = true;
    }
    push();
}

void push() {
    if (playback::active()) return;   // nothing may reach heimdall (the settings are a sandbox meanwhile)
    std::string cmd;
    uint64_t conn = 0;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!ready) return;
        cmd = command_json(station_info.getId(), station_info.getColor());
        conn = DataReceiver::control_connection();
        // Already tried on this connection: sent, or it failed and the link has
        // not come back since (the drain reconnects every 5 s; the new
        // connection's number brings it then) - nothing to do
        if (cmd == last_sent && last_conn == conn) return;
    }
    // (not under mu: the send drains the socket, which calls ingest)
    if (conn) asked_conn.store(conn);   // (before: another thread may read the answer first)
    const uint64_t on = DataReceiver::send_control_command_on(cmd);
    {
        std::lock_guard<std::mutex> lk(mu);
        last_sent = cmd;
        last_conn = on ? on : conn;
    }
    if (on) asked_conn.store(on);
}

void ingest(const char* data, size_t n) {
    // Lines; only while a push is unanswered on this connection
    static std::mutex imu;
    std::lock_guard<std::mutex> lk(imu);
    const uint64_t conn = DataReceiver::control_connection();
    for (size_t i = 0; i < n; i++) {
        if (data[i] != '\n') {
            if (pending.size() < 512) pending.push_back(data[i]);   // a reply line; a longer one is a status
            continue;
        }
        const bool unknown = pending.find("\"status\":\"error\"") != std::string::npos &&
                             pending.find("\"message\":\"Unknown command\"") != std::string::npos;
        pending.clear();
        if (!unknown || asked_conn.load() != conn || noted_conn.load() == conn) continue;
        noted_conn.store(conn);
        // not a fault: an older heimdall without the station identity
        std::cout << "Station identity: heimdall answered \"Unknown command\" (an older heimdall without "
                     "set_station_identity?) - its page won't show the station; not repeated on this connection"
                  << std::endl;
    }
}
}  // namespace stnident

void StationInfo::setSource(LocationSource s) {
    std::lock_guard<std::mutex> lock(mutex_);
    source_ = s;
}

LocationSource StationInfo::getSource() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return source_;
}

void StationInfo::setStatic(double lat, double lon, double heading) {
    std::lock_guard<std::mutex> lock(mutex_);
    static_lat_ = lat;
    static_lon_ = lon;
    static_heading_ = heading;
}

void StationInfo::getStatic(double& lat, double& lon, double& heading) const {
    std::lock_guard<std::mutex> lock(mutex_);
    lat = static_lat_;
    lon = static_lon_;
    heading = static_heading_;
}

void StationInfo::setGpsHeading(double deg) {
    std::lock_guard<std::mutex> lock(mutex_);
    gps_heading_ = deg;
}

double StationInfo::getGpsHeading() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gps_heading_;
}

void StationInfo::setPlaybackOverride(double lat, double lon, double heading, bool moving, double speed) {
    std::lock_guard<std::mutex> lock(mutex_);
    ov_on_ = true;
    ov_lat_ = lat;
    ov_lon_ = lon;
    ov_heading_ = heading;
    ov_moving_ = moving;
    ov_speed_ = speed;
}

void StationInfo::clearPlaybackOverride() {
    std::lock_guard<std::mutex> lock(mutex_);
    ov_on_ = false;
}

bool StationInfo::overridden() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ov_on_;
}

GpsFix station_gps_fix(LocationSource s) {
    if (s == LocationSource::GPS) return gps_client.get();
    if (s == LocationSource::MOBILE) return mobilepos::fix();
    return GpsFix{};
}

StationLocation StationInfo::resolve() const {
    StationLocation out;
    double typed = NAN;   // the GPS station's typed heading (NaN: auto)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out.id = id_;
        if (ov_on_) {
            // a recording plays: where it was made (a static station, or a
            // fix of its GPS track at the playback's position)
            out.source = ov_moving_ ? LocationSource::GPS : LocationSource::STATIC;
            out.lat = ov_lat_;
            out.lon = ov_lon_;
            out.heading = ov_heading_ >= 0 ? ov_heading_ : 0.0;
            out.heading_valid = ov_heading_ >= 0;
            out.speed = ov_speed_;
            if (ov_moving_)
                out.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()).count();
            return out;
        }
        out.source = source_;
        typed = gps_heading_;
        if (source_ == LocationSource::STATIC) {
            out.lat = static_lat_;
            out.lon = static_lon_;
            out.heading = static_heading_;
            out.heading_valid = true;   // user-specified
            out.from_compass = false;
        }
    }

    // GPS and the phone: the same snapshot, read the same way (rule M6)
    if (out.source == LocationSource::GPS || out.source == LocationSource::MOBILE) {
        GpsFix f = station_gps_fix(out.source);
        out.typed_position = out.source == LocationSource::MOBILE && mobilepos::typed_position();
        if (f.has_fix()) {
            out.lat = f.lat;
            out.lon = f.lon;
            out.speed = f.speed;
            out.timestamp_ms = f.timestamp_ms;
        }
        // A typed heading (GPS_HEADING:<deg>) wins over a compass and the
        // course; a compass heading can be valid even without a position fix;
        // otherwise fall back to the movement-derived track. Mirrors GpsFix::heading().
        // It is the setting of a parked GPS station (the page offers it there only): a phone's goes by the phone
        if (out.source == LocationSource::GPS && is_finite_value(typed)) {
            out.heading = typed;
            out.heading_valid = true;
            out.from_compass = false;
            out.manual_heading = true;
        } else if (f.has_compass) {
            out.heading = f.compass_heading;
            out.heading_valid = true;
            out.from_compass = true;
        } else if (f.track_valid) {
            out.heading = f.track;
            out.heading_valid = true;
            out.from_compass = false;
        }
    }

    return out;
}

std::string web_app_manifest(bool hide_callsign) {
    std::string name = hide_callsign ? std::string() : station_info.getId();
    if (name.find_first_not_of(" \t") == std::string::npos) name = "KrakenSDR";
    const std::string n = json_escape(name);
    return "{\"name\":\"" + n + "\",\"short_name\":\"" + n + "\","
           "\"start_url\":\"/\",\"scope\":\"/\",\"display\":\"standalone\",\"orientation\":\"any\","
           "\"background_color\":\"#05080c\",\"theme_color\":\"#0b0f14\",\"icons\":["
           "{\"src\":\"/app-icons/192.png\",\"sizes\":\"192x192\",\"type\":\"image/png\",\"purpose\":\"any\"},"
           "{\"src\":\"/app-icons/512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\",\"purpose\":\"any\"},"
           "{\"src\":\"/app-icons/maskable-512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\",\"purpose\":\"maskable\"}]}";
}
