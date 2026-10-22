// GLONASS L1OF ranging code and time mark (ICD GLONASS ed. 5.1 3.3.2.1, 3.3.2.2)

#include "codes_glo.hpp"

namespace gnss {

std::vector<int8_t> glo_l1of_code() {
    std::vector<int8_t> out(GLO_CODE_CHIPS);
    unsigned r = 0x1FF;   // stage k = bit k-1
    for (int i = 0; i < GLO_CODE_CHIPS; i++) {
        out[static_cast<size_t>(i)] = ((r >> 6) & 1u) ? -1 : 1;
        r = ((r << 1) | (((r >> 4) ^ (r >> 8)) & 1u)) & 0x1FFu;
    }
    return out;
}

std::vector<int8_t> glo_time_mark() {
    uint8_t a[GLO_TIME_MARK_SYMBOLS];
    for (int n = 0; n < GLO_TIME_MARK_SYMBOLS; n++) a[n] = n < 5 ? 1 : a[n - 3] ^ a[n - 5];
    std::vector<int8_t> out(GLO_TIME_MARK_SYMBOLS);
    for (int n = 0; n < GLO_TIME_MARK_SYMBOLS; n++) out[static_cast<size_t>(n)] = a[n] ? -1 : 1;
    return out;
}

std::vector<int8_t> glo_l1of_primary(int k, bool) {
    return k >= GLO_K_MIN && k <= GLO_K_MAX ? glo_l1of_code() : std::vector<int8_t>{};
}

bool codes_glo_selftest(std::string* why) {
    std::string sink;
    if (!why) why = &sink;
    const auto c = glo_l1of_code();
    // 3.3.2.1: "the first character in the group 111111100"
    static const char first9[] = "111111100";
    for (size_t i = 0; i < 9; i++)
        if ((c[i] < 0) != (first9[i] == '1')) {
            *why = "GLONASS code: first 9 chips are not the ICD's 111111100";
            return false;
        }
    int ones = 0;
    for (int8_t v : c) ones += v < 0;
    if (ones != 256) {
        *why = "GLONASS code: not a 511-chip m-sequence (" + std::to_string(ones) + " ones)";
        return false;
    }
    for (int k = 1; k < GLO_CODE_CHIPS; k++) {
        int s = 0;
        for (int i = 0; i < GLO_CODE_CHIPS; i++)
            s += c[static_cast<size_t>(i)] * c[static_cast<size_t>((i + k) % GLO_CODE_CHIPS)];
        if (s != -1) {
            *why = "GLONASS code: autocorrelation " + std::to_string(s) + " at lag " + std::to_string(k);
            return false;
        }
    }
    // 3.3.2.2, printed in the ICD
    static const char tm[] = "111110001101110101000010010110";
    const auto m = glo_time_mark();
    for (size_t i = 0; i < m.size(); i++)
        if ((m[i] < 0) != (tm[i] == '1')) {
            *why = "GLONASS time mark differs from the ICD's string at symbol " + std::to_string(i);
            return false;
        }
    *why = "GLONASS L1OF code first 9 chips 111111100, m-sequence (256 ones, autocorrelation -1), time mark = ICD";
    return true;
}

}  // namespace gnss
