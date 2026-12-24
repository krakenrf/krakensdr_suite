// Digital TV: the signalling bits (DVB-T TPS with its BCH parity made good, ISDB-T TMCC) as DBPSK symbols
#include "fuzz.hpp"
#include "dtv/ofdm.hpp"
using namespace sfn;
void fuzz_one(In& in) {
    static FuzzHost h;
    static auto dvbt = make_dvbt(h), isdbt = make_isdbt(h);
    const int kind = in.u8();
    const bool jp = kind & 1;
    OfdmStandard& s = *static_cast<OfdmEstimator&>(*(jp ? isdbt : dvbt)).std_;
    const auto modes = s.modes(0);
    const OfdmMode m = modes[in.u8() % modes.size()];
    if (kind & 2) s.reset_signalling();
    OfdmStandard::SigBurst b;
    float v = 1;
    auto put = [&](bool bit) {
        if (bit) v = -v;
        b.sig.push_back({kp::cf(v, 0)});
        b.ref.push_back(jp ? std::vector<kp::cf>{} : std::vector<kp::cf>{kp::cf(1, 0)});
        b.follows.push_back(b.sig.size() > 1);
    };
    put(false);
    while (in.left()) {
        const int k = in.u8();
        std::vector<uint8_t> f(jp ? 204 : 68, 0);   // f[1..]
        const uint32_t w = k & 1 ? 0xCA11 : 0x35EE;
        for (int i = 0; i < 16; i++) f[static_cast<size_t>(1 + i)] = w >> (15 - i) & 1;
        const auto d = in.bits(jp ? 101 : 37);
        std::copy(d.begin(), d.end(), f.begin() + (jp ? 20 : 17));
        if (jp) {
            for (size_t i = 110; i < 122; i++) f[i] = 1;
            if (k & 2) {   // the segments of the layers in use: 13 together
                int left = 13;
                for (int l = 0; l < 3; l++) {
                    const int n = l == 2 ? left : std::min(left, k >> (2 + 3 * l) & 7);
                    left -= n;
                    for (int i = 0; i < 4; i++) f[static_cast<size_t>(28 + 13 * l + 9 + i)] = (n ? n : 15) >> (3 - i) & 1;
                    f[static_cast<size_t>(28 + 13 * l)] = n == 0;
                }
                for (size_t i = 67; i < 107; i++) f[i] = 1;
            }
        } else {
            uint32_t r = 0;   // BCH (67, 53): x^14 + x^9 + x^8 + x^6 + x^5 + x^4 + x^2 + x + 1
            for (size_t i = 1; i <= 53; i++) {
                const bool fb = (r >> 13 & 1) ^ f[i];
                r = r << 1 & 0x3FFF;
                if (fb) r ^= 0x0377;
            }
            for (int i = 0; i < 14; i++) f[static_cast<size_t>(54 + i)] = r >> (13 - i) & 1;
        }
        for (size_t i = 1; i < f.size(); i++) put(f[i]);
        if (k & 0x80) b.follows.back() = 0;
        put(false);
    }
    s.signalling(m, b);
    for (const auto& [a, t] : s.info(m)) h.fact(a, t);
    for (const auto& n : s.take_news()) h.event(n, 0);
}
