// bhist_scale: the bearing history's IDs at scale, through the real worker code (BHIST_TEST: a simulated clock, the
// worker driven in this thread) - docs/dev/bearing-history.md "The lobe per ID (2026-12-20)". Built and run by
// tools/bhist_scale.sh (one command, nothing but the receiver's own build). Modes:
//   cost             the sampler's time per ID result (id_frame), the worker's take of a second and its 5-s flush at
//                    100 and 500 talkers a second; with lobes, the queue's byte bound
//   day [days] [live_mb] [arch_mb]
//                    an ADS-B day (100 aircraft at once, 3,000 a day, a result a second each, ~7.4 M points a day; the
//                    VFO's own 5 frames a second), rotation every 10 simulated min with those limits: per day the
//                    store's ID bytes (and the lobes' share), bytes a point / a lobe, the store file's growth, the
//                    process' written bytes an hour (/proc/self/io), the flush's time; then a restart and the answers
// The lobes are realistic, not ideal: each second's spectrum is the receiver's own MUSIC (MUSICProcessor::
// spectrumFromCovariance, a 5-element UCA of 120 mm at 1090 MHz) on a covariance of 1-6 packets' samples - levels 3 to
// 25 dB over the noise, half the aircraft with a multipath echo 6-12 dB down 45 / 110 deg away, an array error the
// model does not know (0.7 dB, 6 deg an element) - from a pool made at the start.
#define BHIST_TEST 1
#include BH_SRC
#include BIDS_SRC
#include "signal_processing/music_processor.hpp"

#include <complex>
#include <cstdio>
#include <random>
#include <unistd.h>

#ifndef BH_LOBES
#define BH_LOBES 1
#endif

static int64_t g_now = 1767225600000LL;
static int64_t g_steady = 1000000;
namespace bhist {
namespace {
int64_t bhist_test_now_ms() { return g_now; }
int64_t bhist_test_steady_ms() { return g_steady; }
}  // namespace
}  // namespace bhist
using namespace bhist;

static std::map<int, double> vfos;
static double wall_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static Worker* W = nullptr;
static bool direct(std::function<void()> f) {
    f();
    return true;
}
static void drain() {
    std::deque<QF> fs;
    std::deque<QI> is;
    {
        std::lock_guard<std::mutex> lk(q_mu);
        fs.swap(qf);
        is.swap(qi);
#if BH_LOBES
        g_qi_bytes = 0;
#endif
    }
    for (const auto& q : fs) W->take(q);
    for (const auto& q : is) W->take_id(q);
}
static int64_t q64(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* q = nullptr;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW) v = sqlite3_column_int64(q, 0);
    if (q) sqlite3_finalize(q);
    return v;
}
static int64_t dbbytes(sqlite3* db, const char* names) {
    return q64(db, std::string("SELECT SUM(pgsize) FROM dbstat WHERE name IN (") + names + ")");
}
static long rss_kb() {
    FILE* f = fopen("/proc/self/statm", "r");
    long a = 0, b = 0;
    if (f) {
        if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0;
        fclose(f);
    }
    return b * (sysconf(_SC_PAGESIZE) / 1024);
}
// the bytes this process caused to be written to storage (Linux; -1 elsewhere)
static int64_t write_bytes() {
    FILE* f = fopen("/proc/self/io", "r");
    if (!f) return -1;
    char line[256];
    long long v = -1;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "write_bytes: %lld", &v) == 1) break;
    fclose(f);
    return v;
}

// ---- realistic lobes ------------------------------------------------------------------------------------------------
using cd = std::complex<double>;
struct LobePool {
    static constexpr int LV = 8, EC = 5, VAR = 48;   // levels 3, 6 .. 24 dB; echo none / +-45 / +-110 deg; variants
    std::vector<std::vector<float>> spec;            // [(lv * EC + ec) * VAR + v]: 360 bins, its source at bin 0
    bool ok = false;
    // the pool: each entry the receiver's MUSIC of a second of 1-6 packets (135 pulse samples each) at a random bearing,
    // turned so its source is at bin 0
    void make(std::mt19937_64& R) {
        active_num_elements = 5;
        MUSICProcessor mp;
        mp.setArrayTopology(ArrayTopology::UCA);
        mp.setArrayRadius(120.0f);
        mp.setFrequency(1090e6f);
        mp.setNumSignalSources(1);
        MUSICProcessor::AzimuthSteering S;
        if (!mp.azimuthSteering(1090e6, &S) || S.M != 5 || S.num_angles != 360) {
            fprintf(stderr, "no steering vectors: the ideal lobes instead\n");
            return;
        }
        std::normal_distribution<double> N01(0.0, 1.0);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        Eigen::VectorXcd err(5);
        {
            std::mt19937_64 E(5);
            for (int m = 0; m < 5; m++) err(m) = std::pow(10.0, N01(E) * 0.7 / 20) * std::polar(1.0, N01(E) * 6 * M_PI / 180);
        }
        const int eoff[EC] = {0, 45, -45, 110, -110};
        spec.assign(LV * EC * VAR, std::vector<float>());
        for (int lv = 0; lv < LV; lv++)
            for (int ec = 0; ec < EC; ec++)
                for (int v = 0; v < VAR; v++) {
                    const int th = static_cast<int>(R() % 360);
                    const Eigen::VectorXcd a = S.A.col(th).cwiseProduct(err);
                    const Eigen::VectorXcd b = S.A.col(((th + eoff[ec]) % 360 + 360) % 360).cwiseProduct(err);
                    const double P = std::pow(10.0, (3.0 + 3.0 * lv + 3.0 * U(R) - 1.5) / 10);
                    const double beta = ec ? std::pow(10.0, -(6.0 + 6.0 * U(R)) / 20) : 0.0;
                    const int npk = 1 + static_cast<int>(R() % 6), K = 135 * npk;
                    Eigen::MatrixXcd Rm = Eigen::MatrixXcd::Zero(5, 5);
                    cd prev = std::polar(1.0, 2 * M_PI * U(R));
                    for (int k = 0; k < K; k++) {
                        // a pulse sample: the direct wave + its echo (the previous symbol's, delayed) + the noise
                        const cd s = std::polar(std::sqrt(P), 2 * M_PI * U(R));
                        Eigen::VectorXcd x = s * a + beta * prev * b;
                        for (int m = 0; m < 5; m++) x(m) += cd(N01(R), N01(R)) * std::sqrt(0.5);
                        Rm += x * x.adjoint();
                        prev = (k % 3 == 2) ? s : prev;
                    }
                    Rm /= static_cast<double>(K);
                    Eigen::VectorXd sp;
                    float pk = 0, cf = 0;
                    if (!mp.spectrumFromCovariance(Rm, &sp, &pk, &cf, 1) || sp.size() != 360) return;
                    auto& o = spec[static_cast<size_t>((lv * EC + ec) * VAR + v)];
                    o.resize(360);
                    for (int i = 0; i < 360; i++) o[static_cast<size_t>(i)] = static_cast<float>(sp((i + th) % 360));
                }
        ok = true;
    }
    // a spectrum of class (lv, ec) whose source is at bin `at`
    void at(int lv, int ec, int at, std::mt19937_64& R, std::vector<float>* out) const {
        const auto& s = spec[static_cast<size_t>((lv * EC + ec) * VAR + static_cast<int>(R() % VAR))];
        out->resize(360);
        for (int i = 0; i < 360; i++) (*out)[static_cast<size_t>(i)] = s[static_cast<size_t>(((i - at) % 360 + 360) % 360)];
    }
};
static LobePool pool;
static std::vector<std::vector<float>> ideal(360, std::vector<float>(360));
static void spec_of(int lv, int ec, double p, std::mt19937_64& R, std::vector<float>* out) {
    const int at = static_cast<int>(std::lround(p)) % 360;
    if (pool.ok) pool.at(lv, ec, at, R, out);
    else *out = ideal[static_cast<size_t>(at)];
}

struct Plane {
    int64_t t0, t1;
    std::string icao, cs;
    double b0, sw;
    int lv, ec;
};

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "cost";
    if (mode != "cost" && mode != "day") {
        fprintf(stderr, "usage: bhist_scale cost | day [days] [live_mb] [arch_mb]\n");
        return 2;
    }
    std::filesystem::remove_all("bhist_scale_run");
    std::filesystem::create_directories("bhist_scale_run");
    if (chdir("bhist_scale_run") != 0) return 2;
    std::mt19937_64 R(3);
    for (int p = 0; p < 360; p++)
        for (int i = 0; i < 360; i++) {
            const double d = std::remainder(i - p, 360.0);
            ideal[static_cast<size_t>(p)][static_cast<size_t>(i)] = static_cast<float>(0.02 + std::exp(-0.5 * d * d / 6.0));
        }
    {
        const double a = wall_ms();
        pool.make(R);
        printf("lobes: %s (%zu made in %.0f ms)\n", pool.ok ? "the receiver's MUSIC, the pool" : "IDEAL (no steering)", pool.spec.size(), wall_ms() - a);
    }
    g_mb = 100000;
    g_arch_mb = 0;
    g_running = true;
    g_restored = true;
    g_db_ready = true;   // (id_frame asks both, as music_frame)
    g_test_vfos = [] { return std::vector<std::pair<int, double>>(vfos.begin(), vfos.end()); };
    W = new Worker;
    g_worker = W;
    if (!W->begin()) return 2;
    vfos[0] = 1090e6;
    std::vector<float> spec(360);
    Frame f;
    f.pos = true;
    f.lat = -36.85;
    f.lon = 174.76;
    f.heading = true;
    f.hdg = 0;
    f.fixed = f.fix = true;
    f.vfo = 0;
    f.freq_hz = 1090e6;
    f.n = 360;
    f.res_deg = 1.0;
    f.conf = 0.7f;
    if (mode == "cost") {
        for (int nt : {100, 500}) {
            std::vector<std::string> tids;
            for (int i = 0; i < nt; i++) {
                char b[16];
                snprintf(b, sizeof b, "%06X", 0x100000 + i * 7919);
                tids.push_back(b);
            }
            double t_frame = 0, t_take = 0, t_flush = 0, flush_max = 0;
            int nflush = 0;
            std::vector<double> fl;
            const int secs = 300;
            for (int s = 0; s < secs; s++) {
                g_now += 1000;
                g_steady += 1000;
                for (int i = 0; i < nt; i++) {
                    spec_of(i % LobePool::LV, i % LobePool::EC, std::fmod(i * 37.0 + s * 0.1, 360.0), R, &spec);
                    f.spec = spec.data();
                    f.t_ms = g_now - 1500;
                    const double a = wall_ms();
                    id_frame(f, tids[static_cast<size_t>(i)], "CS" + std::to_string(i), "adsb", true, 3);
                    t_frame += wall_ms() - a;
                }
                for (int fr = 0; fr < 5; fr++) {   // (the VFO's own frames)
                    spec_of(5, 0, 90, R, &spec);
                    f.spec = spec.data();
                    f.t_ms = g_now - 1000 + fr * 200;
                    frame(f);
                }
                const double a = wall_ms();
                drain();
                W->watch(g_now);
                W->close(g_now, false);
                t_take += wall_ms() - a;
                if (s % 5 == 4) {
                    const double b = wall_ms();
                    W->flush();
                    const double d = wall_ms() - b;
                    t_flush += d;
                    flush_max = std::max(flush_max, d);
                    nflush++;
                    fl.push_back(d);
                }
                W->ids_retire(g_now / 1000);
            }
            printf("%d talkers a second, %d s: id_frame %.2f us a result (%.3f ms a second of the sampler); the worker's take of a second "
                   "(VFO frames + ID results + watch/close) %.3f ms; the 5-s flush %.2f ms mean, %.2f median, %.2f max; open pieces %zu\n",
                   nt, secs, 1000 * t_frame / (static_cast<double>(nt) * secs), t_frame / secs, t_take / secs, t_flush / nflush,
                   (std::nth_element(fl.begin(), fl.begin() + static_cast<long>(fl.size() / 2), fl.end()), fl[fl.size() / 2]), flush_max, W->pieces.size());
            fflush(stdout);
            vfos[0] += 1e6;   // (a new track for the next run)
            f.freq_hz = vfos[0];
        }
#if BH_LOBES
        // the queue's bound: results with a lobe, nobody taking them (a worker stalled on the SD card)
        {
            const uint64_t lost0 = g_qi_lost.load();
            spec_of(3, 0, 10, R, &spec);
            f.spec = spec.data();
            size_t mx = 0;
            const int NQ = 200000;
            for (int i = 0; i < NQ; i++) {
                f.t_ms = g_now - 1500;
                id_frame(f, "Q" + std::to_string(i % 5000), "", "adsb", true, 1);
                std::lock_guard<std::mutex> lk(q_mu);
                mx = std::max(mx, g_qi_bytes);
            }
            printf("queue: %d results with a lobe, none taken - the queue's bytes at most %.1f MB (bound %.1f MB, %zu results), dropped %llu\n", NQ,
                   mx / 1e6, IQUEUE_MAX_BYTES / 1e6, qi.size(), static_cast<unsigned long long>(g_qi_lost.load() - lost0));
            drain();
        }
#endif
        W->db.close();
        if (chdir("..") == 0) std::filesystem::remove_all("bhist_scale_run");
        return 0;
    }
    // ---- days
    const int days = argc > 2 ? atoi(argv[2]) : 1;
    const double live_mb = argc > 3 ? atof(argv[3]) : 2000, arch_mb = argc > 4 ? atof(argv[4]) : 4000;
    g_test_params = [&](rot::Params& p) {
        p.live_limit = live_mb * 1e6;
        p.arch_limit = arch_mb * 1e6;
        p.arch_days = 0;
        p.free_bytes = [] { return int64_t{1} << 40; };
    };
    sqlite3* RO = nullptr;
    sqlite3_open_v2(DB_FILE, &RO, SQLITE_OPEN_READONLY, nullptr);
    std::vector<Plane> planes;
    const int64_t T0 = g_now / 1000;
    const int per_day = 3000;
    for (int i = 0; i < per_day * days + 100; i++) {
        Plane p;
        const double dwell = (0.4 + 1.2 * (R() % 1000) / 1000.0) * 2880;
        p.t0 = T0 + static_cast<int64_t>(i * 86400.0 / per_day) - static_cast<int64_t>(i < 100 ? dwell * (R() % 1000) / 1000.0 : 0);
        p.t1 = p.t0 + static_cast<int64_t>(dwell);
        char b[16];
        snprintf(b, sizeof b, "%06X", static_cast<int>(0x100000 + (R() % 0xEFFFFF)));
        p.icao = b;
        p.cs = "FL" + std::to_string(i);
        p.b0 = static_cast<double>(R() % 360);
        p.sw = (60 + static_cast<double>(R() % 110)) * ((R() & 1) ? 1 : -1);
        p.lv = static_cast<int>(R() % LobePool::LV);
        p.ec = (R() & 1) ? 1 + static_cast<int>(R() % 4) : 0;
        planes.push_back(p);
    }
    size_t pi = 0;
    std::vector<Plane> act;
    int64_t pts_day = 0, pts_all = 0;
    double flush_ms = 0, flush_max = 0, pass_ms = 0;
    int nflush = 0, npass = 0;
    int64_t wb0 = write_bytes(), fsz0 = 0;
    const bool has_lb = q64(W->db.db, "SELECT COUNT(*) FROM pragma_table_info('idp') WHERE name='lb'") > 0;
    printf("day | ID points | idp bytes (lobes) | B a point | B a lobe | store file MB (+ a day) | written MB an hour | open pieces | archives MB | "
           "RSS MB | flush ms mean / max | rotation pass ms\n");
    for (int64_t s = T0; s < T0 + 86400LL * days; s++) {
        g_now = s * 1000 + 500;
        g_steady += 1000;
        while (pi < planes.size() && planes[pi].t0 <= s) act.push_back(planes[pi++]);
        act.erase(std::remove_if(act.begin(), act.end(), [&](const Plane& p) { return p.t1 < s; }), act.end());
        for (const auto& p : act) {
            if (R() % 100 < 12) continue;
            const double fr = static_cast<double>(s - p.t0) / std::max<int64_t>(1, p.t1 - p.t0);
            spec_of(p.lv, p.ec, std::fmod(360.0 + std::fmod(-(p.b0 + p.sw * fr), 360.0), 360.0), R, &spec);
            f.spec = spec.data();
            f.t_ms = s * 1000 - 1200;
            id_frame(f, p.icao, p.cs, "adsb", true, 1 + static_cast<int>(R() % 6));
            pts_day++;
        }
        for (int k = 0; k < 5; k++) {
            spec_of(5, 0, 200, R, &spec);
            f.spec = spec.data();
            f.t_ms = s * 1000 + k * 200 - 1000;
            frame(f);
        }
        drain();
        W->watch(g_now);
        W->close(g_now, false);
        if (s % 5 == 4) {
            const double b = wall_ms();
            W->flush();
            const double d = wall_ms() - b;
            flush_ms += d;
            flush_max = std::max(flush_max, d);
            nflush++;
        }
        W->ids_retire(s);
        if (s % 600 == 599) {
            const double b = wall_ms();
            arch_pass(RO, arch::dir_path(), direct);
            {
                std::deque<std::function<void()>> js;
                {
                    std::lock_guard<std::mutex> lk(a_mu);
                    js.swap(a_jobs);
                }
                for (auto& j : js) j();
            }
            publish_files();
            W->stats_all();
            pass_ms += wall_ms() - b;
            npass++;
        }
        if ((s - T0) % 86400 == 86399) {
            pts_all += pts_day;
            int64_t fb = 0;
            {
                std::lock_guard<std::mutex> lk(SH().mu);
                for (const auto& fi : SH().files) fb += fi.bytes;
            }
            const int64_t idb = dbbytes(W->db.db, "'idp','idp_key','idp_tr','idp_k'");
            const int64_t held = W->db.scalar("SELECT IFNULL(SUM(n), 0) FROM idp");
            int64_t lbb = 0, nlb = 0;
            if (has_lb) {
                lbb = q64(W->db.db, "SELECT IFNULL(SUM(LENGTH(lb)), 0) FROM idp");
                // (the lobes held: a lobe a stored point - its seconds' count, from the sections' masks, is the points')
                nlb = held;
            }
            const int64_t fsz = static_cast<int64_t>(std::filesystem::file_size(DB_FILE));
            const int64_t wb = write_bytes();
            printf("%3lld | %lld (held %lld) | %lld (%lld) | %.2f | %s | %.1f (%+.1f) | %.1f | %zu | %.1f | %.0f | %.2f / %.2f | %.1f\n",
                   (long long)((s - T0) / 86400 + 1), (long long)pts_day, (long long)held, (long long)idb, (long long)lbb,
                   held ? static_cast<double>(idb) / held : 0.0, nlb ? std::to_string(static_cast<double>(lbb) / nlb).substr(0, 5).c_str() : "-",
                   fsz / 1e6, (fsz - fsz0) / 1e6, wb >= 0 && wb0 >= 0 ? (wb - wb0) / 24.0 / 1e6 : -1.0, W->pieces.size(), fb / 1e6, rss_kb() / 1024.0,
                   flush_ms / std::max(1, nflush), flush_max, pass_ms / std::max(1, npass));
            fflush(stdout);
            fsz0 = fsz;
            wb0 = wb;
            pts_day = 0;
            flush_ms = flush_max = pass_ms = 0;
            nflush = npass = 0;
        }
    }
    // a restart: begin() of the store as it is (a stop's way: every piece closed, every open minute's lobes written)
    W->close(g_now, true);
#if BH_LOBES
    W->flush_all_lobes();
#else
    W->flush();
#endif
    W->db.close();
    delete W;
    {
        Shared& S = SH();
        S.~Shared();
        new (&S) Shared;
    }
    const double b = wall_ms();
    W = new Worker;
    g_worker = W;
    const bool okb = W->begin();
    publish_files();
    printf("restart: begin() %s in %.1f ms; directory %lld entries; store file %.1f MB\n", okb ? "ok" : "FAILED", wall_ms() - b,
           (long long)W->db.scalar("SELECT COUNT(*) FROM ids"), std::filesystem::file_size(DB_FILE) / 1e6);
    const int64_t tr = W->track_of(0) ? W->track_of(0) : 1;
    const int64_t t1 = g_now / 1000, t0 = t1 - 86400;
    double a = wall_ms();
    std::string r1 = W->ids_list(1, -1, tr, t0, t1, 200, 0, "");
    printf("BRG_HIST_IDQ a day (200 of them): %.1f ms, %zu bytes\n", wall_ms() - a, r1.size());
    a = wall_ms();
    r1 = W->ids_traces(3, -1, tr, t0, t1, 1000, 0, 64, {});
    printf("BRG_HIST_IDT a day, 1000 rows, 64 IDs: %.1f ms, %zu bytes\n", wall_ms() - a, r1.size());
    // a moment of an ID with its lobe, and two minutes of moments (BRG_HIST_AT / BRG_HIST_ATS at their limit of
    // 120 s): the aircraft heard longest of those still heard
    if (!act.empty()) {
        const Plane& p = *std::min_element(act.begin(), act.end(), [](const Plane& x, const Plane& y) { return x.t0 < y.t0; });
        a = wall_ms();
        std::string at = W->id_at(4, tr, p.icao, std::max(p.t0, t1 - 3600), t1, -1, 0);
        const double at_ms = wall_ms() - a;
        printf("BRG_HIST_AT of an ID over the last hour: %.2f ms, %zu bytes, lobe %s\n", at_ms, at.size(), at.find("\"lobe\":\"") != std::string::npos ? "yes" : "no");
        Worker::Subj sj;
        sj.kind = 2;
        sj.track = tr;
        sj.tid = p.icao;
        sj.text = bids::handle(tr, p.icao);
        a = wall_ms();
        const std::string ats = W->moments(5, sj, t1 - 600, t1 - 480, 0);
        const double ats_ms = wall_ms() - a;
        size_t nsec = 0, nlobe = 0;
        for (size_t i = 0; (i = ats.find("\"t\":", i)) != std::string::npos; i++) nsec++;
        for (size_t i = 0; (i = ats.find("\"lobe\":\"", i)) != std::string::npos; i++) nlobe++;
        printf("BRG_HIST_ATS of an ID, 120 s: %.2f ms, %zu bytes, %zu moments with a lobe\n", ats_ms, ats.size(), nlobe);
        (void)nsec;
    }
    if (RO) sqlite3_close(RO);
    W->db.close();
    printf("points recorded %lld\n", (long long)pts_all);
    return 0;
}
