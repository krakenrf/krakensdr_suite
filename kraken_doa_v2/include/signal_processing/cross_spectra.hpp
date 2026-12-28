#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

// The bearing spectrum's running covariances (bin_doa.cpp): per bin the sums
// of x_a conj(x_b) over blocks of every antenna's spectrum.
//
// Stored in chunks of CH bins, every row of a chunk side by side (a chunk of
// five antennas: 9 KB). As whole rows of nb bins, a power of two, the six
// arrays one loop walks lay at the same place of the L1 cache's ways and threw
// each other out: 1.3 - 1.5 times the time for the sums (i7-11800H, 12 ways;
// a Pi 4 has 2, a Pi 5 has 4).
// The sums are bigger than a cache keeps (5 antennas, 8192 bins: 819 KB; a
// Pi 4 has 1 MB for everything): up to BLOCKS spectra wait and are added in
// one pass over them, not one pass each.
// Tested against the plain sums by tools/cross_spectra_test.cpp.
class CrossSpectra {
public:
    static constexpr int CH = 64;
    static constexpr int BLOCKS = 4;

    void setup(int nb, int M) {
        nb_ = nb;
        M_ = M;
        chunks_ = (nb + CH - 1) / CH;
        waiting_ = 0;
        due_ = 1.0f;
        x_.assign(static_cast<size_t>(chunks_) * BLOCKS * 2 * M * CH, 0.0f);
        r_.assign(static_cast<size_t>(chunks_) * M * M * CH, 0.0f);
        pow_.assign(static_cast<size_t>(chunks_) * CH, 0.0f);
    }
    void release() {
        std::vector<float>().swap(x_);
        std::vector<float>().swap(r_);
        std::vector<float>().swap(pow_);
        nb_ = M_ = chunks_ = waiting_ = 0;
    }
    void clear() {
        waiting_ = 0;
        due_ = 1.0f;
        std::fill(r_.begin(), r_.end(), 0.0f);
        std::fill(pow_.begin(), pow_.end(), 0.0f);
    }
    // everything added so far times d (done with the next pass)
    void scale(float d) {
        if (waiting_) pass();
        due_ *= d;
    }

    // antenna a's spectrum of the next block from an FFT's output, DC-centred
    // (bin k = FFT bin k + nb / 2, mod nb; nb even)
    void load(int a, const float (*f)[2]) {
        const int half = nb_ / 2;
        for (int c = 0; c < chunks_; c++) {
            float* re = x_.data() + ((static_cast<size_t>(c) * BLOCKS + waiting_) * 2 * M_ + 2 * a) * CH;
            float* im = re + CH;
            const int k0 = c * CH, n = std::min(CH, nb_ - k0);
            if (k0 + n <= half || k0 >= half) {
                const float(*s)[2] = f + (k0 < half ? k0 + half : k0 - half);
                for (int k = 0; k < n; k++) { re[k] = s[k][0]; im[k] = s[k][1]; }
            } else {
                for (int k = 0; k < n; k++) {
                    const int j = k0 + k < half ? k0 + k + half : k0 + k - half;
                    re[k] = f[j][0];
                    im[k] = f[j][1];
                }
            }
        }
    }

    // the loaded block (every antenna) is one of the sums'. Each bin's snapshot
    // (its M antennas) is normalised to power wgt: the average then weighs
    // every block alike, however strong; the bin's own power goes to power()
    void add(float wgt) {
        wgt_[waiting_] = wgt;
        if (++waiting_ == BLOCKS) pass();
    }

    // the sums as M^2 whole rows of nb bins: the diagonals, then re / im of
    // each pair a < b
    void rows(std::vector<float>& out) {
        if (waiting_ || due_ != 1.0f) pass();
        out.resize(static_cast<size_t>(M_) * M_ * nb_);
        for (int c = 0; c < chunks_; c++) {
            const int k0 = c * CH, n = std::min(CH, nb_ - k0);
            for (int row = 0; row < M_ * M_; row++)
                std::copy_n(r_.data() + (static_cast<size_t>(c) * M_ * M_ + row) * CH, n,
                            out.data() + static_cast<size_t>(row) * nb_ + k0);
        }
    }
    void power(std::vector<float>& out) {
        if (waiting_ || due_ != 1.0f) pass();
        out.assign(pow_.begin(), pow_.begin() + nb_);
    }

private:
    // the waiting blocks into the sums, a chunk of bins at a time
    void pass() {
        const int M = M_;
        for (int c = 0; c < chunks_; c++) {
            float* __restrict r = r_.data() + static_cast<size_t>(c) * M * M * CH;
            float* __restrict pw = pow_.data() + static_cast<size_t>(c) * CH;
            if (due_ != 1.0f) {
                for (int i = 0; i < M * M * CH; i++) r[i] *= due_;
                for (int k = 0; k < CH; k++) pw[k] *= due_;
            }
            for (int w = 0; w < waiting_; w++)
                add_chunk(x_.data() + (static_cast<size_t>(c) * BLOCKS + w) * 2 * M * CH, r, pw, wgt_[w]);
        }
        waiting_ = 0;
        due_ = 1.0f;
    }

    void add_chunk(float* __restrict x, float* __restrict r, float* __restrict pw, float wgt) const {
        const int M = M_;
        float sc[CH] = {};
        for (int a = 0; a < M; a++) {
            const float *ra = x + 2 * a * CH, *ia = ra + CH;
            for (int k = 0; k < CH; k++) sc[k] += ra[k] * ra[k] + ia[k] * ia[k];
        }
        for (int k = 0; k < CH; k++) {
            pw[k] += wgt * sc[k];
            sc[k] = sc[k] > 0.0f ? std::sqrt(wgt / sc[k]) : 0.0f;
        }
        for (int a = 0; a < M; a++) {
            float *ra = x + 2 * a * CH, *ia = ra + CH;
            for (int k = 0; k < CH; k++) { ra[k] *= sc[k]; ia[k] *= sc[k]; }
        }
        int row = M;
        for (int a = 0; a < M; a++) {
            const float *ra = x + 2 * a * CH, *ia = ra + CH;
            float* p = r + a * CH;
            for (int k = 0; k < CH; k++) p[k] += ra[k] * ra[k] + ia[k] * ia[k];
            for (int b = a + 1; b < M; b++, row += 2) {
                const float *rb = x + 2 * b * CH, *ib = rb + CH;
                float *cr = r + row * CH, *ci = cr + CH;
                for (int k = 0; k < CH; k++) {
                    cr[k] += ra[k] * rb[k] + ia[k] * ib[k];
                    ci[k] += ia[k] * rb[k] - ra[k] * ib[k];
                }
            }
        }
    }

    int waiting_ = 0;            // blocks loaded, not in the sums yet
    float wgt_[BLOCKS] = {};     // their weights
    float due_ = 1.0f;           // a scale() the sums haven't had
    int nb_ = 0, M_ = 0, chunks_ = 0;
    std::vector<float> x_;     // [chunk][block][antenna][re, im][CH]: the waiting blocks
    std::vector<float> r_;     // [chunk][row][CH]
    std::vector<float> pow_;   // each bin's power (all antennas, not normalised)
};
