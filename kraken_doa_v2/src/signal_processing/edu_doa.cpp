// Educational mode: Bartlett, Capon (MVDR) and MEM from MUSIC's covariance
// (edu_doa.hpp; docs/dev/educational-doa.md)
#include "signal_processing/edu_doa.hpp"

#include <algorithm>
#include <complex>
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

}  // namespace edu_doa
