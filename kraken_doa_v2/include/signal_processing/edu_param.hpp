#pragma once
// Educational mode (docs/dev/educational-doa.md): parametric DoA estimators
// and spatial smoothing on MUSIC's own covariance R (M x M Hermitian, trace-
// normalised; M <= 8). Pure functions: no globals, no I/O, no locks; Eigen
// temporaries of size M only (runs per DoA frame).
//
// AZIMUTH CONVENTION: every azimuth is in MUSIC's internal raw convention -
// the bin angle (degrees, [0, 360)) at which MUSIC's raw pseudospectrum
// (before applyOutputTransforms: no array offset, no half-plane mask) peaks
// for that source. That follows from the steering columns of
// MUSICProcessor::buildAzimuthSteeringLocked:
//   ULA  a_m(theta) = exp(-j 2 pi m s sin(theta)),  m = 0..M-1, s = spacing / wavelength
//        (facing forward element 0 is leftmost, element m a distance m d to its right = -90 deg): theta and 180 - theta give the
//        same column (the front / back mirror about the array axis)
//   UCA  a_m(theta) = exp(+j 2 pi r cos(theta - g_m)), g_m = uca_angle_sign() 2 pi m / M,
//        r = radius / wavelength (ANT0 on +x, elements wired clockwise: sign -1)
//
// The ULA's direction cosine u = sin(theta) is what the array measures: a
// rotation z = exp(-j 2 pi s u) between neighbouring elements. Each u gives two
// azimuths: az_a = asin(u) in the forward half-plane ([0, 90] U [270, 360),
// the half MUSIC's FORWARD output mode keeps) and az_b = 180 - asin(u) in the
// backward half ((90, 270); az_b == az_a at u = +-1).
//
// GRATING ALIASES (spacing_wl > 0.5): z only fixes u modulo 1 / s, so every
// u + k / s inside [-1, 1] is an equally valid direction - MUSIC's grid shows
// all of them as equal peaks. The functions report ALL of them: one Estimate
// per alias, same `source`, `alias` 0..n_alias-1 (alias 0 = the principal
// value u = -arg(z) / (2 pi s) when it is visible). spacing_wl <= 0.5 has
// exactly one alias; a noisy root with |u| > 1 (possible for s < 0.5) is
// reported once with visible = false and u clamped to +-1 (endfire).
#include <Eigen/Dense>
#include <vector>

namespace edu_param {

struct Estimate {
    double az_a = 0.0;      // deg [0, 360), internal convention. ULA: forward half; UCA: the azimuth
    double az_b = 0.0;      // deg. ULA: the mirror 180 - az_a (backward half); UCA: = az_a
    double u = 0.0;         // ULA: sin(az_a) (direction cosine along the array axis, clamped to +-1);
                            // UCA: |mu| = sin of the angle from zenith (1 = in the array plane)
    double el_deg = 0.0;    // UCA: elevation above the array plane, acos(min(|mu|, 1)) (deg); ULA: 0
    double quality = 0.0;   // |z| of the root / rotation eigenvalue; 1 = a perfect plane wave
                            //   ESPRIT: |z| of the eigenvalue of Psi (may be > 1)
                            //   Root-MUSIC: |z| of the root inside the unit circle (0..1]
                            //   UCA-ESPRIT: |mu| (1 = in the array plane; > 1 = noise / aliasing)
    int source = 0;         // 0..d-1, ordered by | quality - 1 | (most plane-wave-like first)
    int alias = 0;          // 0..n_alias-1 (spacing_wl > 0.5: grating aliases of this source)
    int n_alias = 1;
    bool visible = true;    // false: |u| > 1 before clamping (no real direction; az at endfire)
};

// ULA spatial smoothing (Shan, Wax & Kailath 1985; forward-backward: Pillai &
// Kwon 1989): the average of the K = M - L + 1 overlapping L x L subarray
// covariances R[k..k+L-1, k..k+L-1]; fb additionally averages with J conj(Rf) J
// (J = the exchange matrix). Decorrelates d coherent sources when L > d and
// K >= d (forward) or 2K >= d (forward-backward). 2 <= L <= M. Rs is L x L (not trace-renormalised:
// its trace equals the mean subarray trace). ULA only - a UCA has no shift
// invariance (its element-space smoothing would be meaningless).
bool spatial_smooth(const Eigen::MatrixXcd& R, int L, bool fb, Eigen::MatrixXcd& Rs);

// The steering columns for an L-element subarray of the ULA: the first L
// rows of MUSIC's own M x N ULA steering S (element 0 is the reference, the
// subarray steering is a shift-invariant prefix), each column renormalised to
// unit norm (MUSIC's columns have equal-modulus elements, so this is a
// uniform scale of sqrt(M / L): bins and peaks are unchanged). Bartlett /
// Capon / MEM / MUSIC on Rs with SL give the same azimuth convention.
bool ula_subarray_steering(const Eigen::MatrixXcd& S, int L, Eigen::MatrixXcd& SL);

// TLS-ESPRIT on a ULA (Roy & Kailath 1989; Van Trees, Optimum Array
// Processing, 9.3.4): Es = the eigenvectors of the d largest eigenvalues,
// E1 = rows 0..M-2, E2 = rows 1..M-1, the 2d x 2d matrix [E1 E2]^H [E1 E2],
// its d smallest eigenvectors [V12; V22], Psi = -V12 V22^-1; the eigenvalues
// of Psi are z_k = exp(-j 2 pi s u_k). R may be MUSIC's R or a smoothed Rs.
bool esprit_ula(const Eigen::MatrixXcd& R, int d, double spacing_wl, std::vector<Estimate>& out);

// Root-MUSIC on a ULA (Barabell 1983; Van Trees 9.3.3): C = En En^H (En = the
// M - d noise eigenvectors), D(z) = sum_k b_k z^k with b_k = sum of C's k-th
// diagonal (k = column - row), the 2M - 2 roots of z^(M-1) D(z) from the
// companion matrix; roots come in pairs z, 1 / conj(z): of the M - 1 inside
// (or on) the unit circle, the d nearest to it. false also when the
// polynomial's leading coefficient C[0][M-1] vanishes (degenerate subspace).
bool root_music_ula(const Eigen::MatrixXcd& R, int d, double spacing_wl, std::vector<Estimate>& out);

// Root-MUSIC on any planar array, by the Fourier series of the null spectrum (Ruebsamen & Gershman
// 2009, IEEE Trans. SP 57(2), "Fourier-domain root-MUSIC"): f(theta) = |En^H a(theta)|^2 has the
// period 2 pi, f = sum_k F_k z^k with z = e^(j theta), and for an array of radius r its terms vanish
// beyond k ~ 4 pi r / wavelength. The roots of that polynomial inside the unit circle nearest to it are
// the sources, arg z the azimuth. S = MUSIC's own steering over the whole circle (M x N, bin i at
// 360 i / N deg), so the geometry, chirality and array calibration are MUSIC's. Up to max_out roots,
// nearest the circle first (Estimate::quality = |z|; visible = false below 0.5: no plane wave). false:
// also for an array too large for ROOT_MAX_ORDER terms (radius over ~1.3 wavelengths).
constexpr int ROOT_MAX_ORDER = 32;
bool root_music_fourier(const Eigen::MatrixXcd& R, int d, const Eigen::MatrixXcd& S, int max_out,
                        std::vector<Estimate>& out);

// UCA-ESPRIT (Mathews & Zoltowski 1994, IEEE Trans. SP 42(9); Van Trees
// 9.3.5): the phase-mode beamspace of orders -K..K (K = (M - 1) / 2: M = 5
// gives K = 2, 5 modes), made real-valued (the centro-Hermitian structure
// b_-m = (-1)^m conj(b_m) of J_m), its d largest real eigenvectors, and the
// Bessel recurrence J_(m-1) + J_(m+1) = (2m / zeta) J_m solved for Psi in
//   S_-1 Psi + S_+1 conj(Psi) = Gamma S_0,  Gamma = diag(m / (pi r)), m = -(K-1)..K-1
// as a real least-squares problem; the eigenvalues of Psi are
// mu = sin(zenith angle) exp(j azimuth). Needs M >= 5 and d <= K - 1
// (M = 5..6: one source). radius_wl = radius / wavelength; angle_sign =
// uca_angle_sign() (element m at angle angle_sign 2 pi m / M). Uses the
// NOMINAL circle: MUSIC's array calibration (array_cal) is not applied.
// ACCURACY at M = 5 (simulated, 32 x 256 snapshots, 2026-12-21): five
// elements alias phase mode +-2 into -+3 (J_3 / J_2 grows with radius), a
// deterministic, azimuth-dependent bias. Noise-free worst azimuth bias:
// r = 0.2 wl 0.01 deg, 0.3 wl 0.06, 0.425 wl (lambda / 2 spacing) 0.9,
// 0.5 wl 5.4. Azimuth RMSE (random azimuths; MUSIC interpolated in brackets):
// r = 0.2 wl: 30 dB 0.01 (0.12), 10 dB 0.12 (0.13), 0 dB 0.39 (0.27);
// r = 0.425 wl: 0.59 at 30..0 dB (0.12-0.14). The elevation (from |mu|) is
// ill-conditioned for sources near the array plane: a horizon source reads
// 1-3 deg at r = 0.2 wl, 21 deg on average (up to 35) at 0.425 wl; above
// ~20 deg it is good at r = 0.2 wl. Show its azimuth for r <= ~0.3 wl.
bool esprit_uca(const Eigen::MatrixXcd& R, int d, double radius_wl, double angle_sign, std::vector<Estimate>& out);

}  // namespace edu_param
