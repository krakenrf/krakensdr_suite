#pragma once
// Educational mode (EDU_DOA:, docs/dev/educational-doa.md): the classic DoA
// estimators next to MUSIC, from MUSIC's own covariance R, its Hermitian
// eigendecomposition R = V diag(lambda) V^H and its steering vectors.
//
//   Bartlett (delay-and-sum)  P(a) = a^H R a            = sum_i lambda_i |v_i^H a|^2
//   Capon / MVDR              P(a) = 1 / (a^H R^-1 a)   = 1 / sum_i |v_i^H a|^2 / lambda_i
//   MEM (Burg)                P(a) = 1 / |e1^H R^-1 a|^2 = 1 / |sum_i v_i[0] (v_i^H a) / lambda_i|^2
//
// e1 = the reference element ANT0 (element 0). R^-1 = V diag(1/lambda) V^H:
// the inverse comes from the eigendecomposition MUSIC already made, no second
// factorisation. Each eigenvalue is floored at EIG_FLOOR x trace (only a
// guard against rounding to <= 0: MUSIC's R is trace-normalised and carries
// a 1e-12 diagonal loading). The steering columns are MUSIC's (unit norm,
// every element the same modulus), so a's normalisation only scales each
// spectrum by a constant - the page normalises each to its own peak anyway.
#include <Eigen/Dense>
#include <vector>

namespace edu_doa {

constexpr double EIG_FLOOR = 1e-15;   // x trace(R): eigenvalue floor (MUSIC's own threshold)
constexpr double DYN_FLOOR = 1e-15;   // a denominator below this x its largest is floored (150 dB range)

// lambda: eigenvalues (any order), V: the matching eigenvectors as columns
// (M x M), S: steering vectors as columns (M x N). Writes N linear powers
// into each output. B is scratch (M x N), kept by the caller between frames.
void spectra(const Eigen::VectorXd& lambda, const Eigen::MatrixXcd& V, const Eigen::MatrixXcd& S,
             Eigen::MatrixXcd& B, Eigen::VectorXd& bartlett, Eigen::VectorXd& capon, Eigen::VectorXd& mem);

// The channels' phases, from the same R = V diag(lambda) V^H:
//   phase_deg[i]    arg R[i,0]: channel i against the reference element 0 (deg, -180..180; [0] = 0)
//   coherence[i]    |R[i,0]| / sqrt(R[i,i] R[0,0]) (0..1: 1 = one plane wave, ~0 = noise)
//   expected_deg[i] arg(a_i conj(a_0)) of the steering column a that MUSIC peaks at (its noise
//                   subspace: the M - signal_dim smallest eigenvalues; B = V^H S from spectra())
//                   - what a plane wave from MUSIC's bearing would give; NaN without one
void channel_phases(const Eigen::VectorXd& lambda, const Eigen::MatrixXcd& V, const Eigen::MatrixXcd& B,
                    const Eigen::MatrixXcd& S, int signal_dim, std::vector<float>& phase_deg,
                    std::vector<float>& coherence, std::vector<float>& expected_deg);

}  // namespace edu_doa
