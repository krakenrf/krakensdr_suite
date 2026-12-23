#pragma once

#include <atomic>
#include <chrono>
#include <vector>
#include <complex>
#include <cstdint>

// Array Topology Enumeration
enum class ArrayTopology {
    UCA,     // Uniform Circular Array
    ULA,     // Uniform Linear Array
    CUSTOM   // Custom user-defined element positions
};

// ULA Forward/Backward Output Mode
// A uniform linear array has an inherent front/back (mirror) ambiguity about
// its axis: the response at angle theta equals the response at (180 - theta).
// (Also used for CUSTOM arrays whose elements all lie in one vertical plane
// facing forward, e.g. an upright patch panel - same mirror symmetry.)
// This selects which half-plane of the pseudospectrum is reported, resolving
// the ambiguity by truncating the spectrum to one side.
enum class ULAOutputMode {
    BOTH,      // Full ambiguous spectrum (mirror image kept) - default
    FORWARD,   // Forward half only  (within +/-90 deg of 0 deg)
    BACKWARD   // Backward half only (within +/-90 deg of 180 deg)
};

// Element Position for Custom Array Topology (coordinates in mm)
struct ElementPosition {
    float x_mm = 0.0f;  // X coordinate in mm
    float y_mm = 0.0f;  // Y coordinate in mm
    float z_mm = 0.0f;  // Z coordinate in mm (non-zero enables 2D MUSIC with elevation)
};

// Squelch method (per VFO), stored as an int: 0 = FFT, 3 = DIGITAL. 1 / 2
// were the eigenvalue methods (removed - too hard to set up; saved values
// and old commands map to FFT)
enum class SquelchMethod {
    FFT = 0,      // the FFT peak in the VFO's band vs a level (dB)
    DIGITAL = 3   // the VFO's digital decoder: open on valid frames, DoA from exactly their samples
};

// Per-Channel Information Structure
struct ChannelInfo {
    std::atomic<float> frequency_hz{100000000.0f};  // Default 100 MHz
    std::atomic<float> gain_db{49.6f};              // Default gain
    
    ChannelInfo() = default;
    ChannelInfo(const ChannelInfo& other) 
        : frequency_hz(other.frequency_hz.load()), gain_db(other.gain_db.load()) {}
    
    ChannelInfo& operator=(const ChannelInfo& other) {
        frequency_hz = other.frequency_hz.load();
        gain_db = other.gain_db.load();
        return *this;
    }
};

// FFT Work Item: owns its samples - the packet's own block, moved here once
// the decimation is done with it (sample_pool.hpp), not a copy
struct FFTWorkItem {
    uint32_t channel = 0;
    std::vector<std::complex<float>> data;
    std::chrono::steady_clock::time_point timestamp;
    double freq_hz = 0.0;   // the channel's frequency in the packet's header (0 = not given)
    uint64_t seq = 0;       // the packet's number (RawDataPacket::seq)

    FFTWorkItem() = default;
    FFTWorkItem(uint32_t ch, std::vector<std::complex<float>>&& x)
        : channel(ch), data(std::move(x)), timestamp(std::chrono::steady_clock::now()) {}
};

// Compressed Decimated FFT Structure (uint8 for 4x bandwidth reduction)
struct CompressedDecimatedFFT {
    std::vector<float> frequencies;      // Still float32 for accuracy
    std::vector<uint8_t> min_envelope;   // Compressed magnitude data
    std::vector<uint8_t> max_envelope;   // Compressed magnitude data
};
