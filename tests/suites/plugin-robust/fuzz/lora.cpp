// LoRa: payloads behind the CRC - Meshtastic (header, default-key protobuf), LoRaWAN, beacons
#include "fuzz.hpp"
#include "lora/decoder.cpp"
void fuzz_one(In& in) {
    static FuzzHost h;
    h.rate = 2.4e6, h.rf = 915e6;
    static LoraDecoder d(h);
    static lora_phy::LoraRx* rx = nullptr;   // (report() takes it for the channel search only)
    static Channel c;
    d.now_ = h.t;
    alignas(64) static unsigned char room[sizeof(lora_phy::LoraRx)];
    if (!rx) rx = reinterpret_cast<lora_phy::LoraRx*>(room), c.bw = 125e3, c.rate_out = 250e3;
    while (in.left()) {
        const int kind = in.u8();
        lora_phy::Frame f;
        f.sf = 7 + in.u8() % 6;
        size_t n = in.u8();
        f.payload = in.bytes(n);
        f.has_crc = f.crc_ok = !(kind & 1);
        f.inverted = kind & 2;
        f.implicit = (kind & 0x1C) == 0x1C;
        f.sync_word = kind & 4 ? 0x2B : kind & 8 ? 0x34 : 0x12;
        if ((kind & 0x20) && n > 18) {   // a Meshtastic packet of the default channel: header clear, the body encrypted
            f.inverted = f.implicit = false, f.sync_word = 0x2B;
            f.payload[12] = 0x63, f.payload[13] = 8;
            f.payload[4] |= 1;
            mesh::Header mh;
            mesh::parse_header(f.payload.data(), n, mh);
            std::vector<uint8_t> body(f.payload.begin() + 16, f.payload.end());
            mesh::Decoded md = mesh::parse_data(body);   // clear text: also what the strict check refuses
            FuzzHost::num("mesh latitude", md.lat, -90, 90);
            mesh::decrypt_default(mh, body);
            std::copy(body.begin(), body.end(), f.payload.begin() + 16);
        }
        f.byte_ok.assign(f.payload.size(), kind & 0x40 ? 1 : 0);
        h.t += 1;
        d.now_ = h.t;
        f.end_sample = static_cast<int64_t>(h.t * c.rate_out), f.start_sample = f.end_sample - 50000;
        c.lorawan = kind & 0x80;
        d.report(c, *rx, f);
    }
}
