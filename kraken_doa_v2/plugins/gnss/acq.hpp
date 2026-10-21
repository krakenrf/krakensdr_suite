#pragma once

// Acquisition: the parallel code-phase search. Every ms of the input is mixed
// to the search's centre (and once more to centre + 500 Hz) and FFT'd; each
// coarse Doppler bin (500 Hz apart) = that spectrum shifted by whole kHz,
// times the conjugate spectrum of the PRN's code, inverse FFT -> the 1 ms
// correlation at every code phase. Kc of those (a block, coherent) are summed
// with the phase steps of Kc fine bins 500 / Kc Hz apart (a small DFT across
// the ms - the cost grows with Kc, not Kc^2 as one long FFT per bin would);
// |.|^2 of K blocks summed (non-coherent). The peak against the grid's mean is
// tested against the Gamma(K) false-alarm threshold. A block of 4-10 ms (the
// deep search) gains 6-10 dB over 1 ms coherent; a data bit edge inside a
// block costs that block part of its sum. A second search with the tracked
// signal's code phase masked out looks for another signal of the same PRN
// (spoofing: the genuine signal and a counterfeit one at once).

#include "gnss.hpp"
#include "kraken_fft.hpp"

#include <complex>
#include <map>
#include <vector>

namespace gnss {

constexpr int NS = 2400;      // samples per ms = per code period
constexpr int KC_MAX = 10;    // the longest coherent block, ms

struct AcqResult {
    int prn = 0;
    bool found = false;
    double code_start = 0;   // sample index (in the searched block, 0..NS) where a code period begins
    double freq = 0;         // carrier at baseband, Hz
    double metric = 0;       // peak / grid mean
    double thresh = 0;       // the detection threshold of this search
    double cn0 = 0;          // dB-Hz estimate
    double second_ratio = 0; // the peak / the highest peak elsewhere (cross-correlation / spoofing guard)
};

class Acquirer {
public:
    Acquirer();
    ~Acquirer();
    Acquirer(const Acquirer&) = delete;
    Acquirer& operator=(const Acquirer&) = delete;
    // K blocks of Kc ms of x (K x Kc x NS samples). Doppler bins every 500 /
    // Kc Hz over f_center +- (span + 250). mask_code >= 0: code phases within
    // +-mask_w samples of it (all Doppler bins) are left out - the search for
    // a second signal
    void search(int prn, const cf* x, int K, double f_center, double span, AcqResult* r, double mask_code = -1,
                double mask_w = 3.5, int Kc = 1);
    // false-alarm threshold (peak / mean) for K blocks over `cells` cells, probability pfa
    static double threshold(int K, double cells, double pfa);
    // the cost of a search in 2400-point FFTs (the acquisition budget's unit)
    static double cost(int K, double span, int Kc);

private:
    kfft_plan fwd_ = nullptr, inv_ = nullptr;
    kfft_complex *in_ = nullptr, *out_ = nullptr, *tmp_ = nullptr, *res_ = nullptr;
    std::vector<cf> X0_, X5_;               // the block's spectra per ms (mixed to the centre / + 500 Hz)
    std::vector<float> cre_, cim_;          // one coarse bin's 1 ms correlations, per ms
    std::vector<float> sre_, sim_;          // a fine bin's coherent sum
    std::vector<float> grid_;
    std::map<int, std::vector<cf>> codef_;  // prn -> conj(FFT(code)), made on first use
    const std::vector<cf>& code_fft(int prn);
};

}  // namespace gnss
