// SPDX-License-Identifier: MIT
//
// fakertl: a fake librtlsdr for heimdall's tests (no USB, no device access).
//
// Implements the API of the krakenrf fork (its own include/rtl-sdr.h, taken
// from the checkout at build time, so heimdall sees the same feature macros)
// over N simulated dongles that stream 2.4 MS/s in real time through the async
// callback, with retunes that take time and deliver garbage while they settle,
// a USB delivery latency, gains, the KrakenSDR's noise source, phases that
// change with every retune, sample-clock registers that really move the lag,
// and a SCENE of signals at absolute RF frequencies. README.md has the knobs,
// the scene format and what it does not model.
//
// Time base: sample n of every device (n counted from the library's epoch E)
// is taken at E + n / fs. A stream delivers packets k = start_k, start_k + 1,
// ... holding samples [k P, (k + 1) P) (P = buf_len / 2), each at
// E + (k + 1) P / fs + latency. rtlsdr_release_fifos starts every held
// stream at the same k, so the N-th packet of every device is the same
// instant (heimdall's pairing). Signals are closed-form functions of n (CW,
// FM, band noise), so they are phase-continuous for as long as the tuner
// stays put, and the same on every device tuned alike (coherent mode).
//
// It also takes over bind() (below): the executable listens only on the ports
// FAKE_PORTS names, whatever its own constants say.

#include "rtl-sdr.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <time.h>
#include <vector>

namespace {

using cf = std::complex<float>;
constexpr double PI = 3.14159265358979323846;
constexpr double TWO64 = 18446744073709551616.0;

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void sleep_until_ns(int64_t t) {
    timespec ts;
    ts.tv_sec = t / 1000000000LL;
    ts.tv_nsec = t % 1000000000LL;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

double env_d(const char* name, double def) {
    const char* e = std::getenv(name);
    if (!e || !*e) return def;
    char* end = nullptr;
    const double v = std::strtod(e, &end);
    return (end && *end == '\0' && std::isfinite(v)) ? v : def;
}

std::string env_s(const char* name, const char* def) {
    const char* e = std::getenv(name);
    return (e && *e) ? std::string(e) : std::string(def);
}

uint64_t splitmix(uint64_t& s) {
    uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

uint64_t hash2(uint64_t a, uint64_t b) {
    uint64_t s = a * 0x9E3779B97F4A7C15ULL ^ (b + 0x632BE59BD9B4E019ULL);
    return splitmix(s);
}

// ---------------- a minimal JSON reader (the scene) ----------------
struct JVal {
    enum T { NUL, NUM, STR, BOOL, ARR, OBJ } t = NUL;
    double num = 0;
    std::string str;
    bool b = false;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;
    double get(const char* k, double def) const {
        auto it = obj.find(k);
        return (it != obj.end() && it->second.t == NUM) ? it->second.num : def;
    }
    std::string gets(const char* k, const char* def) const {
        auto it = obj.find(k);
        return (it != obj.end() && it->second.t == STR) ? it->second.str : std::string(def);
    }
};

struct JParser {
    const std::string& s;
    size_t p = 0;
    bool ok = true;
    explicit JParser(const std::string& x) : s(x) {}
    void ws() { while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) p++; }
    JVal parse() {
        ws();
        JVal v;
        if (p >= s.size()) { ok = false; return v; }
        const char c = s[p];
        if (c == '{') {
            v.t = JVal::OBJ;
            p++;
            ws();
            if (p < s.size() && s[p] == '}') { p++; return v; }
            for (;;) {
                ws();
                JVal k = parse();
                if (!ok || k.t != JVal::STR) { ok = false; return v; }
                ws();
                if (p >= s.size() || s[p] != ':') { ok = false; return v; }
                p++;
                v.obj[k.str] = parse();
                if (!ok) return v;
                ws();
                if (p < s.size() && s[p] == ',') { p++; continue; }
                if (p < s.size() && s[p] == '}') { p++; return v; }
                ok = false;
                return v;
            }
        }
        if (c == '[') {
            v.t = JVal::ARR;
            p++;
            ws();
            if (p < s.size() && s[p] == ']') { p++; return v; }
            for (;;) {
                v.arr.push_back(parse());
                if (!ok) return v;
                ws();
                if (p < s.size() && s[p] == ',') { p++; continue; }
                if (p < s.size() && s[p] == ']') { p++; return v; }
                ok = false;
                return v;
            }
        }
        if (c == '"') {
            v.t = JVal::STR;
            p++;
            while (p < s.size() && s[p] != '"') {
                if (s[p] == '\\' && p + 1 < s.size()) p++;
                v.str += s[p++];
            }
            if (p >= s.size()) { ok = false; return v; }
            p++;
            return v;
        }
        if (s.compare(p, 4, "true") == 0) { v.t = JVal::BOOL; v.b = true; p += 4; return v; }
        if (s.compare(p, 5, "false") == 0) { v.t = JVal::BOOL; p += 5; return v; }
        if (s.compare(p, 4, "null") == 0) { p += 4; return v; }
        char* end = nullptr;
        v.num = std::strtod(s.c_str() + p, &end);
        if (end == s.c_str() + p) { ok = false; return v; }
        v.t = JVal::NUM;
        p = static_cast<size_t>(end - s.c_str());
        return v;
    }
};

// ---------------- configuration ----------------
enum SigType { CW, FM, BAND };
struct Signal {
    SigType type = CW;
    double hz = 0, amp = 0, dev = 0, tone = 0, bw = 0;
    uint64_t id = 0;
    std::vector<double> phase_deg;   // the wave's phase at each device's antenna (a bearing)
};

struct Config {
    int n_dev = 5;
    std::vector<std::string> serials;
    std::string tuner = "R820T";
    double tune_ms = 3, fast_tune_ms = 3, garbage_ms = 0, gain_ms = 1.0, gain_fast_ms = 0.3, finish_ms = 0.3;
    int finish_rc = 0;
    double latency_us = 1000, jitter_us = 0;
    int lose_dev = -1;
    int64_t lose_every = 0;
    double adc_amp = 0, ns_amp = 0, garb_amp = 0;
    double half_band_hz = 1.2e6;
    uint64_t seed = 1;
    std::vector<double> lag0;   // FAKE_LAG
    std::vector<double> ns_gain_db;   // FAKE_NS_GAIN_DB
    double lag_sign = 1;
    double phase_spread = 1;    // FAKE_PHASE_SPREAD: 0 = every device in phase, always
    int ns_gpio = 0;            // FAKE_NS_GPIO: the pin that switches the noise source
    std::string scene_path, ctl_path, gpio_log;
};

Config cfg;
int64_t epoch_ns = 0;

// The scene (FAKE_SCENE) is read again when its file changes; a packet keeps
// the one it began with
struct Scene {
    std::vector<Signal> sigs;
    double noise_amp = 0;
};
std::mutex scene_m;
std::shared_ptr<const Scene> scene_now;
std::shared_ptr<const Scene> scene() {
    std::lock_guard<std::mutex> lk(scene_m);
    return scene_now;
}

// What a test changes while heimdall runs (FAKE_CTL, a JSON file read again
// when it changes)
constexpr int MAX_DEV = 16;
struct Ctl {
    std::atomic<float> phase_rad[MAX_DEV]{};      // "phase_deg": [..]  added to the device's phase
    std::atomic<bool> stall[MAX_DEV]{};           // "stall": [dev..]   delivers nothing
    // "once": {"id": n, "dev": d, "lose": p, "fail_tunes": t, "fail_gains": g}, done once per new id
    std::atomic<int64_t> lose[MAX_DEV]{};         // its next packets are lost
    std::atomic<int64_t> fail_tunes[MAX_DEV]{};   // its next retunes fail (the tuner stays where it is)
    std::atomic<int64_t> fail_gains[MAX_DEV]{};   // its next gain changes fail
} ctl;

bool take(std::atomic<int64_t>& left) {
    if (left.load(std::memory_order_relaxed) <= 0) return false;
    left.fetch_sub(1);
    return true;
}
std::once_flag init_once;

constexpr int LUT_BITS = 14;
constexpr int LUT_N = 1 << LUT_BITS;
std::vector<cf> lut;               // e^{j 2 pi i / LUT_N}
constexpr int NT_BITS = 20;
constexpr uint32_t NT_MASK = (1u << NT_BITS) - 1;
std::vector<cf> white;             // unit-power complex gaussian (per-device noise, garbage)
std::vector<cf> nsrc;              // the noise source (common to every device)
constexpr int BT_BITS = 16;
constexpr uint32_t BT_MASK = (1u << BT_BITS) - 1;
std::mutex band_mutex;
std::map<std::pair<int, int>, std::shared_ptr<std::vector<cf>>> band_tables;   // (width / 25 kHz, delay / LAG_STEPS)
constexpr int LAG_STEPS = 128;     // a band signal's fractional delay is rounded to 1 / this sample
std::atomic<uint32_t> gpio0_mask{0};                            // the noise source (persists across close)

const int R820T_GAINS[] = {0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197, 207, 229, 254,
                           280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496};
constexpr int N_GAINS = sizeof(R820T_GAINS) / sizeof(R820T_GAINS[0]);

void fft_inplace(std::vector<std::complex<double>>& a, bool inverse) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = 2 * PI / static_cast<double>(len) * (inverse ? 1 : -1);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1);
            for (size_t j = 0; j < len / 2; j++) {
                const std::complex<double> u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// Unit-power noise, flat over |f| <= width/2 at 2.4 MS/s, periodic in 2^16,
// delayed by fq / LAG_STEPS samples
std::shared_ptr<std::vector<cf>> band_table(int wq, int fq) {
    std::lock_guard<std::mutex> lk(band_mutex);
    auto it = band_tables.find({wq, fq});
    if (it != band_tables.end()) return it->second;
    const size_t N = 1u << BT_BITS;
    std::vector<std::complex<double>> X(N);
    uint64_t s = cfg.seed * 1000003ULL + static_cast<uint64_t>(wq);
    const double half = wq * 25e3 / 2;
    size_t used = 0;
    for (size_t k = 0; k < N; k++) {
        const double f = (k < N / 2 ? static_cast<double>(k) : static_cast<double>(k) - N) * 2.4e6 / N;
        if (std::fabs(f) <= half) {
            const double ph = 2 * PI * (splitmix(s) >> 11) * (1.0 / 9007199254740992.0);
            X[k] = std::polar(1.0, ph - 2 * PI * f / 2.4e6 * fq / LAG_STEPS);
            used++;
        }
    }
    fft_inplace(X, true);
    double pw = 0;
    for (auto& x : X) pw += std::norm(x);
    const double sc = used ? 1.0 / std::sqrt(pw / N) : 0.0;
    auto t = std::make_shared<std::vector<cf>>(N);
    for (size_t i = 0; i < N; i++) (*t)[i] = cf(static_cast<float>(X[i].real() * sc), static_cast<float>(X[i].imag() * sc));
    band_tables[{wq, fq}] = t;
    return t;
}

bool read_json(const std::string& path, JVal& root) {
    std::ifstream f(path);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    JParser jp(text);
    root = jp.parse();
    return jp.ok && root.t == JVal::OBJ;
}

std::vector<double> num_list(const JVal& o, const char* key) {
    std::vector<double> out;
    auto it = o.obj.find(key);
    if (it != o.obj.end() && it->second.t == JVal::ARR)
        for (const JVal& v : it->second.arr) out.push_back(v.t == JVal::NUM ? v.num : 0);
    return out;
}

bool load_scene() {
    auto sc = std::make_shared<Scene>();
    double noise_dbfs = -38;
    bool ok = true;
    if (!cfg.scene_path.empty()) {
        JVal root;
        ok = read_json(cfg.scene_path, root);
        if (!ok) {
            std::fprintf(stderr, "fakertl: cannot read the scene %s\n", cfg.scene_path.c_str());
        } else {
            noise_dbfs = root.get("noise_dbfs", noise_dbfs);
            auto it = root.obj.find("signals");
            if (it != root.obj.end() && it->second.t == JVal::ARR) {
                uint64_t id = 1;
                for (const JVal& v : it->second.arr) {
                    if (v.t != JVal::OBJ) continue;
                    Signal s;
                    const std::string t = v.gets("type", "cw");
                    s.type = t == "fm" ? FM : t == "band" ? BAND : CW;
                    s.hz = v.get("hz", 0);
                    s.amp = std::pow(10.0, v.get("dbfs", -30) / 20.0);
                    s.dev = v.get("dev_hz", 2500);
                    s.tone = v.get("tone_hz", 1000);
                    s.bw = v.get("bw_hz", 1e6);
                    s.phase_deg = num_list(v, "phase_deg");
                    s.id = id++;
                    if (s.hz > 0 && s.tone > 0 && s.bw > 0) sc->sigs.push_back(s);
                }
            }
        }
    }
    sc->noise_amp = std::pow(10.0, env_d("FAKE_NOISE_DBFS", noise_dbfs) / 20.0);
    std::lock_guard<std::mutex> lk(scene_m);
    if (ok || !scene_now) scene_now = sc;
    return ok;
}

void load_ctl() {
    static double once_id = 0;
    JVal root;
    if (!read_json(cfg.ctl_path, root)) return;
    const std::vector<double> ph = num_list(root, "phase_deg");
    auto flags = [&](const char* key, std::atomic<bool>* out) {
        const std::vector<double> l = num_list(root, key);
        for (int i = 0; i < MAX_DEV; i++) out[i].store(std::find(l.begin(), l.end(), i) != l.end());
    };
    for (int i = 0; i < MAX_DEV; i++)
        ctl.phase_rad[i].store(static_cast<float>(i < static_cast<int>(ph.size()) ? ph[i] * PI / 180 : 0));
    flags("stall", ctl.stall);
    auto it = root.obj.find("once");
    if (it != root.obj.end() && it->second.t == JVal::OBJ && it->second.get("id", 0) != once_id) {
        const JVal& o = it->second;
        once_id = o.get("id", 0);
        const int d = static_cast<int>(o.get("dev", -1));
        if (d >= 0 && d < MAX_DEV) {
            ctl.lose[d].fetch_add(static_cast<int64_t>(o.get("lose", 0)));
            ctl.fail_tunes[d].fetch_add(static_cast<int64_t>(o.get("fail_tunes", 0)));
            ctl.fail_gains[d].fetch_add(static_cast<int64_t>(o.get("fail_gains", 0)));
        }
    }
    std::fprintf(stderr, "fakertl: control file read\n");
}

// Re-reads the scene and the control file when they change (a rename over the
// old file: rig.py writes them so)
void watch_files() {
    auto stamp = [](const std::string& p) {
        struct stat st;
        if (p.empty() || stat(p.c_str(), &st) != 0) return std::pair<int64_t, uint64_t>(0, 0);
        return std::pair<int64_t, uint64_t>(st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec, st.st_ino);
    };
    auto s0 = stamp(cfg.scene_path), c0 = decltype(s0)(0, 0);
    for (;;) {
        const auto s1 = stamp(cfg.scene_path), c1 = stamp(cfg.ctl_path);
        if (c1 != c0) { c0 = c1; load_ctl(); }
        if (s1 != s0) {
            s0 = s1;
            if (load_scene()) std::fprintf(stderr, "fakertl: scene read again\n");
        }
        sleep_until_ns(now_ns() + 10000000);
    }
}

void init_lib() {
    std::call_once(init_once, [] {
        epoch_ns = now_ns();
        cfg.n_dev = std::clamp(static_cast<int>(env_d("FAKE_DEVICES", 5)), 0, 16);
        const std::string sl = env_s("FAKE_SERIALS", "");
        if (!sl.empty()) {
            std::stringstream ss(sl);
            std::string t;
            while (std::getline(ss, t, ',')) cfg.serials.push_back(t);
        }
        while (static_cast<int>(cfg.serials.size()) < cfg.n_dev)
            cfg.serials.push_back(std::to_string(1000 + cfg.serials.size()));
        cfg.tuner = env_s("FAKE_TUNER", "R820T");
        cfg.tune_ms = env_d("FAKE_TUNE_MS", 3);
        cfg.fast_tune_ms = env_d("FAKE_FAST_TUNE_MS", cfg.tune_ms);
        cfg.garbage_ms = env_d("FAKE_GARBAGE_MS", 0);
        cfg.gain_ms = env_d("FAKE_GAIN_MS", 1.0);
        cfg.gain_fast_ms = env_d("FAKE_GAIN_FAST_MS", 0.3);
        cfg.finish_ms = env_d("FAKE_FINISH_MS", 0.3);
        cfg.finish_rc = static_cast<int>(env_d("FAKE_FINISH_RC", 0));
        cfg.latency_us = env_d("FAKE_LATENCY_US", 1000);
        cfg.jitter_us = env_d("FAKE_JITTER_US", 0);
        cfg.scene_path = env_s("FAKE_SCENE", "");
        cfg.ctl_path = env_s("FAKE_CTL", "");
        cfg.gpio_log = env_s("FAKE_GPIO_LOG", "");
        cfg.phase_spread = env_d("FAKE_PHASE_SPREAD", 1);
        cfg.ns_gpio = static_cast<int>(env_d("FAKE_NS_GPIO", 0));
        cfg.lose_dev = static_cast<int>(env_d("FAKE_LOSE_DEV", -1));
        cfg.lose_every = static_cast<int64_t>(env_d("FAKE_LOSE_EVERY", 0));
        cfg.adc_amp = std::pow(10.0, env_d("FAKE_ADC_DBFS", -60) / 20.0);
        cfg.ns_amp = std::pow(10.0, env_d("FAKE_NS_DBFS", -15) / 20.0);
        cfg.garb_amp = std::pow(10.0, env_d("FAKE_GARBAGE_DBFS", -6) / 20.0);
        cfg.half_band_hz = env_d("FAKE_HALF_BAND_HZ", 1.2e6);
        cfg.seed = static_cast<uint64_t>(env_d("FAKE_SEED", 1));
        {   // FAKE_LAG "l0,l1,..." (samples, per device) + FAKE_LAG_SIGN: the
            // sample-clock register moves it by sign * corr * P per packet
            const std::string ll = env_s("FAKE_LAG", "");
            std::stringstream ss(ll);
            std::string t;
            while (std::getline(ss, t, ',')) cfg.lag0.push_back(std::atof(t.c_str()));
            cfg.lag_sign = env_d("FAKE_LAG_SIGN", 1.0);
            // FAKE_NS_GAIN_DB "g0,g1,...": each device's level (dB)
            std::stringstream sg(env_s("FAKE_NS_GAIN_DB", ""));
            while (std::getline(sg, t, ',')) cfg.ns_gain_db.push_back(std::atof(t.c_str()));
        }
        load_scene();
        lut.resize(LUT_N);
        for (int i = 0; i < LUT_N; i++) {
            const double a = 2 * PI * i / LUT_N;
            lut[i] = cf(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
        }
        auto gauss_table = [](std::vector<cf>& t, uint64_t s) {
            t.resize(1u << NT_BITS);
            for (auto& x : t) {
                const double u1 = ((splitmix(s) >> 11) + 1) * (1.0 / 9007199254740993.0);
                const double u2 = (splitmix(s) >> 11) * (1.0 / 9007199254740992.0);
                const double r = std::sqrt(-std::log(u1));   // unit power complex: E|x|^2 = 1
                x = cf(static_cast<float>(r * std::cos(2 * PI * u2)), static_cast<float>(r * std::sin(2 * PI * u2)));
            }
        };
        gauss_table(white, cfg.seed * 7 + 1);
        gauss_table(nsrc, cfg.seed * 7 + 2);
        std::fprintf(stderr,
                     "fakertl: %d device(s), tuner %s, tune %.2f ms (fast %.2f), garbage +%.2f ms, latency %.0f us, "
                     "scene %s (%zu signals, noise %.1f dBFS)\n",
                     cfg.n_dev, cfg.tuner.c_str(), cfg.tune_ms, cfg.fast_tune_ms, cfg.garbage_ms, cfg.latency_us,
                     cfg.scene_path.empty() ? "(none)" : cfg.scene_path.c_str(), scene()->sigs.size(),
                     20 * std::log10(scene()->noise_amp));
        std::thread(watch_files).detach();
    });
}

uint64_t phase_inc64(double f_off, double fs) {
    double c = f_off / fs;
    c -= std::floor(c);
    double v = c * TWO64;
    if (v >= TWO64) v = 0;
    return static_cast<uint64_t>(v);
}

// timeline events
enum EvKind { EV_FREQ, EV_GAIN, EV_GARB_ON, EV_GARB_OFF };
struct Ev {
    int64_t t;
    int kind;
    int64_t v;
};

}  // namespace

struct rtlsdr_dev {
    int index = 0;
    std::mutex call_m;   // one API call at a time per device
    std::mutex tl_m;     // the timeline
    std::vector<Ev> ev;  // sorted by t
    uint32_t b_freq = 100000000;
    int b_gain = 0;
    int b_garb = 0;
    std::atomic<uint32_t> freq{100000000};
    std::atomic<int> gain{0};
    std::atomic<bool> held{false}, cancel{false}, in_async{false};
    std::atomic<int64_t> start_k{-1};
    std::atomic<uint32_t> P{16384};
    uint32_t rate = 2400000;
    float corr = 0;
    std::atomic<float> corr_a{0};   // FAKE_LAG: the servo register, read by the stream thread
    double lag = 0;                 // FAKE_LAG: this device's stream lag (samples) vs the noise source
    int64_t lag_i = 0;              // its integer part used for the packet being made
    // the register as a timeline: every write (t_ns, value); the
    // stream thread integrates it over each packet's sample times, so a write
    // acts from the moment it is made (as the RTL2832's sample clock does),
    // not per packet
    std::mutex corr_m;
    std::vector<std::pair<int64_t, float>> corr_ev;
    float corr_int = 0;             // the value integrated from t_int on
    int64_t t_int = -1;             // integrated up to here (-1: not yet)
    double lag_pkt = 0;             // the (fractional) lag of the packet being made
    int if_mode = 0;
    bool manual = true;
    bool fast_pending = false;
    uint64_t rng = 1;
    double level = 1;               // FAKE_NS_GAIN_DB
    std::vector<cf> work;
};

namespace {

void tl_insert(rtlsdr_dev* d, const Ev& e) {
    auto it = std::upper_bound(d->ev.begin(), d->ev.end(), e.t, [](int64_t t, const Ev& x) { return t < x.t; });
    d->ev.insert(it, e);
}

void tl_apply(uint32_t& f, int& g, int& garb, const Ev& e) {
    if (e.kind == EV_FREQ) f = static_cast<uint32_t>(e.v);
    else if (e.kind == EV_GAIN) g = static_cast<int>(e.v);
    else if (e.kind == EV_GARB_ON) garb++;
    else if (e.kind == EV_GARB_OFF) garb = std::max(0, garb - 1);
}

double gain_lin(int g) {
    if (g < 0) g = 496;   // tuner AGC: as the top gain
    return std::pow(10.0, (g - 496) / 200.0);
}

// The device's own phase and level: another one at every frequency (a PLL
// locks anywhere) and a little of it from the gain, as on the real tuners -
// what the phase calibration takes out
cf dev_phasor(const rtlsdr_dev* d, uint32_t fc, int g) {
    double th = 0;
    if (d->index > 0) {
        th = 2 * PI * static_cast<double>(hash2(static_cast<uint64_t>(d->index) + cfg.seed * 977, fc) >> 32) / 4294967296.0;
        th += 0.12 * d->index * (g < 0 ? 496 : g) / 496.0;
    }
    th = th * cfg.phase_spread + ctl.phase_rad[d->index % MAX_DEV].load(std::memory_order_relaxed);
    return cf(static_cast<float>(d->level * std::cos(th)), static_cast<float>(d->level * std::sin(th)));
}

// Samples [a, b) of the stream into out[a - n0 ...], state (fc, gain, garbage)
void gen_run(rtlsdr_dev* d, int64_t n0, int64_t a, int64_t b, uint32_t fc, int g, bool garb, uint32_t noff, cf* out, const Scene& scn) {
    if (b <= a) return;
    const double fs = d->rate;
    cf* o = out + (a - n0);
    const int64_t len = b - a;
    const uint32_t base = static_cast<uint32_t>(noff + (a - n0));
    if (garb) {
        const float ga = static_cast<float>(cfg.garb_amp);
        for (int64_t i = 0; i < len; i++) o[i] = ga * white[(base + i) & NT_MASK];
        return;
    }
    const double gl = gain_lin(g);
    const cf phasor = dev_phasor(d, fc, g);
    if (gpio0_mask.load(std::memory_order_relaxed)) {
        // the noise source: common to every device (by sample index), the
        // device's own phase offset, over the device's own floor
        const cf ns = static_cast<float>(cfg.ns_amp) * phasor;
        const float fl = static_cast<float>(std::sqrt(std::pow(scn.noise_amp * gl, 2) + cfg.adc_amp * cfg.adc_amp));
        // a fractional lag: a 32-tap Blackman-windowed sinc delay
        const double L = d->lag_pkt;
        const int64_t Li = static_cast<int64_t>(std::floor(L));
        const double fr = L - static_cast<double>(Li);
        if (fr < 1e-6 || fr > 1 - 1e-6) {
            const int64_t Lr = std::llround(L);
            for (int64_t i = 0; i < len; i++)
                o[i] = ns * nsrc[static_cast<uint32_t>(a + i - Lr) & NT_MASK] + fl * white[(base + i) & NT_MASK];
            return;
        }
        constexpr int HT = 16;   // taps t = -HT+1 .. HT
        float h[2 * HT];
        double hs = 0;
        for (int k = 0; k < 2 * HT; k++) {
            const double t = (k - HT + 1) - fr;           // tap offset minus the fraction
            const double sinc = std::abs(t) < 1e-12 ? 1.0 : std::sin(PI * t) / (PI * t);
            const double u = (t + HT) / (2.0 * HT);       // 0..1 across the window
            const double w = 0.42 - 0.5 * std::cos(2 * PI * u) + 0.08 * std::cos(4 * PI * u);
            h[k] = static_cast<float>(sinc * w);
            hs += sinc * w;
        }
        for (int k = 0; k < 2 * HT; k++) h[k] = static_cast<float>(h[k] / hs);
        for (int64_t i = 0; i < len; i++) {
            cf acc(0, 0);
            const int64_t m = a + i - Li;
            for (int k = 0; k < 2 * HT; k++) acc += h[k] * nsrc[static_cast<uint32_t>(m - (k - HT + 1)) & NT_MASK];
            o[i] = ns * acc + fl * white[(base + i) & NT_MASK];
        }
        return;
    }
    const float fl = static_cast<float>(std::sqrt(std::pow(scn.noise_amp * gl, 2) + cfg.adc_amp * cfg.adc_amp));
    for (int64_t i = 0; i < len; i++) o[i] = fl * white[(base + i) & NT_MASK];
    const double hb = cfg.half_band_hz;
    // the antennas' signals come through the same delay as the noise source
    const double L = d->lag_pkt;
    // a phase of `inc` turns / 2^64 per sample at sample a, delayed by L
    auto phase_at = [&](double f, uint64_t inc) {
        double c = -f / fs * L;
        c -= std::floor(c);
        return static_cast<uint64_t>(a) * inc + static_cast<uint64_t>(c * 18446744073709549568.0);
    };
    for (const Signal& s : scn.sigs) {
        const double off = s.hz - static_cast<double>(fc);
        cf sc = static_cast<float>(s.amp * gl) * phasor;
        if (d->index < static_cast<int>(s.phase_deg.size())) {
            const double w = s.phase_deg[d->index] * PI / 180;
            sc *= cf(static_cast<float>(std::cos(w)), static_cast<float>(std::sin(w)));
        }
        if (s.type == BAND) {
            const double lo = std::max(off - s.bw / 2, -hb), hi = std::min(off + s.bw / 2, hb);
            if (hi - lo < 1e3) continue;
            const int wq = std::max(1, static_cast<int>(std::lround((hi - lo) / 25e3)));
            int64_t Li = static_cast<int64_t>(std::floor(L));
            int fq = static_cast<int>(std::lround((L - static_cast<double>(Li)) * LAG_STEPS));
            if (fq == LAG_STEPS) { fq = 0; Li++; }
            auto tab = band_table(wq, fq);
            const cf scb = sc * static_cast<float>(std::sqrt((hi - lo) / s.bw));
            const uint64_t inc = phase_inc64((lo + hi) / 2, fs);
            uint64_t ph = phase_at((lo + hi) / 2, inc);
            const uint32_t toff = static_cast<uint32_t>(s.id * 2654435761u);
            const cf* t = tab->data();
            for (int64_t i = 0; i < len; i++, ph += inc)
                o[i] += scb * t[(static_cast<uint32_t>(a + i - Li) + toff) & BT_MASK] * lut[ph >> (64 - LUT_BITS)];
            continue;
        }
        if (std::fabs(off) > hb) continue;
        if (s.type == CW) {
            const uint64_t inc = phase_inc64(off, fs);
            uint64_t ph = phase_at(off, inc);
            for (int64_t i = 0; i < len; i++, ph += inc) o[i] += sc * lut[ph >> (64 - LUT_BITS)];
        } else {
            // phi(n) = 2 pi off n / fs + (dev / tone) sin(2 pi tone n / fs)
            const uint64_t inc = phase_inc64(off, fs), tinc = phase_inc64(s.tone, fs);
            uint64_t ph = phase_at(off, inc), tph = phase_at(s.tone, tinc);
            const double beta_cyc = s.dev / s.tone / (2 * PI) * 4294967296.0;
            for (int64_t i = 0; i < len; i++, ph += inc, tph += tinc) {
                const float sv = lut[tph >> (64 - LUT_BITS)].imag();
                const uint32_t p32 = static_cast<uint32_t>(ph >> 32) +
                                     static_cast<uint32_t>(static_cast<int64_t>(std::llrint(beta_cyc * sv)));
                o[i] += sc * lut[p32 >> (32 - LUT_BITS)];
            }
        }
    }
}

int64_t packet_ns(const rtlsdr_dev* d, uint32_t P) { return static_cast<int64_t>(1e9 * P / d->rate); }

// The first grid packet whose samples all lie after `t`
int64_t next_k(const rtlsdr_dev* d, uint32_t P, int64_t t) {
    const double pk = 1e9 * P / d->rate;
    return static_cast<int64_t>(std::ceil((t - epoch_ns) / pk));
}

void make_packet(rtlsdr_dev* d, int64_t k, uint32_t P, unsigned char* buf) {
    const double fs = d->rate;
    const int64_t n0 = k * P, n1 = n0 + P;
    auto t_of = [&](int64_t n) { return epoch_ns + static_cast<int64_t>(n * 1e9 / fs); };
    const int64_t t0 = t_of(n0), t1 = t_of(n1);
    {   // the register's time integral over this packet's span
        std::lock_guard<std::mutex> lk(d->corr_m);
        if (d->t_int < 0) d->t_int = t0;
        double integ = 0;   // s x correction
        size_t i = 0;
        for (; i < d->corr_ev.size() && d->corr_ev[i].first <= t1; i++) {
            const int64_t te = std::max(d->corr_ev[i].first, d->t_int);
            integ += static_cast<double>(d->corr_int) * (te - d->t_int) * 1e-9;
            d->t_int = te;
            d->corr_int = d->corr_ev[i].second;
        }
        d->corr_ev.erase(d->corr_ev.begin(), d->corr_ev.begin() + static_cast<long>(i));
        if (t1 > d->t_int) {
            integ += static_cast<double>(d->corr_int) * (t1 - d->t_int) * 1e-9;
            d->t_int = t1;
        }
        d->lag -= cfg.lag_sign * integ * fs;
    }
    d->lag_pkt = d->lag;
    d->lag_i = std::llround(d->lag);
    std::vector<Ev> evs;
    uint32_t f;
    int g, garb;
    {
        std::lock_guard<std::mutex> lk(d->tl_m);
        size_t i = 0;
        while (i < d->ev.size() && d->ev[i].t <= t0) tl_apply(d->b_freq, d->b_gain, d->b_garb, d->ev[i++]);
        d->ev.erase(d->ev.begin(), d->ev.begin() + static_cast<long>(i));
        for (const Ev& e : d->ev)
            if (e.t < t1) evs.push_back(e);
        f = d->b_freq;
        g = d->b_gain;
        garb = d->b_garb;
    }
    const std::shared_ptr<const Scene> scn = scene();
    d->work.resize(P);
    cf* out = d->work.data();
    const uint32_t noff = static_cast<uint32_t>(splitmix(d->rng));
    int64_t cur = n0;
    for (const Ev& e : evs) {
        int64_t ni = n0 + static_cast<int64_t>(std::ceil((e.t - t0) * fs / 1e9));
        ni = std::clamp(ni, cur, n1);
        gen_run(d, n0, cur, ni, f, g, garb > 0, noff, out, *scn);
        cur = ni;
        tl_apply(f, g, garb, e);
    }
    gen_run(d, n0, cur, n1, f, g, garb > 0, noff, out, *scn);
    for (uint32_t i = 0; i < P; i++) {
        const float re = 127.5f + 127.5f * out[i].real(), im = 127.5f + 127.5f * out[i].imag();
        buf[2 * i] = static_cast<unsigned char>(std::clamp(std::lrintf(re), 0L, 255L));
        buf[2 * i + 1] = static_cast<unsigned char>(std::clamp(std::lrintf(im), 0L, 255L));
    }
}

int nearest_gain(int g) {
    int best = R820T_GAINS[0];
    for (int v : R820T_GAINS)
        if (std::abs(v - g) < std::abs(best - g)) best = v;
    return best;
}

// A retune: garbage from the call's start until garbage_ms after its end,
// the new frequency (and gain) from its end
int do_tune(rtlsdr_dev* d, uint32_t hz, double ms, int gain, double gain_ms) {
    if (hz < 24000000u || hz > 1766000000u) return -1;
    if (take(ctl.fail_tunes[d->index % MAX_DEV])) return -1;
    const std::shared_ptr<const Scene> scn = scene();
    int64_t t0;
    {
        std::lock_guard<std::mutex> lk(d->tl_m);
        t0 = now_ns();
        tl_insert(d, {t0, EV_GARB_ON, 0});
    }
    // the band tables this frequency needs (made now, inside the tune's time)
    for (const Signal& s : scn->sigs) {
        if (s.type != BAND) continue;
        const double off = s.hz - static_cast<double>(hz);
        const double lo = std::max(off - s.bw / 2, -cfg.half_band_hz), hi = std::min(off + s.bw / 2, cfg.half_band_hz);
        if (hi - lo >= 1e3) band_table(std::max(1, static_cast<int>(std::lround((hi - lo) / 25e3))), 0);
    }
    sleep_until_ns(t0 + static_cast<int64_t>((ms + (gain >= -1 ? gain_ms : 0)) * 1e6));
    {
        std::lock_guard<std::mutex> lk(d->tl_m);
        const int64_t t1 = now_ns();
        tl_insert(d, {t1, EV_FREQ, hz});
        if (gain >= -1) tl_insert(d, {t1, EV_GAIN, gain});
        tl_insert(d, {t1 + static_cast<int64_t>(cfg.garbage_ms * 1e6), EV_GARB_OFF, 0});
    }
    d->freq.store(hz);
    if (gain >= -1) d->gain.store(gain);
    return 0;
}

int do_gain(rtlsdr_dev* d, int g, double ms) {
    if (take(ctl.fail_gains[d->index % MAX_DEV])) return -1;
    const int64_t t0 = now_ns();
    sleep_until_ns(t0 + static_cast<int64_t>(ms * 1e6));
    {
        std::lock_guard<std::mutex> lk(d->tl_m);
        tl_insert(d, {now_ns(), EV_GAIN, g});
    }
    d->gain.store(g);
    return 0;
}

}  // namespace

extern "C" {

uint32_t rtlsdr_get_device_count(void) {
    init_lib();
    return static_cast<uint32_t>(cfg.n_dev);
}

const char* rtlsdr_get_device_name(uint32_t index) {
    init_lib();
    return static_cast<int>(index) < cfg.n_dev ? "Generic RTL2832U OEM (fakertl)" : "";
}

int rtlsdr_get_device_usb_strings(uint32_t index, char* manufact, char* product, char* serial) {
    init_lib();
    if (static_cast<int>(index) >= cfg.n_dev) return -1;
    if (manufact) std::snprintf(manufact, 256, "fakertl");
    if (product) std::snprintf(product, 256, "RTL2838UHIDIR");
    if (serial) std::snprintf(serial, 256, "%s", cfg.serials[index].c_str());
    return 0;
}

int rtlsdr_get_index_by_serial(const char* serial) {
    init_lib();
    if (!serial) return -1;
    for (int i = 0; i < cfg.n_dev; i++)
        if (cfg.serials[i] == serial) return i;
    return -3;
}

int rtlsdr_open(rtlsdr_dev_t** dev, uint32_t index) {
    init_lib();
    if (!dev || static_cast<int>(index) >= cfg.n_dev) return -1;
    auto* d = new rtlsdr_dev();   // never freed: a late reader can't touch freed memory
    d->index = static_cast<int>(index);
    d->rng = cfg.seed * 1000 + index * 7919 + 17;
    if (index < cfg.ns_gain_db.size()) d->level = std::pow(10.0, cfg.ns_gain_db[index] / 20.0);
    if (index < cfg.lag0.size()) { d->lag = cfg.lag0[index]; d->lag_i = std::llround(d->lag); }
    *dev = d;
    return 0;
}

int rtlsdr_close(rtlsdr_dev_t* dev) {
    if (!dev) return -1;
    dev->cancel.store(true);
    return 0;
}

int rtlsdr_set_xtal_freq(rtlsdr_dev_t*, uint32_t, uint32_t) { return 0; }
int rtlsdr_get_xtal_freq(rtlsdr_dev_t*, uint32_t* a, uint32_t* b) {
    if (a) *a = 28800000;
    if (b) *b = 28800000;
    return 0;
}
int rtlsdr_get_usb_strings(rtlsdr_dev_t* dev, char* m, char* p, char* s) {
    return dev ? rtlsdr_get_device_usb_strings(static_cast<uint32_t>(dev->index), m, p, s) : -1;
}
int rtlsdr_write_eeprom(rtlsdr_dev_t*, uint8_t*, uint8_t, uint16_t) { return -1; }
int rtlsdr_read_eeprom(rtlsdr_dev_t*, uint8_t*, uint8_t, uint16_t) { return -1; }

int rtlsdr_set_center_freq(rtlsdr_dev_t* dev, uint32_t freq) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    dev->fast_pending = false;
    return do_tune(dev, freq, cfg.tune_ms, -999, 0);
}
int rtlsdr_set_center_freq64(rtlsdr_dev_t* dev, uint64_t freq) {
    return freq > 0xffffffffULL ? -1 : rtlsdr_set_center_freq(dev, static_cast<uint32_t>(freq));
}
int rtlsdr_set_center_freq_fast(rtlsdr_dev_t* dev, uint32_t freq, int flags) {
    if (!dev) return -1;
    if (flags == 0) return rtlsdr_set_center_freq(dev, freq);
    std::lock_guard<std::mutex> lk(dev->call_m);
    if (flags & RTLSDR_TUNE_KEEP_AUTOTUNE) dev->fast_pending = true;
    return do_tune(dev, freq, cfg.fast_tune_ms, -999, 0);
}
int rtlsdr_finish_tune(rtlsdr_dev_t* dev) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    if (!dev->fast_pending) return 0;
    sleep_until_ns(now_ns() + static_cast<int64_t>(cfg.finish_ms * 1e6));
    dev->fast_pending = false;
    return cfg.finish_rc;
}
int rtlsdr_set_tuner_gain_fast(rtlsdr_dev_t* dev, int gain, int) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    const int g = nearest_gain(gain);
    if (dev->manual && dev->gain.load() == g) return 0;
    return do_gain(dev, g, cfg.gain_fast_ms);
}
int rtlsdr_set_center_freq_gain_fast(rtlsdr_dev_t* dev, uint32_t freq, int gain, int flags) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    if (flags & RTLSDR_TUNE_KEEP_AUTOTUNE) dev->fast_pending = true;
    const int g = dev->manual ? nearest_gain(gain) : -1;
    return do_tune(dev, freq, cfg.fast_tune_ms, g, dev->gain.load() == g ? 0 : cfg.gain_fast_ms);
}
int rtlsdr_set_harmonic_rx(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_is_tuner_PLL_locked(rtlsdr_dev_t*) { return 1; }
uint32_t rtlsdr_get_center_freq(rtlsdr_dev_t* dev) { return dev ? dev->freq.load() : 0; }
uint64_t rtlsdr_get_center_freq64(rtlsdr_dev_t* dev) { return dev ? dev->freq.load() : 0; }
int rtlsdr_set_freq_correction(rtlsdr_dev_t* dev, int ppm) { return dev ? (ppm == 0 ? -2 : 0) : -1; }
int rtlsdr_get_freq_correction(rtlsdr_dev_t*) { return 0; }

enum rtlsdr_tuner rtlsdr_get_tuner_type(rtlsdr_dev_t* dev) {
    if (!dev) return RTLSDR_TUNER_UNKNOWN;
    if (cfg.tuner == "R828D") return RTLSDR_TUNER_R828D;
    if (cfg.tuner == "E4000") return RTLSDR_TUNER_E4000;
    return RTLSDR_TUNER_R820T;
}
int rtlsdr_get_tuner_gains(rtlsdr_dev_t* dev, int* gains) {
    if (!dev) return -1;
    if (gains)
        for (int i = 0; i < N_GAINS; i++) gains[i] = R820T_GAINS[i];
    return N_GAINS;
}
int rtlsdr_set_tuner_gain(rtlsdr_dev_t* dev, int gain) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    return do_gain(dev, dev->manual ? nearest_gain(gain) : -1, cfg.gain_ms);
}
int rtlsdr_set_and_get_tuner_bandwidth(rtlsdr_dev_t*, uint32_t bw, uint32_t* applied, int) {
    if (applied) *applied = bw;
    return 0;
}
int rtlsdr_set_tuner_bandwidth(rtlsdr_dev_t*, uint32_t) { return 0; }
int rtlsdr_set_tuner_band_center(rtlsdr_dev_t*, int32_t) { return 0; }
int rtlsdr_set_tuner_sideband(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_get_tuner_gain(rtlsdr_dev_t* dev) { return dev ? dev->gain.load() : 0; }
int rtlsdr_set_tuner_gain_ext(rtlsdr_dev_t*, int, int, int) { return 0; }
int rtlsdr_set_tuner_if_gain(rtlsdr_dev_t*, int, int) { return 0; }
int rtlsdr_set_tuner_gain_mode(rtlsdr_dev_t* dev, int manual) {
    if (!dev) return -1;
    std::lock_guard<std::mutex> lk(dev->call_m);
    dev->manual = manual != 0;
    if (!dev->manual) return do_gain(dev, -1, cfg.gain_ms);
    return 0;
}
int rtlsdr_set_tuner_if_mode(rtlsdr_dev_t* dev, int if_mode) {
    if (!dev) return -1;
    dev->if_mode = if_mode;
    return 0;
}
int rtlsdr_set_sample_rate(rtlsdr_dev_t* dev, uint32_t rate) {
    if (!dev || rate < 225001 || rate > 3200000) return -1;
    dev->rate = rate;
    return 0;
}
uint32_t rtlsdr_get_sample_rate(rtlsdr_dev_t* dev) { return dev ? dev->rate : 0; }
int rtlsdr_set_testmode(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_set_agc_mode(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_set_direct_sampling(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_get_direct_sampling(rtlsdr_dev_t*) { return 0; }
int rtlsdr_set_ds_mode(rtlsdr_dev_t*, enum rtlsdr_ds_mode, uint32_t) { return 0; }
int rtlsdr_set_offset_tuning(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_get_offset_tuning(rtlsdr_dev_t*) { return 0; }
int rtlsdr_set_dithering(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_reset_buffer(rtlsdr_dev_t* dev) { return dev ? 0 : -1; }

int rtlsdr_set_fifo_hold(rtlsdr_dev_t* dev, int hold) {
    if (!dev) return -1;
    if (hold) {
        dev->held.store(true);
    } else if (dev->held.exchange(false)) {
        dev->start_k.store(next_k(dev, dev->P.load(), now_ns() + 200000));
    }
    return 0;
}

int rtlsdr_release_fifos(rtlsdr_dev_t** devs, int n, int timeout_ms, int* done_us) {
    if (!devs || n <= 0) return -1;
    const int64_t deadline = now_ns() + static_cast<int64_t>(timeout_ms) * 1000000;
    bool all = false;
    while (now_ns() < deadline) {
        all = true;
        for (int i = 0; i < n; i++)
            if (devs[i] && !devs[i]->in_async.load()) all = false;
        if (all) break;
        sleep_until_ns(now_ns() + 200000);
    }
    rtlsdr_dev_t* first = nullptr;
    for (int i = 0; i < n; i++)
        if (devs[i]) { first = devs[i]; break; }
    if (!first) return -1;
    const int64_t k0 = next_k(first, first->P.load(), now_ns() + 200000);
    for (int i = 0; i < n; i++) {
        if (!devs[i]) continue;
        devs[i]->start_k.store(k0);
        devs[i]->held.store(false);
        if (done_us) done_us[i] = 0;
    }
    return all ? 0 : 1;
}

int rtlsdr_read_sync(rtlsdr_dev_t*, void*, int, int* n_read) {
    if (n_read) *n_read = 0;
    return -1;
}

int rtlsdr_read_async(rtlsdr_dev_t* dev, rtlsdr_read_async_cb_t cb, void* ctx, uint32_t buf_num, uint32_t buf_len) {
    if (!dev || !cb) return -1;
    if (buf_num == 0) buf_num = 15;
    if (buf_len == 0) buf_len = 16 * 32 * 512;
    const uint32_t P = buf_len / 2;
    dev->P.store(P);
    dev->cancel.store(false);   // (as the real library: a cancel before the stream runs is lost)
    std::vector<unsigned char> buf(buf_len);
    dev->in_async.store(true);
    while (dev->held.load() && !dev->cancel.load()) sleep_until_ns(now_ns() + 200000);
    int64_t k = dev->start_k.exchange(-1);
    if (k < 0) k = next_k(dev, P, now_ns());
    const int64_t pk = packet_ns(dev, P);
    uint64_t jr = dev->rng ^ 0x5bd1e995;
    while (!dev->cancel.load()) {
        const int64_t t_pe = epoch_ns + static_cast<int64_t>((k + 1) * P * 1e9 / dev->rate);
        // sleep in slices: a cancel must end the stream quickly
        for (int64_t t = now_ns(); t < t_pe && !dev->cancel.load(); t = now_ns())
            sleep_until_ns(std::min(t_pe, t + 5000000));
        if (dev->cancel.load()) break;
        // a reader far behind: the transfers' ring overflowed - samples lost
        const int64_t late = now_ns() - t_pe;
        if (late > static_cast<int64_t>(buf_num) * pk) {
            k += late / pk - 1;
            continue;
        }
        if (ctl.stall[dev->index % MAX_DEV].load(std::memory_order_relaxed)) {   // a silent dongle
            k++;
            continue;
        }
        if (take(ctl.lose[dev->index % MAX_DEV])) {   // a packet lost on request
            k++;
            continue;
        }
        if (dev->index == cfg.lose_dev && cfg.lose_every > 0 && k % cfg.lose_every == 0) {   // a lost packet
            k++;
            continue;
        }
        make_packet(dev, k, P, buf.data());
        double lat = cfg.latency_us;
        if (cfg.jitter_us > 0) lat += cfg.jitter_us * ((splitmix(jr) >> 11) * (1.0 / 9007199254740992.0));
        sleep_until_ns(t_pe + static_cast<int64_t>(lat * 1000));
        cb(buf.data(), buf_len, ctx);
        k++;
    }
    dev->in_async.store(false);
    return 0;
}

int rtlsdr_wait_async(rtlsdr_dev_t* dev, rtlsdr_read_async_cb_t cb, void* ctx) { return rtlsdr_read_async(dev, cb, ctx, 0, 0); }
int rtlsdr_prealloc_async(rtlsdr_dev_t* dev, uint32_t, uint32_t) { return dev ? 1 : -1; }
int rtlsdr_cancel_async(rtlsdr_dev_t* dev) {
    if (!dev) return -1;
    dev->cancel.store(true);
    return 0;
}
int rtlsdr_ir_query(rtlsdr_dev_t*, uint8_t*, size_t) { return 0; }

// FAKE_GPIO_LOG: every GPIO write, "<device> <pin or -1> <value>"
static void note_gpio(const rtlsdr_dev_t* dev, int gpio, int value) {
    if (cfg.gpio_log.empty() || !dev) return;
    static std::mutex lm;
    std::lock_guard<std::mutex> lk(lm);
    if (FILE* f = std::fopen(cfg.gpio_log.c_str(), "a")) {
        std::fprintf(f, "%d %d %d\n", dev->index, gpio, value);
        std::fclose(f);
    }
}
int rtlsdr_set_bias_tee_gpio(rtlsdr_dev_t* dev, int gpio, int on) {
    if (!dev) return -1;
    note_gpio(dev, gpio, on);
    if (gpio == cfg.ns_gpio) {
        if (on) gpio0_mask.fetch_or(1u << dev->index);
        else gpio0_mask.fetch_and(~(1u << dev->index));
    }
    return 0;
}
int rtlsdr_set_bias_tee(rtlsdr_dev_t* dev, int on) { return rtlsdr_set_bias_tee_gpio(dev, 0, on); }
int rtlsdr_set_gpio_output(rtlsdr_dev_t* dev, uint8_t gpio) {
    note_gpio(dev, gpio, -1);
    return 0;
}
int rtlsdr_set_gpio_input(rtlsdr_dev_t* dev, uint8_t gpio) {
    note_gpio(dev, gpio, -2);
    return 0;
}
int rtlsdr_set_gpio_bit(rtlsdr_dev_t* dev, uint8_t gpio, int val) { return rtlsdr_set_bias_tee_gpio(dev, gpio, val); }
int rtlsdr_get_gpio_bit(rtlsdr_dev_t* dev, uint8_t gpio, int* val) {
    if (!dev) return -1;
    if (val) *val = gpio == cfg.ns_gpio ? ((gpio0_mask.load() >> dev->index) & 1) : 0;
    return 0;
}
int rtlsdr_set_gpio_byte(rtlsdr_dev_t* dev, int val) {
    note_gpio(dev, -1, val);
    return 0;
}
int rtlsdr_get_gpio_byte(rtlsdr_dev_t*, int* val) {
    if (val) *val = 0;
    return 0;
}
int rtlsdr_set_gpio_status(rtlsdr_dev_t*, int* status) {
    if (status) *status = 0;
    return 0;
}
int rtlsdr_set_opt_string(rtlsdr_dev_t*, const char*, int) { return 0; }
const char* rtlsdr_get_opt_help(int) { return ""; }
int rtlsdr_set_tuner_i2c_register(rtlsdr_dev_t*, unsigned, unsigned, unsigned) { return 0; }
int rtlsdr_get_tuner_i2c_register(rtlsdr_dev_t*, unsigned char*, int) { return 0; }
int rtlsdr_set_tuner_i2c_override(rtlsdr_dev_t*, unsigned, unsigned, unsigned) { return 0; }
int rtlsdr_set_sample_freq_correction_f(rtlsdr_dev_t* dev, float correction) {
    if (!dev) return -1;
    {   // as the fork: 2^-24 counts, truncated, clamped to +-0x1FFF
        double q = std::trunc(static_cast<double>(correction) * 16777216.0);
        q = std::clamp(q, -8191.0, 8191.0);
        correction = static_cast<float>(q / 16777216.0);
    }
    dev->corr = correction;
    dev->corr_a.store(correction, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(dev->corr_m);
        dev->corr_ev.emplace_back(now_ns(), correction);
    }
    {   // FAKE_CORR_LOG: every register write, "<t_ns> <dev> <correction>"
        static std::mutex lm;
        static const std::string path = env_s("FAKE_CORR_LOG", "");
        if (!path.empty()) {
            std::lock_guard<std::mutex> lk(lm);
            if (FILE* f = std::fopen(path.c_str(), "a")) {
                std::fprintf(f, "%lld %d %.9g\n", static_cast<long long>(now_ns()), dev->index, correction);
                std::fclose(f);
            }
        }
    }
    return 0;
}
const char* rtlsdr_get_ver_id() { return "fakertl (krakensdr test rig)"; }
uint32_t rtlsdr_get_version() { return 0x00000001; }


// Where the executable may listen: FAKE_PORTS="8091=36091,..." maps its own
// ports; any other port is refused, so a rig can never take a live one. (The
// executable's definition wins over the C library's.)
int bind(int fd, const struct sockaddr* addr, socklen_t len) noexcept {
    sockaddr_storage ss{};
    std::memcpy(&ss, addr, std::min<size_t>(len, sizeof(ss)));
    uint16_t* port = ss.ss_family == AF_INET    ? &reinterpret_cast<sockaddr_in*>(&ss)->sin_port
                     : ss.ss_family == AF_INET6 ? &reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port
                                                : nullptr;
    if (port && *port) {
        const std::string want = std::to_string(ntohs(*port)) + "=";
        std::stringstream map(env_s("FAKE_PORTS", ""));
        std::string t;
        int to = 0;
        while (std::getline(map, t, ','))
            if (t.compare(0, want.size(), want) == 0) to = std::atoi(t.c_str() + want.size());
        if (to <= 0) {
            std::fprintf(stderr, "fakertl: port %d is not in FAKE_PORTS - refused\n", ntohs(*port));
            errno = EACCES;
            return -1;
        }
        *port = htons(static_cast<uint16_t>(to));
    }
    return static_cast<int>(syscall(SYS_bind, fd, &ss, len));
}

}  // extern "C"
