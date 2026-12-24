// 406 MHz beacons: messages behind their BCH codes
#include "fuzz.hpp"
#include "beacon406/cs406.hpp"
void fuzz_one(In& in) {
    const int k = in.u8();
    auto b = in.bits(k & 1 ? 144 : 112);
    b[24] = k & 1;
    const auto m = b406::parse(b, k & 2 ? -1 : k >> 2 & 3);
    if (m.has_pos) FuzzHost::num("latitude", m.lat, -90, 90), FuzzHost::num("longitude", m.lon, -180, 180);
    for (const auto& [a, v] : m.fields) FuzzHost::text("field", a), FuzzHost::text("field", v);
    for (const auto& s : {m.country_name, m.protocol, m.type, m.ident, m.pos_text, m.emergency, m.homing_text, m.hex15, m.map_kind})
        FuzzHost::text("message", s);
}
