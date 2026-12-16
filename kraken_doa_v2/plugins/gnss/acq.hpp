#pragma once

// Acquisition: the parallel code-phase search, for any signal (signals.hpp).
// Every code period T of the input (ns samples: 2400 for 1 ms - GPS, SBAS,
// QZSS C/A, GLONASS, NavIC, BeiDou B1I -, 9600 for Galileo E1's 4 ms, 24000
// for the 10 ms of B1C / L1C) is mixed to the search's centre (and once more
// to centre + 1 / 2T) and FFT'd; each coarse Doppler bin (1 / 2T apart: 500 Hz
// for 1 ms) = that spectrum shifted by whole bins, times the conjugate
// spectrum of the code, inverse FFT -> the correlation over one period at
// every code phase. Kc of those (a block, coherent) are summed with the phase
// steps of Kc fine bins 1 / (2 T Kc) apart (a small DFT across the periods -
// the cost grows with Kc, not Kc^2 as one long FFT per bin would); |.|^2 of K
// blocks summed (non-coherent). A signal with a data and a pilot component
// (Galileo E1-B / E1-C, B1C) is searched on both, their powers summed (their
// relative signs are unknown). The peak against the grid's mean is tested
// against the Gamma(K x components) false-alarm threshold. A block of 4-10
// periods (the deep search) gains 6-10 dB over one; a data bit edge inside a
// block costs that block part of its sum. A second search with the tracked
// signal's code phase masked out looks for another signal of the same PRN
// (spoofing: the genuine signal and a counterfeit one at once).

#include "gnss.hpp"
#include "kraken_fft.hpp"
#include "signals.hpp"

#include <complex>
#include <map>
#include <memory>
#include <vector>

namespace gnss {

constexpr int NS = 2400;      // samples per ms (a 1 ms code period)
constexpr int KC_MAX = 10;    // the longest coherent block, code periods

struct AcqResult {
    Sig sig = Sig::GPS_CA;
    int prn = 0;             // the code searched (GLONASS: the FDMA channel k)
    bool found = false;
    double code_start = 0;   // sample index (in the searched block, 0..ns) where a code period begins
    double freq = 0;         // carrier at baseband, Hz
    double metric = 0;       // peak / grid mean
    double thresh = 0;       // the detection threshold of this search
    double cn0 = 0;          // dB-Hz estimate
    double second_ratio = 0; // the peak / the highest peak elsewhere (cross-correlation / spoofing guard)
    double masked_cn0 = 0;   // a second-signal search (mask_code >= 0): the peak inside the mask - the
                             // tracked signal in the same block - as dB-Hz
    double row_ratio = 0;    // the peak's Doppler row's mean / the grid's mean: a narrowband line (a CW not
                             // notched yet) lifts whole rows, a signal one peak (~1 + metric / ns)
    double bin_hz = 0;       // the search's Doppler bins' spacing (500 Hz: a 1 ms code's single periods)
};

class Acquirer {
public:
    Acquirer();
    ~Acquirer();
    Acquirer(const Acquirer&) = delete;
    Acquirer& operator=(const Acquirer&) = delete;
    // K blocks of Kc code periods of x (K x Kc x ns samples, ns = the period
    // of signal s) for its code prn. Doppler bins every 1 / (2 T Kc) Hz over
    // f_center +- (span + 1 / 4T). mask_code >= 0: code phases within
    // +-mask_w samples of it (all Doppler bins) are left out - the search for
    // a second signal. sec: the secondary code's chips (+1 / -1) the periods carry -
    // period m of block k has chip (sec_c0 + k Kc + m) mod sec_len -, wiped before
    // the coherent sum (B1I D1's NH: the caller aligns x to the code epochs and the
    // blocks to the data bits, from the satellite's predicted time - Receiver)
    void search(Sig s, int prn, const cf* x, int K, double f_center, double span, AcqResult* r, double mask_code = -1,
                double mask_w = 3.5, int Kc = 1, const int8_t* sec = nullptr, int sec_len = 0, int sec_c0 = 0);
    // ... the same search in slices (search() = begin, advance to the end, finish): advance does
    // one piece - a block's spectra, one coarse Doppler bin of it, one coarse bin's rows of the
    // result's scan (the grid zeroed by the first block's, scanned by the last's) - at a time until stop()
    // says so (called after each; at least one piece per call) and returns true when all are
    // done; finish then gives search()'s result, bit for bit (the same sums in the same order).
    // x must stay as it is until then; sec is copied. One search at a time: begin starts over
    void begin(Sig s, int prn, const cf* x, int K, double f_center, double span, double mask_code = -1, double mask_w = 3.5,
               int Kc = 1, const int8_t* sec = nullptr, int sec_len = 0, int sec_c0 = 0);
    template <class Stop>
    bool advance(Stop stop) {
        while (piece()) {
            if (stop()) return false;
        }
        return true;
    }
    void finish(AcqResult* r);
    bool active() const { return sl_.on; }
    int pieces() const { return sl_.K * (2 * sl_.J + 2) + 2 * sl_.J + 1; }   // (a search's pieces in all)
    // false-alarm threshold (peak / mean) for K blocks over `cells` cells, probability pfa
    static double threshold(int K, double cells, double pfa);
    // the cost of a search in 2400-point FFTs (the acquisition budget's unit);
    // ns = the code period in samples, comps = the components searched
    static double cost(int K, double span, int Kc, int ns = NS, int comps = 1);
    // the components a search of signal s correlates (1 or 2)
    static int components(Sig s);

private:
    struct Plan {
        int n = 0;
        kfft_plan fwd = nullptr, inv = nullptr;
        kfft_complex *in = nullptr, *out = nullptr, *tmp = nullptr, *res = nullptr;
        ~Plan();
    };
    std::map<int, std::unique_ptr<Plan>> plans_;   // by period length
    std::vector<cf> X0_, X5_;               // the block's spectra per period (mixed to the centre / + 1 / 2T)
    std::vector<float> cre_, cim_;          // one coarse bin's period correlations, per period
    std::vector<float> sre_, sim_;          // a fine bin's coherent sum
    std::vector<float> grid_;
    // (signal, prn) -> conj(FFT(code)) per component, made on first use
    std::map<long long, std::vector<std::vector<cf>>> codef_;
    Plan& plan(int ns);
    // the search in progress (begin .. finish)
    struct Slice {
        bool on = false;
        Sig s{};
        int prn = 0, K = 0, Kc = 1, ns = 0, nc = 0, J = 0, nf = 1, nbt = 0, sec_c0 = 0;
        const cf* x = nullptr;
        double f_center = 0, mask_code = -1, mask_w = 3.5, hb = 0, h = 0, w0 = 0, w5 = 0;
        Plan* pl = nullptr;
        const std::vector<std::vector<cf>>* CC = nullptr;
        std::vector<int8_t> sec;
        std::vector<float> twr, twi;
        int k = 0, j = 0;   // the next piece: block k, its spectra (j = -J - 1) or coarse bin j; k = K: the
                            // result's second scan, coarse bin j's rows
        double sum = 0;     // the grid's scans: its sum, best (bj, bn) - the last block's pieces -, then the
        float best = -1, other = 0, masked = 0;   // best elsewhere / under the mask (finish)
        int bj = 0, bn = 0;
    } sl_;
    bool piece();   // the next piece; false: none left
    const std::vector<std::vector<cf>>& code_fft(Sig s, int prn, Plan& p);
};

}  // namespace gnss
