// Educational mode: ESPRIT, Root-MUSIC, UCA-ESPRIT and spatial smoothing on
// MUSIC's covariance (edu_param.hpp; docs/dev/educational-doa.md). Formulas
// from the papers / textbook cited in the header.
#include "signal_processing/edu_param.hpp"

#include <Eigen/Eigenvalues>
#include <algorithm>
#include <cmath>
#include <complex>

namespace edu_param {

namespace {

using cd = std::complex<double>;
constexpr double PI = 3.14159265358979323846;
constexpr double RAD2DEG = 180.0 / PI;

bool valid_r(const Eigen::MatrixXcd& R) {
    return R.rows() >= 2 && R.rows() == R.cols() && R.allFinite();
}

bool valid_d(const Eigen::MatrixXcd& R, int d) {
    return d >= 1 && d < R.rows();
}

double wrap360(double deg) {
    double a = std::fmod(deg, 360.0);
    if (a < 0.0) a += 360.0;
    if (a >= 360.0) a -= 360.0;
    return a;
}

// one ULA source from its rotation z (phase per element step): every alias
// u = (arg z + 2 pi k) / (2 pi s) in [-1, 1], principal (k = 0) first
void push_ula(cd z, double s, int source, std::vector<Estimate>& out) {
    const double phi = std::arg(z);
    const double u0 = -phi / (2.0 * PI * s);   // (element m to the RIGHT of element 0: right is -90 deg)
    const double q = std::abs(z);
    const size_t first = out.size();
    auto add = [&](double u, bool visible) {
        Estimate e;
        const double a = std::asin(std::clamp(u, -1.0, 1.0)) * RAD2DEG;   // -90..90
        e.az_a = wrap360(a);
        e.az_b = wrap360(180.0 - a);
        e.u = std::clamp(u, -1.0, 1.0);
        e.el_deg = 0.0;
        e.quality = q;
        e.source = source;
        e.visible = visible;
        out.push_back(e);
    };
    // |k| up to 2s + 1 covers [-1, 1] (aliases are 1 / s apart)
    const int kmax = static_cast<int>(std::ceil(2.0 * s)) + 1;
    for (int i = 0; i <= 2 * kmax; i++) {
        const int k = (i & 1) ? (i + 1) / 2 : -(i / 2);   // 0, 1, -1, 2, -2, ...
        const double u = u0 + k / s;
        if (std::abs(u) <= 1.0) add(u, true);
    }
    if (out.size() == first) add(u0, false);   // s < 0.5, |u| > 1: invisible
    const int n = static_cast<int>(out.size() - first);
    for (int i = 0; i < n; i++) {
        out[first + i].alias = i;
        out[first + i].n_alias = n;
    }
}

// sort the d sources by |quality - 1| (aliases of one source stay together,
// in their order) and renumber them
void order_sources(std::vector<Estimate>& out) {
    std::stable_sort(out.begin(), out.end(), [](const Estimate& a, const Estimate& b) {
        const double da = std::abs(a.quality - 1.0), db = std::abs(b.quality - 1.0);
        if (a.source == b.source) return a.alias < b.alias;
        if (da != db) return da < db;
        return a.source < b.source;
    });
    int src = -1, prev = -1;
    for (Estimate& e : out) {
        if (e.source != prev) {
            prev = e.source;
            src++;
        }
        e.source = src;
    }
}

}  // namespace

bool spatial_smooth(const Eigen::MatrixXcd& R, int L, bool fb, Eigen::MatrixXcd& Rs) {
    if (!valid_r(R)) return false;
    const int M = static_cast<int>(R.rows());
    if (L < 2 || L > M) return false;
    const int K = M - L + 1;
    Rs.setZero(L, L);
    for (int k = 0; k < K; k++) Rs += R.block(k, k, L, L);
    Rs *= 1.0 / K;
    if (fb) {
        const Eigen::MatrixXcd back = Rs.conjugate().reverse();   // J conj(Rf) J (eval: no aliasing)
        Rs = 0.5 * (Rs + back);
    }
    return true;
}

bool ula_subarray_steering(const Eigen::MatrixXcd& S, int L, Eigen::MatrixXcd& SL) {
    if (S.rows() < 2 || S.cols() < 1 || L < 2 || L > S.rows() || !S.allFinite()) return false;
    SL = S.topRows(L);
    for (Eigen::Index j = 0; j < SL.cols(); j++) {
        const double nrm = SL.col(j).norm();
        if (nrm > 1e-15) SL.col(j) /= nrm;
    }
    return true;
}

bool esprit_ula(const Eigen::MatrixXcd& R, int d, double spacing_wl, std::vector<Estimate>& out) {
    out.clear();
    if (!valid_r(R) || !valid_d(R, d) || !std::isfinite(spacing_wl) || !(spacing_wl > 0.0)) return false;
    const int M = static_cast<int>(R.rows());
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> es(R);   // ascending
    if (es.info() != Eigen::Success) return false;
    const Eigen::MatrixXcd Es = es.eigenvectors().rightCols(d);
    // TLS: [E1 E2] (M-1 x 2d), the d smallest eigenvectors of its Gram matrix
    Eigen::MatrixXcd E12(M - 1, 2 * d);
    E12.leftCols(d) = Es.topRows(M - 1);
    E12.rightCols(d) = Es.bottomRows(M - 1);
    const Eigen::MatrixXcd C = E12.adjoint() * E12;
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> ec(C);
    if (ec.info() != Eigen::Success) return false;
    const Eigen::MatrixXcd Vn = ec.eigenvectors().leftCols(d);   // [V12; V22]
    const Eigen::MatrixXcd V22 = Vn.bottomRows(d);
    Eigen::FullPivLU<Eigen::MatrixXcd> lu(V22);
    if (!lu.isInvertible()) return false;
    const Eigen::MatrixXcd Psi = -Vn.topRows(d) * lu.inverse();
    Eigen::ComplexEigenSolver<Eigen::MatrixXcd> ep(Psi, false);
    if (ep.info() != Eigen::Success) return false;
    for (int k = 0; k < d; k++) {
        const cd z = ep.eigenvalues()(k);
        if (!std::isfinite(z.real()) || !std::isfinite(z.imag()) || std::abs(z) == 0.0) {
            out.clear();
            return false;
        }
        push_ula(z, spacing_wl, k, out);
    }
    order_sources(out);
    return true;
}

bool root_music_ula(const Eigen::MatrixXcd& R, int d, double spacing_wl, std::vector<Estimate>& out) {
    out.clear();
    if (!valid_r(R) || !valid_d(R, d) || !std::isfinite(spacing_wl) || !(spacing_wl > 0.0)) return false;
    const int M = static_cast<int>(R.rows());
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> es(R);
    if (es.info() != Eigen::Success) return false;
    const Eigen::MatrixXcd En = es.eigenvectors().leftCols(M - d);
    const Eigen::MatrixXcd C = En * En.adjoint();
    // p_j = b_(j - (M-1)), j = 0..2M-2; b_k = sum_m C(m, m + k) (k = col - row)
    const int n = 2 * M - 2;
    Eigen::VectorXcd p(n + 1);
    double pmax = 0.0;
    for (int j = 0; j <= n; j++) {
        const int k = j - (M - 1);
        cd b(0.0, 0.0);
        for (int m = std::max(0, -k); m < M && m + k < M; m++) b += C(m, m + k);
        p(j) = b;
        pmax = std::max(pmax, std::abs(b));
    }
    if (!(pmax > 0.0) || std::abs(p(n)) < 1e-12 * pmax) return false;
    // companion matrix of the monic polynomial: its eigenvalues are the roots
    Eigen::MatrixXcd comp = Eigen::MatrixXcd::Zero(n, n);
    for (int i = 1; i < n; i++) comp(i, i - 1) = 1.0;
    for (int i = 0; i < n; i++) comp(i, n - 1) = -p(i) / p(n);
    Eigen::ComplexEigenSolver<Eigen::MatrixXcd> ec(comp, false);
    if (ec.info() != Eigen::Success) return false;
    // the M - 1 smallest |z| (the inside of each z, 1/conj(z) pair), then
    // the d of those nearest the circle
    std::vector<cd> roots(static_cast<size_t>(n));
    for (int i = 0; i < n; i++) roots[i] = ec.eigenvalues()(i);
    for (const cd& z : roots)
        if (!std::isfinite(z.real()) || !std::isfinite(z.imag())) return false;
    std::sort(roots.begin(), roots.end(), [](const cd& a, const cd& b) { return std::abs(a) < std::abs(b); });
    const int inside = M - 1;
    for (int k = 0; k < d; k++) {
        cd z = roots[static_cast<size_t>(inside - 1 - k)];
        const double a = std::abs(z);
        if (a == 0.0) {
            out.clear();
            return false;
        }
        if (a > 1.0) z /= a;   // a pair split by rounding: on the circle
        push_ula(z, spacing_wl, k, out);
    }
    order_sources(out);
    return true;
}

bool root_music_fourier(const Eigen::MatrixXcd& R, int d, const Eigen::MatrixXcd& S, int max_out,
                        std::vector<Estimate>& out) {
    out.clear();
    const int N = static_cast<int>(S.cols());
    if (!valid_r(R) || !valid_d(R, d) || S.rows() != R.rows() || N < 4 * ROOT_MAX_ORDER || max_out < 1) return false;
    const int M = static_cast<int>(R.rows());
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> es(R);
    if (es.info() != Eigen::Success) return false;
    const Eigen::VectorXd f = (es.eigenvectors().leftCols(M - d).adjoint() * S).colwise().squaredNorm().transpose();
    // F_k, k = 0..: f is real, F_-k = conj(F_k)
    std::vector<cd> F;
    int K = 0;
    for (int k = 0; k <= ROOT_MAX_ORDER + 1; k++) {
        const cd w = std::polar(1.0, -2.0 * PI * k / N);
        cd sum(0.0, 0.0), z(1.0, 0.0);
        for (int i = 0; i < N; i++) { sum += f(i) * z; z *= w; }
        F.push_back(sum / static_cast<double>(N));
        if (!std::isfinite(F.back().real())) return false;
        if (std::abs(F.back()) > 1e-9 * F[0].real()) K = k;   // (deeper than any null)
    }
    if (K < 1 || K > ROOT_MAX_ORDER || !(F[0].real() > 0.0)) return false;
    const int n = 2 * K;
    auto coef = [&](int j) { return j >= K ? F[static_cast<size_t>(j - K)] : std::conj(F[static_cast<size_t>(K - j)]); };
    Eigen::MatrixXcd comp = Eigen::MatrixXcd::Zero(n, n);
    for (int i = 1; i < n; i++) comp(i, i - 1) = 1.0;
    for (int i = 0; i < n; i++) comp(i, n - 1) = -coef(i) / F[static_cast<size_t>(K)];
    Eigen::ComplexEigenSolver<Eigen::MatrixXcd> ec(comp, false);
    if (ec.info() != Eigen::Success) return false;
    std::vector<cd> roots(static_cast<size_t>(n));
    for (int i = 0; i < n; i++) {
        cd z = ec.eigenvalues()(i);
        if (!std::isfinite(z.real()) || !std::isfinite(z.imag())) return false;
        // (the companion's entries reach 1e9: polish the roots that matter)
        for (int it = 0; it < 3 && std::abs(std::abs(z) - 1.0) < 0.5; it++) {
            cd p(0.0, 0.0), q(0.0, 0.0);
            for (int j = n; j >= 0; j--) { q = q * z + p; p = p * z + coef(j); }
            const cd step = p / q;
            if (!std::isfinite(step.real()) || !std::isfinite(step.imag()) || std::abs(step) > 0.05) break;
            z -= step;
        }
        roots[static_cast<size_t>(i)] = z;
    }
    std::sort(roots.begin(), roots.end(), [](const cd& a, const cd& b) { return std::abs(a) < std::abs(b); });
    for (int k = 0; k < std::min(max_out, K); k++) {   // (the K inner ones of the z, 1 / conj(z) pairs)
        const cd z = roots[static_cast<size_t>(K - 1 - k)];
        Estimate e;
        e.quality = std::min(1.0, std::abs(z));
        e.az_a = e.az_b = std::fmod(std::arg(z) * 180.0 / PI + 360.0, 360.0);
        e.source = k;
        e.visible = e.quality > 0.5;
        out.push_back(e);
    }
    return true;
}

bool esprit_uca(const Eigen::MatrixXcd& R, int d, double radius_wl, double angle_sign, std::vector<Estimate>& out) {
    out.clear();
    if (!valid_r(R) || !std::isfinite(radius_wl) || !(radius_wl > 0.0) || !std::isfinite(angle_sign) ||
        angle_sign == 0.0)
        return false;
    const int M = static_cast<int>(R.rows());
    const int K = (M - 1) / 2;                 // highest phase mode (M > 2K)
    const int Mp = 2 * K + 1;                  // modes -K..K
    if (K < 2 || d < 1 || d > K - 1) return false;
    const double sgn = angle_sign < 0.0 ? -1.0 : 1.0;
    // T = W^H F^H (Mp x M): F^H row m = j^-m e^(j m g_n) / sqrt(M) (phase-mode
    // excitation, b_m ~ sqrt(M) J_m(zeta) e^(j m phi)); W^H makes every
    // b with b_-m = (-1)^m conj(b_m) real: row 0 = mode 0, then per m > 0
    // (b_m + (-1)^m b_-m) / sqrt 2 and -j (b_m - (-1)^m b_-m) / sqrt 2
    Eigen::MatrixXcd FH(Mp, M);
    const cd J(0.0, 1.0);
    for (int m = -K; m <= K; m++) {
        cd jm = std::pow(J, -m);
        for (int el = 0; el < M; el++) {
            const double g = sgn * 2.0 * PI * el / M;
            FH(m + K, el) = jm * std::polar(1.0, m * g) / std::sqrt(static_cast<double>(M));
        }
    }
    Eigen::MatrixXcd WH = Eigen::MatrixXcd::Zero(Mp, Mp);
    const double h = 1.0 / std::sqrt(2.0);
    WH(0, K) = 1.0;
    for (int m = 1; m <= K; m++) {
        const double sm = (m & 1) ? -1.0 : 1.0;
        WH(2 * m - 1, K + m) = h;
        WH(2 * m - 1, K - m) = sm * h;
        WH(2 * m, K + m) = -J * h;
        WH(2 * m, K - m) = J * sm * h;
    }
    const Eigen::MatrixXcd T = WH * FH;
    const Eigen::MatrixXd Ry = (T * R * T.adjoint()).real();   // real beamspace covariance
    Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> es(Ry);
    if (es.info() != Eigen::Success) return false;
    const Eigen::MatrixXcd S = WH.adjoint() * es.eigenvectors().rightCols(d).cast<cd>();   // B x real T
    // S_-1 Psi + S_+1 conj(Psi) = Gamma S_0 with Psi = A + jB (real A, B):
    // (S_-1 + S_+1) A + j (S_-1 - S_+1) B = Gamma S_0, split into re / im
    const int rows = Mp - 2;
    const Eigen::MatrixXcd Sm = S.topRows(rows), S0 = S.middleRows(1, rows), Sp = S.bottomRows(rows);
    Eigen::MatrixXcd G = S0;
    for (int i = 0; i < rows; i++) G.row(i) *= (i - (K - 1)) / (PI * radius_wl);
    const Eigen::MatrixXcd P = Sm + Sp, Q = J * (Sm - Sp);
    Eigen::MatrixXd A(2 * rows, 2 * d), Y(2 * rows, d);
    A.topLeftCorner(rows, d) = P.real();
    A.topRightCorner(rows, d) = Q.real();
    A.bottomLeftCorner(rows, d) = P.imag();
    A.bottomRightCorner(rows, d) = Q.imag();
    Y.topRows(rows) = G.real();
    Y.bottomRows(rows) = G.imag();
    const Eigen::MatrixXd X = A.colPivHouseholderQr().solve(Y);
    if (!X.allFinite()) return false;
    const Eigen::MatrixXcd Psi = X.topRows(d).cast<cd>() + J * X.bottomRows(d).cast<cd>();
    Eigen::ComplexEigenSolver<Eigen::MatrixXcd> ep(Psi, false);
    if (ep.info() != Eigen::Success) return false;
    for (int k = 0; k < d; k++) {
        const cd mu = ep.eigenvalues()(k);
        if (!std::isfinite(mu.real()) || !std::isfinite(mu.imag()) || std::abs(mu) == 0.0) {
            out.clear();
            return false;
        }
        Estimate e;
        e.az_a = wrap360(std::arg(mu) * RAD2DEG);
        e.az_b = e.az_a;
        e.quality = std::abs(mu);
        e.u = std::min(e.quality, 1.0);
        e.el_deg = std::acos(e.u) * RAD2DEG;
        e.source = k;
        e.visible = e.quality <= 1.0 + 1e-9;
        out.push_back(e);
    }
    order_sources(out);
    return true;
}

}  // namespace edu_param
