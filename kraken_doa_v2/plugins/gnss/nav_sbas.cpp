// SBAS L1 / QZSS L1S messages (sbas.hpp): the codec, the navigation decoder
// (500 symbols / s = two 1 ms epochs each, the K = 7 code decoded as a stream,
// the 0x53 / 0x9A / 0xC6 preamble cycle, CRC-24Q, the message types), the GPS
// time it takes from the LNAV subframes, the self-tests

#include "fec.hpp"
#include "nav_lnav.hpp"
#include "navdec.hpp"
#include "sbas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <random>

namespace gnss {

namespace {
namespace nav_sbas_impl {

using namespace sbas;

std::string fmt2(const char* f, double a, double c) {
    char b[160];
    snprintf(b, sizeof b, f, a, c);
    return b;
}
// a longitude / latitude as 143.50°E / 0.12°S
std::string deg_ew(double lo, const char* f = "%.2f") { return fmt(f, std::fabs(lo)) + (lo >= 0 ? "°E" : "°W"); }
std::string deg_ns(double la, const char* f = "%.2f") { return fmt(f, std::fabs(la)) + (la >= 0 ? "°N" : "°S"); }

// a scaled field: the value / lsb rounded, clamped to the field (two's complement when signed)
void put_s(uint8_t* b, int p, int n, double v, double lsb) {
    const int64_t hi = (int64_t{1} << (n - 1)) - 1;
    const int64_t q = std::clamp<int64_t>(static_cast<int64_t>(std::llround(v / lsb)), -hi - 1, hi);
    bits_put(b, p, n, static_cast<uint64_t>(q));
}
void put_u(uint8_t* b, int p, int n, int64_t v) {
    const int64_t hi = (int64_t{1} << n) - 1;
    bits_put(b, p, n, static_cast<uint64_t>(std::clamp<int64_t>(v, 0, hi)));
}
double get_s(const uint8_t* b, int p, int n, double lsb) { return static_cast<double>(bits_s(b, p, n)) * lsb; }
int get_u(const uint8_t* b, int p, int n) { return static_cast<int>(bits_u(b, p, n)); }
void header(uint8_t* b, int mt) {
    std::memset(b, 0, MSG_BITS);
    put_u(b, 8, 6, mt);
}

constexpr double P2_11 = 1.0 / 2048, P2_31 = 1.0 / 2147483648.0, P2_39 = P2_31 / 256, P2_40 = P2_39 / 2, P2_30 = 2 * P2_31,
                 P2_50 = P2_40 / 1024;

// the long-term correction half at p (MT24 / 25)
void put_half(uint8_t* b, int p, const LongHalf& h) {
    put_u(b, p, 1, h.vcode);
    if (h.vcode == 0) {
        for (int k = 0; k < 2; k++) {
            const int q = p + 1 + 51 * k;
            put_u(b, q, 6, h.s[k].slot);
            put_u(b, q + 6, 8, h.s[k].iode);
            put_s(b, q + 14, 9, h.s[k].dx, 0.125);
            put_s(b, q + 23, 9, h.s[k].dy, 0.125);
            put_s(b, q + 32, 9, h.s[k].dz, 0.125);
            put_s(b, q + 41, 10, h.s[k].daf0, P2_31);
        }
        put_u(b, p + 103, 2, h.iodp);
    } else {
        put_u(b, p + 1, 6, h.s[0].slot);
        put_u(b, p + 7, 8, h.s[0].iode);
        put_s(b, p + 15, 11, h.s[0].dx, 0.125);
        put_s(b, p + 26, 11, h.s[0].dy, 0.125);
        put_s(b, p + 37, 11, h.s[0].dz, 0.125);
        put_s(b, p + 48, 11, h.s[0].daf0, P2_31);
        put_s(b, p + 59, 8, h.dvx, P2_11);
        put_s(b, p + 67, 8, h.dvy, P2_11);
        put_s(b, p + 75, 8, h.dvz, P2_11);
        put_s(b, p + 83, 8, h.daf1, P2_39);
        put_u(b, p + 91, 13, std::llround(h.t0 / 16));
        put_u(b, p + 104, 2, h.iodp);
    }
}
void get_half(const uint8_t* b, int p, LongHalf* h) {
    *h = LongHalf{};
    h->vcode = get_u(b, p, 1);
    if (h->vcode == 0) {
        for (int k = 0; k < 2; k++) {
            const int q = p + 1 + 51 * k;
            h->s[k].slot = get_u(b, q, 6);
            h->s[k].iode = get_u(b, q + 6, 8);
            h->s[k].dx = get_s(b, q + 14, 9, 0.125);
            h->s[k].dy = get_s(b, q + 23, 9, 0.125);
            h->s[k].dz = get_s(b, q + 32, 9, 0.125);
            h->s[k].daf0 = get_s(b, q + 41, 10, P2_31);
        }
        h->iodp = get_u(b, p + 103, 2);
    } else {
        h->s[0].slot = get_u(b, p + 1, 6);
        h->s[0].iode = get_u(b, p + 7, 8);
        h->s[0].dx = get_s(b, p + 15, 11, 0.125);
        h->s[0].dy = get_s(b, p + 26, 11, 0.125);
        h->s[0].dz = get_s(b, p + 37, 11, 0.125);
        h->s[0].daf0 = get_s(b, p + 48, 11, P2_31);
        h->dvx = get_s(b, p + 59, 8, P2_11);
        h->dvy = get_s(b, p + 67, 8, P2_11);
        h->dvz = get_s(b, p + 75, 8, P2_11);
        h->daf1 = get_s(b, p + 83, 8, P2_39);
        h->t0 = get_u(b, p + 91, 13) * 16.0;
        h->iodp = get_u(b, p + 104, 2);
    }
}

// ---- the IGP grid: RTKLIB 2.4.3 sbas.c igpband1 / igpband2 (BSD-2-Clause, (c) 2007-2020
// T. Takasu) = RTCA DO-229 Appendix A's bands: per band 8 (polar: 5) rows of IGPs, the
// row's fixed coordinate (longitude; polar bands: latitude), the other along it, and the
// mask bits it takes
const int16_t X1[] = {-75, -65, -55, -50, -45, -40, -35, -30, -25, -20, -15, -10, -5, 0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 65, 75, 85};
const int16_t X2[] = {-55, -50, -45, -40, -35, -30, -25, -20, -15, -10, -5, 0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55};
const int16_t X3[] = {-75, -65, -55, -50, -45, -40, -35, -30, -25, -20, -15, -10, -5, 0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 65, 75};
const int16_t X4[] = {-85, -75, -65, -55, -50, -45, -40, -35, -30, -25, -20, -15, -10, -5, 0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 65, 75};
const int16_t X5[] = {-180, -175, -170, -165, -160, -155, -150, -145, -140, -135, -130, -125, -120, -115, -110, -105, -100, -95,
                      -90,  -85,  -80,  -75,  -70,  -65,  -60,  -55,  -50,  -45,  -40,  -35,  -30,  -25,  -20,  -15,  -10,  -5,
                      0,    5,    10,   15,   20,   25,   30,   35,   40,   45,   50,   55,   60,   65,   70,   75,   80,   85,
                      90,   95,   100,  105,  110,  115,  120,  125,  130,  135,  140,  145,  150,  155,  160,  165,  170,  175};
const int16_t X6[] = {-180, -170, -160, -150, -140, -130, -120, -110, -100, -90, -80, -70, -60, -50, -40, -30, -20, -10,
                      0,    10,   20,   30,   40,   50,   60,   70,   80,   90,   100, 110, 120, 130, 140, 150, 160, 170};
const int16_t X7[] = {-180, -150, -120, -90, -60, -30, 0, 30, 60, 90, 120, 150};
const int16_t X8[] = {-170, -140, -110, -80, -50, -20, 10, 40, 70, 100, 130, 160};
struct IgpRow {
    int16_t x;
    const int16_t* y;
    int16_t bits, bite;
};
const IgpRow BAND1[9][8] = {
    {{-180, X1, 1, 28}, {-175, X2, 29, 51}, {-170, X3, 52, 78}, {-165, X2, 79, 101}, {-160, X3, 102, 128}, {-155, X2, 129, 151}, {-150, X3, 152, 178}, {-145, X2, 179, 201}},
    {{-140, X4, 1, 28}, {-135, X2, 29, 51}, {-130, X3, 52, 78}, {-125, X2, 79, 101}, {-120, X3, 102, 128}, {-115, X2, 129, 151}, {-110, X3, 152, 178}, {-105, X2, 179, 201}},
    {{-100, X3, 1, 27}, {-95, X2, 28, 50}, {-90, X1, 51, 78}, {-85, X2, 79, 101}, {-80, X3, 102, 128}, {-75, X2, 129, 151}, {-70, X3, 152, 178}, {-65, X2, 179, 201}},
    {{-60, X3, 1, 27}, {-55, X2, 28, 50}, {-50, X4, 51, 78}, {-45, X2, 79, 101}, {-40, X3, 102, 128}, {-35, X2, 129, 151}, {-30, X3, 152, 178}, {-25, X2, 179, 201}},
    {{-20, X3, 1, 27}, {-15, X2, 28, 50}, {-10, X3, 51, 77}, {-5, X2, 78, 100}, {0, X1, 101, 128}, {5, X2, 129, 151}, {10, X3, 152, 178}, {15, X2, 179, 201}},
    {{20, X3, 1, 27}, {25, X2, 28, 50}, {30, X3, 51, 77}, {35, X2, 78, 100}, {40, X4, 101, 128}, {45, X2, 129, 151}, {50, X3, 152, 178}, {55, X2, 179, 201}},
    {{60, X3, 1, 27}, {65, X2, 28, 50}, {70, X3, 51, 77}, {75, X2, 78, 100}, {80, X3, 101, 127}, {85, X2, 128, 150}, {90, X1, 151, 178}, {95, X2, 179, 201}},
    {{100, X3, 1, 27}, {105, X2, 28, 50}, {110, X3, 51, 77}, {115, X2, 78, 100}, {120, X3, 101, 127}, {125, X2, 128, 150}, {130, X4, 151, 178}, {135, X2, 179, 201}},
    {{140, X3, 1, 27}, {145, X2, 28, 50}, {150, X3, 51, 77}, {155, X2, 78, 100}, {160, X3, 101, 127}, {165, X2, 128, 150}, {170, X3, 151, 177}, {175, X2, 178, 200}},
};
const IgpRow BAND2[2][5] = {
    {{60, X5, 1, 72}, {65, X6, 73, 108}, {70, X6, 109, 144}, {75, X6, 145, 180}, {85, X7, 181, 192}},
    {{-60, X5, 1, 72}, {-65, X6, 73, 108}, {-70, X6, 109, 144}, {-75, X6, 145, 180}, {-85, X8, 181, 192}},
};

// UDREI / GIVEI -> variance (m^2): DO-229 Tables A-6 / A-17 (RTKLIB varfcorr / varicorr)
constexpr double UDRE_VAR[14] = {0.052, 0.0924, 0.1444, 0.283, 0.4678, 0.8315, 1.2992, 1.8709, 2.5465, 3.326, 5.1968, 20.7870, 230.9661, 2078.695};
constexpr double GIVE_VAR[15] = {0.0084, 0.0333, 0.0749, 0.1331, 0.2079, 0.2994, 0.4075, 0.5322, 0.6735, 0.8315, 1.1974, 1.8709, 3.326, 20.787, 187.0826};

// the PRN allocations (the research's 5.6, GPS.gov Jan 2026)
const PrnInfo PRNS[] = {
    {120, "ASECNA", NAN},        {121, "EGNOS", -5.0},        {122, "SouthPAN", 143.5},     {123, "EGNOS", 31.5},
    {124, "SouthPAN", 178.0},    {125, "SDCM", -16.0},        {127, "GAGAN", 55.0},         {128, "GAGAN", 83.0},
    {129, "MSAS (QZS-6)", 90.5}, {130, "BDSBAS", 140.0},      {131, "WAAS", -117.0},        {132, "GAGAN", 93.5},
    {133, "WAAS", -129.0},       {134, "KASS", 91.5},         {135, "WAAS", -125.0},        {136, "EGNOS", 5.0},
    {137, "MSAS (QZS-3)", 127.0}, {138, "WAAS", -117.0},      {139, "MSAS (QZS-7)", -175.5}, {140, "SDCM", 95.0},
    {141, "SDCM", 167.0},        {142, "KASS", 116.0},        {143, "BDSBAS", 110.5},       {144, "BDSBAS", 80.0},
    {145, "Pak-SBAS", 38.2},     {147, "ASECNA", NAN},        {148, "A-SBAS", -24.8},       {150, "EGNOS", 13.0},
    {158, "UK SBAS", -53.9},
};

// the LNAV-type URA table (m): MT9's URA index uses it
constexpr double URA_M[16] = {2.4, 3.4, 4.85, 6.85, 9.65, 13.65, 24, 48, 96, 192, 384, 768, 1536, 3072, 6144, 0};

}  // namespace nav_sbas_impl
}  // namespace

namespace sbas {

void frame(uint8_t* b, int pre) {
    bits_put(b, 0, 8, SBAS_PREAMBLE[((pre % 3) + 3) % 3]);
    sbas_msg_put_crc(b);
}
int msg_type(const uint8_t* b) { return static_cast<int>(bits_u(b, 8, 6)); }
void encode_null(uint8_t* b, int mt) { nav_sbas_impl::header(b, mt); }

void encode(const MaskMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 1);
    for (int p : m.pos)
        if (p >= 1 && p <= 210) b[13 + p] = 1;
    put_u(b, 224, 2, m.iodp);
}
void decode(const uint8_t* b, MaskMsg* m) {
    using namespace nav_sbas_impl;
    m->pos.clear();
    for (int i = 1; i <= 210; i++)
        if (b[13 + i]) m->pos.push_back(i);
    m->iodp = get_u(b, 224, 2);
}
void encode(const FastMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, m.type);
    put_u(b, 14, 2, m.iodf);
    put_u(b, 16, 2, m.iodp);
    for (int i = 0; i < 13; i++) {
        put_s(b, 18 + 12 * i, 12, m.prc[i], 0.125);
        put_u(b, 174 + 4 * i, 4, m.udrei[i]);
    }
}
void decode(const uint8_t* b, FastMsg* m) {
    using namespace nav_sbas_impl;
    m->type = msg_type(b);
    m->iodf = get_u(b, 14, 2);
    m->iodp = get_u(b, 16, 2);
    for (int i = 0; i < 13; i++) {
        m->prc[i] = get_s(b, 18 + 12 * i, 12, 0.125);
        m->udrei[i] = get_u(b, 174 + 4 * i, 4);
    }
}
void encode(const IntegMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 6);
    for (int j = 0; j < 4; j++) put_u(b, 14 + 2 * j, 2, m.iodf[j]);
    for (int i = 0; i < MAX_SLOTS; i++) put_u(b, 22 + 4 * i, 4, m.udrei[i]);
}
void decode(const uint8_t* b, IntegMsg* m) {
    using namespace nav_sbas_impl;
    for (int j = 0; j < 4; j++) m->iodf[j] = get_u(b, 14 + 2 * j, 2);
    for (int i = 0; i < MAX_SLOTS; i++) m->udrei[i] = get_u(b, 22 + 4 * i, 4);
}
void encode(const DegrMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 7);
    put_u(b, 14, 4, m.t_lat);
    put_u(b, 18, 2, m.iodp);
    for (int i = 0; i < MAX_SLOTS; i++) put_u(b, 22 + 4 * i, 4, m.ai[i]);
}
void decode(const uint8_t* b, DegrMsg* m) {
    using namespace nav_sbas_impl;
    m->t_lat = get_u(b, 14, 4);
    m->iodp = get_u(b, 18, 2);
    for (int i = 0; i < MAX_SLOTS; i++) m->ai[i] = get_u(b, 22 + 4 * i, 4);
}
void encode(const GeoNav& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 9);
    put_u(b, 14, 8, m.iodn);
    put_u(b, 22, 13, std::llround(m.t0 / 16));
    put_u(b, 35, 4, m.ura);
    put_s(b, 39, 30, m.x, 0.08);
    put_s(b, 69, 30, m.y, 0.08);
    put_s(b, 99, 25, m.z, 0.4);
    put_s(b, 124, 17, m.vx, 0.000625);
    put_s(b, 141, 17, m.vy, 0.000625);
    put_s(b, 158, 18, m.vz, 0.004);
    put_s(b, 176, 10, m.ax, 0.0000125);
    put_s(b, 186, 10, m.ay, 0.0000125);
    put_s(b, 196, 10, m.az, 0.0000625);
    put_s(b, 206, 12, m.af0, P2_31);
    put_s(b, 218, 8, m.af1, P2_40);
}
void decode(const uint8_t* b, GeoNav* m) {
    using namespace nav_sbas_impl;
    m->iodn = get_u(b, 14, 8);
    m->t0 = get_u(b, 22, 13) * 16.0;
    m->ura = get_u(b, 35, 4);
    m->x = get_s(b, 39, 30, 0.08);
    m->y = get_s(b, 69, 30, 0.08);
    m->z = get_s(b, 99, 25, 0.4);
    m->vx = get_s(b, 124, 17, 0.000625);
    m->vy = get_s(b, 141, 17, 0.000625);
    m->vz = get_s(b, 158, 18, 0.004);
    m->ax = get_s(b, 176, 10, 0.0000125);
    m->ay = get_s(b, 186, 10, 0.0000125);
    m->az = get_s(b, 196, 10, 0.0000625);
    m->af0 = get_s(b, 206, 12, P2_31);
    m->af1 = get_s(b, 218, 8, P2_40);
}
void encode(const UtcMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 12);
    put_s(b, 14, 24, m.A1, P2_50);
    put_s(b, 38, 32, m.A0, P2_30);
    put_u(b, 70, 8, std::llround(m.tot / 4096));
    put_u(b, 78, 8, m.wnt & 0xFF);
    put_s(b, 86, 8, m.dtls, 1);
    put_u(b, 94, 8, m.wnlsf & 0xFF);
    put_u(b, 102, 8, m.dn);
    put_s(b, 110, 8, m.dtlsf, 1);
    put_u(b, 118, 3, m.utc_id);
    put_u(b, 121, 20, m.tow);
    put_u(b, 141, 10, m.wn & 0x3FF);
    put_u(b, 151, 1, m.glo_ind);
}
void decode(const uint8_t* b, UtcMsg* m) {
    using namespace nav_sbas_impl;
    m->A1 = get_s(b, 14, 24, P2_50);
    m->A0 = get_s(b, 38, 32, P2_30);
    m->tot = get_u(b, 70, 8) * 4096.0;
    m->wnt = get_u(b, 78, 8);
    m->dtls = static_cast<int>(bits_s(b, 86, 8));
    m->wnlsf = get_u(b, 94, 8);
    m->dn = get_u(b, 102, 8);
    m->dtlsf = static_cast<int>(bits_s(b, 110, 8));
    m->utc_id = get_u(b, 118, 3);
    m->tow = get_u(b, 121, 20);
    m->wn = get_u(b, 141, 10);
    m->glo_ind = get_u(b, 151, 1);
}
void encode(const AlmMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 17);
    for (int i = 0; i < 3; i++) {
        const int p = 14 + 67 * i;
        const GeoAlm& e = m.e[i];
        put_u(b, p, 2, e.data_id);
        put_u(b, p + 2, 8, e.prn);
        put_u(b, p + 10, 8, e.health);
        put_s(b, p + 18, 15, e.x, 2600);
        put_s(b, p + 33, 15, e.y, 2600);
        put_s(b, p + 48, 9, e.z, 26000);
        put_s(b, p + 57, 3, e.vx, 10);
        put_s(b, p + 60, 3, e.vy, 10);
        put_s(b, p + 63, 4, e.vz, 40.96);
    }
    // (3 x 67 + 14 = 215: the research's "211" is a typo - its verifier read t0 at 215)
    put_u(b, 215, 11, std::llround(m.t0 / 64));
}
void decode(const uint8_t* b, AlmMsg* m) {
    using namespace nav_sbas_impl;
    for (int i = 0; i < 3; i++) {
        const int p = 14 + 67 * i;
        GeoAlm& e = m->e[i];
        e.data_id = get_u(b, p, 2);
        e.prn = get_u(b, p + 2, 8);
        e.health = get_u(b, p + 10, 8);
        e.x = get_s(b, p + 18, 15, 2600);
        e.y = get_s(b, p + 33, 15, 2600);
        e.z = get_s(b, p + 48, 9, 26000);
        e.vx = get_s(b, p + 57, 3, 10);
        e.vy = get_s(b, p + 60, 3, 10);
        e.vz = get_s(b, p + 63, 4, 40.96);
    }
    m->t0 = get_u(b, 215, 11) * 64.0;
}
void encode(const IgpMaskMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 18);
    put_u(b, 14, 4, m.nbands);
    put_u(b, 18, 4, m.band);
    put_u(b, 22, 2, m.iodi);
    for (int i = 1; i <= 201; i++) b[23 + i] = m.mask[i - 1] ? 1 : 0;
}
void decode(const uint8_t* b, IgpMaskMsg* m) {
    using namespace nav_sbas_impl;
    m->nbands = get_u(b, 14, 4);
    m->band = get_u(b, 18, 4);
    m->iodi = get_u(b, 22, 2);
    for (int i = 1; i <= 201; i++) m->mask[i - 1] = b[23 + i];
}
void encode(const MixedMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 24);
    for (int i = 0; i < 6; i++) {
        put_s(b, 14 + 12 * i, 12, m.prc[i], 0.125);
        put_u(b, 86 + 4 * i, 4, m.udrei[i]);
    }
    put_u(b, 110, 2, m.iodp);
    put_u(b, 112, 2, m.blk);
    put_u(b, 114, 2, m.iodf);
    put_half(b, 120, m.lt);
}
void decode(const uint8_t* b, MixedMsg* m) {
    using namespace nav_sbas_impl;
    for (int i = 0; i < 6; i++) {
        m->prc[i] = get_s(b, 14 + 12 * i, 12, 0.125);
        m->udrei[i] = get_u(b, 86 + 4 * i, 4);
    }
    m->iodp = get_u(b, 110, 2);
    m->blk = get_u(b, 112, 2);
    m->iodf = get_u(b, 114, 2);
    get_half(b, 120, &m->lt);
}
void encode(const LongMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 25);
    put_half(b, 14, m.h[0]);
    put_half(b, 120, m.h[1]);
}
void decode(const uint8_t* b, LongMsg* m) {
    using namespace nav_sbas_impl;
    get_half(b, 14, &m->h[0]);
    get_half(b, 120, &m->h[1]);
}
void encode(const IonoMsg& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 26);
    put_u(b, 14, 4, m.band);
    put_u(b, 18, 4, m.block);
    for (int i = 0; i < 15; i++) {
        put_u(b, 22 + 13 * i, 9, m.dnu[i] ? 511 : std::min<int64_t>(510, std::llround(m.delay[i] / 0.125)));
        put_u(b, 31 + 13 * i, 4, m.givei[i]);
    }
    put_u(b, 217, 2, m.iodi);
}
void decode(const uint8_t* b, IonoMsg* m) {
    using namespace nav_sbas_impl;
    m->band = get_u(b, 14, 4);
    m->block = get_u(b, 18, 4);
    for (int i = 0; i < 15; i++) {
        const int d = get_u(b, 22 + 13 * i, 9);
        m->dnu[i] = d == 511;
        m->delay[i] = d == 511 ? 0 : d * 0.125;
        m->givei[i] = get_u(b, 31 + 13 * i, 4);
    }
    m->iodi = get_u(b, 217, 2);
}
// QZSS L1S (IS-QZSS-L1S-009: its 1-based bit numbers - 1)
void encode(const SlasStations& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 47);
    for (int i = 0; i < 5; i++) {
        const int p = 14 + 42 * i;
        put_u(b, p, 6, m.code[i]);
        put_s(b, p + 6, 15, m.lat[i], 0.005);
        put_s(b, p + 21, 15, m.lon[i] - 115.0, 0.005);
        put_u(b, p + 36, 6, std::llround((m.hgt[i] + 100) / 50));
    }
}
void decode(const uint8_t* b, SlasStations* m) {
    using namespace nav_sbas_impl;
    for (int i = 0; i < 5; i++) {
        const int p = 14 + 42 * i;
        m->code[i] = get_u(b, p, 6);
        m->lat[i] = get_s(b, p + 6, 15, 0.005);
        m->lon[i] = get_s(b, p + 21, 15, 0.005) + 115.0;
        m->hgt[i] = get_u(b, p + 36, 6) * 50.0 - 100.0;
    }
}
void encode(const SlasMask& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 48);
    put_u(b, 14, 2, m.iodp);
    for (int i = 0; i < 181; i++) b[16 + i] = m.mask[i] ? 1 : 0;
}
void decode(const uint8_t* b, SlasMask* m) {
    using namespace nav_sbas_impl;
    m->iodp = get_u(b, 14, 2);
    for (int i = 0; i < 181; i++) m->mask[i] = b[16 + i];
}
void encode(const SlasIod& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 49);
    put_u(b, 14, 2, m.iodi);
    for (int i = 0; i < 23; i++) {
        b[16 + i] = m.sv[i] ? 1 : 0;
        put_u(b, 39 + 8 * i, 8, m.iod[i]);
    }
    put_u(b, 223, 2, m.iodp);
}
void decode(const uint8_t* b, SlasIod* m) {
    using namespace nav_sbas_impl;
    m->iodi = get_u(b, 14, 2);
    for (int i = 0; i < 23; i++) {
        m->sv[i] = b[16 + i];
        m->iod[i] = get_u(b, 39 + 8 * i, 8);
    }
    m->iodp = get_u(b, 223, 2);
}
void encode(const SlasDgps& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 50);
    put_u(b, 14, 2, m.iodp);
    put_u(b, 16, 2, m.iodi);
    put_u(b, 18, 6, m.gms);
    put_u(b, 24, 1, m.gms_health);
    for (int i = 0; i < 23; i++) b[25 + i] = m.sv[i] ? 1 : 0;
    for (int i = 0; i < 14; i++) put_s(b, 48 + 12 * i, 12, m.prc[i], 0.04);
}
void decode(const uint8_t* b, SlasDgps* m) {
    using namespace nav_sbas_impl;
    m->iodp = get_u(b, 14, 2);
    m->iodi = get_u(b, 16, 2);
    m->gms = get_u(b, 18, 6);
    m->gms_health = get_u(b, 24, 1);
    for (int i = 0; i < 23; i++) m->sv[i] = b[25 + i];
    for (int i = 0; i < 14; i++) m->prc[i] = get_s(b, 48 + 12 * i, 12, 0.04);
}
void encode(const SlasHealth& m, uint8_t* b) {
    using namespace nav_sbas_impl;
    header(b, 51);
    for (int i = 0; i < 181; i++) b[16 + i] = m.h[i] ? 1 : 0;
}
void decode(const uint8_t* b, SlasHealth* m) {
    for (int i = 0; i < 181; i++) m->h[i] = b[16 + i];
}

const char* type_name(int mt, bool l1s) {
    if (l1s) {
        switch (mt) {
        case 0: return "test mode";
        case 43: return "DC report (JMA)";
        case 44: return "DCX message";
        case 47: return "monitoring stations";
        case 48: return "PRN mask";
        case 49: return "IOD";
        case 50: return "DGPS correction";
        case 51: return "satellite health";
        case 63: return "null";
        default: return "?";
        }
    }
    switch (mt) {
    case 0: return "do not use (test)";
    case 1: return "PRN mask";
    case 2: case 3: case 4: case 5: return "fast corrections";
    case 6: return "integrity";
    case 7: return "fast correction degradation";
    case 9: return "GEO navigation";
    case 10: return "degradation parameters";
    case 12: return "network time / UTC";
    case 17: return "GEO almanacs";
    case 18: return "IGP mask";
    case 24: return "mixed fast / long-term";
    case 25: return "long-term corrections";
    case 26: return "ionospheric delays";
    case 27: return "service message";
    case 28: return "clock-ephemeris covariance";
    case 62: return "internal test";
    case 63: return "null";
    default: return "spare / reserved";
    }
}

bool igp_of(int band, int bit, int* lat, int* lon) {
    using namespace nav_sbas_impl;
    if (band >= 0 && band <= 8) {
        for (const IgpRow& r : BAND1[band])
            if (bit >= r.bits && bit <= r.bite) {
                *lon = r.x;
                *lat = r.y[bit - r.bits];
                return true;
            }
    } else if (band >= 9 && band <= 10) {
        for (const IgpRow& r : BAND2[band - 9])
            if (bit >= r.bits && bit <= r.bite) {
                *lat = r.x;
                *lon = r.y[bit - r.bits];
                return true;
            }
    }
    return false;
}

bool igp_bit(int lat, int lon, int* band, int* bit) {
    for (int bd = 0; bd < NUM_BANDS; bd++)
        for (int i = 1; i <= 201; i++) {
            int a, o;
            if (igp_of(bd, i, &a, &o) && a == lat && o == lon) {
                *band = bd;
                *bit = i;
                return true;
            }
        }
    return false;
}

double udre_var(int u) { return u >= 0 && u <= 13 ? nav_sbas_impl::UDRE_VAR[u] : -1; }
double give_var(int g) { return g >= 0 && g <= 14 ? nav_sbas_impl::GIVE_VAR[g] : -1; }

const PrnInfo* prn_info(int prn) {
    for (const PrnInfo& p : nav_sbas_impl::PRNS)
        if (p.prn == prn) return &p;
    return nullptr;
}

bool gps_time_at(const State& s, double h, double* t) {
    if (!std::isfinite(s.gps_off) || s.gps_off_t < 0 || std::fabs(h - s.gps_off_t) > 3600) return false;
    double v = std::fmod(h + s.gps_off, WEEK_S);
    if (v < 0) v += WEEK_S;
    *t = v;
    return true;
}

}  // namespace sbas

namespace {
namespace nav_sbas_impl {

constexpr int DEPTH = 64;              // the stream's decision depth (9 K)
constexpr size_t HIST = 4000;          // epochs kept until the symbols' phase is known
constexpr double GPS_TRANSIT = 0.077;  // a GPS satellite's typical transit (67-87 ms)
constexpr double GEO_TRANSIT = 0.128;  // a GEO's (119-137 ms)
constexpr double FLIP_S = 12;          // no message this long after the symbol phase: try the other phase
constexpr double TEST_HOLD_S = 60;     // MT0: the GEO's data not used for a minute (QZSS L1S IS 4.1.2.3)

// the GPS time of the LNAV subframes 4 / 5 every GPS satellite sends: the subframe's
// last bit was just decoded - its end is the next subframe's start, TOW x 6 s at the
// satellite, received a transit later (the bit's last epoch within the last block, ~5 ms
// before the newest sample). A subframe rebuilt from the prompts kept before the bit sync
// is older: its offset comes out smaller - a lower one than the last (within a minute) is
// such a one and kept out, unless the same satellite's next subframe (6 / 12 s on) says the
// same: GPS time went back (a looping recording's seam, a replay) - rebuilt ones come in
// one burst at the bit sync, the live one after them is higher again
void gps_page(const uint32_t d[10], int key, NavCtx* ctx) {
    const int tow = static_cast<int>((d[1] >> 7) & 0x1FFFF);
    if (tow >= 100800) return;
    State& s = ctx->state<State>();
    const double off = std::fmod(tow * 6.0, WEEK_S) + GPS_TRANSIT + 0.005 - ctx->host_t;
    if (std::isfinite(s.gps_off) && ctx->host_t - s.gps_off_t < 60 && wrap_week(off - s.gps_off) < -0.05) {
        auto it = s.gps_low.find(key);
        const bool again = it != s.gps_low.end() && std::fabs(wrap_week(off - it->second[0])) < 0.05 &&
                           ctx->host_t - it->second[1] > 5 && ctx->host_t - it->second[1] < 13;
        s.gps_low[key] = {off, ctx->host_t};
        if (!again) return;
        s.gps_low.clear();
    } else {
        s.gps_low.erase(key);
    }
    s.gps_off = off;
    s.gps_off_t = ctx->host_t;
}
const LnavPageReg reg_nav_sbas_gpstime(Sys::GPS, gps_page);

class SbasDec : public NavDec {
public:
    SbasDec(int key_, NavCtx* ctx_) : NavDec(key_, ctx_), vit_{ViterbiStream(CONV_STD, DEPTH), ViterbiStream(CONV_STD, DEPTH)} {}

    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)locked_ms;
        ok_ = ok;
        if (t_start_ < 0) t_start_ = ctx->host_t;
        in(k, prompt, false);
    }
    void gap(int64_t k) override {
        gap_t_ = ctx->host_t;   // (Host time doesn't count a told gap: GPS time from before it lags)
        in(k, cf(0, 0), true);
    }
    bool time_at(int64_t k, double* t) const override {
        if (!have_time_) return false;
        *t = t_msg_ + static_cast<double>(k - k_msg_) / 1000.0;
        return true;
    }
    bool time_known() const override { return have_time_; }
    int64_t ref_epoch() const override { return have_time_ ? k_msg_ : -1; }
    void drop_time() override { have_time_ = false; }
    int sym_phase() const override { return phase_; }
    int sym_epochs() const override { return phase_ >= 0 ? 2 : 1; }
    const char* state() const override {
        if (phase_ < 0) return "tracking";
        if (!frames) return "symbol sync";
        const Geo* g = geo_const();
        if (g && g->test_t >= 0 && ctx->host_t - g->test_t < TEST_HOLD_S) return "messages (test mode)";
        return "messages";
    }
    std::vector<std::pair<std::string, std::string>> details() const override;

private:
    // symbols: the energy of each 2-epoch window phase (as the receiver's stand-in)
    int phase_ = -1;
    double en_[2] = {}, cnt_[2] = {};
    int cand_ = -1, hits_ = 0;
    cf prev_p_ = 0;
    int64_t next_k_ = -1, n_in_ = 0;
    std::deque<cf> hist_;   // prompts (0 = gap) until the phase is known
    int64_t hist_k0_ = 0;
    double phase_t_ = -1;   // host time the phase was set
    int flips_ = 0;
    int frames_ph_ = 0;     // messages since the phase was set
    int miss_run_ = 0;      // expected messages that failed in a row (the C/N0 over the lock limit)
    bool ok_ = false;       // the receiver's C/N0 over its lock limit (epoch())
    double t_start_ = -1;   // host time of the channel's first epoch
    double gap_t_ = -1;     // host time of the last told gap (gap())
    double ren_[2] = {};    // the two phases' 2-epoch sums' energy once the phase is known (decaying)
    // symbol accumulation
    int64_t sym_k0_ = -1;   // epoch of symbol 0
    int64_t sym_n_ = 0;     // symbols emitted
    float sacc_ = 0, sprev_ = 0;
    bool sopen_ = false;
    double m2_ = 0, m4_ = 0;   // the symbols' moments (Es/N0)
    // the two pairings of symbols (which one is G1)
    ViterbiStream vit_[2];
    std::deque<uint8_t> bits_[2];
    int64_t bit0_[2] = {0, 0};   // stream bit index of bits_[p][0]
    int64_t nbit_[2] = {0, 0};
    // messages
    int64_t k_cur_ = 0;
    int64_t k_msg_ = -1;    // epoch the latest good message began at
    int pre_msg_ = -1;
    int sync_p_ = -1;
    int64_t k_fail_ = -1;   // the latest expected message that failed (counted once)
    // the last expected messages: epoch, good, the Es/N0 then (dB)
    struct Expect {
        int64_t km;
        bool good;
        double esn0;
    };
    std::deque<Expect> expect_;
    bool have_time_ = false;
    double t_msg_ = 0;      // GPS second (of week) the message at k_msg_ began
    int gps_bad_ = 0;
    double cycle_bad_t_ = -1;   // host time of the last message whose preamble broke the cycle
    double hint_t_ = -1;
    std::string hint_mt9_, hint_coh_;
    bool nav_pending_ = false, alm_pending_ = false;   // an MT9 / MT17 without a date yet
    std::deque<std::pair<double, std::array<uint8_t, MSG_BITS>>> held_;   // messages waiting for their mask
    double t_now_ = 0;   // the host time of the message parse() is reading
    bool told_first_ = false, told_test_ = false, told_nav_ = false, told_mask_ = false, told_time_ = false, told_slot_ = false;
    int told_iodp_ = -1;
    std::string slot_note_;

    std::string name() const { return sat_name(key) + (sig == Sig::QZS_L1S ? "-L1S" : ""); }
    Geo& geo() {
        Geo& g = ctx->state<State>().geo[key];
        g.key = key;
        g.l1s = sig == Sig::QZS_L1S;
        return g;
    }
    const Geo* geo_const() const {
        const State* s = ctx->find_state<State>();
        if (!s) return nullptr;
        auto it = s->geo.find(key);
        return it == s->geo.end() ? nullptr : &it->second;
    }

    void restart() {
        phase_ = -1;
        en_[0] = en_[1] = cnt_[0] = cnt_[1] = 0;
        cand_ = -1;
        hits_ = 0;
        n_in_ = 0;
        flips_ = 0;
        frames_ph_ = 0;
        miss_run_ = 0;
        ren_[0] = ren_[1] = 0;
        hist_.clear();
        open_streams();
    }
    // the symbols' phase was right, then the expected messages fail while the other phase's
    // 2-epoch sums hold more energy than this one's: the epochs slipped by one (1 ms)
    // against the symbols - every sum straddles an edge and nothing would decode again (the
    // phase was tested only before the first message). The other phase; the time goes until
    // a message re-anchors it (k_msg_ kept: the slip then shows as a timing jump, as a 2 ms
    // one does). A weak signal's failures leave both phases' energies alike: no switch
    void slipped() {
        ctx->notes.push_back(name() + ": its messages stopped decoding, the other symbol phase holds the energy - a 1 ms slip, symbol sync again");
        phase_ = 1 - phase_;
        phase_t_ = ctx->host_t;
        frames_ph_ = 0;
        miss_run_ = 0;
        ren_[0] = ren_[1] = 0;
        open_streams();
        have_time_ = false;
        expect_.clear();
    }
    void open_streams() {
        sym_k0_ = -1;
        sym_n_ = 0;
        sopen_ = false;
        for (int p = 0; p < 2; p++) {
            vit_[p].reset();
            bits_[p].clear();
            bit0_[p] = nbit_[p] = 0;
        }
    }

    void in(int64_t k, cf p, bool erased) {
        if (next_k_ >= 0 && k != next_k_) restart();
        next_k_ = k + 1;
        k_cur_ = k;
        if (phase_ < 0) {
            if (hist_.empty()) hist_k0_ = k;
            hist_.push_back(erased ? cf(0, 0) : p);
            if (hist_.size() > HIST) {
                hist_.pop_front();
                hist_k0_++;
            }
            // the complex sum of two epochs (no phase lock needed): the window on a whole
            // symbol sums the most energy, one across an edge cancels half the time
            if (n_in_++ > 0 && !erased) {
                const int ph = static_cast<int>(((k - 1) % 2 + 2) % 2);
                en_[ph] += std::norm(p + prev_p_);
                cnt_[ph] += 1;
            }
            prev_p_ = erased ? cf(0, 0) : p;
            // every 100 ms from 300 ms on: one phase 10 % above the other, three times
            if (n_in_ >= 300 && n_in_ % 100 == 0 && cnt_[0] > 0 && cnt_[1] > 0) {
                const double e0 = en_[0] / cnt_[0], e1 = en_[1] / cnt_[1];
                const int b = e0 >= e1 ? 0 : 1;
                const double r = b == 0 ? e0 / std::max(e1, 1e-30) : e1 / std::max(e0, 1e-30);
                if (r < 1.1) hits_ = 0;
                else if (b == cand_) hits_++;
                else {
                    cand_ = b;
                    hits_ = 1;
                }
                if (hits_ >= 3) set_phase(b);
            }
            return;
        }
        // the two phases' energies on (~1 s memory): a slip's evidence (slipped())
        if (!erased && prev_p_ != cf(0, 0)) {
            const size_t ph = static_cast<size_t>(((k - 1) % 2 + 2) % 2);
            ren_[ph] = 0.998 * ren_[ph] + std::norm(p + prev_p_);
        }
        prev_p_ = erased ? cf(0, 0) : p;
        symbol_epoch(k, erased ? 0.0f : p.real());
    }

    // the phase is known: the symbols since the history began, then on
    void set_phase(int b) {
        phase_ = b;
        phase_t_ = ctx->host_t;
        frames_ph_ = 0;
        miss_run_ = 0;
        ren_[0] = ren_[1] = 0;
        open_streams();
        const std::deque<cf> h = std::move(hist_);
        hist_.clear();
        const int64_t k0 = hist_k0_;
        for (size_t i = 0; i < h.size(); i++) symbol_epoch(k0 + static_cast<int64_t>(i), h[i].real());
    }

    void symbol_epoch(int64_t k, float v) {
        if (((k % 2) + 2) % 2 == phase_) {
            sacc_ = v;
            sopen_ = true;
            return;
        }
        if (!sopen_) return;
        sopen_ = false;
        symbol(k - 1, sacc_ + v);
        // no message has passed its CRC 30 s after the channel began while the symbols are
        // clean: not an SBAS stream as it should be (a weak false lock - a cross-correlation -
        // is dropped by the receiver instead)
        if (!frames && ctx->host_t - t_start_ > 30 && ctx->host_t - hint_t_ > 1 && esn0_db() > 6) {
            hint_t_ = ctx->host_t;
            ctx->hints.push_back({"sbas_crc", key, 1, name() + fmt(": no message passed its CRC in %.0f s", ctx->host_t - t_start_) +
                                                          fmt(" at Es/N0 %.0f dB (a clean signal decodes every one)", esn0_db())});
        }
        // no message long after the phase was set while the symbols are clear: the
        // other phase (an energy test fooled at the start)
        if (!frames_ph_ && phase_t_ >= 0 && ctx->host_t - phase_t_ > FLIP_S * (flips_ + 1) && flips_ < 4) {
            flips_++;
            phase_ = 1 - phase_;
            open_streams();
        }
    }

    void symbol(int64_t ks, float s) {
        if (sym_k0_ < 0) sym_k0_ = ks;
        const int64_t n = (ks - sym_k0_) / 2;
        if (s != 0) {
            const double s2 = static_cast<double>(s) * s;
            const double a = n < 500 ? 1.0 / static_cast<double>(n + 1) : 0.002;
            m2_ += (s2 - m2_) * a;
            m4_ += (s2 * s2 - m4_) * a;
        }
        if (n >= 1) {
            const int p = static_cast<int>((n - 1) % 2);   // the pair (n - 1, n) is stream p's
            uint8_t bit;
            if (vit_[p].push(sprev_, s, &bit)) add_bit(p, bit);
        }
        sprev_ = s;
        sym_n_ = n + 1;
    }

    // Es/N0 (dB) of the symbols from their 2nd / 4th moments (A^4 = (3 M2^2 - M4) / 2): a
    // real symbol A + n has A^2 / sigma^2 = 2 Es / N0 (sigma^2 = N0 / 2 per dimension)
    double esn0_db() const {
        const double a4 = (3 * m2_ * m2_ - m4_) / 2;
        if (!(a4 > 0) || !(m2_ > 0)) return -99;
        const double a2 = std::sqrt(a4), n2 = m2_ - a2;
        return n2 > 0 ? 10 * std::log10(a2 / (2 * n2)) : 40;
    }

    void add_bit(int p, uint8_t bit) {
        std::deque<uint8_t>& B = bits_[p];
        B.push_back(bit);
        const int64_t jb = nbit_[p]++;
        while (B.size() > 600) {
            B.pop_front();
            bit0_[p]++;
        }
        if (B.size() < static_cast<size_t>(MSG_BITS)) return;
        const int64_t j0 = jb - (MSG_BITS - 1);   // the window's first bit (stream index)
        const size_t at = static_cast<size_t>(j0 - bit0_[p]);
        // its epoch: bit j of stream p = the pair of symbols 2 j + p
        const int64_t km = sym_k0_ + 4 * j0 + 2 * p;
        const bool expected = sync_p_ == p && k_msg_ >= 0 && km > k_msg_ && (km - k_msg_) % 1000 == 0;
        unsigned pre = 0;
        for (size_t i = 0; i < 8; i++) pre = (pre << 1) | B[at + i];
        const bool cand = pre == 0x53 || pre == 0x9A || pre == 0xC6 || pre == (0x53 ^ 0xFF) || pre == (0x9A ^ 0xFF) || pre == (0xC6 ^ 0xFF);
        int idx = -1, inv = 0;
        uint8_t m[MSG_BITS];
        if (cand) {
            for (int i = 0; i < MSG_BITS; i++) m[i] = B[at + static_cast<size_t>(i)];
            idx = sbas_msg_check(m, &inv);
        }
        if (idx >= 0) {
            if (inv)
                for (uint8_t& x : m) x ^= 1;
            miss_run_ = 0;
            frames_ph_++;
            message(m, idx, km, p);
            if (expected || sync_p_ == p) note_expect(km, true);
        } else if (expected && km != k_fail_) {
            k_fail_ = km;
            frame_fail++;
            note_expect(km, false);
            // 5 s of them, the other phase's sums 10 % stronger (the search's test): a slip
            if (ok_ && ++miss_run_ >= 5 && ren_[static_cast<size_t>(1 - phase_)] > 1.1 * ren_[static_cast<size_t>(phase_)]) slipped();
        }
    }

    void note_expect(int64_t km, bool good) {
        if (!expect_.empty() && expect_.back().km == km) return;
        expect_.push_back({km, good, esn0_db()});
        while (expect_.size() > 20) expect_.pop_front();
        // a clear signal whose messages fail: not an SBAS stream as it should be - counted only
        // where the signal was clear THEN (a jammer's seconds: S122 decoded 0 of 60 messages under
        // a chirp and 29 of 30 after it, and the failures were judged against the Es/N0 after)
        int bad = 0;
        for (const auto& e : expect_) bad += !e.good && e.esn0 > 6;
        if (expect_.size() >= 20 && bad >= 10 && esn0_db() > 6)
            ctx->hints.push_back({"sbas_crc", key, 1, name() + fmt(": %.0f of its last 20 messages failed their CRC", bad) +
                                                          fmt(" at Es/N0 %.0f dB (a clean signal decodes them all)", esn0_db())});
    }

    void message(const uint8_t* m, int pre, int64_t km, int p) {
        frames++;
        last_frame_t = ctx->host_t;
        Geo& g = geo();
        g.last_t = ctx->host_t;
        const int mt = msg_type(m);
        g.n_mt[static_cast<size_t>(mt)]++;
        if (!told_first_) {
            told_first_ = true;
            ctx->notes.push_back(name() + ": messages decoded (" + (g.l1s ? "SLAS" : "SBAS") + ", first: MT" + std::to_string(mt) + " " +
                                 type_name(mt, g.l1s) + ")");
        }
        // the stream's timing: messages on whole seconds, the preamble cycling
        if (k_msg_ >= 0 && sync_p_ >= 0) {
            const int64_t d = km - k_msg_;
            const int64_t r = ((d % 1000) + 1000) % 1000;
            if (r != 0) {
                time_jumps++;
                last_jump_s = (r > 500 ? r - 1000 : r) / 1000.0;
                ctx->notes.push_back(name() + fmt(": message timing jumped %+.3f s", last_jump_s));
                have_time_ = false;
            } else if (d > 0 && (pre_msg_ + d / 1000) % 3 != pre) {
                cycle_bad_t_ = ctx->host_t;
            }
        }
        // (a minute after the last break: the hint stays while it keeps happening, not for
        // the channel's life)
        if (cycle_bad_t_ >= 0 && ctx->host_t - cycle_bad_t_ < 60 && ctx->host_t - hint_t_ > 1) {
            hint_t_ = ctx->host_t;
            ctx->hints.push_back({"sbas_cycle", key, 1, name() + ": its preambles don't cycle 0x53 / 0x9A / 0xC6 second by second"});
        }
        sync_p_ = p;
        const int64_t k_prev = k_msg_;
        const double t_prev = t_msg_;
        const bool had = have_time_;
        k_msg_ = km;
        pre_msg_ = pre;
        resolve_time(km, pre, had, k_prev, t_prev);
        // (offline tests: --opt sbas_dump=1 logs every message - its GPS second, the bits as hex)
        if (auto io = ctx->opt.find("sbas_dump"); io != ctx->opt.end() && io->second == "1") {
            std::string hx;
            for (int i = 0; i < MSG_BITS + 6; i += 4) {
                int v = 0;
                for (int j = 0; j < 4; j++) v = (v << 1) | (i + j < MSG_BITS ? m[i + j] : 0);
                hx += "0123456789abcdef"[v];
            }
            ctx->log.push_back(name() + (have_time_ ? fmt(" msg %.0f ", t_msg_) : std::string(" msg ? ")) + hx);
        }
        // an MT9 / MT17 that came before any time said its date: now
        if (nav_pending_ && g.nav) nav_pending_ = !geo_nav(g);
        if (alm_pending_) {
            alm_pending_ = false;
            for (const auto& [prn, e] : g.alm) alm_pending_ = !geo_alm(e, g.alm_t0) || alm_pending_;
        }
        if (g.l1s) parse_l1s(m, mt, g);
        else parse(m, mt, g, ctx->host_t);
    }

    // the message's GPS second: its own stream gives it mod 3 (the preamble), the GPS
    // satellites' LNAV the rest (a GEO's transit ~0.13 s, a GPS satellite's ~0.08 s:
    // both known to ~10 ms, the whole budget ~30 ms against the half second rounding)
    void resolve_time(int64_t km, int pre, bool had, int64_t k_prev, double t_prev) {
        const State& s = ctx->state<State>();
        double tn;
        if (had) t_msg_ = std::fmod(t_prev + static_cast<double>(km - k_prev) / 1000.0, WEEK_S);
        // (only a GPS time taken since this channel began: one from before - the whole
        // signal lost at a looping recording's seam - may be the old time, 120 s off)
        // (nor one from before a told gap: Host time doesn't count the samples it lost, so that
        // GPS time read the gap's length behind - "its time jumped -3 s against GPS time")
        if (s.gps_off_t < t_start_ || s.gps_off_t <= gap_t_ || !gps_time_at(s, ctx->host_t, &tn)) return;
        const double t_tx = tn - 0.005 - static_cast<double>(k_cur_ - km) / 1000.0 - GEO_TRANSIT;
        const double sec = std::round(t_tx);
        if (std::fabs(t_tx - sec) > 0.2) return;
        double w = std::fmod(sec, WEEK_S);
        if (w < 0) w += WEEK_S;
        if (static_cast<int64_t>(w) % 3 != pre) {
            // the preamble says another second mod 3 than GPS time
            if (++gps_bad_ % 10 == 1)
                ctx->hints.push_back({"sbas_cycle", key, 1, name() + ": its preamble cycle doesn't fit GPS time (the 0x53 preamble on a 6 s GPS epoch)"});
            return;
        }
        if (had && std::fabs(wrap_week(w - t_msg_)) > 0.5) {
            time_jumps++;
            last_jump_s = wrap_week(w - t_msg_);
            ctx->notes.push_back(name() + fmt(": its time jumped %+.0f s against GPS time", last_jump_s));
        }
        t_msg_ = w;
        if (!have_time_ && !told_time_) {
            told_time_ = true;
            ctx->notes.push_back(name() + ": time from its message stream + GPS time (the preamble cycle fits)");
        }
        have_time_ = true;
    }

    // GPS time now, for a time of day's date: this stream's own, else the GPS satellites',
    // else a GPS ephemeris' reference (+-2 h: enough for the day)
    bool now_gps(double* t) const {
        if (have_time_) {
            *t = std::fmod(t_msg_ + static_cast<double>(k_cur_ - k_msg_) / 1000.0, WEEK_S);
            return true;
        }
        const State* s = ctx->find_state<State>();
        if (s && gps_time_at(*s, ctx->host_t, t)) return true;
        for (const auto& [k, e] : ctx->eph)
            if (e.sys == Sys::GPS && e.kind == Eph::Kind::KEPLER) {
                *t = e.toe;
                return true;
            }
        return false;
    }
    // a time of day (s) -> the GPS second of week it means (the nearest day)
    bool tod_to_gps(double tod, double* t) const {
        double now;
        if (!now_gps(&now)) return false;
        const double day = std::floor(now / 86400.0);
        double v = day * 86400.0 + tod;
        if (v - now > 43200) v -= 86400;
        if (v - now < -43200) v += 86400;
        *t = std::fmod(v + WEEK_S, WEEK_S);
        return true;
    }

    void parse(const uint8_t* m, int mt, Geo& g, double now) {
        t_now_ = now;
        switch (mt) {
        case 0: {
            g.test_t = std::max(g.test_t, now);
            // "MT0/2" (DO-229F A.4.4.1, SouthPAN): the test message carries MT2's content
            const bool content = bits_any(m + 14, 212);
            g.mt0_content = content;
            if (!told_test_) {
                told_test_ = true;
                ctx->notes.push_back(name() + ": test mode (MT0: do not use for safety-of-life)" +
                                     (content ? " - it carries MT2's fast corrections (the MT0/2 strategy)" : ""));
            }
            if (content) {
                FastMsg f;
                decode(m, &f);
                if (!fast(g, f, 0)) hold(m, now);
            }
            break;
        }
        case 1: {
            MaskMsg k;
            decode(m, &k);
            if (k.iodp != g.iodp) {
                // corrections refer to the mask they came with
                g.fc = {};
                g.lc = {};
                g.ai = {};
            }
            g.mask.clear();
            for (int p2 : k.pos)
                if (static_cast<int>(g.mask.size()) < MAX_SLOTS) g.mask.push_back(p2);
            g.iodp = k.iodp;
            g.mask_t = now;
            if (!told_mask_ || k.iodp != told_iodp_) {
                told_mask_ = true;
                told_iodp_ = k.iodp;
                int ngps = 0;
                for (int p2 : g.mask) ngps += p2 <= 37;
                ctx->notes.push_back(name() + fmt(": PRN mask (MT1): %.0f satellites", static_cast<double>(g.mask.size())) +
                                     fmt(" (%.0f GPS)", ngps) + fmt(", IODP %.0f", k.iodp));
            }
            replay(g, -1);
            break;
        }
        case 2: case 3: case 4: case 5: {
            FastMsg f;
            decode(m, &f);
            if (!fast(g, f, (mt - 2) * 13)) hold(m, now);
            break;
        }
        case 6: {
            IntegMsg q;
            decode(m, &q);
            for (int i = 0; i < MAX_SLOTS && i < static_cast<int>(g.mask.size()); i++)
                if (g.fc[static_cast<size_t>(i)].iodf == q.iodf[i / 13]) g.fc[static_cast<size_t>(i)].udrei = q.udrei[i];
            break;
        }
        case 7: {
            DegrMsg q;
            decode(m, &q);
            if (q.iodp != g.iodp) break;
            g.t_lat = q.t_lat;
            for (int i = 0; i < MAX_SLOTS; i++) g.ai[static_cast<size_t>(i)] = q.ai[i];
            g.ai_t = now;
            break;
        }
        case 9: {
            decode(m, &g.gn);
            g.nav = true;
            g.nav_t = now;
            nav_pending_ = !geo_nav(g);
            break;
        }
        case 12: {
            decode(m, &g.u);
            g.utc = true;
            note_leap(ctx->tr, g.u.dtls, key, 2);
            break;
        }
        case 17: {
            AlmMsg a;
            decode(m, &a);
            g.alm_t0 = a.t0;
            g.alm_t = now;
            alm_pending_ = false;
            for (const GeoAlm& e : a.e)
                if (e.prn >= 120 && e.prn <= 158) {
                    g.alm[e.prn] = e;
                    alm_pending_ = !geo_alm(e, a.t0) || alm_pending_;
                }
            break;
        }
        case 18: {
            IgpMaskMsg q;
            decode(m, &q);
            if (q.band < 0 || q.band >= NUM_BANDS) break;
            const size_t b = static_cast<size_t>(q.band);
            std::vector<Geo::Igp> v;
            for (int i = 1; i <= 201; i++) {
                if (!q.mask[i - 1]) continue;
                Geo::Igp ip;
                if (!igp_of(q.band, i, &ip.lat, &ip.lon)) continue;
                // the same IODI and the same points: the delays received stay
                for (const Geo::Igp& o : g.igp[b])
                    if (o.lat == ip.lat && o.lon == ip.lon && g.iodi[b] == q.iodi) ip = o;
                v.push_back(ip);
            }
            g.igp[b] = v;
            g.iodi[b] = q.iodi;
            g.band_t[b] = now;
            g.nbands = q.nbands;
            replay(g, q.band);
            break;
        }
        case 24: {
            MixedMsg q;
            decode(m, &q);
            if (q.iodp != g.iodp || g.mask.empty()) {
                hold(m, now);
                break;
            }
            {
                FastMsg f;
                f.iodf = q.iodf;
                f.iodp = q.iodp;
                for (int i = 0; i < 6; i++) {
                    f.prc[i] = q.prc[i];
                    f.udrei[i] = q.udrei[i];
                }
                for (int i = 6; i < 13; i++) f.udrei[i] = -1;   // (not in this message)
                fast(g, f, q.blk * 13);
            }
            long_half(g, q.lt);
            break;
        }
        case 25: {
            LongMsg q;
            decode(m, &q);
            if (q.h[0].iodp != g.iodp || g.mask.empty()) {
                hold(m, now);
                break;
            }
            long_half(g, q.h[0]);
            long_half(g, q.h[1]);
            break;
        }
        case 26: {
            IonoMsg q;
            decode(m, &q);
            if (q.band < 0 || q.band >= NUM_BANDS) break;
            const size_t b = static_cast<size_t>(q.band);
            if (g.band_t[b] <= 0 || g.iodi[b] != q.iodi) {
                hold(m, now);
                break;
            }
            for (int i = 0; i < 15; i++) {
                const size_t j = static_cast<size_t>(q.block * 15 + i);
                if (j >= g.igp[b].size()) break;
                Geo::Igp& ip = g.igp[b][j];
                ip.delay = q.delay[i];
                ip.givei = q.dnu[i] ? 15 : q.givei[i];
                ip.t = now;
            }
            break;
        }
        default: break;   // 10, 27, 28 (layouts UNVERIFIED), 62 (internal test), 63 (null): counted
        }
    }

    // a message whose mask (MT1's IODP / MT18's IODI) hasn't come yet: kept 2 min and taken
    // when it does (at the start the mask came a minute after the corrections otherwise)
    void hold(const uint8_t* m, double now) {
        std::array<uint8_t, MSG_BITS> a;
        std::copy(m, m + MSG_BITS, a.begin());
        held_.push_back({now, a});
        while (held_.size() > 64) held_.pop_front();
    }
    // band < 0: the PRN mask came (MT0 / 2-5 / 24 / 25 of its IODP); else that band's IGP mask (its MT26)
    void replay(Geo& g, int band) {
        const double now = t_now_;
        std::deque<std::pair<double, std::array<uint8_t, MSG_BITS>>> keep, take;
        for (auto& h : held_) {
            if (now - h.first > 120) continue;
            const uint8_t* m = h.second.data();
            const int mt = msg_type(m);
            bool fits = false;
            if (band < 0 && (mt == 0 || (mt >= 2 && mt <= 5))) fits = static_cast<int>(bits_u(m, 16, 2)) == g.iodp;
            else if (band < 0 && mt == 24) fits = static_cast<int>(bits_u(m, 110, 2)) == g.iodp;
            else if (band < 0 && mt == 25) fits = static_cast<int>(bits_u(m, 14 + (bits_u(m, 14, 1) ? 104 : 103), 2)) == g.iodp;
            else if (band >= 0 && mt == 26) fits = static_cast<int>(bits_u(m, 14, 4)) == band && static_cast<int>(bits_u(m, 217, 2)) == g.iodi[static_cast<size_t>(band)];
            (fits ? take : keep).push_back(h);
        }
        held_ = keep;
        for (const auto& h : take) parse(h.second.data(), msg_type(h.second.data()), g, h.first);
        t_now_ = now;
    }

    bool fast(Geo& g, const FastMsg& f, int slot0) {
        if (f.iodp != g.iodp || g.mask.empty()) return false;
        for (int i = 0; i < 13; i++) {
            const int j = slot0 + i;
            if (j >= static_cast<int>(g.mask.size()) || f.udrei[i] < 0) continue;
            Geo::Fc& c = g.fc[static_cast<size_t>(j)];
            c.prc = f.prc[i];
            c.udrei = f.udrei[i];
            c.iodf = f.iodf;
            c.t = t_now_;
        }
        return true;
    }

    void long_half(Geo& g, const LongHalf& h) {
        if (h.iodp != g.iodp || g.mask.empty()) return;
        for (int k = 0; k < (h.vcode ? 1 : 2); k++) {
            const LongSat& s = h.s[k];
            if (s.slot < 1 || s.slot > static_cast<int>(g.mask.size())) continue;
            Geo::Lc& c = g.lc[static_cast<size_t>(s.slot - 1)];
            c.iode = s.iode;
            c.vel = h.vcode == 1;
            c.d = {s.dx, s.dy, s.dz};
            c.daf0 = s.daf0;
            c.dv = h.vcode ? Vec3{h.dvx, h.dvy, h.dvz} : Vec3{};
            c.daf1 = h.vcode ? h.daf1 : 0;
            c.t0 = h.vcode ? h.t0 : 0;   // (a time of day: the rates' dt wraps within the day)
            c.t = t_now_;
        }
    }

    // MT9 -> the GEO's ephemeris (an ECEF state at t0, as GPS seconds of week) and the checks
    // of where it says the GEO is
    bool geo_nav(const Geo& g) {
        if (sat_sys(key) != Sys::SBAS) return true;   // (an L1S signal's key is its QZSS satellite's)
        double toe;
        if (!tod_to_gps(g.gn.t0, &toe)) return false;
        Eph e;
        e.key = key;
        e.sys = Sys::SBAS;
        e.kind = Eph::Kind::STATE;
        e.toe = e.toc = toe;
        e.x = g.gn.x;
        e.y = g.gn.y;
        e.z = g.gn.z;
        e.vx = g.gn.vx;
        e.vy = g.gn.vy;
        e.vz = g.gn.vz;
        e.ax = g.gn.ax;
        e.ay = g.gn.ay;
        e.az = g.gn.az;
        e.af0 = g.gn.af0;
        e.af1 = g.gn.af1;
        e.ura = g.gn.ura;
        e.ura_m = URA_M[g.gn.ura & 15];
        e.iode = g.gn.iodn;
        e.t_complete = ctx->host_t;
        ctx->eph[key] = e;
        const Vec3 p{g.gn.x, g.gn.y, g.gn.z};
        double la, lo, h;
        ecef_to_lla(p, &la, &lo, &h);
        if (!told_nav_) {
            told_nav_ = true;
            ctx->notes.push_back(name() + ": GEO navigation (MT9): " + deg_ew(lo) + " " + deg_ns(la) + fmt(", URA %.0f", g.gn.ura) +
                                 (g.gn.ura == 15 ? " (not for ranging)" : ""));
        }
        // a geostationary orbit: 42164 km from the Earth's centre, near the equator
        const double r = norm(p);
        if (std::fabs(r - 42164e3) > 1000e3 || std::fabs(la) > 15)
            ctx->hints.push_back({"sbas_mt9", key, 1, name() + fmt(": its GEO navigation (MT9) is no geostationary orbit (%.0f km", r / 1e3) +
                                                           fmt(" from the Earth's centre, latitude %.1f°)", la)});
        // the PRN's allocation (a note: satellites move, recordings are old)
        if (const PrnInfo* pi = prn_info(sat_num(key)); pi && std::isfinite(pi->lon) && !told_slot_) {
            const double d = std::fabs(std::remainder(lo - pi->lon, 360.0));
            if (d > 10) {
                told_slot_ = true;
                slot_note_ = fmt("%.1f°", d) + " from the PRN's allocation (" + pi->system + fmt(" at %.1f°E, 2026)", pi->lon);
                ctx->notes.push_back(name() + ": its GEO navigation puts it " + slot_note_);
            }
        }
        coherence(sat_num(key));
        return true;
    }

    // MT17 -> the GEO's almanac (the acquisition's aid list, and its direction while it has no MT9)
    bool geo_alm(const GeoAlm& a, double t0) {
        double toe;
        if (!tod_to_gps(t0, &toe)) return false;
        const int k = sat_key(Sys::SBAS, a.prn);
        Eph e;
        e.key = k;
        e.sys = Sys::SBAS;
        e.kind = Eph::Kind::STATE;
        e.toe = e.toc = toe;
        e.x = a.x;
        e.y = a.y;
        e.z = a.z;
        e.vx = a.vx;
        e.vy = a.vy;
        e.vz = a.vz;
        e.ura = 15;
        e.iode = -1;
        e.health = 0;
        e.t_complete = ctx->host_t;
        ctx->alm[k] = e;
        // no GEO navigation of its own (yet, or for 10 min): its direction from the almanac
        auto it = ctx->eph.find(k);
        if (it == ctx->eph.end() || (it->second.iode < 0) || ctx->host_t - it->second.t_complete > 600) ctx->eph[k] = e;
        coherence(a.prn);
        return true;
    }

    // DO-229's coherency test (the research's [EGSN]): a GEO's MT9 and an MT17 of it more
    // than 200 km apart - one of them is not the GEO's
    void coherence(int prn) {
        const State& s = ctx->state<State>();
        const Geo* nav = nullptr;
        auto in = s.geo.find(sat_key(Sys::SBAS, prn));
        if (in != s.geo.end() && in->second.nav && ctx->host_t - in->second.nav_t < 600) nav = &in->second;
        if (!nav) return;
        for (const auto& [k, g] : s.geo) {
            auto ia = g.alm.find(prn);
            if (ia == g.alm.end() || ctx->host_t - g.alm_t > 900) continue;
            const GeoAlm& a = ia->second;
            // both carried to the newer reference (velocities: a few m/s - minutes are metres)
            const double dt = wrap_day(nav->gn.t0 - g.alm_t0);
            const Vec3 pa{a.x + a.vx * dt, a.y + a.vy * dt, a.z + a.vz * dt};
            const double d = norm(pa - Vec3{nav->gn.x, nav->gn.y, nav->gn.z});
            if (d > 200e3)
                ctx->hints.push_back({"sbas_coh", sat_key(Sys::SBAS, prn), 2,
                                      sat_name(sat_key(Sys::SBAS, prn)) + ": its GEO navigation (MT9) and " + sat_name(k) +
                                          fmt("'s almanac of it (MT17) are %.0f km apart (DO-229 allows 200)", d / 1e3)});
        }
    }

    void parse_l1s(const uint8_t* m, int mt, Geo& g) {
        const double now = ctx->host_t;
        switch (mt) {
        case 0:
            g.test_t = now;
            if (!told_test_) {
                told_test_ = true;
                ctx->notes.push_back(name() + ": test mode (MT0: its SLAS messages not to be used for 60 s)");
            }
            break;
        case 43:
        case 44: g.dc_reports++; break;
        case 47: {
            SlasStations q;
            decode(m, &q);
            for (int i = 0; i < 5; i++)
                if (q.code[i] != 63) g.stations[q.code[i]] = {q.lat[i], q.lon[i], q.hgt[i]};
            break;
        }
        case 48:
            decode(m, &g.smask);
            g.smask_t = now;
            break;
        case 50: {
            SlasDgps q;
            decode(m, &q);
            g.dgps[q.gms] = q;
            break;
        }
        case 51:
            decode(m, &g.shealth);
            g.shealth_t = now;
            break;
        default: break;   // 49 (IOD), 63
        }
    }
};

std::vector<std::pair<std::string, std::string>> SbasDec::details() const {
    std::vector<std::pair<std::string, std::string>> d;
    const Geo* g = geo_const();
    const PrnInfo* pi = sat_sys(key) == Sys::SBAS ? prn_info(sat_num(key)) : nullptr;
    if (pi) d.push_back({"SBAS", std::string(pi->system) + (std::isfinite(pi->lon) ? fmt(" (PRN allocation 2026: %.1f°E)", pi->lon) : " (PRN allocation 2026)")});
    if (phase_ >= 0) d.push_back({"Symbols", fmt("Es/N0 %.1f dB", esn0_db()) + (flips_ ? fmt(" (phase tried %.0f times)", flips_ + 1) : "")});
    if (!g) return d;
    std::string types;
    for (int t = 0; t < 64; t++)
        if (g->n_mt[static_cast<size_t>(t)]) types += (types.empty() ? "" : ", ") + fmt("MT%.0f", t) + fmt(" x%.0f", g->n_mt[static_cast<size_t>(t)]);
    if (!types.empty()) d.push_back({"Message types", types});
    const double now = ctx->host_t;
    if (g->test_t >= 0)
        d.push_back({"Mode", now - g->test_t < TEST_HOLD_S ? std::string("test (MT0: do not use)") + (g->mt0_content ? ", MT0 carries MT2 (MT0/2)" : "")
                                                         : fmt("operational (last MT0 %.0f s ago)", now - g->test_t)});
    if (g->l1s) {
        int nm = 0, unh = 0;
        for (uint8_t v : g->smask.mask) nm += v;
        for (uint8_t v : g->shealth.h) unh += v;
        if (g->smask_t >= 0) d.push_back({"SLAS PRN mask (MT48)", fmt("%.0f satellites", nm) + fmt(", IODP %.0f", g->smask.iodp)});
        if (!g->stations.empty()) d.push_back({"Monitoring stations (MT47)", fmt("%.0f", static_cast<double>(g->stations.size()))});
        if (!g->dgps.empty()) {
            std::string s;
            for (const auto& [id, q] : g->dgps) {
                double mx = 0;
                for (double v : q.prc) mx = std::max(mx, std::fabs(v));
                s += (s.empty() ? "" : "; ") + fmt("station %.0f", id) + fmt(": |PRC| <= %.2f m", mx) + (q.gms_health ? " (unhealthy)" : "");
            }
            d.push_back({"DGPS corrections (MT50)", s + " - not applied (SLAS is for Japan)"});
        }
        if (g->shealth_t >= 0) d.push_back({"Satellite health (MT51)", fmt("%.0f unhealthy", unh)});
        if (g->dc_reports) d.push_back({"DC reports (MT43 / 44)", fmt("%.0f (disaster / crisis messages; content not decoded)", g->dc_reports)});
        return d;
    }
    if (!g->mask.empty()) {
        int ngps = 0;
        for (int p : g->mask) ngps += p <= 37;
        d.push_back({"PRN mask (MT1)", fmt("%.0f satellites", static_cast<double>(g->mask.size())) + fmt(" (%.0f GPS)", ngps) +
                                           fmt(", IODP %.0f", g->iodp)});
        int nf = 0, nl = 0, umin = 99, umax = -1;
        double mx = 0;
        for (size_t i = 0; i < g->mask.size(); i++) {
            const Geo::Fc& c = g->fc[i];
            if (c.t >= 0 && now - c.t < 18) {
                nf++;
                mx = std::max(mx, std::fabs(c.prc));
                umin = std::min(umin, c.udrei);
                umax = std::max(umax, c.udrei);
            }
            if (g->lc[i].t >= 0 && now - g->lc[i].t < 360) nl++;
        }
        if (nf) d.push_back({"Fast corrections", fmt("%.0f satellites", nf) + fmt(", |PRC| <= %.2f m", mx) + fmt2(", UDREI %.0f-%.0f", umin, umax)});
        if (nl) d.push_back({"Long-term corrections", fmt("%.0f satellites", nl)});
    }
    int nig = 0, nd = 0, nb = 0;
    double dmax = 0;
    for (size_t b = 0; b < static_cast<size_t>(NUM_BANDS); b++) {
        if (g->band_t[b] <= 0) continue;
        nb++;
        for (const Geo::Igp& ip : g->igp[b]) {
            nig++;
            if (ip.t >= 0 && ip.givei < 15) {
                nd++;
                dmax = std::max(dmax, ip.delay);
            }
        }
    }
    if (nb) d.push_back({"Ionosphere grid", fmt("%.0f band(s), ", nb) + fmt("%.0f IGPs", nig) + fmt(", %.0f with delays", nd) +
                                                (nd ? fmt(" (<= %.2f m vertical)", dmax) : "")});
    if (g->nav) {
        const Vec3 p{g->gn.x, g->gn.y, g->gn.z};
        double la, lo, h;
        ecef_to_lla(p, &la, &lo, &h);
        d.push_back({"GEO navigation (MT9)", deg_ew(lo) + " " + deg_ns(la) +
                                                 fmt(", %.0f km", norm(p) / 1e3) + fmt(", URA %.0f", g->gn.ura) +
                                                 (g->gn.ura == 15 ? " (not for ranging)" : "") + fmt(", t0 %.0f s of day", g->gn.t0)});
        if (!slot_note_.empty()) d.push_back({"Its allocation", slot_note_});
    }
    if (!g->alm.empty()) {
        std::string s;
        for (const auto& [prn, a] : g->alm) {
            double la, lo, h;
            ecef_to_lla(Vec3{a.x, a.y, a.z}, &la, &lo, &h);
            s += (s.empty() ? "" : ", ") + fmt("S%.0f ", prn) + deg_ew(lo, "%.1f") + fmt(" (SPID %.0f", a.health >> 4) +
                 ((a.health & 1) ? ", no ranging)" : ")");
        }
        d.push_back({"GEO almanacs (MT17)", s});
    }
    if (g->utc)
        d.push_back({"Network time (MT12)", fmt("leap seconds %.0f", g->u.dtls) + fmt(", UTC id %.0f", g->u.utc_id) +
                                                (g->u.tow ? fmt(", TOW %.0f s", g->u.tow) : std::string(", no TOW")) + " (tail UNVERIFIED)"});
    d.push_back({"Time", have_time_ ? "message stream + GPS time (preamble cycle fits)" : "unknown (GPS time needed)"});
    if (const State* s = ctx->find_state<State>(); s && s->corr_t >= 0) {
        if (s->corr_geo == key && (s->corr_n || s->corr_iono))
            d.push_back({"Corrections", fmt("fast + long-term to %.0f GPS satellites", s->corr_n) + fmt(", the ionosphere grid to %.0f", s->corr_iono)});
        else if (s->corr_geo == key)
            d.push_back({"Corrections", "this GEO's, none applied yet (no long-term correction for an ephemeris' IODE, no grid point around a pierce point)"});
        else if (!s->corr_why.empty()) d.push_back({"Corrections", s->corr_why});
    }
    return d;
}

std::unique_ptr<NavDec> make(int key, NavCtx* ctx) { return std::make_unique<SbasDec>(key, ctx); }
const NavReg reg_nav_sbas_l1(Sig::SBAS_L1, make);
const NavReg reg_nav_sbas_l1s(Sig::QZS_L1S, make);   // QZSS L1S: the same framing, the SLAS message types

// ---- self-tests ----

bool hex_bits(const char* h, uint8_t* b250) {
    for (int i = 0; i < MSG_BITS; i++) {
        const char c = h[i / 4];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return false;
        b250[i] = static_cast<uint8_t>((v >> (3 - i % 4)) & 1);
    }
    return true;
}
bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// every type through encode -> frame -> CRC check -> decode with random field values at
// the fields' resolution; the IGP bands' shape and their inverse
bool st_codec(std::string* why) {
    std::mt19937 rng(7);
    auto ri = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    auto rs = [&](int n, double lsb) { return ri(-(1 << (n - 1)), (1 << (n - 1)) - 1) * lsb; };
    uint8_t b[MSG_BITS];
    auto framed = [&](int pre) {
        frame(b, pre);
        return sbas_msg_check(b) == pre;
    };
    for (int it = 0; it < 100; it++) {
        const int pre = it % 3;
        MaskMsg k1, k2;
        for (int p = 1; p <= 210; p++)
            if (ri(0, 4) == 0) k1.pos.push_back(p);
        k1.iodp = ri(0, 3);
        encode(k1, b);
        if (!framed(pre) || msg_type(b) != 1) return *why = "MT1 frame", false;
        decode(b, &k2);
        if (k2.pos != k1.pos || k2.iodp != k1.iodp) return *why = "MT1 fields", false;
        FastMsg f1, f2;
        f1.type = ri(2, 5);
        f1.iodf = ri(0, 3);
        f1.iodp = ri(0, 3);
        for (int i = 0; i < 13; i++) {
            f1.prc[i] = rs(12, 0.125);
            f1.udrei[i] = ri(0, 15);
        }
        encode(f1, b);
        if (!framed(pre)) return *why = "MT2-5 frame", false;
        decode(b, &f2);
        for (int i = 0; i < 13; i++)
            if (f2.prc[i] != f1.prc[i] || f2.udrei[i] != f1.udrei[i] || f2.type != f1.type || f2.iodf != f1.iodf || f2.iodp != f1.iodp)
                return *why = "MT2-5 fields", false;
        IntegMsg i1, i2;
        for (int j = 0; j < 4; j++) i1.iodf[j] = ri(0, 3);
        for (int j = 0; j < MAX_SLOTS; j++) i1.udrei[j] = ri(0, 15);
        encode(i1, b);
        if (!framed(pre)) return *why = "MT6 frame", false;
        decode(b, &i2);
        if (!std::equal(i1.udrei, i1.udrei + MAX_SLOTS, i2.udrei) || !std::equal(i1.iodf, i1.iodf + 4, i2.iodf)) return *why = "MT6 fields", false;
        DegrMsg d1, d2;
        d1.t_lat = ri(0, 15);
        d1.iodp = ri(0, 3);
        for (int j = 0; j < MAX_SLOTS; j++) d1.ai[j] = ri(0, 15);
        encode(d1, b);
        if (!framed(pre)) return *why = "MT7 frame", false;
        decode(b, &d2);
        if (d2.t_lat != d1.t_lat || d2.iodp != d1.iodp || !std::equal(d1.ai, d1.ai + MAX_SLOTS, d2.ai)) return *why = "MT7 fields", false;
        GeoNav g1, g2;
        g1.iodn = ri(0, 255);
        g1.t0 = ri(0, 5399) * 16.0;
        g1.ura = ri(0, 15);
        g1.x = rs(30, 0.08);
        g1.y = rs(30, 0.08);
        g1.z = rs(25, 0.4);
        g1.vx = rs(17, 0.000625);
        g1.vy = rs(17, 0.000625);
        g1.vz = rs(18, 0.004);
        g1.ax = rs(10, 0.0000125);
        g1.ay = rs(10, 0.0000125);
        g1.az = rs(10, 0.0000625);
        g1.af0 = rs(12, P2_31);
        g1.af1 = rs(8, P2_40);
        encode(g1, b);
        if (!framed(pre)) return *why = "MT9 frame", false;
        decode(b, &g2);
        if (g2.iodn != g1.iodn || g2.t0 != g1.t0 || g2.ura != g1.ura || g2.x != g1.x || g2.y != g1.y || g2.z != g1.z || g2.vx != g1.vx ||
            g2.vy != g1.vy || g2.vz != g1.vz || g2.ax != g1.ax || g2.ay != g1.ay || g2.az != g1.az || g2.af0 != g1.af0 || g2.af1 != g1.af1)
            return *why = "MT9 fields", false;
        UtcMsg u1, u2;
        u1.A1 = rs(24, P2_50);
        u1.A0 = rs(32, P2_30);
        u1.tot = ri(0, 255) * 4096.0;
        u1.wnt = ri(0, 255);
        u1.dtls = ri(-128, 127);
        u1.wnlsf = ri(0, 255);
        u1.dn = ri(0, 255);
        u1.dtlsf = ri(-128, 127);
        u1.utc_id = ri(0, 7);
        u1.tow = ri(0, 604799);
        u1.wn = ri(0, 1023);
        u1.glo_ind = ri(0, 1);
        encode(u1, b);
        if (!framed(pre)) return *why = "MT12 frame", false;
        decode(b, &u2);
        if (u2.A1 != u1.A1 || u2.A0 != u1.A0 || u2.tot != u1.tot || u2.wnt != u1.wnt || u2.dtls != u1.dtls || u2.wnlsf != u1.wnlsf ||
            u2.dn != u1.dn || u2.dtlsf != u1.dtlsf || u2.utc_id != u1.utc_id || u2.tow != u1.tow || u2.wn != u1.wn || u2.glo_ind != u1.glo_ind)
            return *why = "MT12 fields", false;
        AlmMsg a1, a2;
        for (GeoAlm& e : a1.e) {
            e.data_id = ri(0, 3);
            e.prn = ri(0, 255);
            e.health = ri(0, 255);
            e.x = rs(15, 2600);
            e.y = rs(15, 2600);
            e.z = rs(9, 26000);
            e.vx = rs(3, 10);
            e.vy = rs(3, 10);
            e.vz = rs(4, 40.96);
        }
        a1.t0 = ri(0, 1349) * 64.0;
        encode(a1, b);
        if (!framed(pre)) return *why = "MT17 frame", false;
        decode(b, &a2);
        for (int j = 0; j < 3; j++) {
            const GeoAlm &x = a1.e[j], &y = a2.e[j];
            if (x.data_id != y.data_id || x.prn != y.prn || x.health != y.health || x.x != y.x || x.y != y.y || x.z != y.z || x.vx != y.vx ||
                x.vy != y.vy || x.vz != y.vz)
                return *why = "MT17 fields", false;
        }
        if (a2.t0 != a1.t0) return *why = "MT17 t0", false;
        IgpMaskMsg m1, m2;
        m1.nbands = ri(0, 11);
        m1.band = ri(0, 10);
        m1.iodi = ri(0, 3);
        for (uint8_t& v : m1.mask) v = static_cast<uint8_t>(ri(0, 1));
        encode(m1, b);
        if (!framed(pre)) return *why = "MT18 frame", false;
        decode(b, &m2);
        if (m2.nbands != m1.nbands || m2.band != m1.band || m2.iodi != m1.iodi || !std::equal(m1.mask, m1.mask + 201, m2.mask)) return *why = "MT18 fields", false;
        auto half = [&](LongHalf* h) {
            h->vcode = ri(0, 1);
            h->iodp = ri(0, 3);
            for (int k = 0; k < 2; k++) {
                h->s[k].slot = ri(0, 51);
                h->s[k].iode = ri(0, 255);
                const int n = h->vcode ? 11 : 9;
                h->s[k].dx = rs(n, 0.125);
                h->s[k].dy = rs(n, 0.125);
                h->s[k].dz = rs(n, 0.125);
                h->s[k].daf0 = rs(h->vcode ? 11 : 10, P2_31);
            }
            if (h->vcode) {
                h->s[1] = LongSat{};
                h->dvx = rs(8, P2_11);
                h->dvy = rs(8, P2_11);
                h->dvz = rs(8, P2_11);
                h->daf1 = rs(8, P2_39);
                h->t0 = ri(0, 5399) * 16.0;
            }
        };
        auto same_half = [](const LongHalf& x, const LongHalf& y) {
            bool ok = x.vcode == y.vcode && x.iodp == y.iodp;
            for (int k = 0; k < (x.vcode ? 1 : 2); k++)
                ok = ok && x.s[k].slot == y.s[k].slot && x.s[k].iode == y.s[k].iode && x.s[k].dx == y.s[k].dx && x.s[k].dy == y.s[k].dy &&
                     x.s[k].dz == y.s[k].dz && x.s[k].daf0 == y.s[k].daf0;
            if (x.vcode) ok = ok && x.dvx == y.dvx && x.dvy == y.dvy && x.dvz == y.dvz && x.daf1 == y.daf1 && x.t0 == y.t0;
            return ok;
        };
        LongMsg l1, l2;
        half(&l1.h[0]);
        half(&l1.h[1]);
        encode(l1, b);
        if (!framed(pre)) return *why = "MT25 frame", false;
        decode(b, &l2);
        if (!same_half(l1.h[0], l2.h[0]) || !same_half(l1.h[1], l2.h[1])) return *why = "MT25 fields", false;
        MixedMsg x1, x2;
        for (int i = 0; i < 6; i++) {
            x1.prc[i] = rs(12, 0.125);
            x1.udrei[i] = ri(0, 15);
        }
        x1.iodp = ri(0, 3);
        x1.blk = ri(0, 3);
        x1.iodf = ri(0, 3);
        half(&x1.lt);
        encode(x1, b);
        if (!framed(pre)) return *why = "MT24 frame", false;
        decode(b, &x2);
        for (int i = 0; i < 6; i++)
            if (x2.prc[i] != x1.prc[i] || x2.udrei[i] != x1.udrei[i]) return *why = "MT24 fields", false;
        if (x2.iodp != x1.iodp || x2.blk != x1.blk || x2.iodf != x1.iodf || !same_half(x1.lt, x2.lt)) return *why = "MT24 fields", false;
        IonoMsg o1, o2;
        o1.band = ri(0, 10);
        o1.block = ri(0, 13);
        o1.iodi = ri(0, 3);
        for (int i = 0; i < 15; i++) {
            o1.dnu[i] = ri(0, 9) == 0;
            o1.delay[i] = o1.dnu[i] ? 0 : ri(0, 510) * 0.125;
            o1.givei[i] = ri(0, 15);
        }
        encode(o1, b);
        if (!framed(pre)) return *why = "MT26 frame", false;
        decode(b, &o2);
        for (int i = 0; i < 15; i++)
            if (o2.dnu[i] != o1.dnu[i] || o2.delay[i] != o1.delay[i] || o2.givei[i] != o1.givei[i]) return *why = "MT26 fields", false;
        if (o2.band != o1.band || o2.block != o1.block || o2.iodi != o1.iodi) return *why = "MT26 fields", false;
        SlasStations s1, s2;
        for (int i = 0; i < 5; i++) {
            s1.code[i] = ri(0, 63);
            s1.lat[i] = rs(15, 0.005);
            s1.lon[i] = 115.0 + rs(15, 0.005);
            s1.hgt[i] = ri(0, 63) * 50.0 - 100;
        }
        encode(s1, b);
        if (!framed(pre)) return *why = "MT47 frame", false;
        decode(b, &s2);
        for (int i = 0; i < 5; i++)
            if (s2.code[i] != s1.code[i] || !near(s2.lat[i], s1.lat[i], 1e-9) || !near(s2.lon[i], s1.lon[i], 1e-9) || s2.hgt[i] != s1.hgt[i])
                return *why = "MT47 fields", false;
        SlasDgps q1, q2;
        q1.iodp = ri(0, 3);
        q1.iodi = ri(0, 3);
        q1.gms = ri(0, 63);
        q1.gms_health = ri(0, 1);
        for (uint8_t& v : q1.sv) v = static_cast<uint8_t>(ri(0, 1));
        for (double& v : q1.prc) v = rs(12, 0.04);
        encode(q1, b);
        if (!framed(pre)) return *why = "MT50 frame", false;
        decode(b, &q2);
        if (q2.iodp != q1.iodp || q2.iodi != q1.iodi || q2.gms != q1.gms || q2.gms_health != q1.gms_health || !std::equal(q1.sv, q1.sv + 23, q2.sv))
            return *why = "MT50 fields", false;
        for (int i = 0; i < 14; i++)
            if (!near(q2.prc[i], q1.prc[i], 1e-9)) return *why = "MT50 PRC", false;
        SlasIod v1, v2;
        v1.iodi = ri(0, 3);
        v1.iodp = ri(0, 3);
        for (int i = 0; i < 23; i++) {
            v1.sv[i] = static_cast<uint8_t>(ri(0, 1));
            v1.iod[i] = ri(0, 255);
        }
        encode(v1, b);
        if (!framed(pre)) return *why = "MT49 frame", false;
        decode(b, &v2);
        if (v2.iodi != v1.iodi || v2.iodp != v1.iodp || !std::equal(v1.sv, v1.sv + 23, v2.sv) || !std::equal(v1.iod, v1.iod + 23, v2.iod))
            return *why = "MT49 fields", false;
        SlasMask w1, w2;
        w1.iodp = ri(0, 3);
        for (uint8_t& v : w1.mask) v = static_cast<uint8_t>(ri(0, 1));
        encode(w1, b);
        if (!framed(pre)) return *why = "MT48 frame", false;
        decode(b, &w2);
        if (w2.iodp != w1.iodp || !std::equal(w1.mask, w1.mask + 181, w2.mask)) return *why = "MT48 fields", false;
    }
    // the IGP bands: 201 IGPs in bands 0-7, 200 in 8, 192 in 9 / 10 (the polar bands'
    // rows at 60-85 deg repeat some of bands 0-8: igp_bit gives the first); band 0 bit 1 =
    // 75 S 180 W, band 9 bit 192 = 85 N 150 E (DO-229 Table A-15)
    int tot = 0;
    for (int bd = 0; bd < NUM_BANDS; bd++) {
        int n = 0;
        for (int i = 1; i <= 201; i++) {
            int la, lo, b2, i2, la2, lo2;
            if (!igp_of(bd, i, &la, &lo)) continue;
            n++;
            if (!igp_bit(la, lo, &b2, &i2) || !igp_of(b2, i2, &la2, &lo2) || la2 != la || lo2 != lo || (bd <= 8 && (b2 != bd || i2 != i)))
                return *why = "IGP " + std::to_string(bd) + "/" + std::to_string(i) + ": not found back", false;
        }
        if (n != (bd <= 7 ? 201 : bd == 8 ? 200 : 192)) return *why = "IGP band " + std::to_string(bd) + ": " + std::to_string(n) + " points", false;
        tot += n;
    }
    int la, lo;
    if (!igp_of(0, 1, &la, &lo) || la != -75 || lo != -180 || !igp_of(9, 192, &la, &lo) || la != 85 || lo != 150) return *why = "IGP corners", false;
    *why = "16 message types x 100 random field sets round trip; " + std::to_string(tot) + " IGPs in 11 bands";
    return true;
}

// independent check values: the research's own encoder's 6-message stream (scripts/sbas.py,
// codes/sbas_example_stream.txt) - our encoder must make the same bits, our decoder read
// its values; and real MSAS messages (PRN 129 / 137, 2011: the Furuno GW10 log in RTKLIB's
// BSD-2 test data, test/data/rcvraw/gw10_20110121.sbas, as the research's verifier decoded
// them - SPEC VERIFICATION V.4)
bool st_vectors(std::string* why) {
    static const char* EX[6] = {"53fc0000000000000000000000000000000000000000000000000000018036c0",
                                "9a04a0400000000000000000000000000100000000000000000000009b2f4240",
                                "c6245c008493fd040cd33ffb7ff5ed0fee0fdafc00d1fd7fc007ca01c3f42240",
                                "53447a814a85331400001122167f595100000000000000000000015163c05180",
                                "9a3000000fffffffed8d944a241c4baa32730a00000000000000000008771a80",
                                "c60000000000000000000000000000000000000000000000000000003da81e00"};
    uint8_t b[MSG_BITS], e[MSG_BITS];
    for (int i = 0; i < 6; i++) {
        if (!hex_bits(EX[i], b) || sbas_msg_check(b) != i % 3) return *why = "example message " + std::to_string(i) + ": CRC / preamble", false;
    }
    auto same = [&](int i) {
        hex_bits(EX[i], b);
        return std::equal(b, b + MSG_BITS, e);
    };
    encode_null(e, 63);
    frame(e, 0);
    if (!same(0)) return *why = "example MT63 re-encoded differs", false;
    MaskMsg k;
    k.pos = {3, 5, 12, 122};
    k.iodp = 2;
    encode(k, e);
    frame(e, 1);
    if (!same(1)) return *why = "example MT1 re-encoded differs", false;
    GeoNav g;   // the IGS RINEX GEO-nav example (PRN 122, 2003-10-18 00:01:04) the research encoded
    g.iodn = 23;
    g.t0 = 64;
    g.ura = 2;
    g.x = 2.482832392e7;
    g.y = -3.408920872e7;
    g.z = -1.65056e4;
    g.vx = -0.359375;
    g.vy = -1.480625;
    g.vz = 0.836;
    g.ax = -1.375e-4;
    g.ay = -5e-5;
    g.az = 6.25e-5;
    g.af0 = -1.005828380585e-7;
    g.af1 = 6.366462912410e-12;
    encode(g, e);
    frame(e, 2);
    if (!same(2)) return *why = "example MT9 re-encoded differs", false;
    AlmMsg a;
    a.e[0] = {0, 122, 0x81, 2.48e7, -3.41e7, 0, 0, 0, 0};
    a.e[1] = {0, 137, 0x10, -2.53e7, 3.37e7, 0, 0, 0, 0};
    a.t0 = 86336;
    encode(a, e);
    frame(e, 0);
    if (!same(3)) return *why = "example MT17 re-encoded differs", false;
    UtcMsg u;
    u.A1 = 3 * P2_50;
    u.A0 = -5 * P2_30;
    u.tot = 405504;
    u.wnt = 101;
    u.dtls = 18;
    u.wnlsf = 137;
    u.dn = 7;
    u.dtlsf = 18;
    u.utc_id = 7;
    u.tow = 345678;
    u.wn = 389;
    encode(u, e);
    frame(e, 1);
    if (!same(4)) return *why = "example MT12 re-encoded differs", false;
    encode_null(e, 0);
    frame(e, 2);
    if (!same(5)) return *why = "example MT0 re-encoded differs", false;
    // the real ones
    struct Real {
        const char* hex;
        int mt;
    };
    static const Real R[] = {{"9a25c80c8d3f574632853c69a015eebff2d7df580018fe3fcff79c38c3f51540", 9},
                             {"534481209ee0a2a402001124130652257fc00000000000000000000675d1a340", 17},
                             {"c605fffffffc00000000000000000000000202000000000000000000ff8f5400", 1},
                             {"5348df0000000000fc0000ffc0007ff0003ffc001ffc0007ff8003ff972d5300", 18},
                             {"9a6a0817a09d03e81b809c0ff0df86fc23c0ee06682b411c06e02fe0200ac780", 26},
                             {"536631900c097fe01381827e8081af800000000000000000000000002819ac80", 25},
                             {"c61c73ffffffffffffffffffffffffffffffffc000000000000000000f718c40", 7},
                             {"5308dffc010005ffc00dffc009ffdffc001ffdffdfffbabbbbbb9bbb83a9ce00", 2}};
    for (const Real& r : R)
        if (!hex_bits(r.hex, b) || sbas_msg_check(b) < 0 || msg_type(b) != r.mt) return *why = "real MSAS MT" + std::to_string(r.mt) + ": CRC", false;
    hex_bits(R[0].hex, b);
    decode(b, &g);
    double la, lo, h;
    ecef_to_lla(Vec3{g.x, g.y, g.z}, &la, &lo, &h);
    if (g.t0 != 1600 || g.ura != 6 || !near(norm(Vec3{g.x, g.y, g.z}), 42156.6e3, 100) || !near(lo, 140.06, 0.01) || !near(g.z, 35.9e3, 100) ||
        !near(g.af0, -1.863e-7, 1e-10) || !near(g.af1, -2.638e-11, 1e-13))
        return *why = "real MSAS MT9 fields", false;
    hex_bits(R[1].hex, b);
    decode(b, &a);
    ecef_to_lla(Vec3{a.e[0].x, a.e[0].y, a.e[0].z}, &la, &lo, &h);
    double la2, lo2;
    ecef_to_lla(Vec3{a.e[1].x, a.e[1].y, a.e[1].z}, &la2, &lo2, &h);
    if (a.t0 != 1600 || a.e[0].prn != 129 || a.e[0].health != 0x20 || !near(lo, 140.1, 0.06) || a.e[1].prn != 137 || a.e[1].health != 0x20 ||
        !near(lo2, 145.0, 0.06) || a.e[2].prn != 0)
        return *why = "real MSAS MT17 fields", false;
    hex_bits(R[2].hex, b);
    decode(b, &k);
    std::vector<int> want;
    for (int p = 2; p <= 32; p++) want.push_back(p);
    want.push_back(129);
    want.push_back(137);
    if (k.pos != want || k.iodp != 3) return *why = "real MSAS MT1 mask", false;
    hex_bits(R[3].hex, b);
    IgpMaskMsg im;
    decode(b, &im);
    int nig = 0;
    for (uint8_t v : im.mask) nig += v;
    if (im.nbands != 3 || im.band != 7 || im.iodi != 3 || nig != 73) return *why = "real MSAS MT18", false;
    hex_bits(R[4].hex, b);
    IonoMsg io;
    decode(b, &io);
    static const int GV[15] = {13, 13, 13, 14, 14, 15, 15, 15, 14, 14, 13, 13, 14, 14, 15};
    if (io.band != 8 || io.block != 2 || io.iodi != 3 || !std::equal(GV, GV + 15, io.givei)) return *why = "real MSAS MT26", false;
    hex_bits(R[5].hex, b);
    LongMsg lm;
    decode(b, &lm);
    const LongHalf& lh = lm.h[0];
    if (lh.vcode != 1 || lh.s[0].slot != 6 || lh.s[0].iode != 50 || lh.s[0].dx != 1.5 || lh.s[0].dy != 9.375 || lh.s[0].dz != -1.0 ||
        !near(lh.s[0].daf0 * C, 5.45, 0.01) || !near(lh.dvx, 0.0015, 1e-4) || !near(lh.dvy, 0.002, 1e-4) || !near(lh.dvz, -0.0015, 1e-4) ||
        lh.t0 != 1712 || lh.iodp != 3)
        return *why = "real MSAS MT25", false;
    hex_bits(R[6].hex, b);
    DegrMsg dm;
    decode(b, &dm);
    if (dm.t_lat != 1 || dm.iodp != 3 || dm.ai[0] != 15) return *why = "real MSAS MT7", false;
    *why = "the research's 6 example messages re-encoded bit for bit; 8 real MSAS messages (MT1, 2, 7, 9, 17, 18, 25, 26) = its verifier's values";
    return true;
}

// symbols -> the decoder: the research's example stream (its own encoder; noiseless,
// symbol phase 1, inverted), then a stream of ours with noise at Es/N0 +2 dB: messages,
// their types, the time (from a GPS subframe through the LNAV page hook), MT9 -> STATE
bool st_stream(std::string* why) {
    static const char* SYM =
        "3876e4f26b000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000003536c0d785cdf19dfb26edfbc70000000000000000000000000000000000000000000000000003bc70000"
        "0000000000000000000000000000000000000ec422f986d79c749e380a3fafab00ef272bade4f1d74bc7d40c6a3024ffc4d7"
        "e3ff1e118da7a94c40ea19413644826b00d7641531e123f26b00365e8aedc368a6941d79ff09806064cf16bb2df875602e47"
        "630fe37b700000003bfc28f324970931e27e808cc7000000000000000000000000000000000000000038408f94b596b38782"
        "da81908db000000000d94ffffffffffffc4d48bb8beb8c26e30a04689025b0bc20837747fd51edc000000000000000000000"
        "00000000000000ef2abc39ed7f92e36c00000000000000000000000000000000000000000000000000000000000000000000"
        "00000000000000000000000000000000000000d9a3672df665";
    {
        NavCtx ctx;
        auto d = make_navdec(Sig::SBAS_L1, sat_key(Sys::SBAS, 122), 122, &ctx);
        if (!d) return *why = "no decoder", false;
        int64_t k = 0;
        d->epoch(k++, cf(0.3f, 0), true, 0);   // (symbol phase 1)
        for (int i = 0; i < 3000; i++) {
            const char c = SYM[i / 4];
            const int v = c >= 'a' ? c - 'a' + 10 : c - '0';
            const float s = ((v >> (3 - i % 4)) & 1) ? 1.0f : -1.0f;   // (inverted: 1 -> +1)
            for (int r = 0; r < 2; r++) {
                ctx.host_t = static_cast<double>(k) / 1000;
                d->epoch(k++, cf(s, 0), true, 1000);
            }
        }
        const State* st = ctx.find_state<State>();
        const Geo* g = st && st->geo.count(sat_key(Sys::SBAS, 122)) ? &st->geo.at(sat_key(Sys::SBAS, 122)) : nullptr;
        // the stream's last message has no bits after it: 5 of 6 decided
        if (d->frames != 5 || d->sym_phase() != 1 || !g || g->n_mt[63] != 1 || g->n_mt[1] != 1 || g->n_mt[9] != 1 || g->n_mt[17] != 1 ||
            g->n_mt[12] != 1 || g->mask.size() != 4)
            return *why = "the research's stream: " + std::to_string(d->frames) + " messages", false;
    }
    // ours: 40 messages from GPS second s0, noise, symbol phase 0, the GEO at 125 ms
    std::mt19937 rng(3);
    std::normal_distribution<double> N(0, 1);
    const double s0 = 345600 - 96;   // (a multiple of 3: the first preamble 0x53; its time of day of 16 s, 96 = 64 + 32)
    std::vector<uint8_t> bits;
    std::vector<int> types;
    for (int i = 0; i < 40; i++) {
        uint8_t m[MSG_BITS];
        const int sel = i % 8;
        if (sel == 0) {
            MaskMsg k;
            k.pos = {1, 3, 7, 11, 122, 137};
            k.iodp = 1;
            encode(k, m);
        } else if (sel == 1) {
            FastMsg f;
            f.iodp = 1;
            for (int j = 0; j < 13; j++) {
                f.prc[j] = 0.125 * j;
                f.udrei[j] = 5;
            }
            encode(f, m);
        } else if (sel == 2) {
            GeoNav g;
            g.t0 = std::fmod(s0, 86400.0) - 16;
            g.ura = 15;
            g.x = 42164e3 * std::cos(2.5);
            g.y = 42164e3 * std::sin(2.5);
            encode(g, m);
        } else if (sel == 3) {
            AlmMsg a;
            a.e[0] = {0, 122, 0x81, 42164e3 * std::cos(2.5), 42164e3 * std::sin(2.5), 0, 0, 0, 0};
            a.t0 = std::fmod(s0, 86400.0) - 96;
            encode(a, m);
        } else if (sel == 4) {
            LongMsg l;
            l.h[0].vcode = 1;
            l.h[0].iodp = 1;
            l.h[0].s[0] = {2, 77, 1.0, -2.0, 0.5, 1e-8};
            l.h[0].t0 = std::fmod(s0, 86400.0);
            l.h[1].iodp = 1;
            encode(l, m);
        } else if (sel == 5) {
            encode_null(m, 0);
        } else {
            encode_null(m, 63);
        }
        frame(m, static_cast<int>(std::fmod(s0 + i, 3.0)));
        types.push_back(msg_type(m));
        bits.insert(bits.end(), m, m + MSG_BITS);
    }
    std::vector<uint8_t> sym(bits.size() * 2);
    unsigned reg = 0;
    conv_encode(bits.data(), static_cast<int>(bits.size()), sym.data(), CONV_STD, &reg);
    NavCtx ctx;
    const int key = sat_key(Sys::SBAS, 122);
    auto d = make_navdec(Sig::SBAS_L1, key, 122, &ctx);
    // host time = receive time - 100 s; GPS time from a GPS satellite's subframe 4 ending at
    // TOW s0 + 6 (its transit 77 ms, as the hook assumes) - after the channel began (one
    // from before it isn't taken: nav_sbas.cpp resolve_time)
    const double transit = 0.125;
    const double h_gps = (s0 + 6) + GPS_TRANSIT + 0.005 - 100;
    bool paged = false;
    const double sig = std::pow(10.0, -2.0 / 20);   // Es/N0 +2 dB per symbol
    for (size_t i = 0; i < sym.size(); i++)
        for (int r = 0; r < 2; r++) {
            const int64_t k = static_cast<int64_t>(2 * i) + r;
            ctx.host_t = s0 + k / 1000.0 + transit - 100;
            if (!paged && ctx.host_t >= h_gps) {
                paged = true;
                uint32_t w[10] = {};
                w[1] = static_cast<uint32_t>((s0 + 6) / 6) << 7;
                const double h = ctx.host_t;
                ctx.host_t = h_gps;
                gps_page(w, 5, &ctx);
                ctx.host_t = h;
            }
            const double v = (sym[i] ? -1.0 : 1.0) + sig * N(rng);   // (two epochs: the symbol's noise sigma^2 = sig^2 / 2)
            d->epoch(k, cf(static_cast<float>(-0.5 * v), static_cast<float>(0.3 * N(rng))), true, 1000);
        }
    const State* st = ctx.find_state<State>();
    double t = 0;
    if (d->frames < 36 || !d->time_known() || !d->time_at(1000 * 10, &t) || std::fabs(t - (s0 + 10)) > 1e-9)
        return *why = "our stream: " + std::to_string(d->frames) + " of 40 messages, time " + (d->time_known() ? fmt("%.3f", t - s0) : "unknown"), false;
    const auto ie = ctx.eph.find(key);
    if (ie == ctx.eph.end() || ie->second.kind != Eph::Kind::STATE || std::fabs(ie->second.toe - (s0 - 16)) > 1e-6 || ie->second.ura != 15)
        return *why = "our stream: MT9 -> ephemeris", false;
    const Geo& g = st->geo.at(key);
    if (g.mask.size() != 6 || g.fc[3].udrei != 5 || g.fc[3].prc != 0.375 || g.lc[1].iode != 77 || g.lc[1].d.y != -2.0 || g.test_t < 0 ||
        !ctx.alm.count(key))
        return *why = "our stream: the corrections' state", false;
    *why = "the research's stream 5 / 5 decided messages; ours at Es/N0 +2 dB " + std::to_string(d->frames) + " / 40, its time and MT9 / MT17 / mask / corrections";
    return true;
}

// QZSS L1S: SLAS messages (IS-QZSS-L1S-009) as a stream through the decoder of QZS_L1S -
// the satellite's key is its QZSS C/A satellite's, nothing goes into ctx->eph
bool st_l1s(std::string* why) {
    std::vector<uint8_t> bits;
    for (int i = 0; i < 12; i++) {
        uint8_t m[MSG_BITS];
        switch (i % 6) {
        case 0: {
            SlasStations q;
            for (int k = 0; k < 5; k++) {
                q.code[k] = k < 2 ? k : 63;
                q.lat[k] = 43.15 - 5 * k;
                q.lon[k] = 141.22 - k;
                q.hgt[k] = 50;
            }
            encode(q, m);
            break;
        }
        case 1: {
            SlasMask q;
            q.iodp = 1;
            for (int k : {0, 2, 4, 64 + 1}) q.mask[k] = 1;   // GPS 1, 3, 5; QZSS 194
            encode(q, m);
            break;
        }
        case 2: {
            SlasDgps q;
            q.gms = 1;
            for (int k = 0; k < 4; k++) {
                q.sv[k] = 1;
                q.prc[k] = 0.04 * (k + 1);
            }
            encode(q, m);
            break;
        }
        case 3: {
            SlasHealth q;
            q.h[2] = 1;
            encode(q, m);
            break;
        }
        case 4: encode_null(m, 43); break;
        default: encode_null(m, 63); break;
        }
        frame(m, i % 3);
        bits.insert(bits.end(), m, m + MSG_BITS);
    }
    std::vector<uint8_t> sym(bits.size() * 2);
    unsigned reg = 0;
    conv_encode(bits.data(), static_cast<int>(bits.size()), sym.data(), CONV_STD, &reg);
    NavCtx ctx;
    const int key = sat_key(Sys::QZSS, 194);
    auto d = make_navdec(Sig::QZS_L1S, key, 184, &ctx);
    if (!d) return *why = "no L1S decoder", false;
    for (size_t i = 0; i < sym.size(); i++)
        for (int r = 0; r < 2; r++) {
            const int64_t k = static_cast<int64_t>(2 * i + r);
            ctx.host_t = k / 1000.0;
            d->epoch(k, cf(sym[i] ? -1.0f : 1.0f, 0), true, 1000);
        }
    const State* st = ctx.find_state<State>();
    if (!st || !st->geo.count(key)) return *why = "L1S: no state", false;
    const Geo& g = st->geo.at(key);
    int nm = 0;
    for (uint8_t v : g.smask.mask) nm += v;
    if (d->frames < 11 || !g.l1s || g.stations.size() != 2 || nm != 4 || !g.dgps.count(1) || std::fabs(g.dgps.at(1).prc[3] - 0.16) > 1e-9 ||
        !g.shealth.h[2] || g.dc_reports < 1 || !ctx.eph.empty())
        return *why = "L1S: " + std::to_string(d->frames) + " of 12 messages, its state", false;
    *why = std::to_string(d->frames) + " / 12 SLAS messages (MT47, 48, 50, 51, 43, 63): stations, mask, DGPS, health; no ephemeris touched";
    return true;
}

// the decoder's own troubles: the epochs slipping one (1 ms) against the symbols mid-stream
// (it takes the other phase and decodes on, the slip a timing jump; before: nothing decoded
// again), the Es/N0 it shows against the true one, and GPS time going back (a looping
// recording's seam: the SBAS time follows the next subframes, not a minute later)
bool st_robust(std::string* why) {
    std::mt19937 rng(5);
    std::normal_distribution<double> N(0, 1);
    const double s0 = 345600 - 96;
    std::vector<uint8_t> bits;
    for (int i = 0; i < 40; i++) {
        uint8_t m[MSG_BITS];
        if (i % 2) {
            encode_null(m, 63);
        } else {
            MaskMsg k;
            k.pos = {1, 3, 5};
            k.iodp = 2;
            encode(k, m);
        }
        frame(m, static_cast<int>(std::fmod(s0 + i, 3.0)));
        bits.insert(bits.end(), m, m + MSG_BITS);
    }
    std::vector<uint8_t> sym(bits.size() * 2);
    unsigned reg = 0;
    conv_encode(bits.data(), static_cast<int>(bits.size()), sym.data(), CONV_STD, &reg);
    NavCtx ctx;
    const int key = sat_key(Sys::SBAS, 126);
    auto d = make_navdec(Sig::SBAS_L1, key, 126, &ctx);
    const double sig = std::pow(10.0, -8.0 / 20);   // Es/N0 8 dB (two epochs per symbol: its noise sigma^2 = sig^2 / 2)
    int64_t k = 0;
    for (size_t e = 0; e < sym.size() * 2; e++) {
        if (e == 30001) continue;   // (one epoch lost mid-symbol at 15 s: every later one a ms early)
        const double v = (sym[e / 2] ? -1.0 : 1.0) + sig * N(rng);
        ctx.host_t = static_cast<double>(k) / 1000;
        d->epoch(k++, cf(static_cast<float>(0.5 * v), 0), true, 1000);
    }
    double es = -99;
    for (const auto& [l, v] : d->details())
        if (l == "Symbols") es = std::atof(v.c_str() + 6);   // "Es/N0 x dB"
    bool told = false;
    for (const std::string& n : ctx.notes) told = told || n.find("1 ms slip") != std::string::npos;
    if (d->frames < 30 || d->time_jumps != 1 || std::fabs(d->last_jump_s + 0.001) > 1e-9 || !told)
        return *why = "slip: " + std::to_string(d->frames) + " of 40 messages, " + std::to_string(d->time_jumps) + " timing jumps", false;
    if (std::fabs(es - 8) > 1) return *why = fmt("Es/N0 shown %.1f dB for 8", es), false;
    // GPS time back by 120 s between two subframes of G05: kept out once, taken the next
    // time; a burst of lower ones (rebuilt at a bit sync) then the live one: not taken
    NavCtx c2;
    uint32_t w[10] = {};
    auto page = [&](double tow_s, double host) {
        w[1] = static_cast<uint32_t>(tow_s / 6) << 7;
        c2.host_t = host;
        gps_page(w, sat_key(Sys::GPS, 5), &c2);
        return c2.state<State>().gps_off;
    };
    const double h0 = 1200 + GPS_TRANSIT + 0.005 - 100;   // offset 100 s
    page(1200, h0);
    page(1206, h0 + 6);
    if (std::fabs(page(1092, h0 + 12) - 100) > 1e-6 || std::fabs(page(1098, h0 + 18) + 20) > 1e-6)
        return *why = "GPS time back: not followed at the next subframe", false;
    page(1110, h0 + 30);
    page(1104, h0 + 30);   // (a rebuilt one: 6 s older, offset -26)
    if (std::fabs(page(1110, h0 + 30) + 20) > 1e-6 || std::fabs(page(1116, h0 + 36) + 20) > 1e-6)
        return *why = "GPS time: a rebuilt subframe taken", false;
    *why = std::to_string(d->frames) + " / 40 messages across a 1 ms slip (a -1 ms timing jump), Es/N0 shown " + fmt("%.1f dB for 8", es) +
           "; GPS time back 120 s followed at the next subframe, a rebuilt one kept out";
    return true;
}

const SelftestReg st_nav_sbas_codec("sbas_codec", st_codec);
const SelftestReg st_nav_sbas_robust("sbas_robust", st_robust);
const SelftestReg st_nav_sbas_l1s("sbas_l1s", st_l1s);
const SelftestReg st_nav_sbas_vectors("sbas_vectors", st_vectors);
const SelftestReg st_nav_sbas_stream("sbas_stream", st_stream);

}  // namespace nav_sbas_impl
}  // namespace

}  // namespace gnss
