// LTE: MIB-scheduled system information (ASN.1 UPER) behind the transport block CRC
#include "fuzz.hpp"
#include "cells/lte_rrc.hpp"
void fuzz_one(In& in) {
    const int len = in.u16() % 2200 + 1;
    const auto b = in.bits(static_cast<size_t>(len));
    cells::lte::Sib1 s;
    cells::lte::SiMsg m;
    cells::lte::parse_bcch(b, &s, &m);
    for (const auto& [k, v] : s.lines) FuzzHost::text("SIB1", k), FuzzHost::text("SIB1", v);
    for (const auto& [k, v] : m.lines) FuzzHost::text("SI", k), FuzzHost::text("SI", v);
    for (const auto& p : s.plmn) FuzzHost::text("PLMN", p.text());
}
