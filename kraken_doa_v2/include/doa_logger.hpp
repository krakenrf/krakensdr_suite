#pragma once

// DoA rows in the legacy formats, and the DoA Recording's legacy commands.
//
// The row: the same payload /DOA_value.html serves (the KrakenSDR Android
// app's format), one per VFO and MUSIC frame. Two file formats:
//   - Legacy CSV: byte-identical to DOA_value.html, one row per line.
//   - SQLite:     `entries` (peak fields + the spectrum as a u8 blob) + `meta`,
//                 the layout the Android app opens.
//
// The capture / format helpers below are the single source of truth shared
// with the DOA_value.html handler, the web mapper and the bearing history's
// exports (bearing_history.cpp), so no file can drift from the live page.
//
// The recording itself is the bearing history's store (bearing_history.hpp,
// docs/dev/bearing-history.md): it keeps every VFO's rows at the row interval
// (LOG_INTERVAL:) all the time. DoaLogger is what is left of the old
// recording thread - the LOG_* commands' state: LOG_START marks a session,
// whose rows the store writes into the named file (in LOG_FORMAT:) as they
// are stored, up to LOG_STOP (bhist::session_*).

#include "decimator_manager.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;
struct StationLocation;

// One bearing line for one decimator at one instant. Mirrors a DOA_value.html row.
struct DoaRecord {
    int64_t  timestamp_ms = 0;     // capture time; internal logging/record provenance
    // Android Doppler compatibility adjustment (2026): keep source-frame identity.
    int64_t  source_stamp_ms = 0;  // MUSIC frame stamp — legacy freshness + dedup key
    int      decimator_id = 0;
    float    app_bearing = 0;      // 360 - bearing, wrapped to [0,360); sub-degree
                                   // (parabolic-interpolated peak), as in DOA_value.html
    double   confidence = 0.0;
    double   power_db = 0.0;          // Internal MUSIC eigenvalue-derived metric
    double   legacy_power_db = -100.0; // Legacy Android RF-like peak [-100, 0] dB
    uint64_t freq_hz = 0;
    std::string antenna;           // "UCA" / "ULA" / "Custom"
    std::string station_id_csv;    // comma/newline-stripped callsign
    double   lat = 0.0, lon = 0.0;
    double   gps_heading = 0.0, compass_heading = 0.0;
    std::string heading_sensor;    // "GPS" / "Compass"
    std::vector<double> spectrum;  // doa_log[i] + shift (>= 0), one value per angle
    bool     noise = false;        // a noise-source frame (MUSICProcessor::isResultNoise; Debug only)
    // a DATA POINT of the DoA recording (rdf_mapper's recording gate): its
    // facts (bearing_history.hpp PT_*, the store's recs.hs); 0 = a frame's row
    // (the live views, a legacy row of an older recording)
    uint32_t row_flags = 0;
};

// True while the server is pulsing the noise source for a retune calibration;
// bearings computed then are garbage and must not be logged/served.
// The noise gate of everything that stores or sends bearings (logger, web
// mapper, mobile DF, Signal ID, the VFO level, the assistant, ...) - Debug
// doesn't change it.
bool doa_is_calibrating();

// Debug (DOA_DEBUG:0|1, the page's sidebar): DoA keeps running while the
// noise source is on, to see the bearing it gives. One flag for every page,
// never saved: off at every start.
bool doa_debug_enabled();
void set_doa_debug_enabled(bool on);

// The DoA display gate: the noise source holds the bearing computation and
// its live outputs (MUSIC, so the page's DoA plots and the beamformer's
// steering; the bearing spectrum; DOA_value.html) = doa_is_calibrating()
// (or the caller's reading of it) unless Debug is on. The retune hold is
// separate (data_receiver.cpp).
bool doa_display_held(bool calibrating);
inline bool doa_display_held() { return doa_display_held(doa_is_calibrating()); }
// MUSIC itself (data_receiver.cpp): as doa_display_held, and Educational mode
// runs it through the noise source too (the lab watches the DoA while it
// calibrates). Those frames are marked (setNoiseInput): only the page shows
// them - the logger, map, web mapper, Bearings, Voice to Text, the assistant
// and DOA_value.html skip them as before.
bool doa_music_held(bool calibrating);

// A VFO's received power as V1 and the Android app report it ("power"): the
// peak of the averaged FFT across the VFO passband in dBFS, clamped to
// [-100, 0] (-100 also = no FFT data yet). Read from the FFT of the VFO's
// tuner - the active channel in coherent mode, its own tuner_channel in
// wideband scan / independent mode, as the FFT squelch does. The one source
// for DOA_value.html field 4 and system_status decimator_squelch[].power_dbfs
// (the app's V2 connection), so both connection methods report one scale.
float vfo_power_dbfs(int tuner_channel, float offset_hz, int bandwidth_hz);

// One decimator's row now (timestamp = the capture time, sl = the station as
// resolved now). false: nothing to record (MUSIC off, a stale result from
// before a retune, no bearing, no spectrum, a noise-source frame - the Debug
// switch's - unless noise_frames). Caller checks doa_is_calibrating().
bool capture_doa_record(const DecimatorManager::DecimatorInstance& dec, int64_t timestamp_ms,
                        const StationLocation& sl, DoaRecord* out, bool noise_frames = false);

// Snapshot the current bearing rows for all enabled decimators. Caller must
// have already checked doa_is_calibrating() (returns rows regardless).
// A decimator whose latest frame came from the noise source (Debug on) is
// left out unless noise_frames (DOA_value.html with Debug on).
std::vector<DoaRecord> capture_doa_records(bool noise_frames = false);

// Exact DOA_value.html line for one record (", " separators, trailing " \n").
std::string format_doa_csv_line(const DoaRecord& rec);

// The SQLite format's spectrum: rec.spectrum quantised to u8 over [0, max]
// (*maxv = max; all 0 when max ~ 0). The bearing history stores exactly this.
void doa_spectrum_u8(const std::vector<double>& spectrum, std::vector<uint8_t>* out, double* maxv);

// All recordings live in a single fixed folder ("doa_recordings/" under the
// app's working directory) so the browser can list/download/delete them without
// ever exposing arbitrary device paths.
struct RecFile {
    std::string name;
    uint64_t    size = 0;
    int64_t     mtime_ms = 0;
};
std::string doa_recordings_dir();                            // absolute path, created on demand
std::string doa_sanitize_filename(const std::string& name); // basename only; "" if invalid
std::vector<RecFile> doa_list_recordings();                 // sorted, sidecar files hidden
bool doa_delete_recording(const std::string& name);         // deletes file (+ -wal/-shm)

enum class DoaFormat { CSV, SQLITE };
const char* doa_format_name(DoaFormat fmt);   // "csv" / "sqlite"

// A recording file in one of the legacy formats: the writer the old logger
// used, now fed by the bearing history's exports. An existing file is added
// to (CSV lines appended, SQLite rows inserted) as the logger did; CSV text
// is never appended to an SQLite file.
class DoaFileWriter {
public:
    DoaFileWriter() = default;
    ~DoaFileWriter();
    DoaFileWriter(const DoaFileWriter&) = delete;
    DoaFileWriter& operator=(const DoaFileWriter&) = delete;

    bool open(DoaFormat fmt, const std::string& path, std::string* err);
    bool is_open() const { return csv_ || db_; }
    // CSV lines (flushed) / one SQLite transaction
    bool write(const std::vector<DoaRecord>& recs, std::string* err);
    bool sync(std::string* err);    // durable on the medium: fsync / WAL checkpoint
    bool close(std::string* err);   // the final checkpoint: a self-contained file
    // (false + *err: the data may not be on the medium - a full disk)
    // the size of the file as downloaded (SQLite: page_count x page_size)
    uint64_t bytes();

private:
    bool sqlite_row(const DoaRecord& rec, std::string* err);
    DoaFormat fmt_ = DoaFormat::SQLITE;
    std::string path_;
    FILE* csv_ = nullptr;
    sqlite3* db_ = nullptr;
    sqlite3_stmt* ins_ = nullptr;
};

// The LOG_* commands' state. A session (LOG_START .. LOG_STOP) is written by
// the bearing history (bhist::session_*); this keeps what the old logger kept:
// the configured format and file name, and the "recording" status object.
class DoaLogger {
public:
    using Format = DoaFormat;

    // Config (thread-safe). The interval is the store's row interval and
    // applies live; format / file name take effect on the next start().
    void setIntervalSeconds(double seconds);   // clamped to [0.001, 60]
    void setFormat(Format fmt);
    void setFormatString(const std::string& s); // "csv" | "sqlite"
    void setFilename(const std::string& name);  // bare name; saved under doa_recordings/

    int  intervalMs() const;
    bool isRunning() const;              // a session runs (not once LOG_STOP was sent)
    bool isBusy() const;                 // running, or its file still being finished
    std::string filename() const;        // configured target filename
    std::string activeFilename() const;  // the session's file ("" if none runs / is finished)
    uint64_t    fileBytes() const;       // its size
    uint64_t    entries() const;         // rows written into it this session

    // Begin a session: the store's rows from now on go into the file (and
    // recording is made sure to be on - the caller's job, control_handler).
    // false (+ the error in the status) without starting: no / a bad name,
    // CSV onto an SQLite file, the file can't be opened.
    bool start();
    // End it: the rows up to now are written, the file closed (asynchronous,
    // ~5 s of rows; stopAndWait for the process' shutdown)
    void stop();
    void stopAndWait(int timeout_ms);

    // Append the "recording":{...} object (no leading comma) to a JSON stream,
    // for inclusion in the periodic system_status broadcast.
    void appendStatusJson(std::string& out) const;

private:
    void setError(const std::string& msg);
    mutable std::mutex mtx_;
    Format      format_ = Format::SQLITE;   // configured
    std::string filename_;                  // configured (bare name)
    std::string last_error_;                // a start's refusal
};

extern DoaLogger doa_logger;
