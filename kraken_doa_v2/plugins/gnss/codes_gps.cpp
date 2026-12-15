// GPS L1 C/A and SBAS L1 spreading codes (IS-GPS-200 3.3.2.3, Table 3-Ia;
// SBAS G2 delays from RTCA DO-229), registered with the code registry
// (signals.hpp)

#include "signals.hpp"

#include <array>

namespace gnss {

namespace {
namespace codes_gps_impl {

// G2 delay (chips) of each PRN: IS-GPS-200 Table 3-Ia (1..37), SBAS from
// RTCA DO-229 (120..158)
int g2_delay_gps(int prn) {
    static const short gps_d[37] = {5,   6,   7,   8,   17,  18,  139, 140, 141, 251, 252, 254, 255,
                                    256, 257, 258, 469, 470, 471, 472, 473, 474, 509, 512, 513, 514,
                                    515, 516, 859, 860, 861, 862, 863, 950, 947, 948, 950};
    return prn >= 1 && prn <= 37 ? gps_d[prn - 1] : -1;
}
int g2_delay_sbas(int prn) {
    static const short sbas_d[39] = {145, 175, 52,  21,  237, 235, 886, 657, 634, 762, 355, 1012, 176,
                                     603, 130, 359, 595, 68,  386, 797, 456, 499, 883, 307, 127,  211,
                                     121, 118, 163, 628, 853, 484, 289, 811, 202, 1021, 463, 568, 904};
    return prn >= 120 && prn <= 158 ? sbas_d[prn - 120] : -1;
}

std::vector<int8_t> gps_ca(int prn, bool) {
    const int d = g2_delay_gps(prn);
    return d < 0 ? std::vector<int8_t>{} : gps_ca_gold(d);
}
std::vector<int8_t> sbas_l1(int prn, bool) {
    const int d = g2_delay_sbas(prn);
    return d < 0 ? std::vector<int8_t>{} : gps_ca_gold(d);
}

const CodeReg reg_codes_gps(Sig::GPS_CA, gps_ca);
const CodeReg reg_codes_sbas(Sig::SBAS_L1, sbas_l1);

// the periodic correlation of two codes at lag k
int xcorr(const std::vector<int8_t>& a, const std::vector<int8_t>& b, int k) {
    int s = 0;
    const int n = static_cast<int>(a.size());
    for (int i = 0; i < n; i++) s += a[static_cast<size_t>(i)] * b[static_cast<size_t>((i + k) % n)];
    return s;
}

}  // namespace codes_gps_impl
}  // namespace

// G1 = 1 + x^3 + x^10, G2 = 1 + x^2 + x^3 + x^6 + x^8 + x^9 + x^10, both from
// all ones; the code = G1 xor G2 delayed by the PRN's G2 delay; logic 1 = -1
std::vector<int8_t> gps_ca_gold(int d) {
    std::array<uint8_t, CODE_LEN> g1{}, g2{};
    unsigned r1 = 0x3FF, r2 = 0x3FF;   // bit 9 = stage 10 (the output)
    for (int i = 0; i < CODE_LEN; i++) {
        g1[static_cast<size_t>(i)] = (r1 >> 9) & 1;
        g2[static_cast<size_t>(i)] = (r2 >> 9) & 1;
        const unsigned f1 = ((r1 >> 2) ^ (r1 >> 9)) & 1;
        const unsigned f2 = ((r2 >> 1) ^ (r2 >> 2) ^ (r2 >> 5) ^ (r2 >> 7) ^ (r2 >> 8) ^ (r2 >> 9)) & 1;
        r1 = ((r1 << 1) | f1) & 0x3FF;
        r2 = ((r2 << 1) | f2) & 0x3FF;
    }
    std::vector<int8_t> out(CODE_LEN);
    for (int i = 0; i < CODE_LEN; i++)
        out[static_cast<size_t>(i)] = (g1[static_cast<size_t>(i)] ^ g2[static_cast<size_t>((i - d + CODE_LEN) % CODE_LEN)]) ? -1 : 1;
    return out;
}

namespace {
namespace codes_gps_impl {

// IS-GPS-200 Table 3-Ia "first 10 chips" (octal, chip 1 = the MSB, 1 = logic
// 1) of PRN 1..37; SBAS: the Gold family's three-valued cross-correlation
// against GPS PRN 1 and its own autocorrelation sidelobes
bool selftest(std::string* why) {
    static const int first10[37] = {01440, 01620, 01710, 01744, 01133, 01455, 01131, 01454, 01626, 01504, 01642, 01750, 01764,
                                    01772, 01775, 01776, 01156, 01467, 01633, 01715, 01746, 01763, 01063, 01706, 01743, 01761,
                                    01770, 01774, 01127, 01453, 01625, 01712, 01745, 01713, 01134, 01456, 01713};
    for (int prn = 1; prn <= 37; prn++) {
        const auto c = primary_code(Sig::GPS_CA, prn);
        if (c.size() != CODE_LEN) {
            *why = "GPS PRN " + std::to_string(prn) + ": no code";
            return false;
        }
        int v = 0;
        for (int i = 0; i < 10; i++) v = (v << 1) | (c[static_cast<size_t>(i)] < 0 ? 1 : 0);
        if (v != first10[prn - 1]) {
            char b[96];
            snprintf(b, sizeof b, "GPS PRN %d: first 10 chips %04o, IS-GPS-200 says %04o", prn, v, first10[prn - 1]);
            *why = b;
            return false;
        }
    }
    const auto g1 = primary_code(Sig::GPS_CA, 1);
    for (int prn = 120; prn <= 158; prn++) {
        const auto s = primary_code(Sig::SBAS_L1, prn);
        if (s.size() != CODE_LEN) {
            *why = "SBAS PRN " + std::to_string(prn) + ": no code";
            return false;
        }
        for (int k = 0; k < CODE_LEN; k++) {
            const int x = xcorr(s, g1, k), a = k ? xcorr(s, s, k) : 63;
            if ((x != -65 && x != -1 && x != 63) || (a != -65 && a != -1 && a != 63)) {
                *why = "SBAS PRN " + std::to_string(prn) + ": not a code of the C/A Gold family";
                return false;
            }
        }
    }
    if (!primary_code(Sig::GPS_CA, 38).empty() || !primary_code(Sig::SBAS_L1, 119).empty()) {
        *why = "a code for a PRN outside the tables";
        return false;
    }
    *why = "GPS PRN 1-37 first chips = Table 3-Ia, SBAS 120-158 Gold-family correlations";
    return true;
}

const SelftestReg st_codes_gps("codes_gps", selftest);

}  // namespace codes_gps_impl
}  // namespace

}  // namespace gnss
