#include "rdf_engine.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <memory>
#include <numeric>

namespace rdf {

namespace {
constexpr double PI = 3.14159265358979323846;
constexpr double D2R = PI / 180.0, R2D = 180.0 / PI;
constexpr double EARTH_R = 6371008.8;

double wrap360(double a) {
    a = std::fmod(a, 360.0);
    return a < 0 ? a + 360.0 : a;
}
}  // namespace

// ---------------------------------------------------------------- geodesy

double distance_m(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * D2R, p2 = lat2 * D2R, dp = p2 - p1, dl = (lon2 - lon1) * D2R;
    const double a = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
    return 2 * EARTH_R * std::asin(std::min(1.0, std::sqrt(a)));
}

double bearing_deg(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * D2R, p2 = lat2 * D2R, dl = (lon2 - lon1) * D2R;
    const double y = std::sin(dl) * std::cos(p2);
    const double x = std::cos(p1) * std::sin(p2) - std::sin(p1) * std::cos(p2) * std::cos(dl);
    return wrap360(std::atan2(y, x) * R2D);
}

void to_enu(double lat0, double lon0, double lat, double lon, double* e, double* n) {
    const double d = distance_m(lat0, lon0, lat, lon);
    const double b = bearing_deg(lat0, lon0, lat, lon) * D2R;
    *e = d * std::sin(b);
    *n = d * std::cos(b);
}

void from_enu(double lat0, double lon0, double e, double n, double* lat, double* lon) {
    const double d = std::hypot(e, n) / EARTH_R, b = std::atan2(e, n);
    const double p1 = lat0 * D2R, l1 = lon0 * D2R;
    const double p2 = std::asin(std::sin(p1) * std::cos(d) + std::cos(p1) * std::sin(d) * std::cos(b));
    const double l2 = l1 + std::atan2(std::sin(b) * std::sin(d) * std::cos(p1), std::cos(d) - std::sin(p1) * std::sin(p2));
    *lat = p2 * R2D;
    *lon = std::fmod(l2 * R2D + 540.0, 360.0) - 180.0;
}

// ---------------------------------------------------------------- lobes

bool north_lobe(const float* spec, int n, double res_deg, double heading_deg, double sigma_deg, Lobe* out) {
    if (!spec || n < 8 || !(res_deg > 0)) return false;
    float mx = 0;
    for (int i = 0; i < n; i++) {
        if (!(spec[i] >= 0) || spec[i] > 3e38f) return false;
        mx = std::max(mx, spec[i]);
    }
    if (!(mx > 0)) return false;
    // bin k = compass bearing tau; the array sees it at unit-circle angle
    // heading - tau (its forward axis = the heading, angles counter-clockwise)
    std::array<double, BINS> v;
    for (int k = 0; k < BINS; k++) {
        const double b = wrap360(heading_deg - k * BIN_DEG);
        const double x = b / res_deg;
        int i0 = static_cast<int>(x);
        const double f = x - i0;
        i0 %= n;
        v[k] = (spec[i0] * (1 - f) + spec[(i0 + 1) % n] * f) / mx;
    }
    // bearing uncertainty: circular Gaussian blur
    const double sb = std::max(sigma_deg, 0.25) / BIN_DEG;
    const int half = static_cast<int>(std::ceil(3 * sb));
    std::vector<double> ker(2 * half + 1);
    double ks = 0;
    for (int j = -half; j <= half; j++) ks += ker[j + half] = std::exp(-0.5 * j * j / (sb * sb));
    double tot = 0;
    for (int k = 0; k < BINS; k++) {
        double s = 0;
        for (int j = -half; j <= half; j++) s += ker[j + half] * v[(k + j + BINS) % BINS];
        (*out)[k] = static_cast<float>(s / ks);
        tot += s / ks;
    }
    if (!(tot > 0) || !std::isfinite(tot)) return false;
    for (auto& x : *out) x = static_cast<float>(x / tot);
    return true;
}

double lobe_peak_deg(const Lobe& p) {
    int m = 0;
    for (int k = 1; k < BINS; k++)
        if (p[k] > p[m]) m = k;
    const double a = p[(m + BINS - 1) % BINS], b = p[m], c = p[(m + 1) % BINS];
    const double den = a - 2 * b + c;
    const double d = den < 0 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    return wrap360((m + d) * BIN_DEG);
}

// ---------------------------------------------------------------- the row

double row_round(double v, double inv) { return std::round(v * inv) / inv; }

void row_shift(double* db) {
    double mn = 0;
    for (int d = 0; d < 360; d++) mn = std::min(mn, db[d]);
    const double smax = row_round(-mn, ROW_DB_INV);
    for (int d = 0; d < 360; d++) db[d] = std::max(0.0, db[d] + smax);
}

void lobe_to_row(const Lobe& p, double heading_deg, double* spec) {
    double mx = 0;
    for (int d = 0; d < 360; d++) {
        const double x = wrap360(heading_deg - d) / BIN_DEG;
        int k0 = static_cast<int>(x);
        const double f = x - k0;
        k0 %= BINS;
        spec[d] = p[k0] * (1 - f) + p[(k0 + 1) % BINS] * f;
        mx = std::max(mx, spec[d]);
    }
    for (int d = 0; d < 360; d++) spec[d] = mx > 0 && spec[d] > 0 ? std::max(-100.0, 10.0 * std::log10(spec[d] / mx)) : -100.0;
    row_shift(spec);
}

void row_q_u8(const uint8_t* u, double smax, int* q, int* m) {
    const long long mm = std::llround(smax * ROW_DB_INV);
    *m = static_cast<int>(mm);
    for (int d = 0; d < 360; d++) q[d] = static_cast<int>((2LL * u[d] * mm + 255) / 510);
}

void row_q_text(const double* v, int* q, int* m) {
    int mx = 0;
    for (int d = 0; d < 360; d++) {
        q[d] = static_cast<int>(std::llround(v[d] * ROW_DB_INV));
        mx = std::max(mx, q[d]);
    }
    *m = mx;
}

bool row_to_lobe(const int* q, int m, double heading_deg, Lobe* out) {
    std::array<double, 360> lin;
    for (int d = 0; d < 360; d++) lin[d] = std::pow(10.0, (q[d] - m) / 1000.0);
    double tot = 0;
    std::array<double, BINS> v;
    for (int k = 0; k < BINS; k++) {
        const double a = wrap360(heading_deg - k * BIN_DEG);
        int i0 = static_cast<int>(a);
        const double f = a - i0;
        i0 %= 360;
        v[k] = lin[i0] * (1 - f) + lin[(i0 + 1) % 360] * f;
        tot += v[k];
    }
    if (!(tot > 0) || !std::isfinite(tot)) return false;
    for (int k = 0; k < BINS; k++) (*out)[k] = static_cast<float>(v[k] / tot);
    return true;
}

// ---------------------------------------------------------------- gate

void Gate::reset() {
    n_ = n_l_ = np_ = np_l_ = 0;
    has0_ = false;
    slat_ = slon_ = sconf_ = 0;
    aslat_ = aslon_ = asconf_ = 0;
    tsum_ = atsum_ = 0;
    sum_.fill(0);
    aux_.assign(static_cast<size_t>(std::max(0, cfg_.aux_n)), 0.0);
    moved_m_ = 0;
    open_ = false;
    lw_ = false;
}

void Gate::configure(const GateCfg& c) {
    cfg_ = c;
    reset();   // a window is never made under two rules
}

double Gate::gate_for(double est_range_m) const {
    if (cfg_.fixed_gate_m > 0) return cfg_.fixed_gate_m;
    const double R = est_range_m > 0 ? est_range_m : cfg_.default_range_m;
    return std::clamp(R * std::tan(cfg_.gate_sigma_deg * D2R), cfg_.min_gate_m, cfg_.max_gate_m);
}

// the window's record (then reset). Distance mode: the position is the plain
// mean (as it always was); time mode: the mean of the offsets from the first
// frame - a static location's records are exactly its position. Time, position
// and conf: the lobe's frames' (all frames' when it has none - keep)
void Gate::emit(Record* out) {
    const bool time = cfg_.mode == GateMode::TIME;
    const bool l = n_l_ > 0;
    out->t_ms = t0_ + (l ? tsum_ / n_l_ : atsum_ / n_);
    const int np = l && np_l_ > 0 ? np_l_ : np_;
    const double sla = l && np_l_ > 0 ? slat_ : aslat_, slo = l && np_l_ > 0 ? slon_ : aslon_;
    if (np > 0) {
        out->lat = time ? lat0_ + sla / np : sla / np;
        out->lon = time ? lon0_ + slo / np : slo / np;
        if (time && out->lon > 180) out->lon -= 360;   // (the offsets are taken across the antimeridian)
        else if (time && out->lon < -180) out->lon += 360;
    } else {
        out->lat = out->lon = NAN;
    }
    out->conf = static_cast<float>(l ? sconf_ / n_l_ : asconf_ / n_);
    out->frames = n_l_;
    out->all_frames = n_;
    out->lobe = n_l_ > 0;
    out->map = !cfg_.keep || map_;
    // the window's bearing: normalised geometric mean of its frames
    if (l) {
        const double mx = *std::max_element(sum_.begin(), sum_.end());
        double tot = 0;
        for (int k = 0; k < BINS; k++) tot += std::exp((sum_[k] - mx) / n_l_);
        for (int k = 0; k < BINS; k++) out->p[k] = static_cast<float>(std::exp((sum_[k] - mx) / n_l_) / tot);
    } else {
        out->p.fill(1.0f / BINS);
    }
    out->aux.assign(aux_.size(), 0.0);
    for (size_t i = 0; i < aux_.size(); i++) out->aux[i] = aux_[i] / n_;
    reset();
}

// one frame into the open window's sums (offsets: time mode's, from the first frame with a position)
void Gate::take(int64_t t_ms, double lat, double lon, const Lobe* p, float conf, const double* aux, bool offsets) {
    const bool pos = std::isfinite(lat) && std::isfinite(lon);
    double la = lat, lo = lon;
    if (pos && offsets) {
        double dlon = lon - lon0_;
        if (dlon > 180) dlon -= 360;
        else if (dlon < -180) dlon += 360;
        la = lat - lat0_;
        lo = dlon;
    }
    if (p) {
        // repeated views of one bearing multiply: sum the per-frame log
        // probabilities (with an outlier floor, so one bad frame can't veto)
        for (int k = 0; k < BINS; k++) sum_[k] += std::log(0.95 * (*p)[k] + 0.05 / BINS);
        if (pos) {
            slat_ += la;
            slon_ += lo;
            np_l_++;
        }
        sconf_ += conf;
        tsum_ += t_ms - t0_;
        n_l_++;
    }
    if (pos) {
        aslat_ += la;
        aslon_ += lo;
        np_++;
    }
    asconf_ += conf;
    atsum_ += t_ms - t0_;
    if (aux)
        for (size_t i = 0; i < aux_.size(); i++) aux_[i] += aux[i];
    n_++;
}

// keep: the open window ends - a record when it holds min_frames frames of any
// kind; a bearing of the map when `map` and it is a lobe window with
// min_frames in its lobe
bool Gate::end(Record* out, bool map) {
    if (n_ == 0) return false;
    // (time mode: a lobe window's end bounds every later frame, a no-lobe window's only the frames without a
    // lobe - the usable frames' timing is never another's)
    if (cfg_.mode == GateMode::TIME) {
        int64_t& u = lw_ ? closed_until_ : nl_until_;
        u = std::max(u, tany_ + 1);
    }
    map_ = map && lw_ && n_l_ >= cfg_.min_frames;
    const bool rec = n_ >= cfg_.min_frames;
    if (rec) emit(out);
    else reset();
    return rec;
}

bool Gate::flush(Record* out) {
    if (cfg_.keep) return end(out, false);
    if (n_ == 0) return false;
    if (cfg_.mode == GateMode::TIME) closed_until_ = std::max(closed_until_, tlast_ + 1);
    const bool rec = n_ >= cfg_.min_frames;
    if (rec) emit(out);
    else reset();
    return rec;
}

bool Gate::add(int64_t t_ms, double lat, double lon, const Lobe* p, float conf, double est_range_m, Record* out,
               const double* aux) {
    if (cfg_.keep && cfg_.mode == GateMode::TIME) return add_time_keep(t_ms, lat, lon, p, conf, est_range_m, out, aux);
    if (cfg_.keep) return add_keep(t_ms, lat, lon, p, conf, est_range_m, out, aux);
    if (cfg_.mode == GateMode::TIME) return add_time(t_ms, lat, lon, p, conf, est_range_m, out, aux);
    bool rec = false;
    // a pause: the window's geometry is lost - dropped
    if (n_ > 0 && t_ms - tlast_ > cfg_.max_gap_s * 1000) reset();
    if (n_ == 0) {
        t0_ = t_ms;
        gate_m_ = gate_for(est_range_m);
    }
    const bool pos = std::isfinite(lat) && std::isfinite(lon);
    if (!has0_ && pos) {
        lat0_ = lat;
        lon0_ = lon;
        has0_ = true;
    }
    take(t_ms, lat, lon, p, conf, aux, false);
    tlast_ = t_ms;
    if (pos) moved_m_ = distance_m(lat0_, lon0_, lat, lon);
    // (a window's first frame never closes it: moved 0 - at most one record per frame)
    if (moved_m_ >= gate_m_ && n_ >= cfg_.min_frames) {
        emit(out);
        return true;
    }
    if (t_ms - t0_ > cfg_.max_window_s * 1000) reset();   // crawling / circling on the spot
    return rec;
}

// keep, distance mode (GateCfg::keep: lobe windows = the gate without keep on
// the usable frames, rule for rule; no-lobe windows between them)
bool Gate::add_keep(int64_t t_ms, double lat, double lon, const Lobe* p, float conf, double est_range_m, Record* out,
                    const double* aux) {
    const bool use = p != nullptr;
    const double gap = cfg_.max_gap_s * 1000;
    bool rec = false;
    if (n_ > 0) {
        if (lw_ && t_ms - tlast_ > gap) {
            // no usable frame for max_gap: the lobe window ends (the gate without keep drops it) - a
            // bearing of the map only after a signal pause (no frame at all for max_gap: a burst ended)
            rec = end(out, t_ms - tany_ > gap);
        } else if (!lw_ && (use || t_ms - tlast_ > gap)) {
            rec = end(out, false);   // a usable frame (or its own pause) ends a no-lobe window
        } else if (lw_ && !use) {
            // a frame without a lobe in a lobe window: it only counts
            take(t_ms, lat, lon, nullptr, conf, aux, false);
            tany_ = std::max(tany_, t_ms);
            return false;
        }
    }
    if (n_ == 0) {
        t0_ = t_ms;
        gate_m_ = gate_for(est_range_m);
        lw_ = use;
    }
    const bool pos = std::isfinite(lat) && std::isfinite(lon);
    if (!has0_ && pos) {
        lat0_ = lat;
        lon0_ = lon;
        has0_ = true;
    }
    take(t_ms, lat, lon, p, conf, aux, false);
    tlast_ = t_ms;
    tany_ = std::max(tany_, t_ms);
    if (pos) moved_m_ = distance_m(lat0_, lon0_, lat, lon);
    if (moved_m_ >= gate_m_ && (lw_ ? n_l_ : n_) >= cfg_.min_frames) {
        map_ = lw_;
        emit(out);
        return true;
    }
    if (t_ms - t0_ > cfg_.max_window_s * 1000) return end(out, false) || rec;   // its age: a row
    return rec;
}

bool Gate::close_time(Record* out) {
    const bool rec = n_ >= cfg_.min_frames;
    (cfg_.keep && !lw_ ? nl_until_ : closed_until_) = end_ms();
    map_ = lw_ && n_l_ >= cfg_.min_frames;   // (keep)
    if (rec) emit(out);
    else reset();
    return rec;
}

bool Gate::add_time(int64_t t_ms, double lat, double lon, const Lobe* p, float conf, double est_range_m, Record* out,
                    const double* aux) {
    // a frame of a later period closes the open window first
    const bool rec = open_ && t_ms >= end_ms() && close_time(out);
    // older than the open window, or inside a period already closed: dropped
    if (t_ms < closed_until_ || (open_ && t_ms < t0_)) {
        late_++;
        return rec;
    }
    if (!open_) {
        open_ = true;
        t0_ = t_ms;
        gate_m_ = gate_for(est_range_m);
    }
    const bool pos = std::isfinite(lat) && std::isfinite(lon);
    if (!has0_ && pos) {
        lat0_ = lat;
        lon0_ = lon;
        has0_ = true;
    }
    if (pos) {
        moved_m_ = distance_m(lat0_, lon0_, lat, lon);
        if (moved_m_ > gate_m_) {   // one record = one view
            far_++;
            return rec;
        }
    }
    take(t_ms, lat, lon, p, conf, aux, true);
    tlast_ = t_ms;
    return rec;
}

// keep, time mode: lobe windows = the gate without keep on the usable frames
// (the period from the first usable frame, the far rule on usable frames). A
// frame without a lobe past the open lobe window's end closes it as poll would
// (the same record - the receiver polls anyway): with frames in time order, as
// a VFO's are, the lobe windows are exactly the gate's without keep
bool Gate::add_time_keep(int64_t t_ms, double lat, double lon, const Lobe* p, float conf, double est_range_m,
                         Record* out, const double* aux) {
    const bool use = p != nullptr;
    bool rec = open_ && t_ms >= end_ms() && close_time(out);
    // late: older than a lobe window closed, a frame without a lobe older than a no-lobe window closed, older
    // than the open window (a usable frame older than an open no-lobe window ends it: not late)
    if (t_ms < closed_until_ || (!use && t_ms < nl_until_) || (open_ && t_ms < t0_ && (lw_ || !use))) {
        late_++;
        return rec;
    }
    if (open_ && !lw_ && use) rec = end(out, false) || rec;   // a usable frame ends a no-lobe window
    const bool pos = std::isfinite(lat) && std::isfinite(lon);
    if (open_ && lw_ && !use) {
        // a frame without a lobe in a lobe window: it only counts (its position as an
        // offset from the window's first usable position, when there is one)
        const bool pp = pos && has0_;
        take(t_ms, pp ? lat : NAN, pp ? lon : NAN, nullptr, conf, aux, true);
        tany_ = std::max(tany_, t_ms);
        return rec;
    }
    if (!open_) {
        open_ = true;
        t0_ = t_ms;
        gate_m_ = gate_for(est_range_m);
        lw_ = use;
    }
    if (!has0_ && pos) {
        lat0_ = lat;
        lon0_ = lon;
        has0_ = true;
    }
    if (pos) {
        moved_m_ = distance_m(lat0_, lon0_, lat, lon);
        if (moved_m_ > gate_m_) {   // one record = one view
            far_++;
            return rec;
        }
    }
    take(t_ms, lat, lon, p, conf, aux, true);
    tlast_ = t_ms;
    tany_ = std::max(tany_, t_ms);
    return rec;
}

bool Gate::poll(int64_t t_ms, Record* out) {
    if (cfg_.mode != GateMode::TIME) {
        // keep: a signal pause - no frame of any kind for max_gap - ends the open window
        // (a lobe window's: a bearing of the map, the burst's)
        if (!cfg_.keep || n_ == 0) return false;
        if (t_ms - tany_ > cfg_.max_gap_s * 1000) return end(out, true);
        return false;
    }
    if (!open_ || t_ms < end_ms()) return false;
    return close_time(out);
}

// ---------------------------------------------------------------- grid

Grid::Grid(const Options& o, double lat0, double lon0, double half_m, int n, double cx_m, double cy_m)
    : o_(o), lat0_(lat0), lon0_(lon0), half_(half_m), cell_(2 * half_m / n), cx_(cx_m), cy_(cy_m), n_(n),
      k_(static_cast<int>(o.offsets_deg.size())) {
    if (k_ == 0) {
        o_.offsets_deg = {0};
        k_ = 1;
    }
    L_.assign(static_cast<size_t>(k_) * n_ * n_, 0);
    // offsets a whole number of bins apart, ascending (the default: 2 deg = 4 bins): add_rect's shared fraction
    const double st = k_ > 1 ? (o_.offsets_deg[1] - o_.offsets_deg[0]) / BIN_DEG : 0;
    step_ = k_ > 1 && st >= 1 && st <= BINS / 2 && std::abs(st - std::round(st)) < 1e-9 ? static_cast<int>(std::lround(st)) : 0;
    for (int k = 2; k < k_ && step_; k++)
        if (std::abs((o_.offsets_deg[k] - o_.offsets_deg[k - 1]) / BIN_DEG - step_) > 1e-9) step_ = 0;
    e_.resize(static_cast<size_t>(n_) * n_);
    nn_.resize(e_.size());
    place();
    double ls = 0;
    for (double d : o_.offsets_deg) {
        const double sd = std::max(o_.offset_prior_sd_deg, 0.1);
        lprior_.push_back(-0.5 * d * d / (sd * sd));
    }
    double mx = *std::max_element(lprior_.begin(), lprior_.end());
    for (double& x : lprior_) ls += std::exp(x - mx);
    for (double& x : lprior_) x -= mx + std::log(ls);
}

void Grid::clear() {
    std::fill(L_.begin(), L_.end(), 0);
    records_ = 0;
    ver_++;
}

void Grid::place() {
    // (from the cell's whole-cell index in the frame: a cell has the same coordinates in every window that holds it -
    // a record's values going out after a scroll are those that went in)
    const double ci = std::round(cx_ / cell_) - n_ / 2.0 + 0.5, cj = std::round(cy_ / cell_) - n_ / 2.0 + 0.5;
    for (int j = 0; j < n_; j++)
        for (int i = 0; i < n_; i++) {
            e_[j * n_ + i] = static_cast<float>((ci + i) * cell_);
            nn_[j * n_ + i] = static_cast<float>((cj + j) * cell_);
        }
}

void Grid::add(const Record& r) {
    add_rect(r, 0, n_, 0, n_);
    records_++;
    ver_++;
}

void Grid::sub(const Record& r) {
    add_rect(r, 0, n_, 0, n_, -1);
    records_--;
    ver_++;
}

void Grid::add_rect(const Record& r, int i0, int i1, int j0, int j1, int sign) {
    if (i0 >= i1 || j0 >= j1) return;
    const int K = k_, S = step_;
    // log-likelihood ratio per bin against a uniform bearing, in the sums' units (x L_SCALE: a power of 2, exact);
    // past BINS it wraps around, as far as the planes' shift reads (S > 0)
    const int span = S > 0 ? (K - 1) * S : 0;
    std::vector<float> ell(BINS + 1 + span);
    for (int k = 0; k < BINS; k++)
        ell[k] = static_cast<float>(o_.alpha * std::log((1 - o_.eps) * r.p[k] * BINS + o_.eps)) * L_SCALE;
    for (int q = BINS; q <= BINS + span; q++) ell[q] = ell[q - BINS];
    const int32_t near_v = sign * static_cast<int32_t>(std::lrint(o_.alpha * o_.near_value * L_SCALE));
    // the record in the grid's metric frame; true north there is rotated
    // from grid north by gamma (meridian convergence of the projection)
    double er, nr;
    to_enu(lat0_, lon0_, r.lat, r.lon, &er, &nr);
    double la2, lo2;
    from_enu(lat0_, lon0_, er, nr + 1000.0, &la2, &lo2);
    const double gamma = bearing_deg(r.lat, r.lon, la2, lo2);   // true bearing of grid north
    const float near2 = static_cast<float>(std::pow(std::max(o_.near_m, 1.5 * cell_), 2));
    const size_t cells = static_cast<size_t>(n_) * n_;
    std::vector<float> xoff(K);
    for (int k = 0; k < K; k++) xoff[k] = static_cast<float>((gamma - o_.offsets_deg[k]) / BIN_DEG);
    const float fer = static_cast<float>(er), fnr = static_cast<float>(nr);
    constexpr float INV_BIN = static_cast<float>(BINS / (2 * PI));
    const bool interp = o_.interpolate;
    const float* el = ell.data();
    for (int j = j0; j < j1; j++)
        for (size_t c = static_cast<size_t>(j) * n_ + i0, ce = static_cast<size_t>(j) * n_ + i1; c < ce; c++) {
            const float dx = e_[c] - fer, dy = nn_[c] - fnr;
            int32_t* lp = &L_[c];
            if (dx * dx + dy * dy < near2) {
                for (int k = 0; k < K; k++) lp[k * cells] += near_v;
                continue;
            }
            // grid bearing (rad -> bins) + per offset: the lobe at (bearing - offset), rounded to the sums' units
            // (the same units in as out)
            const float xb = std::atan2(dx, dy) * INV_BIN;
            if (S > 0) {
                // offsets S bins apart: plane k reads S * (K - 1 - k) bins past the last one, at the same fraction
                float x = xb + xoff[K - 1];
                x -= BINS * std::floor(x / BINS);
                int i = static_cast<int>(x);
                const int wrap = i >= BINS ? BINS : 0;   // (a hair under north rounds up to BINS: x goes round with i, or the fraction below is 720)
                i -= wrap;
                x -= static_cast<float>(wrap);
                if (interp) {
                    const float f = x - static_cast<float>(i);
                    for (int k = 0, q = i + span; k < K; k++, q -= S) lp[k * cells] += sign * static_cast<int32_t>(std::lrint(el[q] + f * (el[q + 1] - el[q])));
                } else {
                    const int jj = static_cast<int>(x + 0.5f);   // (BINS: bin 0, as ell[BINS] is)
                    for (int k = 0, q = jj + span; k < K; k++, q -= S) lp[k * cells] += sign * static_cast<int32_t>(std::lrint(el[q]));
                }
            } else {
                for (int k = 0; k < K; k++) {
                    float x = xb + xoff[k];
                    x -= BINS * std::floor(x / BINS);
                    int i = static_cast<int>(x);
                    const int wrap = i >= BINS ? BINS : 0;   // (as above)
                    i -= wrap;
                    x -= static_cast<float>(wrap);
                    if (interp) {
                        const float f = x - static_cast<float>(i);
                        lp[k * cells] += sign * static_cast<int32_t>(std::lrint(el[i] + f * (el[i + 1] - el[i])));
                    } else {
                        const int jj = static_cast<int>(x + 0.5f);
                        lp[k * cells] += sign * static_cast<int32_t>(std::lrint(el[jj >= BINS ? jj - BINS : jj]));
                    }
                }
            }
        }
}

void Grid::scroll(int di, int dj, const std::vector<Record>& recs, size_t count) {
    if (!di && !dj) return;
    ver_++;
    const size_t cells = static_cast<size_t>(n_) * n_;
    // the kept cells move by (-di, -dj); the rest is cleared for the new records' sums
    if (std::abs(di) >= n_ || std::abs(dj) >= n_) std::fill(L_.begin(), L_.end(), 0);
    else {
        std::vector<int32_t> plane(cells);
        for (int k = 0; k < k_; k++) {
            int32_t* L = &L_[k * cells];
            std::fill(plane.begin(), plane.end(), 0);
            for (int j = std::max(0, -dj); j < std::min(n_, n_ - dj); j++) {
                const int i0 = std::max(0, -di), i1 = std::min(n_, n_ - di);
                std::copy(L + static_cast<size_t>(j + dj) * n_ + i0 + di, L + static_cast<size_t>(j + dj) * n_ + i1 + di,
                          plane.begin() + static_cast<size_t>(j) * n_ + i0);
            }
            std::copy(plane.begin(), plane.end(), L);
        }
    }
    cx_ += di * cell_;
    cy_ += dj * cell_;
    place();
    // the cells that came in: a column band (east / west) and a row band (north / south)
    const int ci0 = di > 0 ? std::max(0, n_ - di) : 0, ci1 = di > 0 ? n_ : std::min(n_, -di);
    const int rj0 = dj > 0 ? std::max(0, n_ - dj) : 0, rj1 = dj > 0 ? n_ : std::min(n_, -dj);
    const bool all = std::abs(di) >= n_ || std::abs(dj) >= n_;
    for (size_t q = 0; q < count && q < recs.size(); q++) {
        if (all) { add_rect(recs[q], 0, n_, 0, n_); continue; }
        if (di) add_rect(recs[q], ci0, ci1, 0, n_);
        // (the row band without the corner the column band already did)
        if (dj) add_rect(recs[q], di > 0 ? 0 : ci1, di > 0 ? ci0 : n_, rj0, rj1);
    }
}

void Grid::centre(double* lat, double* lon) const { from_enu(lat0_, lon0_, cx_, cy_, lat, lon); }

void Grid::corners(double* nw_lat, double* nw_lon, double* se_lat, double* se_lon) const {
    from_enu(lat0_, lon0_, cx_ - half_, cy_ + half_, nw_lat, nw_lon);
    from_enu(lat0_, lon0_, cx_ + half_, cy_ - half_, se_lat, se_lon);
}

double Grid::north_deg() const {
    double la, lo, la2, lo2;
    from_enu(lat0_, lon0_, cx_, cy_, &la, &lo);
    from_enu(lat0_, lon0_, cx_, cy_ + 1000.0, &la2, &lo2);
    double b = bearing_deg(la, lo, la2, lo2);
    return b > 180 ? b - 360 : b;
}

void Grid::marginal(std::vector<float>* m) const {
    const size_t cells = static_cast<size_t>(n_) * n_;
    m->assign(cells, 0.f);
    if (!o_.marginalize_offsets) {
        // the single best offset (the plane with the highest cell)
        int best = 0;
        int32_t bv = INT32_MIN;
        for (int k = 0; k < k_; k++) {
            const int32_t v = *std::max_element(L_.begin() + k * cells, L_.begin() + (k + 1) * cells);
            if (v > bv) { bv = v; best = k; }
        }
        for (size_t c = 0; c < cells; c++) (*m)[c] = static_cast<float>(L_[best * cells + c] * L_INV);
        return;
    }
    for (size_t c = 0; c < cells; c++) {
        double mx = -1e300;
        for (int k = 0; k < k_; k++) mx = std::max(mx, L_[k * cells + c] * L_INV + lprior_[k]);
        double s = 0;
        for (int k = 0; k < k_; k++) s += std::exp(L_[k * cells + c] * L_INV + lprior_[k] - mx);
        (*m)[c] = static_cast<float>(mx + std::log(s));
    }
}

Estimate Grid::estimate() const {
    // (the solver asks twice for one state: the fine grid's decision, then the estimate)
    if (est_ver_ != ver_) {
        est_ = compute_estimate();
        est_ver_ = ver_;
    }
    return est_;
}

Estimate Grid::compute_estimate() const {
    Estimate e;
    e.records = records_;
    if (records_ == 0) return e;
    const size_t cells = static_cast<size_t>(n_) * n_;
    std::vector<float> M;
    marginal(&M);
    const size_t cmax = std::max_element(M.begin(), M.end()) - M.begin();
    const double Mmax = M[cmax];
    const double s = std::min(1.0, o_.ess_cap / (o_.alpha * records_));
    std::vector<double> w(cells);
    double total = 0;
    for (size_t c = 0; c < cells; c++) total += w[c] = std::exp(s * (M[c] - Mmax));
    // the main mode: 8-connected cells around the peak above 1e-4 of it
    std::vector<char> in(cells, 0);
    std::vector<size_t> mode, stack{cmax};
    in[cmax] = 1;
    while (!stack.empty()) {
        const size_t c = stack.back();
        stack.pop_back();
        mode.push_back(c);
        const int i = static_cast<int>(c % n_), j = static_cast<int>(c / n_);
        if (i == 0 || j == 0 || i == n_ - 1 || j == n_ - 1) e.at_edge = true;
        for (int dj = -1; dj <= 1; dj++)
            for (int di = -1; di <= 1; di++) {
                const int a = i + di, b = j + dj;
                if (a < 0 || b < 0 || a >= n_ || b >= n_) continue;
                const size_t q = static_cast<size_t>(b) * n_ + a;
                if (!in[q] && w[q] >= 1e-4) {
                    in[q] = 1;
                    stack.push_back(q);
                }
            }
    }
    double mm = 0, me = 0, mn = 0;
    for (size_t c : mode) {
        mm += w[c];
        me += w[c] * e_[c];
        mn += w[c] * nn_[c];
    }
    me /= mm;
    mn /= mm;
    double cee = 0, cnn = 0, cen = 0;
    for (size_t c : mode) {
        const double de = e_[c] - me, dn = nn_[c] - mn;
        cee += w[c] * de * de;
        cnn += w[c] * dn * dn;
        cen += w[c] * de * dn;
    }
    const double cell_var = cell_ * cell_ / 12.0;   // a single cell is not a point
    cee = cee / mm + cell_var;
    cnn = cnn / mm + cell_var;
    cen /= mm;
    const double tr = cee + cnn, det = cee * cnn - cen * cen;
    const double l1 = tr / 2 + std::sqrt(std::max(0.0, tr * tr / 4 - det)), l2 = std::max(0.0, tr - l1);
    e.ell_a_m = std::sqrt(l1);
    e.ell_b_m = std::sqrt(l2);
    // major axis: CW from grid north, + the true bearing of grid north there
    // (meridian convergence: a window far from the frame's origin is turned)
    double gla, glo, gla2, glo2;
    from_enu(lat0_, lon0_, me, mn, &gla, &glo);
    from_enu(lat0_, lon0_, me, mn + 1000.0, &gla2, &glo2);
    e.ell_ang_deg = wrap360(0.5 * std::atan2(2 * cen, cnn - cee) * R2D + bearing_deg(gla, glo, gla2, glo2));
    // HPD radii (within the mode)
    std::vector<double> ws;
    ws.reserve(mode.size());
    for (size_t c : mode) ws.push_back(w[c]);
    std::sort(ws.begin(), ws.end(), std::greater<double>());
    double acc = 0;
    size_t n50 = 0, n95 = 0;
    for (size_t i = 0; i < ws.size(); i++) {
        acc += ws[i];
        if (!n50 && acc >= 0.5 * mm) n50 = i + 1;
        if (!n95 && acc >= 0.95 * mm) { n95 = i + 1; break; }
    }
    if (!n95) n95 = ws.size();
    if (!n50) n50 = n95;
    e.r50_m = std::sqrt(n50 * cell_ * cell_ / PI);
    e.r95_m = std::sqrt(n95 * cell_ * cell_ / PI);
    e.mode_mass = mm / total;
    from_enu(lat0_, lon0_, me, mn, &e.mean_lat, &e.mean_lon);
    // the point estimate: the most likely cell, refined by a parabola per axis
    // (the mode's mean is pulled along a banana-shaped posterior)
    const int ci = static_cast<int>(cmax % n_), cj = static_cast<int>(cmax / n_);
    auto sub = [&](int di, int dj) {
        const int a = ci - di, b = cj - dj, c = ci + di, d = cj + dj;
        if (a < 0 || b < 0 || c >= n_ || d >= n_ || a >= n_ || b >= n_ || c < 0 || d < 0) return 0.0;
        const double ya = M[b * n_ + a], yb = M[cmax], yc = M[d * n_ + c];
        const double den = ya - 2 * yb + yc;
        return den < 0 ? std::clamp(0.5 * (ya - yc) / den, -0.5, 0.5) : 0.0;
    };
    from_enu(lat0_, lon0_, e_[cmax] + sub(1, 0) * cell_, nn_[cmax] + sub(0, 1) * cell_, &e.lat, &e.lon);
    e.peak_lat = e.lat;
    e.peak_lon = e.lon;
    // the systematic offset: posterior over the planes
    if (k_ > 1) {
        std::vector<double> lp(k_);
        for (int k = 0; k < k_; k++) {
            double s2 = 0;
            for (size_t c = 0; c < cells; c++) s2 += std::exp(s * (L_[k * cells + c] * L_INV - Mmax));
            lp[k] = (o_.marginalize_offsets ? lprior_[k] : 0.0) + std::log(std::max(s2, 1e-300));
        }
        const double mx = *std::max_element(lp.begin(), lp.end());
        double z = 0, m1 = 0, m2 = 0;
        for (int k = 0; k < k_; k++) {
            const double p = std::exp(lp[k] - mx);
            z += p;
            m1 += p * o_.offsets_deg[k];
            m2 += p * o_.offsets_deg[k] * o_.offsets_deg[k];
        }
        e.offset_deg = m1 / z;
        e.offset_sd_deg = std::sqrt(std::max(0.0, m2 / z - e.offset_deg * e.offset_deg));
    }
    e.valid = true;
    return e;
}

std::vector<uint8_t> Grid::raster(double nats_range) const {
    std::vector<uint8_t> out(static_cast<size_t>(n_) * n_, 0);
    if (!records_) return out;
    std::vector<float> M;
    marginal(&M);
    const float Mmax = *std::max_element(M.begin(), M.end());
    const double s = std::min(1.0, o_.ess_cap / (o_.alpha * records_));
    for (int row = 0; row < n_; row++) {
        const int j = n_ - 1 - row;   // row 0 = north
        for (int i = 0; i < n_; i++) {
            const double v = 1 + s * (M[j * n_ + i] - Mmax) / nats_range;
            out[row * n_ + i] = static_cast<uint8_t>(std::lround(255 * std::clamp(v, 0.0, 1.0)));
        }
    }
    return out;
}

// ---------------------------------------------------------------- solver

namespace {
constexpr int FINE_N = 128;
// frames' origins: the whole degrees of latitude and longitude nearest - every map's cells on the same lattice; a
// window farther than ANCHOR_SWITCH_DEG (latitude or longitude) from its frame's origin: a new frame (0.05 deg past
// the half-way: no new frame to and fro along a line between two)
constexpr double ANCHOR_SWITCH_DEG = 0.55;
// the fine grid's half-widths: FINE_MIN_M * sqrt(2)^k (at most a third of the coarse half-width)
constexpr double FINE_MIN_M = 250;
constexpr double FINE_SWITCH = 1.2;     // (half-way between two sizes: 2^0.25 = 1.189)
void anchor_of(double lat, double lon, double* lat0, double* lon0) {
    *lat0 = std::clamp(std::floor(lat + 0.5), -89.0, 89.0);
    double l = std::floor(lon + 0.5);
    if (l >= 180) l -= 360;
    *lon0 = l;
}
double dlon_deg(double a, double b) { return std::fmod(a - b + 540.0, 360.0) - 180.0; }
constexpr double KEEP_EST = 0.7;        // a confident estimate stays within this much of the coarse half-width
constexpr int FOLLOW_STEP = 2;          // the coarse window moves at most this many cells a record (or 1.5x the vehicle)
}

Solver::Solver(Options o, double half_km, int n) : o_(std::move(o)), half_km_(half_km), n_(n) {}

void Solver::reset() {
    subs_ = 0;
    recs_.clear();
    coarse_.reset();
    fine_.reset();
    est_ = {};
    pull_valid_ = false;
    version_++;
}

std::unique_ptr<Grid> Solver::make_grid(double lat, double lon, double half_m, int n, const Grid* frame) const {
    double la0, lo0;
    if (frame) {
        la0 = frame->lat0();
        lo0 = frame->lon0();
    } else {
        anchor_of(lat, lon, &la0, &lo0);
    }
    double e, nn;
    to_enu(la0, lo0, lat, lon, &e, &nn);
    const double cell = 2 * half_m / n;
    return std::make_unique<Grid>(o_, la0, lo0, half_m, n, std::round(e / cell) * cell, std::round(nn / cell) * cell);
}

void Solver::rebuild_coarse(double lat, double lon) {
    coarse_ = make_grid(lat, lon, half_km_ * 1000, n_);
    for (const auto& r : recs_) coarse_->add(r);
}

void Solver::refresh_estimate() {
    est_ = coarse_ ? coarse_->estimate() : Estimate{};
    if (fine_) {
        Estimate f = fine_->estimate();
        if (f.valid && !f.at_edge) {
            f.mode_mass = std::min(f.mode_mass, est_.mode_mass);   // the fine grid sees only the mode
            est_ = f;
        }
    }
    // the coarse window keeps a confident estimate in it (follow_coarse) - the records' now only, none from records
    // gone (a map built afresh over the same records sits where this one does)
    pull_valid_ = est_.valid && est_.mode_mass > 0.5 && !est_.at_edge;
    if (pull_valid_) {
        pull_lat_ = est_.lat;
        pull_lon_ = est_.lon;
    }
}

// The coarse window follows the vehicle (the record r: centred on it), but
// the last confident estimate is kept within KEEP_EST of the half-width from
// the centre (else the transmitter could slide out of the grid; the last
// one, not only while the estimate is confident: a confidence coming and
// going made the window jump between the two places). It moves at most
// FOLLOW_STEP cells a record, or 1.5x what the vehicle moved - so it never
// lags the vehicle, and anything else (a new estimate) is followed over a
// few records. `count` = the records already in it. Whole cells; past
// ANCHOR_SWITCH_DEG from its frame's origin a new frame where the window is
void Solver::follow_coarse(const Record& r, size_t count, bool limit) {
    Grid& g = *coarse_;
    double tx, ty;
    to_enu(g.lat0(), g.lon0(), r.lat, r.lon, &tx, &ty);
    if (pull_valid_) {
        double ex, ey;
        to_enu(g.lat0(), g.lon0(), pull_lat_, pull_lon_, &ex, &ey);
        const double dx = tx - ex, dy = ty - ey, d = std::hypot(dx, dy), lim = KEEP_EST * g.half_m();
        if (d > lim) {
            tx = ex + dx * lim / d;
            ty = ey + dy * lim / d;
        }
    }
    int di = static_cast<int>(std::lround((tx - g.cx_m()) / g.cell_m())), dj = static_cast<int>(std::lround((ty - g.cy_m()) / g.cell_m()));
    if (!di && !dj) return;
    if (limit) {
        const double moved = count ? distance_m(recs_[count - 1].lat, recs_[count - 1].lon, r.lat, r.lon) / g.cell_m() : 0;
        const int step = std::max(FOLLOW_STEP, static_cast<int>(std::ceil(1.5 * moved)));
        di = std::clamp(di, -step, step);
        dj = std::clamp(dj, -step, step);
    }
    const double ncx = g.cx_m() + di * g.cell_m(), ncy = g.cy_m() + dj * g.cell_m();
    double la, lo;
    from_enu(g.lat0(), g.lon0(), ncx, ncy, &la, &lo);
    if (std::abs(la - g.lat0()) > ANCHOR_SWITCH_DEG || std::abs(dlon_deg(lo, g.lon0())) > ANCHOR_SWITCH_DEG) {
        coarse_ = make_grid(la, lo, half_km_ * 1000, n_);
        for (size_t q = 0; q < count; q++) coarse_->add(recs_[q]);
        return;
    }
    g.scroll(di, dj, recs_, count);
}

void Solver::update_fine(bool force) {
    const Estimate c = coarse_ ? coarse_->estimate() : Estimate{};
    const double ch = half_km_ * 1000;
    const bool confident = c.valid && c.records >= 5 && c.mode_mass > 0.5 && !c.at_edge && c.r95_m < ch / 3;
    if (!confident) {
        fine_.reset();
        return;
    }
    const double want = std::clamp(4 * c.r95_m, FINE_MIN_M, ch / 3);
    // (the coarse grid in a new frame: the fine one follows it there)
    bool rebuild = force || !fine_ || fine_->lat0() != coarse_->lat0() || fine_->lon0() != coarse_->lon0();
    if (fine_) {
        // a size on the ladder: a new one when another is nearer want (and want 1 % past the half-way: not to and
        // fro on noise) - the size then is what a map built afresh over these records has
        const double ratio = want / fine_->half_m();
        if (ratio > FINE_SWITCH || ratio < 1 / FINE_SWITCH) rebuild = true;
    }
    if (!rebuild) {
        // the window follows the estimate by whole cells (a jump of half the grid or more: rebuilt there)
        double ex, ey;
        to_enu(fine_->lat0(), fine_->lon0(), c.lat, c.lon, &ex, &ey);
        const int di = static_cast<int>(std::lround((ex - fine_->cx_m()) / fine_->cell_m()));
        const int dj = static_cast<int>(std::lround((ey - fine_->cy_m()) / fine_->cell_m()));
        if (!di && !dj) return;
        if (std::abs(di) < FINE_N / 2 && std::abs(dj) < FINE_N / 2) {
            fine_->scroll(di, dj, recs_, recs_.size());
            return;
        }
    }
    // the ladder's size nearest want (at most the cap)
    const int k = static_cast<int>(std::round(2 * std::log2(want / FINE_MIN_M)));
    const double half = std::min(std::ldexp(FINE_MIN_M * (k % 2 ? std::sqrt(2.0) : 1.0), k / 2), ch / 3);
    fine_ = make_grid(c.lat, c.lon, half, FINE_N, coarse_.get());
    for (const auto& r : recs_) fine_->add(r);
}

void Solver::add(const Record& r) {
    if (recs_.size() >= MAX_RECORDS) {
        // full: the oldest out (the newest MAX_RECORDS kept - the same rule for a replay from any start)
        std::vector<Record> out(recs_.begin(), recs_.begin() + static_cast<std::ptrdiff_t>(recs_.size() - MAX_RECORDS + 1));
        recs_.erase(recs_.begin(), recs_.begin() + static_cast<std::ptrdiff_t>(out.size()));
        take_out(out);   // (the fine grid and the estimate follow with r)
    }
    recs_.push_back(r);
    if (!coarse_) {
        rebuild_coarse(r.lat, r.lon);
    } else {
        follow_coarse(r, recs_.size() - 1);   // (r is not in it yet)
        coarse_->add(r);
    }
    if (fine_) fine_->add(r);
    update_fine(false);
    refresh_estimate();
    version_++;
}

bool Solver::drop_before(int64_t t_ms) {
    const auto old = [t_ms](const Record& r) { return r.t_ms < t_ms; };
    if (std::none_of(recs_.begin(), recs_.end(), old)) return false;
    std::vector<Record> out;
    if (std::is_partitioned(recs_.begin(), recs_.end(), old)) {
        // (the usual case - the records in time order: the oldest at the front, taken off it)
        const auto e = std::partition_point(recs_.begin(), recs_.end(), old);
        out.assign(recs_.begin(), e);
        recs_.erase(recs_.begin(), e);
    } else {
        std::vector<Record> keep;
        for (auto& r : recs_) (old(r) ? out : keep).push_back(std::move(r));
        recs_.swap(keep);
    }
    drop(out);
    version_++;
    return true;
}

// out: just taken from recs_ - out of the grids (subtracted; every REBUILD_SUBS removals built again from the
// records). true: rebuilt (the fine grid then too)
bool Solver::take_out(const std::vector<Record>& out) {
    if (recs_.empty()) {
        coarse_.reset();
        fine_.reset();
        est_ = {};
        pull_valid_ = false;
        subs_ = 0;
        return false;
    }
    subs_ += out.size();
    if (subs_ >= REBUILD_SUBS) {
        subs_ = 0;
        double la, lo;
        coarse_->centre(&la, &lo);
        rebuild_coarse(la, lo);
        fine_.reset();
        return true;
    }
    for (const auto& r : out) {
        if (coarse_) coarse_->sub(r);
        if (fine_) fine_->sub(r);
    }
    return false;
}

void Solver::drop(const std::vector<Record>& out) {
    const bool rebuilt = take_out(out);
    if (recs_.empty()) return;
    update_fine(rebuilt);
    refresh_estimate();
}

void Solver::set_range_km(double half_km) {
    half_km_ = half_km;
    if (!coarse_) return;
    double la, lo;
    coarse_->centre(&la, &lo);
    rebuild_coarse(la, lo);
    update_fine(true);
    refresh_estimate();
    version_++;
}

void Solver::recentre(double lat, double lon) {
    if (recs_.empty()) return;
    rebuild_coarse(lat, lon);
    update_fine(true);
    refresh_estimate();
    version_++;
}

void Solver::load(std::vector<Record> recs) {
    recs_ = std::move(recs);
    coarse_.reset();
    fine_.reset();
    pull_valid_ = false;
    if (!recs_.empty()) {
        // the window where the vehicle was last (and a confident estimate in it - straight there)
        rebuild_coarse(recs_.back().lat, recs_.back().lon);
        update_fine(true);
        refresh_estimate();
        follow_coarse(recs_.back(), recs_.size(), false);
        update_fine(false);
    }
    refresh_estimate();
    version_++;
}

}  // namespace rdf
