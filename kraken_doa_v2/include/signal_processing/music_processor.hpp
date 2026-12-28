#pragma once
#include <vector>
#include <limits>
#include <array>
#include <atomic>
#include <complex>
#include <mutex>
#include <random>
#include <memory>
#include <chrono>
#include <deque>
#include <functional>
#include <thread>
#include <Eigen/Dense>
#include <Eigen/Eigenvalues>
#include "types.hpp"
#include "signal_processing/shared_decimator.hpp"
#include "config.hpp"

struct MUSICConfig {
    size_t snapshot_length = 256;           // Samples per snapshot
    size_t num_snapshots = 32;              // Number of snapshots for correlation matrix
    size_t overlap_samples = 64;            // Overlap between snapshots (for continuity)
    size_t min_snapshots = 16;              // Minimum snapshots before processing
};

class MUSICProcessor {
public:
    MUSICProcessor();
    ~MUSICProcessor();
    
    // Configuration
    void setConfig(const MUSICConfig& config);
    // Cap on snapshot_length x num_snapshots (samples per frame). Every buffer
    // scales with it in complex<double> - at the old 2048 x 128 maximum about
    // 200 MB per VFO - while an <=8-element covariance gains nothing from
    // 262k-sample frames. setConfig enforces it (num_snapshots gives way).
    static constexpr size_t MAX_FRAME_SAMPLES = 65536;
    static size_t accumulatorSamplesFor(const MUSICConfig& cfg);
    // The array offset the CURRENT (published) spectrum was rotated by - not
    // the live setting, which can change while the DoA is frozen (squelch)
    float getSpectrumArrayOffset() const;
    MUSICConfig getConfig() const;
    
    void setFrequencyWithOffset(float base_freq_hz, float offset_hz);
    float getEffectiveFrequency() const { std::lock_guard<std::mutex> l(config_mutex_); return current_frequency; }

    // Process pre-decimated complex IQ data with optimized accumulation.
    // The data is only READ (copied into the internal accumulator), so the
    // const& form is the real implementation; the rvalue overload just
    // delegates - neither copies the input.
    bool processDecimatedIQ(const SharedDecimator::MultiChannelDecimated& decimated_data);
    bool processDecimatedIQ(SharedDecimator::MultiChannelDecimated&& decimated_data);

    
    Eigen::VectorXd getPseudospectrum() const;

    // Get peak DoA angle in degrees [0, 360). Sub-grid accuracy via a 3-point
    // parabolic fit on the log-pseudospectrum around the maximum, so the
    // readout is finer than the angular grid resolution (~0.1deg-class at the
    // default 1deg grid). Returns -1 if no valid DoA available.
    float getPeakAngle() const;

    // Get peak DoA angle with confidence (peak-to-average ratio)
    // Returns interpolated angle in degrees [0, 360) and confidence (0.0-1.0)
    std::pair<float, float> getPeakAngleWithConfidence() const;

    // Get eigenvalue ratio for signal detection (squelch)
    // Returns λ1 / mean(λ2..λN) - high ratio indicates coherent signal present
    // Typical values: ~1 for noise only, >2-3 for weak signal, >10 for strong signal
    float getEigenvalueRatio() const;

    // Peak-held eigenvalue ratio: the maximum over the last EIGEN_PEAK_HOLD_MS.
    // A bursty transmission spikes the ratio for a fraction of a second - far
    // shorter than the UI status period - so the instantaneous readout misses
    // it; the held peak is what to set a squelch threshold against.
    float getEigenvalueRatioPeak() const;
    static constexpr int EIGEN_PEAK_HOLD_MS = 5000;

    // External publish hold: while set, frames are computed (ratio, frame
    // tap stay fresh) but never published. Used for the FFT method with
    // beamforming (a closed squelch freezes the displayed DoA) and for the
    // Digital squelch (the VFO's DoA comes from publishFromCovariance
    // instead). steer: held frames still say where a beam should point
    // (getSteering) - the beam's squelch and the decoder only hear what the
    // beam lets through: left on the last station, one from another
    // direction never opened it.
    void setPublishHold(bool hold, bool steer = false) {
        hold_steers_.store(steer, std::memory_order_relaxed);
        publish_hold_.store(hold, std::memory_order_relaxed);
    }

    // Digital squelch (talker_doa.cpp): MUSIC on a given covariance -
    // the samples the VFO's decoder confirmed - PUBLISHED as this
    // processor's result (pseudospectrum, peak, elevation for 3D arrays,
    // stamp), with the current array setup like spectrumFromCovariance.
    // false: R doesn't fit (element count changed) / no steering vectors.
    bool publishFromCovariance(const Eigen::MatrixXcd& R);

    // Where a beam should point: the last published peak, or the newer one of
    // a held frame that has a signal in it (setPublishHold). Degrees in the
    // array's own frame (no array offset); the elevation is a 3D array's,
    // else 0. false: nothing measured yet
    bool getSteering(float* azimuth, float* elevation) const;

    // Monotonic-per-frame stamp (system_clock ms) set whenever a NEW pseudospectrum
    // is published. Used by the DoA logger to dedup: the same frame is never logged
    // twice, and sub-frame logging intervals collapse to the real data rate.
    int64_t getResultStampMs() const { return result_stamp_ms_.load(std::memory_order_relaxed); }
    // True from a frequency change (centre retune or VFO move) until the next
    // published frame: the pseudospectrum still holds the OLD frequency's
    // bearing. Publishers of records (web mapper, DOA_value page, recorder)
    // skip it - they used to send the old bearing labelled with the new
    // frequency for the ~4 s retune hold.
    bool isResultStale() const { return result_stale_.load(std::memory_order_relaxed); }

    // Debug (DOA_DEBUG, doa_logger.hpp doa_display_held): the blocks given to
    // processDecimatedIQ from now on were taken while heimdall's noise source
    // was on (doa_is_calibrating). Set per block; only ever true with Debug
    // on - MUSIC is skipped then otherwise. Their frames are published (the
    // page's displays, the 8081 page) but marked (isResultNoise) and never go
    // to the frame tap (talker DoA). Each switch drops the accumulator and the
    // covariance average, so no frame mixes noise-source and antenna samples.
    void setNoiseInput(bool noise) { noise_input_req_.store(noise, std::memory_order_relaxed); }
    // True while the published frame came from noise-source blocks (only
    // possible with Debug on): what stores or sends bearings skips it, as it
    // skips a stale one.
    bool isResultNoise() const { return result_noise_.load(std::memory_order_relaxed); }

    // Talker DoA (talker_doa.hpp): called for every computed frame - published
    // or not - with that frame's OWN trace-normalised covariance (before the
    // temporal averaging, which would mix in earlier frames = other radios),
    // the VFO stream samples [a, b) it was computed from
    // (MultiChannelDecimated::stream_pos), the sample rate, the MUSIC
    // frequency and the eigenvalue ratio. Runs on the processing thread under
    // the processor's lock: copy and queue, nothing more. Empty = off.
    using FrameTap = std::function<void(const Eigen::MatrixXcd& R, uint64_t a, uint64_t b, float rate_hz,
                                        double freq_hz, float eig_ratio)>;
    void setFrameTap(FrameTap tap);

    // MUSIC on a given covariance with the current array setup (steering
    // vectors, source count, half-plane, array offset): the talker DoA runs
    // each radio's own frames through it. spec = a pseudospectrum like
    // getPseudospectrum(); peak / conf like getPeakAngleWithConfidence().
    // false: R doesn't fit the array (element count changed) or no steering
    // vectors yet. Leaves the processor's own results alone. sources > 0:
    // that many signals instead of the processor's setting (an SFN
    // transmitter's own covariance from a plugin, kp::Spatial, holds one)
    bool spectrumFromCovariance(const Eigen::MatrixXcd& R, Eigen::VectorXd* spec, float* peak_deg, float* conf,
                                int sources = 0) const;

    // Educational mode (doa_educational, EDU_DOA:; edu_doa.hpp,
    // docs/dev/educational-doa.md): while it is on, every PUBLISHED frame
    // (the live one and publishFromCovariance's) also gets Bartlett, Capon
    // and MEM from the same R, eigendecomposition and steering vectors as its
    // MUSIC, with the same output transforms (half-plane mask, array offset).
    // A held frame (setPublishHold) holds them with MUSIC. 3D custom arrays:
    // the 2D grid, then the maximum over elevation per azimuth - the
    // projection MUSIC's azimuth spectrum is. For the page only: every
    // operational consumer keeps reading the MUSIC pseudospectrum.
    struct EduSpectra {
        Eigen::VectorXd bartlett, capon, mem;   // linear, num_angles bins as getPseudospectrum()
        std::vector<float> eig;                 // the eigenvalues of R (trace-normalised), largest first
        int signal_dim = 0;                     // the signal-subspace dimension MUSIC used
        int est_sources = -1;                   // the automatic estimate (-1: the manual setting is used)
        float offset_deg = 0.0f;                // the array offset baked into the bins
        ArrayTopology topology = ArrayTopology::UCA;
        ULAOutputMode half = ULAOutputMode::BOTH;   // the half-plane mask in force
        bool is3d = false;
        // each channel against element 0 (edu_doa::channel_phases): measured phase (deg), coherence
        // (0..1), the phase a plane wave from MUSIC's peak would give (deg); M values each, or empty
        std::vector<float> phase_deg, coherence, expected_deg;
        // R as MUSIC used it (forward-backward, trace-normalised, averaged), M x M row-major
        std::vector<std::complex<float>> R;
        bool noise = false;                     // computed from noise-source samples (Debug / Educational)
        bool offsets = false;                   // R had the Educational offsets applied (setEduOffset)
        // part F (edu_param.hpp): parametric estimates, shown azimuths (the array offset added, the
        // half-plane setting applied) - method 1 ESPRIT, 2 Root-MUSIC (ULA), 3 UCA-ESPRIT; flags 1
        // visible (a real direction), 2 the ULA's mirror, 4 biased (UCA r > 0.3 lambda), 8 a grating alias
        struct Est { uint8_t method = 0, source = 0, flags = 0; float az = 0.0f, quality = 0.0f; };
        std::vector<Est> est;
        int smooth_L = 0;                       // ULA spatial smoothing in force (subarray size), 0 = none:
        Eigen::VectorXd music_s;                //   then Bartlett / Capon / MEM / this MUSIC are from Rs
    };
    // ULA spatial smoothing for the Educational estimators (EDU_SMOOTH:): subarray size L, 0 = off
    void setEduSmoothing(int L);
    int getEduSmoothing() const;
    // Educational mode's Simulation box (EDU_OFFSET:, docs/dev/educational-doa.md part E).
    // Phase errors and gain correction: R <- D R D^H after the averaging, D = diag(g_i e^{j phi_i}),
    // phi_i the user's phase errors (deg), g_i = 10^(-gain_db_i / 20) (heimdall's measured gains,
    // corrected). Frames are marked like noise-source frames (isResultNoise): the logger, map, mapper
    // skip them. Only while doa_educational is on.
    //
    // Simulated signal: nothing of the received signal is used - R is a random sample covariance of
    // `snr_db` C + I (complex Gaussian source and noise, as many snapshots as the frame had; Wishart by
    // the Bartlett decomposition), then the phase errors. With the steering vectors a_0 (the source at
    // bearing_deg, amplitude 1) and a_k (its multipath, amplitudes g_k = 10^(level/20) e^{j phase}):
    //     C = v v^H + sum_k |g_k|^2 (1 - rho_k^2) a_k a_k^H,   v = a_0 + sum_k rho_k g_k a_k
    // (rho_k: how much of path k is the direct signal, the rest is independent of it: 1 = a pure
    // echo, 0 = another transmitter)
    struct EduPath {
        double bearing_deg = 0.0, level_db = 0.0, phase_deg = 0.0, coherence = 1.0;   // rho 0..1
    };
    struct EduOffset {
        bool on = false;          // anything below is in effect (activate())
        double bearing_deg = std::numeric_limits<double>::quiet_NaN();   // the simulated source (shown bearing)
        std::vector<double> phase_deg, gain_db;   // per channel; missing = 0
        bool errors = true;       // phase_deg / gain_db are applied (false: kept only)
        bool simulated = false;   // the source at bearing_deg replaces the received signal
        double snr_db = 20.0;     // simulated: the direct path over the noise, per element
        std::vector<EduPath> paths;
        void activate();          // sets `on`
    };
    static constexpr size_t MAX_EDU_PATHS = 4;
    // A simulated source shows whatever the squelch says. Thread-safe (one atomic load)
    bool eduSimulated() const { return edu_simulated_.load(std::memory_order_relaxed); }
    void setEduOffset(const EduOffset& o);
    EduOffset getEduOffset() const;
    // false: mode off, no published frame with them yet, or MUSIC has none
    bool getEducational(EduSpectra* out) const;

    // 🎨 Bearing spectrum (bin_doa.hpp): the azimuth steering vectors this
    // processor's MUSIC uses - topology, radius / spacing / custom positions,
    // chirality (uca_angle_sign), the ✈ array calibration - built for freq_hz
    // (not the VFO's frequency), and what MUSIC does to its bearings after
    // the search: the half-plane mask and the array offset. A of M x
    // num_angles, unit-norm columns, column i = array-frame azimuth i x
    // resolution_deg; keep[i] = 0 where the half-plane setting cuts it. 3D
    // custom arrays: the horizon (XY) steering. Re-syncs the element count.
    // false: no valid steering (custom positions not set, a UCA under 3)
    struct AzimuthSteering {
        int M = 0, num_angles = 0;
        float resolution_deg = 1.0f, offset_deg = 0.0f;
        ArrayTopology topology = ArrayTopology::UCA;
        ULAOutputMode half = ULAOutputMode::BOTH;
        bool is3d = false, calibrated = false;
        Eigen::MatrixXcd A;
        std::vector<uint8_t> keep;
    };
    bool azimuthSteering(double freq_hz, AzimuthSteering* out);

    void setArrayTopology(ArrayTopology topology);
    ArrayTopology getArrayTopology() const;

    // The element positions the steering is built from, BEFORE the array
    // calibration (metres; x towards ANT0's angle 0, y 90 deg counter-
    // clockwise, z up) - what array_cal.hpp fits against and matches. false:
    // not calibratable (ULA, custom positions not set).
    bool nominalPositions(std::vector<double>* x, std::vector<double>* y, std::vector<double>* z) const;
    // the steering vectors carry the ✈ array calibration (array_cal::corrections)
    bool isCalibrationApplied() const;
    
    void setArrayRadius(float radius_mm);
    float getArrayRadius() const;
    
    void setElementSpacing(float spacing_mm);
    float getElementSpacing() const;

    void setFrequency(float freq_hz);

    // Angular grid: fixed at 1 degree / 360 bins. Sub-degree bearing accuracy
    // comes from the parabolic peak interpolation (see getPeakAngle()), not
    // from a finer grid, so the grid is not runtime-configurable.
    float getAngularResolution() const;
    int getNumAngles() const;

    // Number of expected signal sources (MUSIC signal-subspace dimension).
    // Clamped at compute time to [1, M-1] where M is the element count.
    void setNumSignalSources(int n);
    int getNumSignalSources() const;

    // ULA forward/backward output mode (resolves the linear-array front/back
    // ambiguity by truncating the pseudospectrum to one half-plane).
    void setULAOutputMode(ULAOutputMode mode);
    ULAOutputMode getULAOutputMode() const;
    // Same half-plane truncation for the CUSTOM topology (an upright patch
    // panel can't tell front from back either). Separate from the ULA setting
    // so a ULA's choice doesn't cut half off a 360-degree custom array.
    void setCustomOutputMode(ULAOutputMode mode);
    ULAOutputMode getCustomOutputMode() const;

    // Array offset, degrees CLOCKWISE seen from above (like the heading, and the
    // original krakensdr_doa): how far the array is turned on its mount, [0,360).
    // The angles are counter-clockwise, so it is subtracted from the reported DoA
    // (array_offset_deg_ / spectrum_offset_deg_ hold the negated, added value).
    void setArrayOffset(float degrees);
    float getArrayOffset() const;

    // Forward-backward averaging: R_fb = (R + J*conj(R)*J)/2. Doubles the
    // effective snapshot support and partially decorrelates coherent multipath.
    // Only valid for a centro-symmetric array, so it is applied at compute time
    // ONLY when topology == ULA (on a UCA, conjugating the covariance maps
    // arrivals to their antipodes and would create 180-degree ghosts).
    void setFBAveragingEnabled(bool enabled);
    bool isFBAveragingEnabled() const;

    // Temporal covariance smoothing across frames:
    //   R_avg = (1 - alpha) * R_avg + alpha * R_frame
    // alpha is the weight of the newest frame; 1.0 disables averaging.
    // The average is reset on frequency/config/topology changes.
    void setCovarianceAveragingAlpha(float alpha);
    float getCovarianceAveragingAlpha() const;

    // Automatic source-count estimation from the covariance eigenvalues.
    // When enabled, the signal-subspace dimension is estimated every frame and
    // the manual num_signal_sources value is ignored. An eigenvalue counts as
    // a source only when BOTH hold:
    //   1. it stands AUTO_SOURCES_THRESHOLD_DB above the running mean of the
    //      noise eigenvalues below it (separates it from the noise floor), AND
    //   2. it is within AUTO_SOURCES_REL_THRESHOLD_DB of the DOMINANT
    //      eigenvalue. Residual-calibration / dispersion / multipath leakage
    //      scatters a strong signal's power into secondary eigenvectors that
    //      scale with SIGNAL power - at high SNR they clear any noise-relative
    //      test, but they sit far below the dominant eigenvalue, which is what
    //      this criterion rejects.
    // The adopted count also has frame hysteresis (AUTO_SOURCES_STABLE_FRAMES)
    // so borderline eigenvalues can't flip it every update.
    // (Information criteria like MDL/AIC are deliberately NOT used: at N~8k
    // samples they flag the sub-dB gain/noise asymmetries of real tuners as
    // "sources" and saturate at M-1.)
    // getEstimatedNumSources() reports the latest adopted estimate (0 = no
    // source detected - the subspace still keeps one dimension; -1 = auto off
    // / no estimate yet).
    void setAutoNumSources(bool enabled);
    bool isAutoNumSources() const;
    int getEstimatedNumSources() const;

    // Custom array positions (for CUSTOM topology). The array is sized to the
    // DOA_NUM_ELEMENTS ceiling; the first getNumElements() entries are used.
    // count = how many leading entries were actually given; elements beyond it
    // (e.g. after the element count grows) get the UI's default - a 50 mm UCA
    // over the live element count - instead of sitting at the origin
    void setCustomPositions(const std::array<ElementPosition, DOA_NUM_ELEMENTS>& positions,
                            int count = DOA_NUM_ELEMENTS);
    std::array<ElementPosition, DOA_NUM_ELEMENTS> getCustomPositions() const;
    int getCustomPositionsCount() const;
    bool hasValidCustomPositions() const { std::lock_guard<std::mutex> l(config_mutex_); return custom_positions_valid_; }

    // Runtime element count M currently in use (follows the global
    // active_num_elements, itself synced from the server's packet header).
    int getNumElements() const { return num_elements_; }

    // 2D MUSIC support (elevation estimation for 3D arrays)
    // True while the azimuth x elevation search is in use: CUSTOM topology with
    // z spread. is_3d_array_ alone describes the saved custom positions and
    // stayed true after switching to UCA/ULA (the UI kept its elevation plot).
    bool is3DArray() const {
        std::lock_guard<std::mutex> l(config_mutex_);
        return current_topology == ArrayTopology::CUSTOM && is_3d_array_;
    }
    Eigen::VectorXd getElevationPseudospectrum() const;
    std::pair<int, int> getPeakAzimuthElevation() const;  // Returns (azimuth_deg, elevation_deg)
    int getNumElevationAngles() const { std::lock_guard<std::mutex> l(config_mutex_); return num_elevation_angles_; }

    // Elevation resolution control (0.5 to 5.0 degrees)
    void setElevationResolution(float resolution_degrees);
    float getElevationResolution() const { return elevation_resolution_; }

    void enable();
    void disable();
    bool isEnabled() const;
    
    size_t getBlocksProcessed() const;
    size_t getTotalSamplesProcessed() const;
    
    // Control methods
    void resetAccumulator();
    
    // Performance monitoring
    struct ProcessingStats {
        size_t blocks_processed = 0;
        size_t snapshots_processed = 0;
        double buffer_fill_ratio = 0.0;
        double last_processing_time_ms = 0.0;      // Last MUSIC algorithm execution time
        double avg_processing_time_ms = 0.0;       // Average processing time
        size_t timing_samples = 0;                 // Number of timing samples collected
    };
    
    ProcessingStats getStats() const;

private:
    // Drop everything accumulated so far (samples + pending snapshots) so the
    // next frame is built only from contiguous new samples. Caller holds
    // config_mutex_ (takes accumulator_.buffer_mutex itself).
    void clearAccumulatorLocked();
    // Input continuity tracking for processDecimatedIQ: a gap longer than
    // MAX_INPUT_GAP (MUSIC skipped while the squelch is closed, calibrating or
    // retuning; dropped packets) or a sample-rate change (bandwidth switch)
    // clears the accumulator, so a frame never mixes pre- and post-gap data.
    static constexpr std::chrono::milliseconds MAX_INPUT_GAP{200};
    // Narrow-bandwidth frame cap (extractFrame): a frame never
    // waits for more than this much signal, nor uses fewer snapshots than this
    static constexpr double MAX_FRAME_SECONDS = 1.0;
    static constexpr size_t MIN_NARROW_SNAPSHOTS = 4;
    // Talker DoA frame tap (see setFrameTap). acc_pos_ maps accumulator
    // samples (global_sample_index) to VFO stream positions: accumulator
    // sample g0 + i came from stream position pos + i.
    FrameTap frame_tap_;
    Eigen::MatrixXcd frame_R_;             // the frame's covariance before temporal averaging
    uint64_t frame_a_ = 0, frame_b_ = 0;   // its stream samples [a, b)
    struct PosSeg { size_t g0; uint64_t pos; size_t n; };
    std::deque<PosSeg> acc_pos_;           // guarded by accumulator_.buffer_mutex
    uint64_t streamPosOf(size_t g) const;  // caller holds accumulator_.buffer_mutex
    std::chrono::steady_clock::time_point last_input_time_{};
    float last_input_rate_hz_ = 0.0f;
    int last_input_bw_hz_ = 0;           // its bandwidth (a change at the same rate rebuilt the filters)
    float last_input_offset_hz_ = 0.0f;  // VFO offset the previous block was decimated with
    size_t eff_snapshot_len_ = 256;      // snapshot length of the current frame (<= configured)
    float spectrum_offset_deg_ = 0.0f;   // array offset baked into the current pseudospectrum
    // Configuration
    MUSICConfig config_;

    // Runtime element count M (2..DOA_NUM_ELEMENTS ceiling). Initialized from
    // active_num_elements in the constructor and re-synced at the start of
    // every processing pass (syncElementCount). Written only under
    // config_mutex_.
    int num_elements_ = DOA_DEFAULT_ELEMENTS;

    ArrayTopology current_topology;
    float array_radius_mm = 50.0f;
    float element_spacing_mm = 30.0f;
    float current_frequency = 100e6f;
    std::atomic<bool> processing_enabled{true};

    // Stamp (system_clock ms) of the most recently published pseudospectrum.
    // See getResultStampMs().
    std::atomic<int64_t> result_stamp_ms_{0};
    std::atomic<bool> result_stale_{false};   // see isResultStale()
    std::atomic<bool> result_noise_{false};   // see isResultNoise()
    std::atomic<bool> noise_input_req_{false};  // see setNoiseInput
    EduOffset edu_offset_;                       // see setEduOffset (config_mutex_)
    int edu_smooth_L_ = 0;                       // see setEduSmoothing (config_mutex_)
    Eigen::MatrixXcd edu_Bs_;                    // scratch: Vs^H SL (smoothing)
    void eduParametricLocked(int signal_dim, const Eigen::MatrixXcd& S);
    bool edu_offset_applied_ = false;            // this pass's R had it (config_mutex_)
    void applyEduOffsetLocked();
    std::atomic<bool> edu_simulated_{false};     // edu_offset_ is a simulated source (Educational mode on: the caller asks)
    std::mt19937 edu_rng_{0x4b72616b};
    bool eduSteeringLocked(double shown_deg, Eigen::VectorXcd& a) const;   // unit phasors at a shown bearing
    bool eduSourceLocked(Eigen::MatrixXcd& C) const;                       // C above
    bool simulateCovarianceLocked(int snapshots);                          // correlation_matrix_ <- the simulated R
    bool noise_input_ = false;                // ... as the processing pass applied it (under config_mutex_)

    // Serializes the processing path against config setters (which resize
    // steering_vectors/pseudospectrum) and against result getters reading
    // pseudospectrum from other threads. Public API boundary only — private
    // helpers assume the caller holds it.
    mutable std::mutex config_mutex_;

    // Angular grid (fixed: 1 degree, 360 bins; peak readout is interpolated)
    float angular_resolution_ = 1.0f;
    int num_angles_ = 360;

    // Expected number of signal sources (signal-subspace dimension). The noise
    // subspace used by MUSIC is (M - num_signal_sources_) dimensional.
    int num_signal_sources_ = 1;

    // ULA front/back output handling (applied only when topology == ULA)
    ULAOutputMode ula_output_mode_ = ULAOutputMode::BOTH;
    // CUSTOM front/back output handling (applied only when topology == CUSTOM)
    ULAOutputMode custom_output_mode_ = ULAOutputMode::BOTH;
    // The half-plane mode in force for the current topology (BOTH = no truncation)
    ULAOutputMode activeOutputMode() const;

    // Array orientation offset in degrees (rotates the reported spectrum/peak)
    float array_offset_deg_ = 0.0f;   // added to the reported angle (counter-clockwise)
    // Sub-grid part of the offset that the whole-bin spectrum rotation can't
    // represent (|x| <= resolution/2); added back to the interpolated peak.
    float offset_residual_deg_ = 0.0f;

    // Forward-backward averaging (applied only when topology == ULA)
    bool fb_averaging_enabled_ = false;

    // Temporal covariance smoothing (weight of the newest frame; 1.0 = off)
    float covariance_alpha_ = 1.0f;
    Eigen::MatrixXcd covariance_avg_;      // Running average of trace-normalized R
    bool covariance_avg_valid_ = false;

    // Automatic source-count estimation (eigenvalue-dominance threshold)
    bool auto_num_sources_ = false;
    std::atomic<int> estimated_num_sources_{-1};   // Latest adopted estimate (-1 = none)

    // Hysteresis state for the auto estimate (guarded by config_mutex_):
    // a raw per-frame estimate must repeat AUTO_SOURCES_STABLE_FRAMES times
    // before being adopted. -1 = no adopted value yet (first frame adopts).
    int auto_k_current_ = -1;
    int auto_k_candidate_ = -1;
    int auto_k_streak_ = 0;

    // Restart the hysteresis (call when the underlying statistics change:
    // retune, topology/config change, averaging change, auto toggled).
    void resetAutoSourceTracking() {
        auto_k_current_ = -1;
        auto_k_candidate_ = -1;
        auto_k_streak_ = 0;
    }

    float DOA_inter_elem_space = 0.5f;

    // Custom element positions (for CUSTOM topology)
    std::array<ElementPosition, DOA_NUM_ELEMENTS> custom_positions_;
    bool custom_positions_valid_ = false;
    int custom_positions_given_ = 0;  // leading entries set by the user (rest = defaults)

    // 2D MUSIC support (elevation estimation for 3D arrays)
    bool is_3d_array_ = false;                 // True when any Z coordinate != 0
    int num_elevation_angles_ = 181;           // -90 to +90 degrees at 1 degree resolution
    float elevation_resolution_ = 1.0f;        // Degrees per elevation step

    // 2D steering vectors: M x (num_azimuth * num_elevation)
    Eigen::MatrixXcd steering_vectors_2d_;
    bool steering_vectors_2d_valid_ = false;

    // Separate spectrums for 2D MUSIC
    Eigen::VectorXd azimuth_pseudospectrum_;    // Marginalized over elevation
    Eigen::VectorXd elevation_pseudospectrum_;  // Marginalized over azimuth

    // 2D peak detection results
    int peak_azimuth_ = 0;     // Azimuth peak index (0 to num_angles_-1)
    int peak_elevation_ = 90;  // Elevation peak index (0=nadir, 90=horizon, 180=zenith for 1 deg res)

    // Optimized circular buffer accumulator
    struct OptimizedAccumulator {
        std::vector<std::complex<float>> buffer;     // Circular, one contiguous stream per channel
        int channels = 0;
        std::complex<float>* channel(int ch) { return buffer.data() + static_cast<size_t>(ch) * buffer_size; }
        size_t write_index = 0;                      // Current write position
        size_t samples_available = 0;                // Available samples for processing
        size_t buffer_size_mask = 0;                 // Mask for fast modulo (size - 1)
        size_t buffer_size = 0;                      // Actual buffer size (power of 2)
        mutable std::mutex buffer_mutex;             // Thread safety (mutable: const getters lock it)
        size_t total_samples = 0;                    // Total processed samples
        size_t global_sample_index = 0;              // Global sample counter
        
        // Helper function to round up to next power of 2
        static size_t nextPowerOf2(size_t n) {
            if (n == 0) return 1;
            n--;
            n |= n >> 1;
            n |= n >> 2;
            n |= n >> 4;
            n |= n >> 8;
            n |= n >> 16;
            if (sizeof(size_t) == 8) {
                n |= n >> 32;
            }
            return n + 1;
        }
        
        void resize(size_t requested_size, int num_channels) {
            // Round up to next power of 2 for efficient masking
            buffer_size = nextPowerOf2(requested_size);
            buffer_size_mask = buffer_size - 1;
            channels = num_channels;
            buffer.assign(static_cast<size_t>(num_channels) * buffer_size, {0.0f, 0.0f});
            write_index = 0;
            samples_available = 0;
        }
    } accumulator_;

    
    // The current frame: `count` windows of `len` samples, `step` apart, the first at
    // buffer index `start` (extractFrame -> processFrame, under config_mutex_, which
    // everything that writes the buffer holds). count 0: none. `block` set: the
    // windows lie in that input block instead, from its first sample on (frameFromBlock)
    struct Frame {
        size_t count = 0, len = 0, step = 0, start = 0;
        const SharedDecimator::MultiChannelDecimated* block = nullptr;
    } frame_;
    // How a frame is cut from the stream at the current settings and rate
    struct FramePlan { size_t len = 0, step = 0, min_count = 0; };
    FramePlan planFrame() const;
    // The whole frame from this block alone, read in place. false: too short
    bool frameFromBlock(const SharedDecimator::MultiChannelDecimated& decimated_data);

    // Pre-allocated working matrices to avoid repeated allocations
    Eigen::MatrixXcd correlation_matrix_;            // Pre-allocated correlation matrix
    Eigen::MatrixXcd EH_S_working_;                  // Pre-allocated for noise subspace projection

    // Pre-allocated eigensolver to avoid repeated construction
    std::unique_ptr<Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd>> eigensolver_;
    bool eigensolver_initialized_ = false;
    
    // Steering vectors
    Eigen::MatrixXcd steering_vectors;
    bool steering_vectors_valid = false;
    
    // Output spectrum
    Eigen::VectorXd pseudospectrum;

    // Eigenvalue ratio for signal detection (computed during MUSIC processing)
    // λ1 / mean(λ2..λN) - high ratio indicates coherent signal
    std::atomic<float> eigenvalue_ratio_{1.0f};

    // Peak hold of the ratio (see getEigenvalueRatioPeak)
    std::atomic<float> eigenvalue_ratio_peak_{1.0f};
    std::atomic<int64_t> eigenvalue_peak_stamp_ms_{0};

    // Store a freshly computed ratio and maintain the held peak
    void storeEigenvalueRatio(float ratio);

    // Publish hold (see setPublishHold)
    std::atomic<bool> publish_hold_{false};
    std::atomic<bool> hold_steers_{false};
    // getSteering's (config_mutex_)
    bool steer_valid_ = false;
    float steer_az_ = 0.0f, steer_el_ = 0.0f;
    void steerFromPublishedLocked(bool use_2d);
    void steerFromHeldLocked(int signal_dimension, bool use_2d);

    // Educational mode (see getEducational; under config_mutex_)
    EduSpectra edu_;
    bool edu_valid_ = false;
    Eigen::MatrixXcd edu_B_;   // scratch: V^H S
    // after a published frame: compute the extras when the mode is on, drop them when off
    void updateEducationalLocked(const Eigen::VectorXd& lambda, const Eigen::MatrixXcd& V, int signal_dim,
                                 int est_sources, bool use_2d);

    // Whether the current frame updated the published pseudospectrum (false
    // while held). Written and read on the processing path under config_mutex_.
    bool frame_published_ = true;

    // Statistics and optimization
    mutable std::mutex stats_mutex_;
    ProcessingStats stats_;
    size_t stats_update_counter_ = 0;                // Reduce stats update frequency
    
    // Timing measurement
    mutable std::chrono::steady_clock::time_point last_timing_start_;
    void startTiming();
    void endTiming();
    
    // Re-sync num_elements_ with the global active_num_elements; when it
    // changed, resizes all per-element state and regenerates steering vectors.
    // Caller must hold config_mutex_.
    void syncElementCount();
    void detect3DArray();  // caller holds config_mutex_

    // Private methods - Optimized accumulation (read-only input)
    void addToAccumulator(const SharedDecimator::MultiChannelDecimated& decimated_data);
    bool extractFrame();
    
    // Private methods - Optimized MUSIC processing with timing
    void computeCorrelationMatrix();
    void computeMUSICSpectrumOptimized();
    bool processFrame();

    // Eigenvalue-dominance estimate of the source count from ascending
    // eigenvalues: grow the noise set from the smallest eigenvalue upward and
    // count everything > AUTO_SOURCES_THRESHOLD_DB above its running mean.
    int estimateNumSources(const Eigen::VectorXd& eigenvalues) const;

    // How far (dB) an eigenvalue must stand above the noise-eigenvalue mean to
    // count as a source. 6 dB ~= per-channel SNR of -2 dB with 5 elements -
    // weaker sources barely perturb the subspace and are better treated as
    // noise. Well above real-hardware eigenvalue spread (sub-dB).
    static constexpr float AUTO_SOURCES_THRESHOLD_DB = 6.0f;

    // How close (dB) an eigenvalue must be to the dominant one to count as a
    // source. Leakage from residual calibration error / band dispersion /
    // partially-decorrelated multipath typically rides 15-25 dB below the
    // signal; a genuine co-channel emitter worth resolving is closer than
    // this. Raise toward 15 to catch weaker second transmitters, lower toward
    // 10 if a dynamic multipath environment still over-counts.
    static constexpr float AUTO_SOURCES_REL_THRESHOLD_DB = 12.0f;

    // Consecutive frames a new estimate must persist before being adopted
    // (borderline eigenvalues otherwise flip the count frame to frame).
    static constexpr int AUTO_SOURCES_STABLE_FRAMES = 3;

    // Signal-subspace dimension for this frame (auto-estimated or the manual
    // expectation), clamped to [1, M-1]. Caller must have run eigensolver_.
    int resolveSignalDimension(int M);

    // Sub-grid peak refinement: 3-point parabolic fit on ln(pseudospectrum)
    // around max_idx with circular indexing. Returns the interpolated angle in
    // degrees [0, 360). Falls back to the grid angle at a masked-bin edge
    // (ULA half-plane zeros). Caller must hold config_mutex_.
    float interpolatePeakAngle(Eigen::Index max_idx, double max_val) const;
    // the same on any spectrum of num_angles_ bins (residual = sub-bin array offset)
    float interpolatePeakAngleOf(const Eigen::VectorXd& spec, Eigen::Index max_idx, double max_val,
                                 float residual) const;
    // peak-to-mean confidence (0..1) of a spectrum, as getPeakAngleWithConfidence()
    static float peakConfidenceOf(const Eigen::VectorXd& spec, double max_val);

    void updateSteeringVectors();
    bool buildAzimuthSteeringLocked(double freq_hz, Eigen::MatrixXcd& sv, bool* cal_applied, const char** err) const;

    // Apply ULA forward/backward truncation and array-offset rotation to the
    // final azimuth `pseudospectrum`. Caller must hold config_mutex_.
    void applyOutputTransforms();
    // the same transforms on any spectrum; *residual = the sub-bin part of
    // the offset (caller holds config_mutex_)
    void applyOutputTransformsTo(Eigen::VectorXd& spec, float* residual) const;

    // 2D MUSIC private methods
    void updateSteeringVectors2D();           // Compute 2D steering vectors for 3D array
    bool nominalPositionsLocked(double* x, double* y, double* z) const;   // caller holds config_mutex_
    uint64_t cal_gen_ = 0;                    // array_cal::generation() the steering was built with
    bool calibration_applied_ = false;
    void computeMUSICSpectrum2D();            // Compute 2D pseudospectrum
    void marginalizeSpectrums(const Eigen::VectorXd& spectrum_2d);  // Marginalize to 1D spectrums
    void initializeCustomPositionsToUCA();    // Initialize custom positions to UCA equivalent
    void fillDefaultCustomPositions();        // defaults for entries [given, num_elements_)
};