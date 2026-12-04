#pragma once

// M17 channel coding and link-setup fields, written from the M17 Protocol
// Specification Part I - Air Interface (github.com/M17-Project/M17_spec:
// v2.1.1, main 9ae2874d8b, 2026-11-19; and the v3.0.0-draft TYPE / META
// layout of its dev branch, ca0a0682af). Section names below are that
// document's. Everything is on UNPACKED bits (one bit per uint8_t, the
// first bit sent first; a byte's MSB is its first bit). Soft bits: > 0 =
// 0, < 0 = 1, 0 = no information (a punctured or missing bit).
//
// Pure functions without state: the receiver (m17.cpp), the unit tests and
// the C++ test generator share them.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

namespace m17 {

// --- physical layer ----------------------------------------------------------
constexpr int SPS = 10;              // 48 kHz / 4800 symbols/s
constexpr int FRAME_SYMS = 192;      // 40 ms
constexpr int SYNC_SYMS = 8;
constexpr int PAYLOAD_SYMS = 184;
constexpr int PAYLOAD_BITS = 368;

// Frame Specific Sync Bursts (Table "Frame Specific Sync Bursts"). LSF and
// STREAM are each other's negation, PACKET and BERT too: an inverted
// discriminator turns one into the other
enum Kind : int { LSF = 0, STREAM = 1, PACKET = 2, BERT = 3 };
constexpr uint16_t SYNC_WORD[4] = {0x55F7, 0xFF5D, 0x75FF, 0xDF55};
constexpr uint16_t EOT_WORD = 0x555D;   // End of Transmission: 192 symbols of it repeated
const char* kind_name(int k);

// Dibit -> symbol (Table "Dibit Symbol Mapping"): 01 +3, 00 +1, 10 -1, 11 -3
inline int symbol(int dibit) { return dibit == 1 ? 3 : dibit == 0 ? 1 : dibit == 2 ? -1 : -3; }
// a 16-bit word's 8 symbols, the first dibit (MSB) first
void word_symbols(uint16_t w, float out[8]);

// Randomizer (appendix "Randomizer Sequence"): 46 bytes = 368 bits, payload
// bit i XORed with bit i (MSB first) - every frame's payload starts at byte 0
const uint8_t* randomizer();
// QPP interleaver pi(x) = (45x + 92x^2) mod 368 (appendix "Interleaving"):
// type-3 bit x is sent as type-4 bit pi(x). pi is its own inverse
int qpp(int x);

// --- convolutional code (appendix "Convolutional Encoder") --------------------
// K = 5, G1 = 1 + D^3 + D^4, G2 = 1 + D + D^2 + D^4, G1's bit first; 4 zero
// flush bits. Puncturing (appendix "Code Puncturing"), each pattern applied
// cyclically from the first type-2 bit:
//   P1 (LSF, 61 entries): 1, then [1 0 1 1] x 15   488 -> 368
//   P2 (stream, BERT):    [1 x 11, 0]              296 -> 272 / 402 -> 369, the last dropped
//   P3 (packet):          [1 x 7, 0]               420 -> 368
enum class Punct { P1, P2, P3 };
int punct_period(Punct p);
const uint8_t* punct_pattern(Punct p);
// n data bits (+ 4 flush bits) -> the first nout punctured type-3 bits
void conv_encode(const uint8_t* bits, int n, Punct p, uint8_t* out, int nout);
// nin soft type-3 bits -> n data bits (soft Viterbi). Returns the hard-
// decision disagreements between the nin received bits and the decoded
// bits encoded again (an estimate of the channel bit errors).
int conv_decode(const float* soft, int nin, int n, Punct p, uint8_t* out);

// --- Golay(24,12) (appendix "Golay Encoder") ----------------------------------
// g(x) = 0xC75: data 23..12, check bits 11..1, parity 0, sent MSB first
uint32_t golay_encode(uint32_t data12);
// LICH: 48 bits -> 4 codewords of 12 data bits each (96 bits)
void lich_encode(const uint8_t* lich48, uint8_t* out96);
// 96 hard bits -> 48; -1 if any codeword is more than 3 bits from the
// nearest one, else the corrected bits in all four
int lich_decode(const uint8_t* hard96, uint8_t* lich48);

// --- CRC (section "CRC") -------------------------------------------------------
// x^16 + x^14 + x^12 + x^11 + x^8 + x^5 + x^4 + x^2 + 1 (0x5935), init 0xFFFF,
// MSB first, not reflected, no final XOR. Over a message with its CRC
// appended it is 0
uint16_t crc16(const uint8_t* bytes, size_t n);

// --- addresses (appendix "Address Encoding") ------------------------------------
// base 40, the first character in the least significant digit
uint64_t addr_encode(const std::string& callsign);
enum class AddrKind { RESERVED_ZERO, CALLSIGN, EXTENDED, BROADCAST };
// "N0CALL"; reserved 0 -> "(zero)"; 0xFFFFFFFFFFFF -> "BROADCAST"; the
// extended range (0xEE6B28000000 ..) -> "EXT:" + 12 hex digits. Characters
// out of the alphabet can't occur (every base-40 digit is one)
std::string addr_decode(uint64_t a, AddrKind* kind = nullptr);
uint64_t addr_from_bytes(const uint8_t* six);

// --- LSF TYPE (section "TYPE"; v3.0.0-draft "TYPE Subfields") -------------------
enum class Content { RESERVED, DATA, VOICE_3200, VOICE_1600_DATA, PACKET };
enum class Enc { NONE, SCRAMBLER, AES, OTHER };
enum class Meta { NONE, TEXT_V2, GNSS, EXT_CALLSIGN, TEXT_V3, AES_IV, RESERVED };
struct TypeInfo {
    uint16_t raw = 0;
    int version = 2;        // 2: v1.x / v2.x layout (bits 12..15 zero); 3: v3.0 draft
    Content content = Content::RESERVED;
    Enc enc = Enc::NONE;
    int key_bits = 0;       // scrambler 8/16/24, AES 128/192/256; 0 = reserved / none
    Meta meta = Meta::NONE;
    bool is_signed = false;
    int can = 0;
    // a valid reading of its layout: v2 = bits 12-15 zero (the reserved
    // bits); v3 = a defined payload (1, 2, F), encryption (0-6) and META
    // kind (0-3, F). Both can't be valid at once (v3 has a non-zero top
    // nibble). Voice plays only from a valid, unencrypted TYPE
    bool valid = false;
    bool stream() const { return content != Content::PACKET; }
};
// v2 (bits): 0 packet/stream, 1-2 data type, 3-4 encryption type, 5-6
// encryption subtype (= META type when not encrypted), 7-10 CAN, 11 signed
// stream, 12-15 reserved (0). v3 draft: 15-12 payload (0 = "before v3"),
// 11-9 encryption, 8 signed, 7-4 META, 3-0 CAN. A non-zero top nibble = v3
TypeInfo parse_type(uint16_t type);
// The bits of TYPE that identify a transmission: all but those that only say
// what META holds - v2: bits 5-6 when the encryption type (bits 3-4) is 00
// (with a scrambler / AES they are the key length); v3: bits 7-4. Payload /
// data type, encryption and key length, signed, CAN and the reserved bits are
// identity. Two TYPEs are the same transmission's iff their identities match
// (each masked by its own layout: clear and encrypted never match)
uint16_t type_identity(uint16_t type);
// LICH chunk cnt (0..5) of a link setup against the link setup's own bytes,
// on the identity only: chunk 0 = DST 0-4, chunk 1 = DST 5 + SRC 0-3, chunk 2
// = SRC 4-5 + TYPE identity (its byte 14, META[0], is not compared); chunks
// 3-5 (META, CRC) carry no identity: always equal
bool chunk_identity_equal(int cnt, const uint8_t* chunk5, const uint8_t* lsd30);
bool lsd_identity_equal(const uint8_t* a30, const uint8_t* b30);
// "unknown TYPE 0x...." for a TYPE with no valid reading, else the content's name
std::string type_name(const TypeInfo& t);
std::string content_name(Content c);
std::string enc_name(const TypeInfo& t);

// --- META (section "META"; v3.0.0-draft chapters GNSS / Text / Extended) --------
struct Gnss {
    int layout = 0;         // 0 = none; 2 = v2.0+ (metric); 1 = v1.x (degrees + 1/65536)
    int source = -1, station = -1;
    bool pos_ok = false, alt_ok = false, vel_ok = false, radius_ok = false;
    double lat = NAN, lon = NAN;   // degrees
    double alt_m = NAN, speed_kmh = NAN, bearing = NAN, radius_m = NAN;
};
// Decodes a GNSS META block. The v2.0 layout and the v1.x layout are told
// apart by byte 1: v2.0's validity nibble makes it >= 0x10 when anything
// is valid; in v1.x it is the station type (0..2, or 0xFF). A block that is
// neither gives layout 0
Gnss parse_gnss(const uint8_t* meta14);
// "fixed station", "mobile station", "handheld", "other" (station type of either layout)
std::string gnss_station_name(int station);

// --- frames ---------------------------------------------------------------------
// Link Setup Frame: 240 type-1 bits (30 bytes: DST 6, SRC 6, TYPE 2, META 14,
// CRC 2), P1. Stream frame: LICH 96 Golay bits + 144 type-1 bits (FN 16,
// payload 128) P2. Packet frame: 206 type-1 bits (200 data + EOF + 5-bit
// counter) P3. BERT: 197 PRBS9 bits, P2 to 369, the last dropped
constexpr int LSF_BITS = 240, STREAM_BITS = 144, PACKET_BITS = 206, BERT_BITS = 197;

// type-1 bits of a frame -> its 368 payload bits as sent (type 4,
// randomized); lich48 only for STREAM
void encode_payload(int kind, const uint8_t* type1, const uint8_t* lich48, uint8_t* out368);
// The receive side: 368 soft payload bits as received (> 0 = 0) -> type-3
// soft bits (derandomized, deinterleaved)
void payload_to_type3(const float* soft368, float* type3);

// BERT PRBS9 (appendix "BERT Details"): x^9 + x^5 + 1, the generated bit is
// the output, state 1 at the start
struct Prbs9 {
    uint16_t state = 1;
    int next() {
        const int b = ((state >> 8) ^ (state >> 4)) & 1;
        state = static_cast<uint16_t>(((state << 1) | b) & 0x1FF);
        return b;
    }
};

}  // namespace m17
