#pragma once

// Small complex Hermitian matrices (m <= 8 antennas): eigen-decomposition by
// cyclic Jacobi rotations, and a linear solve.

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

namespace gnss {

// A (m x m, row-major, Hermitian) -> eigenvalues ascending in *lam, the
// eigenvectors as the COLUMNS of *V (V[i * m + k] = component i of vector k)
inline void herm_eig(const std::vector<std::complex<double>>& A0, int m, std::vector<double>* lam,
                     std::vector<std::complex<double>>* V) {
    using cd = std::complex<double>;
    std::vector<cd> A = A0;
    std::vector<cd>& U = *V;
    U.assign(static_cast<size_t>(m * m), 0.0);
    for (int i = 0; i < m; i++) U[static_cast<size_t>(i * m + i)] = 1;
    auto at = [&](std::vector<cd>& M, int r, int c) -> cd& { return M[static_cast<size_t>(r * m + c)]; };
    for (int sweep = 0; sweep < 60; sweep++) {
        double off = 0, dia = 0;
        for (int p = 0; p < m; p++) {
            dia += std::norm(at(A, p, p));
            for (int q = p + 1; q < m; q++) off += std::norm(at(A, p, q));
        }
        if (off <= 1e-26 * std::max(dia, 1e-300)) break;
        for (int p = 0; p < m; p++)
            for (int q = p + 1; q < m; q++) {
                const cd apq = at(A, p, q);
                const double a = std::abs(apq);
                if (a < 1e-300) continue;
                const double app = at(A, p, p).real(), aqq = at(A, q, q).real();
                // rotate so that A[p][q] = 0: phase first, then a real Jacobi rotation
                const cd ph = apq / a;
                const double tau = (aqq - app) / (2 * a);
                const double t = (tau >= 0 ? 1.0 : -1.0) / (std::fabs(tau) + std::sqrt(1 + tau * tau));
                const double c = 1 / std::sqrt(1 + t * t), s = t * c;
                // columns p, q of A and U:  [c, s ph; -s conj(ph), c] applied as G
                for (int k = 0; k < m; k++) {
                    const cd akp = at(A, k, p), akq = at(A, k, q);
                    at(A, k, p) = c * akp - s * std::conj(ph) * akq;
                    at(A, k, q) = s * ph * akp + c * akq;
                }
                for (int k = 0; k < m; k++) {
                    const cd apk = at(A, p, k), aqk = at(A, q, k);
                    at(A, p, k) = c * apk - s * ph * aqk;
                    at(A, q, k) = s * std::conj(ph) * apk + c * aqk;
                }
                for (int k = 0; k < m; k++) {
                    const cd ukp = at(U, k, p), ukq = at(U, k, q);
                    at(U, k, p) = c * ukp - s * std::conj(ph) * ukq;
                    at(U, k, q) = s * ph * ukp + c * ukq;
                }
            }
    }
    std::vector<int> idx(static_cast<size_t>(m));
    for (int i = 0; i < m; i++) idx[static_cast<size_t>(i)] = i;
    std::sort(idx.begin(), idx.end(), [&](int a, int b) { return at(A, a, a).real() < at(A, b, b).real(); });
    lam->resize(static_cast<size_t>(m));
    std::vector<cd> W(static_cast<size_t>(m * m));
    for (int k = 0; k < m; k++) {
        (*lam)[static_cast<size_t>(k)] = at(A, idx[static_cast<size_t>(k)], idx[static_cast<size_t>(k)]).real();
        for (int i = 0; i < m; i++) W[static_cast<size_t>(i * m + k)] = at(U, i, idx[static_cast<size_t>(k)]);
    }
    U = W;
}

// solves A x = b (m x m complex) by Gaussian elimination with pivoting
inline bool herm_solve(const std::vector<std::complex<double>>& A0, int m, const std::vector<std::complex<double>>& b0,
                       std::vector<std::complex<double>>* x) {
    using cd = std::complex<double>;
    std::vector<cd> A = A0, b = b0;
    for (int c = 0; c < m; c++) {
        int p = c;
        for (int r = c + 1; r < m; r++)
            if (std::abs(A[static_cast<size_t>(r * m + c)]) > std::abs(A[static_cast<size_t>(p * m + c)])) p = r;
        if (std::abs(A[static_cast<size_t>(p * m + c)]) < 1e-300) return false;
        if (p != c) {
            for (int j = 0; j < m; j++) std::swap(A[static_cast<size_t>(p * m + j)], A[static_cast<size_t>(c * m + j)]);
            std::swap(b[static_cast<size_t>(p)], b[static_cast<size_t>(c)]);
        }
        for (int r = c + 1; r < m; r++) {
            const cd f = A[static_cast<size_t>(r * m + c)] / A[static_cast<size_t>(c * m + c)];
            for (int j = c; j < m; j++) A[static_cast<size_t>(r * m + j)] -= f * A[static_cast<size_t>(c * m + j)];
            b[static_cast<size_t>(r)] -= f * b[static_cast<size_t>(c)];
        }
    }
    x->assign(static_cast<size_t>(m), 0.0);
    for (int r = m - 1; r >= 0; r--) {
        cd s = b[static_cast<size_t>(r)];
        for (int j = r + 1; j < m; j++) s -= A[static_cast<size_t>(r * m + j)] * (*x)[static_cast<size_t>(j)];
        (*x)[static_cast<size_t>(r)] = s / A[static_cast<size_t>(r * m + r)];
    }
    return true;
}

// the main eigenvector (unit) and its eigenvalue's share of the trace
inline double main_vec(const std::vector<std::complex<double>>& R, int m, std::vector<std::complex<double>>* u) {
    std::vector<double> lam;
    std::vector<std::complex<double>> V;
    herm_eig(R, m, &lam, &V);
    u->resize(static_cast<size_t>(m));
    for (int i = 0; i < m; i++) (*u)[static_cast<size_t>(i)] = V[static_cast<size_t>(i * m + m - 1)];
    double tr = 0;
    for (double l : lam) tr += std::max(0.0, l);
    return tr > 0 ? std::max(0.0, lam[static_cast<size_t>(m - 1)]) / tr : 0;
}

}  // namespace gnss
