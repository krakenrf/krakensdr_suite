// UAT: ADS-B payloads and ground uplinks behind their Reed-Solomon code
#include "fuzz.hpp"
#include "uat/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    static Uat d(h);
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.3;
        d.now_ = h.t;
        if (kind & 1) {
            const int len = kind & 2 ? 34 : 18;
            auto v = in.bytes(static_cast<size_t>(len));
            uat::AdsbMsg m;
            if (uat::decode_adsb(v.data(), len, m)) uat::dump(m), d.on_adsb(m, h.t - 0.01, h.t, -10, 0);
        } else {
            auto v = in.bytes(432);
            uat::UplinkMsg m;
            if (uat::decode_uplink(v.data(), m)) d.on_uplink(m, h.t - 0.01, h.t, -10);
        }
        d.housekeeping();
    }
}
