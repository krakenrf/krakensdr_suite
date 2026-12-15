// BeiDou B1C (BDS-SIS-ICD-B1C-1.0 5.2, Tables 5-2..5-4) and B1I
// (BDS-SIS-ICD-B1I-3.0 4.3, Table 4-1, 5.2.1) ranging codes

#include "codes_bds.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>

namespace gnss {

namespace {
namespace codes_bds_impl {

// (w, p) of a truncated Weil code + the ICD's check values (first / last 24
// chips, octal as printed, first chip = MSB)
struct WeilRow {
    uint16_t w, p;
    uint32_t first24, last24;
};

// <generated name="bds_b1c"> tests/codes/make_tables.py: BDS-SIS-ICD-B1C-1.0 Table 5-2 (data), 5-3 (pilot), 5-4 (pilot secondary)
const WeilRow b1c_data[BDS_PRN_MAX] = {
    {2678, 699, 053773116, 042711657},  // 1
    {4802, 694, 032235341, 017306122},  // 2
    {958, 7318, 017633713, 001145221},  // 3
    {859, 2127, 041551514, 005307430},  // 4
    {3843, 715, 017205134, 046341377},  // 5
    {2232, 6682, 004254545, 060604443},  // 6
    {124, 7850, 070663435, 050500234},  // 7
    {4352, 5495, 016701045, 027476454},  // 8
    {1816, 1162, 032132263, 070555612},  // 9
    {1126, 7682, 025432015, 043004057},  // 10
    {1860, 6792, 031711760, 007100551},  // 11
    {4800, 9973, 025604267, 015703521},  // 12
    {2267, 6596, 065705054, 012615632},  // 13
    {424, 2092, 024700370, 014267226},  // 14
    {4192, 19, 072405456, 025330122},  // 15
    {4333, 10151, 002621063, 015741134},  // 16
    {2656, 6297, 000506754, 062665617},  // 17
    {4148, 5766, 044317266, 007251312},  // 18
    {243, 2359, 014463723, 026526763},  // 19
    {1330, 7136, 070234110, 033737311},  // 20
    {1593, 1706, 062002462, 034564677},  // 21
    {1470, 2128, 052312612, 030142557},  // 22
    {882, 6827, 034500023, 052015335},  // 23
    {3202, 693, 077312776, 056550366},  // 24
    {5095, 9729, 003712305, 004531416},  // 25
    {2546, 1620, 002501573, 000717773},  // 26
    {1733, 6805, 066632544, 065070030},  // 27
    {4795, 534, 000447425, 065742570},  // 28
    {4577, 712, 050643132, 047674377},  // 29
    {1627, 1929, 075652754, 045534064},  // 30
    {3638, 5355, 040610704, 003636755},  // 31
    {2553, 6139, 060523643, 052040645},  // 32
    {3646, 6339, 030522043, 036645510},  // 33
    {1087, 1470, 006337743, 054551553},  // 34
    {1843, 6867, 041375664, 026065254},  // 35
    {216, 7851, 020200053, 003373656},  // 36
    {2245, 1162, 022017103, 015754234},  // 37
    {726, 7659, 067327102, 036032344},  // 38
    {1966, 1156, 007154144, 000456573},  // 39
    {670, 2672, 045367715, 020772116},  // 40
    {4130, 6043, 046775773, 004657766},  // 41
    {53, 2862, 037123271, 011652043},  // 42
    {4830, 180, 034054132, 063673657},  // 43
    {182, 2663, 036632600, 006140620},  // 44
    {2181, 6940, 043776172, 042103455},  // 45
    {2006, 1645, 013675272, 071143561},  // 46
    {1080, 1582, 053755564, 007122624},  // 47
    {2288, 951, 060621674, 032065524},  // 48
    {2027, 6878, 022415634, 047205733},  // 49
    {271, 7701, 037363473, 071732000},  // 50
    {915, 1823, 077262176, 011057010},  // 51
    {497, 2391, 057132462, 060447016},  // 52
    {139, 2606, 013314107, 077551540},  // 53
    {3693, 822, 054474504, 054256322},  // 54
    {2054, 6403, 076023074, 061777241},  // 55
    {4342, 239, 060652454, 037175533},  // 56
    {3342, 442, 031371623, 000254400},  // 57
    {2592, 6769, 052134040, 051277171},  // 58
    {1007, 2560, 041013755, 057767521},  // 59
    {310, 2502, 020323763, 060063316},  // 60
    {4203, 5072, 052445270, 012771226},  // 61
    {455, 7268, 050735662, 051142373},  // 62
    {4318, 341, 027571255, 047160627},  // 63
};
const WeilRow b1c_pilot[BDS_PRN_MAX] = {
    {796, 7575, 071676756, 013053205},  // 1
    {156, 2369, 060334021, 046604773},  // 2
    {4198, 5688, 024562714, 060007065},  // 3
    {3941, 539, 061011650, 023616424},  // 4
    {1374, 2270, 067337730, 066243127},  // 5
    {1338, 7306, 023762642, 033630334},  // 6
    {1833, 6457, 025365366, 043456307},  // 7
    {2521, 6254, 057226722, 076521063},  // 8
    {3175, 5644, 072643175, 052465264},  // 9
    {168, 7119, 000236125, 076142064},  // 10
    {2715, 1402, 012071371, 060232627},  // 11
    {4408, 5557, 061136116, 005607727},  // 12
    {3160, 5764, 036261215, 077737367},  // 13
    {2796, 1073, 013607013, 016031533},  // 14
    {459, 7001, 031010541, 055416670},  // 15
    {3594, 5910, 073163062, 033076260},  // 16
    {4813, 10060, 030250537, 073355574},  // 17
    {586, 2710, 056226421, 042437243},  // 18
    {1428, 1546, 026205736, 066470710},  // 19
    {2371, 6887, 002450570, 054366756},  // 20
    {2285, 1883, 066511327, 023666556},  // 21
    {3377, 5613, 006323465, 074622250},  // 22
    {4965, 5062, 010633350, 016402734},  // 23
    {3779, 1038, 010544206, 054230354},  // 24
    {4547, 10170, 043714115, 037167223},  // 25
    {1646, 6484, 055641056, 056136734},  // 26
    {1430, 1718, 026572456, 062211315},  // 27
    {607, 2535, 075123401, 040615033},  // 28
    {2118, 1158, 070041254, 063213062},  // 29
    {4709, 526, 053034467, 003066540},  // 30
    {1149, 7331, 050733517, 030062510},  // 31
    {3283, 5844, 073077145, 034360276},  // 32
    {2473, 6423, 055454316, 045431517},  // 33
    {1006, 6968, 037137206, 047647044},  // 34
    {3670, 1280, 045724432, 033773217},  // 35
    {1817, 1838, 055560467, 077620561},  // 36
    {771, 1989, 013467065, 017327352},  // 37
    {2173, 6468, 024245150, 062223375},  // 38
    {740, 2091, 022265044, 067665257},  // 39
    {1433, 1581, 010003471, 027515010},  // 40
    {2458, 1453, 036537736, 037705710},  // 41
    {3459, 6252, 057706617, 076736116},  // 42
    {2155, 7122, 076411007, 077202566},  // 43
    {1205, 7711, 061643153, 025334277},  // 44
    {413, 7216, 050125760, 070220333},  // 45
    {874, 2113, 066657234, 022376763},  // 46
    {2463, 1095, 001350500, 031043217},  // 47
    {1106, 1628, 043621551, 020166102},  // 48
    {1590, 1713, 042435620, 016423062},  // 49
    {3873, 6102, 074327566, 031245527},  // 50
    {4026, 6123, 044553226, 037160613},  // 51
    {4272, 6070, 052231514, 003414402},  // 52
    {3556, 1115, 046576047, 004003162},  // 53
    {128, 8047, 046312270, 054703562},  // 54
    {1200, 6795, 004717127, 025225202},  // 55
    {130, 2575, 050407031, 031643432},  // 56
    {4494, 53, 010044104, 027063234},  // 57
    {1871, 1729, 036610123, 040756155},  // 58
    {3073, 6388, 073470741, 024774305},  // 59
    {4386, 682, 024072445, 051507057},  // 60
    {4098, 5565, 007765425, 012225744},  // 61
    {1923, 7160, 032242545, 062104320},  // 62
    {1176, 2277, 003210227, 056250500},  // 63
};
const WeilRow b1c_secondary[BDS_PRN_MAX] = {
    {269, 1889, 027516364, 067377026},  // 1
    {1448, 1268, 056523173, 022276405},  // 2
    {1028, 1593, 013575116, 064256064},  // 3
    {1324, 1186, 046450720, 022541050},  // 4
    {822, 1239, 012131561, 065326055},  // 5
    {5, 1930, 017464233, 072132153},  // 6
    {155, 176, 065053061, 004514276},  // 7
    {458, 1696, 071707375, 063530655},  // 8
    {310, 26, 034213032, 035460510},  // 9
    {959, 1344, 046160454, 071144703},  // 10
    {1238, 1271, 042153002, 045741561},  // 11
    {1180, 1182, 023004216, 034642255},  // 12
    {1288, 1381, 075723150, 024051066},  // 13
    {334, 1604, 031622150, 002232734},  // 14
    {885, 1333, 077044051, 016722614},  // 15
    {1362, 1185, 057236013, 004521371},  // 16
    {181, 31, 063564466, 062033045},  // 17
    {1648, 704, 070454263, 021634063},  // 18
    {838, 1190, 014276724, 064030307},  // 19
    {313, 1646, 034631517, 036355573},  // 20
    {750, 1385, 066647441, 022662277},  // 21
    {225, 113, 056655305, 007135537},  // 22
    {1477, 860, 044120321, 013737416},  // 23
    {309, 1656, 001401156, 077676406},  // 24
    {108, 1921, 071446113, 033352240},  // 25
    {1457, 1173, 065511011, 024006552},  // 26
    {149, 1928, 023206551, 020557017},  // 27
    {322, 57, 077770161, 014726030},  // 28
    {271, 150, 074540673, 017203546},  // 29
    {576, 1214, 071611373, 023731232},  // 30
    {1103, 1148, 037057206, 037773355},  // 31
    {450, 1458, 023025164, 041547173},  // 32
    {399, 1519, 041327640, 070714166},  // 33
    {241, 1635, 061120023, 046232706},  // 34
    {1045, 1257, 006234040, 037305130},  // 35
    {164, 1687, 074425523, 000744320},  // 36
    {513, 1382, 030506176, 007273204},  // 37
    {687, 1514, 042154245, 043674256},  // 38
    {422, 1, 011240471, 071100451},  // 39
    {303, 1583, 032430440, 002111760},  // 40
    {324, 1806, 045423343, 017414124},  // 41
    {495, 1664, 004254573, 055250612},  // 42
    {725, 1338, 000100444, 043330066},  // 43
    {780, 1111, 010223615, 050630424},  // 44
    {367, 1706, 047340430, 006777411},  // 45
    {882, 1543, 065721741, 051654600},  // 46
    {631, 1813, 056006024, 065061571},  // 47
    {37, 228, 042262216, 027652771},  // 48
    {647, 2871, 002226642, 074310663},  // 49
    {1043, 2884, 030472126, 075564321},  // 50
    {24, 1823, 044032145, 072312644},  // 51
    {120, 75, 054551571, 006432203},  // 52
    {134, 11, 040710042, 074277066},  // 53
    {136, 63, 001560736, 051754340},  // 54
    {158, 1937, 011725354, 054647123},  // 55
    {214, 22, 047676432, 011456125},  // 56
    {335, 1768, 025530310, 066634346},  // 57
    {340, 1526, 034717545, 061553336},  // 58
    {661, 1402, 051512234, 040357216},  // 59
    {889, 1445, 001645770, 063375367},  // 60
    {929, 1680, 005363453, 073263151},  // 61
    {1002, 1290, 076720135, 037304627},  // 62
    {1149, 1245, 024724407, 027051216},  // 63
};
// </generated>

// <generated name="bds_b1i"> tests/codes/make_tables.py: BDS-SIS-ICD-B1I-3.0 Table 4-1 (G2 stages added modulo 2; 0 = none) + the research's own check values (first / last 11 chips, octal; b1i_code_checkvalues.txt - NOT from the ICD)
const uint8_t b1i_taps[BDS_PRN_MAX][3] = {
    {1, 3, 0}, {1, 4, 0}, {1, 5, 0}, {1, 6, 0}, {1, 8, 0}, {1, 9, 0}, {1, 10, 0}, {1, 11, 0},  // 1-8
    {2, 7, 0}, {3, 4, 0}, {3, 5, 0}, {3, 6, 0}, {3, 8, 0}, {3, 9, 0}, {3, 10, 0}, {3, 11, 0},  // 9-16
    {4, 5, 0}, {4, 6, 0}, {4, 8, 0}, {4, 9, 0}, {4, 10, 0}, {4, 11, 0}, {5, 6, 0}, {5, 8, 0},  // 17-24
    {5, 9, 0}, {5, 10, 0}, {5, 11, 0}, {6, 8, 0}, {6, 9, 0}, {6, 10, 0}, {6, 11, 0}, {8, 9, 0},  // 25-32
    {8, 10, 0}, {8, 11, 0}, {9, 10, 0}, {9, 11, 0}, {10, 11, 0}, {1, 2, 7}, {1, 3, 4}, {1, 3, 6},  // 33-40
    {1, 3, 8}, {1, 3, 10}, {1, 3, 11}, {1, 4, 5}, {1, 4, 9}, {1, 5, 6}, {1, 5, 8}, {1, 5, 10},  // 41-48
    {1, 5, 11}, {1, 6, 9}, {1, 8, 9}, {1, 9, 10}, {1, 9, 11}, {2, 3, 7}, {2, 5, 7}, {2, 7, 9},  // 49-56
    {3, 4, 5}, {3, 4, 9}, {3, 5, 6}, {3, 5, 8}, {3, 5, 10}, {3, 5, 11}, {3, 6, 9},  // 57-63
};
const uint16_t b1i_check[BDS_PRN_MAX][2] = {
    {01455, 02065}, {02223, 00412}, {01514, 03625}, {02243, 02332}, {02257, 00656}, {01522, 03707}, {02254, 02363}, {01523, 00551},  // 1-8
    {02656, 00602}, {02424, 03612}, {01313, 00425}, {02444, 01132}, {02450, 03456}, {01325, 00507}, {02453, 01163}, {01324, 03751},  // 9-16
    {02565, 02052}, {01232, 03545}, {01226, 01021}, {02553, 02170}, {01225, 03514}, {02552, 01326}, {02505, 00772}, {02511, 02216},  // 17-24
    {01264, 01347}, {02512, 00723}, {01265, 02111}, {01246, 03701}, {02533, 00650}, {01245, 01234}, {02532, 03406}, {02527, 02334},  // 25-32
    {01251, 03750}, {02526, 01162}, {02524, 00601}, {01253, 02033}, {02525, 03457}, {03375, 00450}, {03107, 03440}, {03167, 01360},  // 33-40
    {03173, 03604}, {03170, 01331}, {00607, 03503}, {03046, 02200}, {03070, 02322}, {03026, 00520}, {03032, 02044}, {03031, 00571},  // 41-48
    {00746, 02343}, {03010, 00402}, {03004, 02166}, {03007, 00453}, {00770, 02261}, {03572, 03650}, {03433, 02010}, {03405, 02132},  // 49-56
    {03641, 01000}, {03677, 01122}, {03621, 03720}, {03635, 01244}, {03636, 03771}, {00141, 01143}, {03617, 03602},  // 57-63
};
// </generated>

constexpr int B1C_N = 10243;   // Legendre length, primary codes
constexpr int B1C_NS = 3607;   // secondary codes

// eq. 5-2: L(0) = 0, L(k) = 1 if k is a non-zero quadratic residue mod n
std::vector<uint8_t> legendre(int n) {
    std::vector<uint8_t> l(static_cast<size_t>(n), 0);
    for (int64_t x = 1; x <= n / 2; x++) l[static_cast<size_t>((x * x) % n)] = 1;
    return l;
}

const std::vector<uint8_t>& leg_primary() {
    static const std::vector<uint8_t> l = legendre(B1C_N);
    return l;
}
const std::vector<uint8_t>& leg_secondary() {
    static const std::vector<uint8_t> l = legendre(B1C_NS);
    return l;
}

// eq. 5-1, 5-3: c(n) = W((n + p - 1) mod N; w), W(k; w) = L(k) xor L((k + w) mod N)
std::vector<int8_t> weil(const std::vector<uint8_t>& l, const WeilRow& r, int len) {
    const int n = static_cast<int>(l.size());
    std::vector<int8_t> out(static_cast<size_t>(len));
    int k = (r.p - 1) % n, kw = (k + r.w) % n;
    for (int i = 0; i < len; i++) {
        out[static_cast<size_t>(i)] = (l[static_cast<size_t>(k)] ^ l[static_cast<size_t>(kw)]) ? -1 : 1;
        if (++k == n) k = 0;
        if (++kw == n) kw = 0;
    }
    return out;
}

// B1I Fig. 4-1: 11-stage registers, bit (11 - k) = stage k, both from
// 01010101010 at every epoch; G1 output = stage 11, G2 output = the Table 4-1
// stages added modulo 2; feedback (G1: 1,7,8,9,10,11; G2: 1,2,3,4,5,8,9,11)
// into stage 1
std::vector<int8_t> b1i_gold(int prn, int len) {
    unsigned sel = 0;
    for (int j = 0; j < 3; j++)
        if (b1i_taps[prn - 1][j]) sel |= 1u << (11 - b1i_taps[prn - 1][j]);
    unsigned r1 = 0x2AA, r2 = 0x2AA;
    std::vector<int8_t> out(static_cast<size_t>(len));
    for (int i = 0; i < len; i++) {
        const unsigned c = (r1 & 1u) ^ (static_cast<unsigned>(std::popcount(r2 & sel)) & 1u);
        out[static_cast<size_t>(i)] = c ? -1 : 1;
        r1 = ((static_cast<unsigned>(std::popcount(r1 & 0x41Fu)) & 1u) << 10) | (r1 >> 1);
        r2 = ((static_cast<unsigned>(std::popcount(r2 & 0x7CDu)) & 1u) << 10) | (r2 >> 1);
    }
    return out;
}

uint32_t chips_to_int(const std::vector<int8_t>& c, size_t from, size_t n) {
    uint32_t v = 0;
    for (size_t i = from; i < from + n; i++) v = (v << 1) | (c[i] < 0 ? 1u : 0u);
    return v;
}

// periodic correlation of two 2047-chip codes at every lag, bit-packed
// (sum = n - 2 * popcount(a xor b shifted)); true if every value is in {-65, -1, 63}
bool gold_three_valued(const std::vector<int8_t>& a, const std::vector<int8_t>& b) {
    constexpr int n = 2047, nw = (n + 63) / 64;
    uint64_t pa[nw] = {}, pb[2 * nw + 1] = {};
    for (int i = 0; i < n; i++) {
        if (a[static_cast<size_t>(i)] < 0) pa[i >> 6] |= uint64_t{1} << (i & 63);
        if (b[static_cast<size_t>(i)] < 0) {
            pb[i >> 6] |= uint64_t{1} << (i & 63);
            pb[(i + n) >> 6] |= uint64_t{1} << ((i + n) & 63);
        }
    }
    const uint64_t last = (uint64_t{1} << (n - 64 * (nw - 1))) - 1;
    for (int k = 0; k < n; k++) {
        const int w0 = k >> 6, s = k & 63;
        int diff = 0;
        for (int w = 0; w < nw; w++) {
            uint64_t v = pb[w0 + w] >> s;
            if (s) v |= pb[w0 + w + 1] << (64 - s);
            if (w == nw - 1) v &= last;
            diff += std::popcount(pa[w] ^ v);
        }
        const int corr = n - 2 * diff;
        if (corr != -65 && corr != -1 && corr != 63) return false;
    }
    return true;
}

}  // namespace codes_bds_impl
}  // namespace

std::vector<int8_t> bds_b1c_data_code(int prn) {
    using namespace codes_bds_impl;
    if (prn < 1 || prn > BDS_PRN_MAX) return {};
    return weil(leg_primary(), b1c_data[prn - 1], BDS_B1C_CODE_CHIPS);
}

std::vector<int8_t> bds_b1c_pilot_code(int prn) {
    using namespace codes_bds_impl;
    if (prn < 1 || prn > BDS_PRN_MAX) return {};
    return weil(leg_primary(), b1c_pilot[prn - 1], BDS_B1C_CODE_CHIPS);
}

std::vector<int8_t> bds_b1c_pilot_secondary(int prn) {
    using namespace codes_bds_impl;
    if (prn < 1 || prn > BDS_PRN_MAX) return {};
    return weil(leg_secondary(), b1c_secondary[prn - 1], BDS_B1C_SEC_CHIPS);
}

std::vector<int8_t> bds_b1i_code(int prn) {
    if (prn < 1 || prn > BDS_PRN_MAX) return {};
    return codes_bds_impl::b1i_gold(prn, BDS_B1I_CODE_CHIPS);
}

std::vector<int8_t> bds_b1i_nh_code() {
    static const char nh[] = "00000100110101001110";
    std::vector<int8_t> out(BDS_B1I_NH_CHIPS);
    for (size_t i = 0; i < out.size(); i++) out[i] = nh[i] == '1' ? -1 : 1;
    return out;
}

std::vector<int8_t> bds_b1c_primary(int prn, bool pilot) {
    return pilot ? bds_b1c_pilot_code(prn) : bds_b1c_data_code(prn);
}
std::vector<int8_t> bds_b1c_secondary(int prn, bool pilot) {
    return pilot ? bds_b1c_pilot_secondary(prn) : std::vector<int8_t>{};
}
std::vector<int8_t> bds_b1i_primary(int prn, bool) { return bds_b1i_code(prn); }
std::vector<int8_t> bds_b1i_secondary(int prn, bool) {
    return prn >= 1 && prn <= BDS_PRN_MAX && !bds_b1i_is_geo(prn) ? bds_b1i_nh_code() : std::vector<int8_t>{};
}

bool codes_bds_selftest(std::string* why) {
    using namespace codes_bds_impl;
    std::string sink;
    if (!why) why = &sink;
    char b[160];
    int n = 0;
    auto check = [&](const char* what, int prn, const std::vector<int8_t>& c, const WeilRow& r) {
        const uint32_t f = chips_to_int(c, 0, 24), l = chips_to_int(c, c.size() - 24, 24);
        if (f != r.first24 || l != r.last24) {
            snprintf(b, sizeof b, "B1C %s PRN %d: first / last 24 chips %08o / %08o, ICD %08o / %08o", what, prn,
                     static_cast<unsigned>(f), static_cast<unsigned>(l), static_cast<unsigned>(r.first24),
                     static_cast<unsigned>(r.last24));
            *why = b;
            return false;
        }
        n += 2;
        return true;
    };
    auto ones = [](const std::vector<int8_t>& c) {
        int s = 0;
        for (int8_t v : c) s += v < 0;
        return s;
    };
    for (int prn = 1; prn <= BDS_PRN_MAX; prn++) {
        const auto d = bds_b1c_data_code(prn), p = bds_b1c_pilot_code(prn);
        if (!check("data", prn, d, b1c_data[prn - 1]) || !check("pilot", prn, p, b1c_pilot[prn - 1]) ||
            !check("pilot secondary", prn, bds_b1c_pilot_secondary(prn), b1c_secondary[prn - 1]))
            return false;
        if (ones(d) != BDS_B1C_CODE_CHIPS / 2 || ones(p) != BDS_B1C_CODE_CHIPS / 2) {
            snprintf(b, sizeof b, "B1C PRN %d: primary code not balanced", prn);
            *why = b;
            return false;
        }
    }
    // B1I: the full 2047-chip codes are balanced Gold codes of one family
    // (ICD 4.3), the 2046 transmitted chips their first 2046
    const auto g1 = b1i_gold(1, 2047);
    for (int prn = 1; prn <= BDS_PRN_MAX; prn++) {
        const auto g = b1i_gold(prn, 2047), c = bds_b1i_code(prn);
        const uint32_t f = chips_to_int(c, 0, 11), l = chips_to_int(c, c.size() - 11, 11);
        const bool gold = ones(g) == 1024 && (prn == 1 || gold_three_valued(g1, g));
        if (!gold || f != b1i_check[prn - 1][0] || l != b1i_check[prn - 1][1] ||
            !std::equal(c.begin(), c.end(), g.begin())) {
            snprintf(b, sizeof b, "B1I PRN %d: %s (first / last 11 chips %04o / %04o, expected %04o / %04o)", prn,
                     gold ? "check values differ" : "not a balanced Gold code of the family", static_cast<unsigned>(f),
                     static_cast<unsigned>(l), static_cast<unsigned>(b1i_check[prn - 1][0]),
                     static_cast<unsigned>(b1i_check[prn - 1][1]));
            *why = b;
            return false;
        }
    }
    const auto nh = bds_b1i_nh_code();
    if (chips_to_int(nh, 0, nh.size()) != 0x04D4Eu) {
        *why = "B1I NH code differs from 00000100110101001110";
        return false;
    }
    if (!bds_b1c_data_code(0).empty() || !bds_b1i_code(64).empty()) {
        *why = "BeiDou: a code for a PRN outside 1-63";
        return false;
    }
    snprintf(b, sizeof b, "B1C %d ICD check values (63 PRNs x data / pilot / secondary); B1I 63 Gold codes + own check values, NH",
             n);
    *why = b;
    return true;
}

}  // namespace gnss
