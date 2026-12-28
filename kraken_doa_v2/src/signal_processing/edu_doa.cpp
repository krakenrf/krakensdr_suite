// Educational mode: Bartlett, Capon (MVDR) and MEM from MUSIC's covariance
// (edu_doa.hpp; docs/dev/educational-doa.md)
#include "signal_processing/edu_doa.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <vector>

namespace edu_doa {

void spectra(const Eigen::VectorXd& lambda, const Eigen::MatrixXcd& V, const Eigen::MatrixXcd& S,
             Eigen::MatrixXcd& B, Eigen::VectorXd& bartlett, Eigen::VectorXd& capon, Eigen::VectorXd& mem) {
    const Eigen::Index M = V.rows(), N = S.cols();
    bartlett.resize(N);
    capon.resize(N);
    mem.resize(N);
    if (M < 1 || V.cols() != M || lambda.size() != M || S.rows() != M || N < 1) {
        bartlett.setZero();
        capon.setZero();
        mem.setZero();
        return;
    }
    // eigenvalues floored (a guard: MUSIC's R is trace-normalised and loaded)
    const double floor_v = EIG_FLOOR * std::max(lambda.cwiseMax(0.0).sum(), 1e-300);
    std::vector<double> lam(static_cast<size_t>(M)), inv(static_cast<size_t>(M));
    std::vector<std::complex<double>> c(static_cast<size_t>(M));
    for (Eigen::Index i = 0; i < M; i++) {
        const double l = std::max(lambda(i), floor_v);
        lam[i] = l;
        inv[i] = 1.0 / l;
        c[i] = V(0, i) / l;   // e1^H v_i / lambda_i: row 0 of R^-1 = sum_i v_i[0] v_i^H / lambda_i
    }
    // B = V^H S: every steering vector in the eigenbasis (M x N)
    B.noalias() = V.adjoint() * S;
    double cmax = 0.0, mmax = 0.0;
    for (Eigen::Index j = 0; j < N; j++) {
        double b = 0.0, ic = 0.0;
        std::complex<double> m(0.0, 0.0);
        for (Eigen::Index i = 0; i < M; i++) {
            const std::complex<double> z = B(i, j);
            const double p = std::norm(z);
            b += lam[i] * p;
            ic += inv[i] * p;
            m += c[i] * z;
        }
        bartlett(j) = b;
        capon(j) = ic;            // a^H R^-1 a (inverted below)
        mem(j) = std::norm(m);    // |e1^H R^-1 a|^2 (inverted below)
        cmax = std::max(cmax, ic);
        mmax = std::max(mmax, mem(j));
    }
    // 1 / x with x floored at DYN_FLOOR of its largest (a null of the MEM
    // denominator would be an infinite peak)
    const double cf = std::max(cmax * DYN_FLOOR, 1e-300), mf = std::max(mmax * DYN_FLOOR, 1e-300);
    for (Eigen::Index j = 0; j < N; j++) {
        capon(j) = 1.0 / std::max(capon(j), cf);
        mem(j) = 1.0 / std::max(mem(j), mf);
    }
}

void channel_phases(const Eigen::VectorXd& lambda, const Eigen::MatrixXcd& V, const Eigen::MatrixXcd& B,
                    const Eigen::MatrixXcd& S, int signal_dim, std::vector<float>& phase_deg,
                    std::vector<float>& coherence, std::vector<float>& expected_deg) {
    const Eigen::Index M = V.rows();
    constexpr double RAD2DEG = 57.29577951308232;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    phase_deg.assign(static_cast<size_t>(std::max<Eigen::Index>(M, 0)), nan);
    coherence.assign(phase_deg.size(), nan);
    expected_deg.assign(phase_deg.size(), nan);
    if (M < 2 || V.cols() != M || lambda.size() != M) return;
    // column 0 and the diagonal of R
    std::vector<std::complex<double>> r0(static_cast<size_t>(M), {0.0, 0.0});
    std::vector<double> d(static_cast<size_t>(M), 0.0);
    for (Eigen::Index k = 0; k < M; k++) {
        const double l = std::max(lambda(k), 0.0);
        const std::complex<double> v0c = std::conj(V(0, k));
        for (Eigen::Index i = 0; i < M; i++) {
            r0[i] += l * V(i, k) * v0c;
            d[i] += l * std::norm(V(i, k));
        }
    }
    for (Eigen::Index i = 0; i < M; i++) {
        phase_deg[i] = i == 0 ? 0.0f : static_cast<float>(std::arg(r0[i]) * RAD2DEG);
        const double den = std::sqrt(std::max(d[i] * d[0], 0.0));
        coherence[i] = den > 0.0 ? static_cast<float>(std::min(1.0, std::abs(r0[i]) / den)) : nan;
    }
    // MUSIC's peak: the column with the least energy in the noise subspace
    const Eigen::Index N = S.cols();
    if (B.rows() != M || B.cols() != N || S.rows() != M || N < 1) return;
    const int dsig = std::clamp(signal_dim, 1, static_cast<int>(M) - 1);
    std::vector<Eigen::Index> order(static_cast<size_t>(M));
    for (Eigen::Index k = 0; k < M; k++) order[k] = k;
    std::sort(order.begin(), order.end(), [&](Eigen::Index a, Eigen::Index b) { return lambda(a) < lambda(b); });
    const size_t nn = static_cast<size_t>(M - dsig);
    Eigen::Index best = -1;
    double best_den = std::numeric_limits<double>::infinity();
    for (Eigen::Index j = 0; j < N; j++) {
        double den = 0.0;
        for (size_t q = 0; q < nn; q++) den += std::norm(B(order[q], j));
        if (den < best_den) { best_den = den; best = j; }
    }
    if (best < 0) return;
    const std::complex<double> a0c = std::conj(S(0, best));
    for (Eigen::Index i = 0; i < M; i++)
        expected_deg[i] = i == 0 ? 0.0f : static_cast<float>(std::arg(S(i, best) * a0c) * RAD2DEG);
}

}  // namespace edu_doa
