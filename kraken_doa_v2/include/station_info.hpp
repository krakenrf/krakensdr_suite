#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

// StationInfo
// -----------
// Holds the station identity (callsign) and the chosen location source, and
// resolves them into the single "effective" location that gets reported on
// DOA_value.html and the WebSocket API. Mirrors the legacy KrakenSDR "Station
// Information" settings.
//
// Location sources:
//   MOBILE  - "Mobile device" (called Phone in the code and docs/dev): the Geolocation of a phone or tablet that has the page
//             open (mobile_pos.hpp, docs/dev/navigation.md section 12) - a
//             moving station like GPS; 0's while no device gives a position.
//             With PHONE_USE:both / compass its compass gives the heading;
//             "compass" alone: at the typed position, as STATIC's.
//   STATIC  - fixed lat/lon/heading typed in by the user.
//   GPS     - live fix from the gpsd-connected receiver (see GpsdClient).
//
// A GPS station's heading (GPS_HEADING:<auto|deg>): auto = from the GPS (a
// compass, else the course over ground); a typed heading (0-360, true north,
// the direction ANT0 / the array's front faces - as a static location's) is
// for a GPS station that stands still and whose array heading is known: the
// position stays live from the fix, the heading is the typed one
// (manual_heading; it wins over a compass and the GPS course). It is only
// true while the array stands: mobile DF keeps frames taken while the GPS
// says the station moves out of every map (rdf_mapper.hpp MANUAL_*). "static"
// meant both "the position is fixed" and "the heading is typed" before; the
// readers of each are listed in docs/dev/mobile-df.md (*Typed heading on a
// GPS station*). A playback's station override still wins over everything.

enum class LocationSource { MOBILE = 0, STATIC = 1, GPS = 2 };

// The station moves with its source (GPS, Phone): every place that follows a
// moving station tests this, not one source (navigation.md rule M7)
inline bool source_moves(LocationSource s) { return s != LocationSource::STATIC; }

// The moving source's snapshot as gpsd gives it: gps_client's for GPS, the
// phone's (mobilepos::fix) for MOBILE, all zero for STATIC. Any thread.
struct GpsFix;
GpsFix station_gps_fix(LocationSource s);

// Effective, ready-to-report station identity + location.
struct StationLocation {
    std::string   id;               // callsign / station name
    LocationSource source = LocationSource::GPS;
    double        lat = 0.0;        // degrees (0 when unavailable)
    double        lon = 0.0;        // degrees (0 when unavailable)
    double        heading = 0.0;    // degrees (0 when unavailable)
    bool          heading_valid = false;
    bool          from_compass = false;  // true => heading is a magnetic/compass heading
    bool          manual_heading = false; // GPS station with a typed heading (GPS_HEADING:<deg>): position live, heading typed
    bool          typed_position = false; // the phone's compass alone: position typed (it stands), heading live
    double        speed = 0.0;      // m/s
    int64_t       timestamp_ms = 0; // epoch ms (0 if unknown)

    const char* source_str() const {
        switch (source) {
            case LocationSource::STATIC: return "static";
            case LocationSource::GPS:    return "gps";
            default:                     return "mobile";
        }
    }

    // Richer heading-origin label for the API/UI ("GPS"/"Compass" are the only
    // values the DOA_value.html sensor field uses; see websocket_server.cpp).
    const char* heading_source_str() const {
        switch (source) {
            case LocationSource::STATIC: return heading_valid ? "Static" : "None";
            case LocationSource::MOBILE:   // the phone: its compass or a GPS course, as gpsd's (rules M6, M22)
            case LocationSource::GPS:
                if (manual_heading) return "Manual";
                if (from_compass) return "Compass";
                return heading_valid ? "GPS" : "None";
        }
        return "None";
    }
};

class StationInfo {
public:
    void setId(const std::string& id);
    std::string getId() const;

    // The station's colour: a swatch id (station_color_valid) or "none" (no
    // colour) - docs/dev/station-identity.md at the repo root
    void setColor(const std::string& id);
    std::string getColor() const;

    void setSource(LocationSource s);
    LocationSource getSource() const;

    void setStatic(double lat, double lon, double heading);
    void getStatic(double& lat, double& lon, double& heading) const;

    // A GPS station's typed heading (GPS_HEADING:): NaN = auto (from the GPS),
    // else 0 <= deg < 360. Applies only while the source is GPS; kept across
    // a switch to another source and back
    void setGpsHeading(double deg);
    double getGpsHeading() const;

    // 📼 Playback of a recording: where the station was while it was recorded
    // (static, or moved along the recording's GPS track) - resolve() returns
    // it instead of the live source until cleared (the map, mobile DF, the
    // north reference of the bearings follow the recording). moving = from a
    // GPS track: reported as a GPS fix (speed, time of now) so mobile DF runs
    void setPlaybackOverride(double lat, double lon, double heading, bool moving = false, double speed = 0);   // heading < 0 = none
    void clearPlaybackOverride();
    bool overridden() const;   // a playback's position is in use

    // Resolve identity + the effective location for the current source.
    // For GPS this reads the live gpsd snapshot; for STATIC the manual values;
    // for MOBILE the phone's (mobile_pos.hpp), read the same way as gpsd's.
    StationLocation resolve() const;

private:
    mutable std::mutex mutex_;
    std::string    id_ = "KrakenSDR";
    std::string    color_ = "none";
    LocationSource source_ = LocationSource::GPS;
    double         static_lat_ = 0.0;
    double         static_lon_ = 0.0;
    double         static_heading_ = 0.0;
    double         gps_heading_ = NAN;   // NaN = auto
    bool           ov_on_ = false;
    double         ov_lat_ = 0.0, ov_lon_ = 0.0, ov_heading_ = -1.0, ov_speed_ = 0.0;
    bool           ov_moving_ = false;
};

// Station identity (docs/dev/station-identity.md at the repo root): the
// callsign and the colour say which receiver a browser tab belongs to. Both
// pages show them; heimdall keeps a copy, which kraken_doa pushes to it.

// A swatch id the page offers (STN_SWATCHES in scripts/station-identity.js),
// or "none"
bool station_color_valid(std::string_view id);

namespace stnident {
// {"command":"set_station_identity","callsign":"...","color":"..."}. The
// callsign is JSON-escaped and its first character, when ASCII, written as a
// \u00XX escape: heimdall's dispatcher matches commands as substrings, so a
// callsign "restart" between the JSON quotes would restart it (an older
// heimdall too); escaped, no "<word>" substring can form
std::string command_json(std::string_view callsign, std::string_view color);
// The startup settings replay is done: the identity is the user's from now
// on (nothing is sent before - never a default). Sends it. uWS loop.
void settings_ready();
// Sends the identity to heimdall when it changed since the last send, or the
// control link reconnected since (heimdall restarted). Any thread; nothing
// before settings_ready() or during a debug playback.
void push();
// heimdall's control-port bytes (the data receiver's drain): an older
// heimdall's "Unknown command" after a push - noted once per connection.
void ingest(const char* data, size_t n);
}  // namespace stnident

// The page's web app manifest (the Home Screen, navigation.md rule M17): the
// callsign as its name ("KrakenSDR" when there is none, or when hide_callsign:
// an API token is set and the manifest is served without one), JSON-escaped.
std::string web_app_manifest(bool hide_callsign);
