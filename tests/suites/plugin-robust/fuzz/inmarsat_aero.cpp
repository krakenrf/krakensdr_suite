// Inmarsat Aero: signal units of the P, C, R and T channels behind their CRC, and ADS-C in ACARS text
#include "fuzz.hpp"
#include "inmarsat_aero/adsc.cpp"
#include "inmarsat_aero/aero_su.hpp"

void fuzz_one(In& in) {
    static FuzzHost h;
    static aero::SuDecoder d(h);
    while (in.left()) {
        const int kind = in.u8();
        h.t += 0.5;
        switch (kind % 5) {
            case 0: {   // a whole user data message: the first SU, then its followers
                auto su = in.bytes(12);
                d.p_su(su.data(), h.t - 0.4, h.t, kind % 7);
                for (int k = (kind >> 3) % 8; k > 0; k--) {
                    auto s2 = in.bytes(12);
                    if (kind & 0x40) s2[0] = static_cast<uint8_t>(0xC0 | k);
                    d.p_su(s2.data(), h.t - 0.4, h.t, k);
                }
                d.frame_done(6, 6);
                break;
            }
            case 1: d.c_su(in.bytes(12).data(), h.t - 0.4, h.t); break;
            case 2: d.r_su(in.bytes(19).data(), h.t - 0.4, h.t); break;
            case 3: {
                auto id = in.bytes(6);
                std::vector<std::vector<uint8_t>> v;
                std::vector<const uint8_t*> p;
                for (int k = 1 + (kind >> 3) % 31; k > 0; k--) v.push_back(in.bytes(12));
                for (const auto& s : v) p.push_back(s.data());
                d.t_burst(id.data(), p, h.t - 0.4, h.t);
                break;
            }
            default: {   // ADS-C: hex text with its CRC
                aero::AdscReport r;
                const auto v = in.rest(120);
                const std::string imi = "ADS", reg = ".N123AB";
                std::string crcd = imi + reg;
                for (uint8_t b : v) crcd += static_cast<char>(b);
                const uint16_t c = static_cast<uint16_t>(aero::arinc_crc(reinterpret_cast<const uint8_t*>(crcd.data()), crcd.size(), 0xFFFF) ^ 0xFFFF);
                std::string t = "/GS1ADDR." + imi + reg;
                char b[4];
                for (uint8_t x : v) snprintf(b, sizeof b, "%02X", x), t += b;
                snprintf(b, sizeof b, "%02X", c >> 8), t += b;
                snprintf(b, sizeof b, "%02X", c & 255), t += b;
                if (aero::adsc_decode(kind & 8 ? "B6" : "A6", t, r)) {
                    if (r.has_pos) FuzzHost::num("ADS-C latitude", r.lat, -90, 90), FuzzHost::num("ADS-C longitude", r.lon, -180, 180);
                    FuzzHost::text("ADS-C", r.summary), FuzzHost::text("ADS-C", r.info);
                }
            }
        }
    }
}
