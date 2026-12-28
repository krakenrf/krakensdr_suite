#include "doa_logger.hpp"
#include "bearing_history.hpp"

#include "globals.hpp"
#include "config.hpp"
#include "types.hpp"
#include "channel_manager.hpp"
#include "decimator_manager.hpp"
#include "scanner_manager.hpp"
#include "station_info.hpp"
#include "signal_processing/music_processor.hpp"
#include "signal_processing/fft_processor.hpp"
#include "utils/fs_compat.hpp"
#include "utils/json_escape.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace std;

// Single global instance.
DoaLogger doa_logger;

// ---------------------------------------------------------------------------
// Shared DoA capture / formatting (one source of truth with DOA_value.html)
// ---------------------------------------------------------------------------

bool doa_is_calibrating() {
    // "Retune calibration in progress": while the server retunes it pulses the
    // noise source and bearings computed on that data are garbage. Gate ONLY on
    // the noise source (+ a short hold for bursts between polls), matching the
    // DOA_value.html handler. Steady-state DoA reports phase_state 4, so a
    // phase_state test would wrongly freeze everything.
    return scanner_manager.isNoiseRecentlyActive();
}

static std::atomic<bool> g_doa_debug{false};
bool doa_debug_enabled() { return g_doa_debug.load(std::memory_order_relaxed); }
void set_doa_debug_enabled(bool on) { g_doa_debug.store(on, std::memory_order_relaxed); }

bool doa_display_held(bool calibrating) {
    return calibrating && !doa_debug_enabled();
}

bool doa_music_held(bool calibrating) {
    return doa_display_held(calibrating) && !doa_educational.load(std::memory_order_relaxed);
}

float vfo_power_dbfs(int tuner_channel, float offset_hz, int bandwidth_hz) {
    const int ch = multi_tuner_mode() ? tuner_channel : active_channel.load(std::memory_order_relaxed);
    return std::clamp(FFTProcessor::get_peak_magnitude_in_range(ch, offset_hz,
                                                                static_cast<float>(bandwidth_hz)),
                      -100.0f, 0.0f);
}

bool capture_doa_record(const DecimatorManager::DecimatorInstance& dec_ref, int64_t timestamp,
                        const StationLocation& sl, DoaRecord* out, bool noise_frames) {
    const auto* dec = &dec_ref;
    if (!dec->music_processor || dec->being_deleted.load()) return false;
    if (!dec->music_processor->isEnabled()) return false;
    if (dec->music_processor->isResultStale()) return false;  // bearing from before a retune / VFO move
    const bool noise = dec->music_processor->isResultNoise();
    if (noise && !noise_frames) return false;                 // a noise-source bearing (Debug)

    auto [bearing, confidence] = dec->music_processor->getPeakAngleWithConfidence();
    if (bearing < 0) return false;

    auto spectrum = dec->music_processor->getPseudospectrum();
    int num_angles = dec->music_processor->getNumAngles();
    if (static_cast<int>(spectrum.size()) != num_angles || num_angles <= 0) return false;

    double doa_gps_heading = (sl.heading_valid && !sl.from_compass) ? sl.heading : 0.0;
    double doa_compass_heading = (sl.heading_valid && sl.from_compass) ? sl.heading : 0.0;
    const char* doa_heading_sensor = sl.from_compass ? "Compass" : "GPS";

    // CSV-safe callsign: commas/newlines would corrupt the record.
    std::string station_id_csv = sl.id;
    for (char& c : station_id_csv)
        if (c == ',' || c == '\n' || c == '\r') c = ' ';

    float eigen_ratio = dec->music_processor->getEigenvalueRatio();
    float power_db = 10.0f * std::log10(std::max(eigen_ratio, 0.001f));

    // Field 4 is the passband's peak in dBFS (V1's value; the Android app
    // maps it to its tone and power trend), not the eigenvalue ratio
    const int active_ch = active_channel.load();
    const float legacy_power_db = vfo_power_dbfs(
        dec->tuner_channel.load(std::memory_order_relaxed), dec->frequency_offset_hz,
        dec->bandwidth_hz.load(std::memory_order_relaxed));

    float center_freq = ChannelManager::get_frequency(active_ch);
    float freq_hz = center_freq + dec->frequency_offset_hz;

    const char* ant_type;
    switch (dec->music_processor->getArrayTopology()) {
        case ArrayTopology::UCA: ant_type = "UCA"; break;
        case ArrayTopology::ULA: ant_type = "ULA"; break;
        default: ant_type = "Custom"; break;
    }

    // Unit-circle -> compass sense, keeping the sub-degree interpolated value
    float app_bearing = 360.0f - bearing;
    if (app_bearing >= 360.0f) app_bearing -= 360.0f;
    if (app_bearing < 0.0f) app_bearing = 0.0f;

    // The legacy DOA_value.html / CSV format is fixed at one value per
    // integer degree (360 total): the KrakenSDR Android app parses exactly
    // 360 spectrum values and breaks on anything else. MUSIC may run at a
    // finer angular resolution (num_angles > 360, e.g. 3600 at 0.1 deg), so
    // resample the pseudospectrum onto the 360-point integer-degree grid.
    // At 1 deg resolution num_angles is already 360 and idx == d, so this is
    // an exact passthrough (output stays byte-identical to before).
    constexpr int LEGACY_ANGLES = 360;
    double max_amp = spectrum.cwiseAbs().maxCoeff();
    std::vector<double> doa_log(LEGACY_ANGLES);
    double min_log = 0.0;
    for (int d = 0; d < LEGACY_ANGLES; d++) {
        int idx = static_cast<int>(std::lround(
            static_cast<double>(d) * num_angles / LEGACY_ANGLES));
        if (idx >= num_angles) idx -= num_angles;  // wrap (360 deg == 0 deg)
        double val = (max_amp > 1e-15) ? (std::abs(spectrum(idx)) / max_amp)
                                       : std::abs(spectrum(idx));
        double log_val = 10.0 * std::log10(std::max(val, 1e-10));
        if (log_val < -100.0) log_val = -100.0;
        doa_log[d] = log_val;
        if (d == 0 || log_val < min_log) min_log = log_val;
    }
    double shift = std::abs(min_log);

    DoaRecord& rec = *out;
    rec.timestamp_ms = timestamp;
    rec.source_stamp_ms = dec->music_processor->getResultStampMs();
    rec.decimator_id = dec->id;
    rec.app_bearing = app_bearing;
    rec.confidence = confidence;
    rec.power_db = power_db;
    rec.legacy_power_db = legacy_power_db;
    rec.freq_hz = static_cast<uint64_t>(freq_hz);
    rec.antenna = ant_type;
    rec.station_id_csv = std::move(station_id_csv);
    rec.lat = sl.lat;
    rec.lon = sl.lon;
    rec.gps_heading = doa_gps_heading;
    rec.compass_heading = doa_compass_heading;
    rec.heading_sensor = doa_heading_sensor;
    rec.spectrum.resize(LEGACY_ANGLES);
    for (int i = 0; i < LEGACY_ANGLES; i++) rec.spectrum[i] = doa_log[i] + shift;
    rec.noise = noise;
    return true;
}

std::vector<DoaRecord> capture_doa_records(bool noise_frames) {
    std::vector<DoaRecord> out;

    int64_t timestamp = chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();

    // Station identity + effective location (resolved from the selected source).
    const StationLocation sl = station_info.resolve();

    for (const auto& dec : decimator_manager.getAllDecimators()) {
        if (!dec) continue;
        DoaRecord rec;
        if (capture_doa_record(*dec, timestamp, sl, &rec, noise_frames)) out.push_back(std::move(rec));
    }

    return out;
}

std::string format_doa_csv_line(const DoaRecord& rec) {
    // Station location block (positions 9-13): lat, lon, gps_heading,
    // compass_heading, heading_sensor. Lat/lon at 6dp, headings at 1dp.
    std::ostringstream gps_ss;
    gps_ss << std::fixed << std::setprecision(6) << rec.lat << ", " << rec.lon
           << ", " << std::setprecision(1) << rec.gps_heading << ", "
           << rec.compass_heading << ", " << rec.heading_sensor;

    // LEGACY FORMAT LOCK: the KrakenSDR Android app parses this line (served
    // verbatim on DOA_value.html), so the bearing stays an INTEGER degree
    // exactly as the original krakensdr_doa software emitted it. The
    // sub-degree interpolated bearing is preserved in rec.app_bearing and in
    // the SQLite log; only this text format rounds.
    int legacy_bearing = static_cast<int>(std::lround(rec.app_bearing)) % 360;

    // Legacy records identify the source MUSIC frame, not the polling request.
    const int64_t legacy_timestamp =
        rec.source_stamp_ms > 0 ? rec.source_stamp_ms : rec.timestamp_ms;

    // Field 14 (the first of four literal "R" placeholders): a DATA POINT of
    // the recording says P<row_flags> there (bearing_history.hpp PT_*) - the
    // page's replay takes such a row as the record it is; a frame's row (the
    // live DOA_value.html line, an older recording's) keeps the "R"
    const std::string f14 = rec.row_flags ? "P" + std::to_string(rec.row_flags) : std::string("R");

    std::ostringstream line;
    line << std::fixed;
    line << legacy_timestamp << ", "
         << legacy_bearing << ", "
         << std::setprecision(2) << rec.confidence << ", "
         << std::setprecision(1) << rec.legacy_power_db << ", "
         << rec.freq_hz << ", "
         << rec.antenna << ", 0, " << rec.station_id_csv << ", "
         << gps_ss.str() << ", " << f14 << ", R, R, R";

    for (double v : rec.spectrum) {
        line << ", " << std::setprecision(2) << v;
    }
    line << " \n";
    return line.str();
}

// ---------------------------------------------------------------------------
// Recordings folder management (fixed "doa_recordings/" under the working dir)
// ---------------------------------------------------------------------------

std::string doa_recordings_dir() {
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::current_path(ec) / "doa_recordings";
    std::filesystem::create_directories(dir, ec);
    return dir.string();
}

std::string doa_sanitize_filename(const std::string& name) {
    // Keep only the final path component and reject anything that could escape
    // the recordings folder or create hidden/odd files.
    std::filesystem::path p(name);
    std::string base = p.filename().string();
    if (base.empty() || base == "." || base == "..") return "";
    if (base.find('/') != std::string::npos || base.find('\\') != std::string::npos) return "";
    if (base[0] == '.') return "";  // no hidden files
    // Names reach browsers (the recordings list) and JSON; markup and quote
    // characters in a name were an HTML-injection route into every client.
    for (unsigned char c : base) {
        if (c < 0x20 || c == 0x7f) return "";
        if (std::strchr("\"'<>`&", c)) return "";
    }
    // Windows: no ':' (an alternate data stream), * ? |, trailing '.' / ' '
    // (another spelling of a name) or device names - "NUL" or "COM3" in the
    // folder is still that device. Always true on Linux.
    if (!fs_portable_name(base)) return "";
    return base;
}

std::vector<RecFile> doa_list_recordings() {
    std::vector<RecFile> out;
    std::error_code ec;
    std::filesystem::path dir = doa_recordings_dir();
    auto ends_with = [](const std::string& s, const char* suf) {
        size_t n = std::strlen(suf);
        return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
    };
    for (std::filesystem::directory_iterator it(dir,
             std::filesystem::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        std::string name = it->path().filename().string();
        // Hide SQLite sidecar / temp files; only the openable recordings show.
        if (ends_with(name, "-wal") || ends_with(name, "-shm") ||
            ends_with(name, "-journal") || ends_with(name, ".tmp")) continue;
        RecFile rf;
        rf.name = name;
        auto sz = it->file_size(fec);
        rf.size = fec ? 0 : static_cast<uint64_t>(sz);
        struct stat stt;
        if (::stat(it->path().string().c_str(), &stt) == 0)   // Windows: path::c_str() is wchar_t
            rf.mtime_ms = static_cast<int64_t>(stt.st_mtime) * 1000;
        out.push_back(std::move(rf));
    }
    std::sort(out.begin(), out.end(),
              [](const RecFile& a, const RecFile& b) { return a.mtime_ms > b.mtime_ms; });  // newest first
    return out;
}

bool doa_delete_recording(const std::string& name) {
    std::string base = doa_sanitize_filename(name);
    if (base.empty()) return false;
    std::error_code ec;
    std::filesystem::path dir = doa_recordings_dir();
    bool removed = std::filesystem::remove(dir / base, ec);
    // Best-effort cleanup of SQLite sidecars.
    std::filesystem::remove(dir / (base + "-wal"), ec);
    std::filesystem::remove(dir / (base + "-shm"), ec);
    return removed;
}

// ---------------------------------------------------------------------------
// The legacy file formats (the old logger's sinks, unchanged)
// ---------------------------------------------------------------------------

namespace {
    std::string iso8601_utc_now() {
        std::time_t t = std::time(nullptr);
        std::tm tmv{};
        gmtime_r(&t, &tmv);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmv);
        return std::string(buf);
    }
}

const char* doa_format_name(DoaFormat fmt) {
    return (fmt == DoaFormat::CSV) ? "csv" : "sqlite";
}

void doa_spectrum_u8(const std::vector<double>& spectrum, std::vector<uint8_t>* out, double* maxv_out) {
    // Quantize the (already >= 0, min-shifted) spectrum to uint8 over [0, max].
    const int n = static_cast<int>(spectrum.size());
    double maxv = 0.0;
    for (double v : spectrum) if (v > maxv) maxv = v;
    out->assign(n, 0);
    if (maxv > 1e-12) {
        for (int i = 0; i < n; i++) {
            long b = std::lround(spectrum[i] / maxv * 255.0);
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            (*out)[i] = static_cast<uint8_t>(b);
        }
    }
    *maxv_out = maxv;
}

DoaFileWriter::~DoaFileWriter() {
    close(nullptr);
}

bool DoaFileWriter::open(DoaFormat fmt, const std::string& path, std::string* err) {
    close(nullptr);
    fmt_ = fmt;
    path_ = path;
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    // Best-effort: create the parent directory so a typed-but-missing folder
    // still works (the browser usually picks an existing one).
    std::error_code ec;
    std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

    if (fmt == DoaFormat::CSV) {
        // Appending CSV text to an existing SQLite recording of the same name
        // corrupts it (the reverse is refused by SQLite itself: "file is not a
        // database"). Check the 16-byte SQLite header first.
        if (std::FILE* probe = std::fopen(path.c_str(), "rb")) {
            char hdr[16] = {};
            const size_t got = std::fread(hdr, 1, sizeof(hdr), probe);
            std::fclose(probe);
            if (got == sizeof(hdr) && std::memcmp(hdr, "SQLite format 3", sizeof(hdr)) == 0)
                return fail("'" + p.filename().string() + "' is an SQLite recording - pick another "
                            "name, or the SQLite format, to add to it");
        }
        csv_ = std::fopen(path.c_str(), "a");
        if (!csv_) return fail("Cannot open CSV file for append: " + path);
        return true;
    }

    // SQLite
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        std::string m = std::string("Cannot open SQLite DB: ") + (db_ ? sqlite3_errmsg(db_) : "unknown");
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        return fail(m);
    }

    const char* schema =
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "PRAGMA temp_store=MEMORY;"
        "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);"
        "CREATE TABLE IF NOT EXISTS entries("
          "id INTEGER PRIMARY KEY,"
          "ts_ms INTEGER NOT NULL,"
          "decimator_id INTEGER,"
          "bearing_deg REAL,"
          "confidence REAL,"
          "power_db REAL,"
          "freq_hz INTEGER,"
          "antenna TEXT,"
          "station_id TEXT,"
          "lat REAL, lon REAL,"
          "gps_heading REAL, compass_heading REAL, heading_sensor TEXT,"
          "spectrum BLOB, spectrum_len INTEGER, spec_min_db REAL, spec_max_db REAL,"
          "row_flags INTEGER);"
        "CREATE INDEX IF NOT EXISTS idx_entries_ts ON entries(ts_ms);";

    char* e = nullptr;
    if (sqlite3_exec(db_, schema, nullptr, nullptr, &e) != SQLITE_OK) {
        std::string m = std::string("SQLite schema error: ") + (e ? e : "unknown");
        if (e) sqlite3_free(e);
        sqlite3_close(db_);
        db_ = nullptr;
        return fail(m);
    }

    // Meta rows: set once at creation (OR IGNORE keeps created_utc stable on append).
    auto set_meta = [&](const char* k, const std::string& v) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "INSERT OR IGNORE INTO meta(key,value) VALUES(?,?)",
                               -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, v.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    };
    // row_flags (the last column): a data point's facts (bearing_history.hpp
    // PT_*), NULL for a frame's row. A file of an older receiver appended to
    // gets the column (the first 17 stay as they were: format_version 1)
    sqlite3_exec(db_, "ALTER TABLE entries ADD COLUMN row_flags INTEGER", nullptr, nullptr, nullptr);
    set_meta("format_version", "1");
    set_meta("app", "kraken_doa_v2");
    set_meta("created_utc", iso8601_utc_now());

    const char* ins =
        "INSERT INTO entries(ts_ms,decimator_id,bearing_deg,confidence,power_db,freq_hz,"
        "antenna,station_id,lat,lon,gps_heading,compass_heading,heading_sensor,"
        "spectrum,spectrum_len,spec_min_db,spec_max_db,row_flags) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, ins, -1, &ins_, nullptr) != SQLITE_OK) {
        std::string m = std::string("SQLite prepare error: ") + sqlite3_errmsg(db_);
        sqlite3_close(db_);
        db_ = nullptr;
        return fail(m);
    }
    return true;
}

bool DoaFileWriter::close(std::string* err) {
    // Final durable flush so a clean Stop leaves a complete, self-contained file.
    // Every step's result counts: a full disk must not end as a finished file.
    bool ok = true;
    auto fail = [&](const std::string& m) {
        if (ok && err) *err = m;
        ok = false;
    };
    if (ins_) { sqlite3_finalize(ins_); ins_ = nullptr; }
    if (db_) {
        // Fold the WAL into the main DB and fsync, so the .sqlite is complete
        // on its own (closing the last connection also checkpoints, but be explicit).
        if (sqlite3_exec(db_, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr) != SQLITE_OK)
            fail(std::string("SQLite checkpoint failed: ") + sqlite3_errmsg(db_));
        if (sqlite3_close(db_) != SQLITE_OK) {
            fail(std::string("SQLite close failed: ") + sqlite3_errmsg(db_));
            sqlite3_close_v2(db_);
        }
        db_ = nullptr;
    }
    if (csv_) {
        if (std::fflush(csv_) != 0) fail("CSV write failed (disk full?)");
        if (::fsync(::fileno(csv_)) != 0) fail("CSV sync failed");
        if (std::fclose(csv_) != 0) fail("CSV close failed");
        csv_ = nullptr;
    }
    return ok;
}

// Force everything written so far all the way to the storage medium so a sudden
// power loss can't discard it. CSV -> fsync the file; SQLite -> checkpoint the
// WAL into the main DB (which fsyncs it) and truncate the WAL.
bool DoaFileWriter::sync(std::string* err) {
    if (csv_) {
        if (std::fflush(csv_) != 0 || ::fsync(::fileno(csv_)) != 0) {
            if (err) *err = "CSV write / sync failed (disk full?)";
            return false;
        }
    }
    if (db_) {
        if (sqlite3_exec(db_, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr) != SQLITE_OK) {
            if (err) *err = std::string("SQLite checkpoint failed: ") + sqlite3_errmsg(db_);
            return false;
        }
    }
    return true;
}

bool DoaFileWriter::sqlite_row(const DoaRecord& rec, std::string* err) {
    std::vector<uint8_t> blob;
    double maxv = 0.0;
    doa_spectrum_u8(rec.spectrum, &blob, &maxv);
    const int n = static_cast<int>(blob.size());

    sqlite3_stmt* st = ins_;
    sqlite3_bind_int64 (st, 1,  rec.timestamp_ms);
    sqlite3_bind_int   (st, 2,  rec.decimator_id);
    sqlite3_bind_double(st, 3,  static_cast<double>(rec.app_bearing));
    sqlite3_bind_double(st, 4,  rec.confidence);
    sqlite3_bind_double(st, 5,  rec.power_db);
    sqlite3_bind_int64 (st, 6,  static_cast<sqlite3_int64>(rec.freq_hz));
    sqlite3_bind_text  (st, 7,  rec.antenna.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text  (st, 8,  rec.station_id_csv.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(st, 9,  rec.lat);
    sqlite3_bind_double(st, 10, rec.lon);
    sqlite3_bind_double(st, 11, rec.gps_heading);
    sqlite3_bind_double(st, 12, rec.compass_heading);
    sqlite3_bind_text  (st, 13, rec.heading_sensor.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob  (st, 14, blob.data(), n, SQLITE_TRANSIENT);
    sqlite3_bind_int   (st, 15, n);
    sqlite3_bind_double(st, 16, 0.0);
    sqlite3_bind_double(st, 17, maxv);
    if (rec.row_flags) sqlite3_bind_int64(st, 18, rec.row_flags);
    else sqlite3_bind_null(st, 18);

    int rc = sqlite3_step(st);
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    if (rc != SQLITE_DONE) {
        if (err) *err = std::string("SQLite insert failed: ") + sqlite3_errmsg(db_);
        return false;
    }
    return true;
}

bool DoaFileWriter::write(const std::vector<DoaRecord>& recs, std::string* err) {
    if (recs.empty()) return true;

    if (fmt_ == DoaFormat::CSV) {
        if (!csv_) return false;
        for (const auto& r : recs) {
            std::string line = format_doa_csv_line(r);
            if (std::fputs(line.c_str(), csv_) == EOF) {
                if (err) *err = "CSV write failed (disk full?)";
                return false;
            }
        }
        if (std::fflush(csv_) != 0) {
            if (err) *err = "CSV write failed (disk full?)";
            return false;
        }
        return true;
    }

    // SQLite: one transaction per call.
    if (!db_ || !ins_) return false;
    if (sqlite3_exec(db_, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) {
        if (err) *err = std::string("SQLite BEGIN failed: ") + sqlite3_errmsg(db_);
        return false;
    }

    bool ok = true;
    for (const auto& r : recs) {
        if (!sqlite_row(r, err)) { ok = false; break; }
    }

    if (ok && sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        if (err) *err = std::string("SQLite COMMIT failed: ") + sqlite3_errmsg(db_);
        ok = false;
    }
    if (!ok) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    return ok;
}

uint64_t DoaFileWriter::bytes() {
    // SQLite: report the LOGICAL database size (page_count * page_size). That is
    // the size the .sqlite will have once the WAL is checkpointed - i.e. the size
    // of the file you download - and it grows monotonically with the data. The
    // raw on-disk sizes can't be used here: the -wal balloons with page-sized
    // frames and is truncated at every checkpoint (sawtooth), and -shm is a
    // transient index, not part of the recording.
    if (db_) {
        auto pragma_u64 = [&](const char* sql) -> uint64_t {
            uint64_t v = 0;
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
                if (sqlite3_step(st) == SQLITE_ROW) v = static_cast<uint64_t>(sqlite3_column_int64(st, 0));
                sqlite3_finalize(st);
            }
            return v;
        };
        uint64_t b = pragma_u64("PRAGMA page_count;") * pragma_u64("PRAGMA page_size;");
        if (b) return b;
    }
    // CSV (or closed / PRAGMA failed): the actual file on disk is exact. For a
    // closed SQLite file the WAL has been folded in, so this is the final size.
    std::error_code ec;
    auto s = std::filesystem::file_size(path_, ec);
    return ec ? 0 : static_cast<uint64_t>(s);
}

// ---------------------------------------------------------------------------
// DoaLogger: the LOG_* commands' state (the session is the bearing history's)
// ---------------------------------------------------------------------------

void DoaLogger::setIntervalSeconds(double seconds) {
    if (!(seconds >= 0.1)) seconds = 0.1;
    if (seconds > 3600.0) seconds = 3600.0;
    bhist::set_interval_ms(static_cast<int>(std::lround(seconds * 1000.0)));
}

int DoaLogger::intervalMs() const { return bhist::interval_ms(); }

void DoaLogger::setFormat(Format fmt) {
    std::lock_guard<std::mutex> lk(mtx_);
    format_ = fmt;
}

void DoaLogger::setFormatString(const std::string& s) {
    setFormat((s == "csv") ? Format::CSV : Format::SQLITE);
}

void DoaLogger::setFilename(const std::string& name) {
    std::string base = doa_sanitize_filename(name);  // bare name, "" if invalid
    std::lock_guard<std::mutex> lk(mtx_);
    filename_ = base;
}

std::string DoaLogger::filename() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return filename_;
}

bool DoaLogger::isRunning() const { return bhist::session_info().running; }
bool DoaLogger::isBusy() const {
    const bhist::SessionInfo si = bhist::session_info();
    return si.running || si.finishing;
}
std::string DoaLogger::activeFilename() const {
    const bhist::SessionInfo si = bhist::session_info();
    return si.running || si.finishing ? si.name : std::string();
}
uint64_t DoaLogger::fileBytes() const { return bhist::session_info().bytes; }
uint64_t DoaLogger::entries() const { return bhist::session_info().entries; }

void DoaLogger::setError(const std::string& msg) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        last_error_ = msg;
    }
    if (!msg.empty()) cerr << "DoaLogger: " << msg << endl;
}

bool DoaLogger::start() {
    if (isRunning()) return true;
    Format fmt;
    std::string fname;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        fmt = format_;
        fname = filename_;
    }
    if (fname.empty()) {
        setError("No recording filename set");
        return false;
    }
    std::string err;
    if (!bhist::session_start(fmt, fname, &err)) {
        setError(err);
        return false;
    }
    setError("");
    cout << "DoaLogger: recording started (" << doa_format_name(fmt) << ") -> "
         << doa_recordings_dir() << "/" << fname << endl;
    return true;
}

void DoaLogger::stop() {
    if (!isRunning()) return;
    bhist::session_stop();
    cout << "DoaLogger: recording stopped (" << entries() << " entries so far; the rest is written)" << endl;
}

void DoaLogger::stopAndWait(int timeout_ms) {
    stop();
    if (!bhist::session_wait(timeout_ms)) cerr << "DoaLogger: the recording's file is still being finished" << endl;
}

void DoaLogger::appendStatusJson(std::string& out) const {
    const bhist::SessionInfo si = bhist::session_info();
    std::string fname, err;
    Format fmt;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        const bool active = si.running || si.finishing;
        fname = active ? si.name : filename_;
        fmt = active ? si.fmt : format_;
        // a refused start, else the session's own (a write failed), else the
        // store's while it runs (its rows don't reach the file then)
        err = !last_error_.empty() ? last_error_ : !si.err.empty() ? si.err : active ? bhist::store_error() : std::string();
    }

    out += "\"recording\":{";
    out += "\"running\":";
    // (true until the file is complete: an older page shows Stopped - and
    // offers the file - only then, as the logger's synchronous stop() did)
    out += si.running || si.finishing ? "true" : "false";
    out += ",\"format\":\"";
    out += doa_format_name(fmt);
    out += "\",\"file\":\"";
    out += json_escape(fname);
    out += "\",\"bytes\":";
    out += std::to_string(si.bytes);
    out += ",\"entries\":";
    out += std::to_string(si.entries);
    out += ",\"interval_ms\":";
    out += std::to_string(bhist::interval_ms());
    out += ",\"error\":\"";
    out += json_escape(err);
    out += "\"}";
}
