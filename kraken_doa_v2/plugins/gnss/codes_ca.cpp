// C/A-family Gold codes (IS-GPS-200 3.3.2.3, Fig. 3-9, 6.3.6.1)

#include "codes_ca.hpp"

namespace gnss {

namespace {
namespace codes_ca_impl {

// stage k = bit k-1, so bit 9 = stage 10 = the output; feedback into stage 1
inline unsigned g1_step(unsigned r) { return ((r << 1) | (((r >> 2) ^ (r >> 9)) & 1u)) & 0x3FFu; }
inline unsigned g2_step(unsigned r) {
    return ((r << 1) | (((r >> 1) ^ (r >> 2) ^ (r >> 5) ^ (r >> 7) ^ (r >> 8) ^ (r >> 9)) & 1u)) & 0x3FFu;
}

// one period of G1 xor (G2 from state r2, delayed by d chips)
std::vector<int8_t> gold(unsigned r2_init, int d) {
    uint8_t g2[CA_FAMILY_CHIPS];
    unsigned r2 = r2_init;
    for (int i = 0; i < CA_FAMILY_CHIPS; i++) {
        g2[i] = static_cast<uint8_t>((r2 >> 9) & 1u);
        r2 = g2_step(r2);
    }
    std::vector<int8_t> out(CA_FAMILY_CHIPS);
    unsigned r1 = 0x3FF;
    for (int i = 0; i < CA_FAMILY_CHIPS; i++) {
        const unsigned c = ((r1 >> 9) & 1u) ^ g2[(i - d + CA_FAMILY_CHIPS) % CA_FAMILY_CHIPS];
        out[static_cast<size_t>(i)] = c ? -1 : 1;
        r1 = g1_step(r1);
    }
    return out;
}

}  // namespace codes_ca_impl
}  // namespace

std::vector<int8_t> ca_family_code_delay(int g2_delay) {
    if (g2_delay < 0 || g2_delay >= CA_FAMILY_CHIPS) return {};
    return codes_ca_impl::gold(0x3FF, g2_delay);
}

std::vector<int8_t> ca_family_code_init(unsigned g2_init) {
    if (g2_init == 0 || g2_init >= 1024u) return {};   // 0: G2 stuck at 0 = G1 alone
    return codes_ca_impl::gold(g2_init, 0);
}

int ca_family_first10(const std::vector<int8_t>& code) {
    if (code.size() < 10) return -1;
    int v = 0;
    for (size_t i = 0; i < 10; i++) v = (v << 1) | (code[i] < 0 ? 1 : 0);
    return v;
}

}  // namespace gnss
