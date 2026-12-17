# M17 decoder plugin

M17 amateur digital voice and data, written from the M17 Protocol
Specification Part I - Air Interface (v2.1.1; the v3.0.0 draft's TYPE and
META layouts are recognised too) and nothing else: 4FSK at 4800 symbols/s
(+-800 / +-2400 Hz, root raised cosine 0.5, either polarity), 40 ms frames
of an 8-symbol sync and 184 payload symbols. Design, choices and
measurements: `kraken_doa_v2/docs/dev/plugin-m17.md`.

What it decodes:

- **Link setup frame (LSF)**: destination, source, TYPE (packet / stream,
  data / voice 3200 / voice 1600 + data, encryption, CAN, signed), META;
  CRC-16 checked.
- **Stream frames**: frame number (end-of-stream bit), the LICH (a sixth
  of the link setup data, Golay-coded, with its counter) and 16 bytes of
  payload: Codec 2 3200 voice, Codec 2 1600 voice + 8 data bytes, or 16
  data bytes. A stream joined late gets its callsigns and TYPE from the
  LICH once a superframe's six chunks pass the link setup CRC. A TYPE
  valid in neither the v2 nor the v3 draft layout is shown as "unknown
  TYPE 0x...." and not played.
- **META**: text (v2: up to 4 blocks of 13 bytes, v3 draft: up to 15),
  GNSS position (v2 layout, and the older v1.x one) as a map point with
  altitude, speed and heading, extended callsign data (originator,
  reflector). An AES stream's META is its nonce and isn't shown.
- **Packet mode**: link setup frame, then up to 33 packet frames; the
  packet's CRC is checked. SMS and APRS packets are shown as text (UTF-8),
  every other type as hex.
- **BERT** (PRBS9): bits and bit errors counted.
- **End of Transmission** pattern; a signed stream's Authentication and
  signature frames (signer, destination, time, a warning when the signer
  is not the originator; the signature itself isn't verified - there are
  no public keys) are never played as voice.

Facts: Source, Destination, Mode, Encryption, CAN, TYPE (with its layout),
Signed, Text, Position, Altitude, Speed / bearing, Originator, Reflector,
Stream data, Signature, Frames, Last packet, BERT, Current call, Voice
codec. Events: "Call: SRC → DST, voice (Codec 2 3200), CAN 0" (with
"encrypted (...)", "signed", "(joined late)"), "Call ended", "Text from",
"Position from", "Packet SRC → DST: SMS ...", "BERT ended". A table of the
stations heard (source, destination, mode, text / data).

## Voice: Codec 2

Codec 2 is not built in: the plugin loads the system's libcodec2 at run time
(`dig::Codec2Lib` in `plugins/lib/dig_vocoder.cpp`), and everything else is
decoded without it. Install it with the package manager:

- Debian / Ubuntu / Raspberry Pi OS: `sudo apt install libcodec2-1.2`
  (trixie, Ubuntu 24.04 and later), `libcodec2-1.0` (bookworm, Ubuntu
  22.04) or `libcodec2-0.9` (bullseye) - whichever `apt` offers;
- macOS: `brew install codec2`;
- Windows: MSYS2's `mingw-w64-ucrt-x86_64-codec2` - see WINDOWS.md (the
  DLL needs two MSYS2 DLLs beside it).

`KRAKEN_CODEC2_LIB` = a path to the library loads that file first; `none` /
`off` turns Codec 2 off. ⚙ Setup Settings → Decoders shows it as "Codec 2
(libcodec2)" (`plugins/lib/build/codecs`: `codec2_ok`, `codec2`).

Voice is played only for unencrypted voice streams, only while someone
listens, and only once the stream's TYPE is known (a late join waits for the
LICH, about 0.3 s: "joined late - waiting for the link setup (LICH)"). The
callsigns and TYPE hold only within one continuous stream: a frame whose
timing, frame number or LICH counter doesn't continue the stream starts a
new transmission (it is joined late again), and a LICH chunk that
contradicts the link setup stops the voice until the next superframe
settles it ("a LICH chunk contradicts the link setup - not played").
So voice pauses for about 0.2 s (5 frames) wherever a stream skips - two
bad frames in a row, a transmitter restarting or jumping its frame number,
a timing jump, a duplicated frame - and on weak signals more often (near
6 dB Eb/N0 about one voice frame in six is not played, at 8 dB under 1 %).
An encrypted stream's voice state says "encrypted
(AES-256) - not played"; without the library it says "Codec 2 voice codec
not installed (libcodec2)" (in red on the page, as the Voice codec fact
"Codec 2: not installed (libcodec2)").

The level is the transmitter's: the plugin hands on the library's decode
at unit gain (speech encoded at -20 dBFS comes out at -19.5), and the
receiver's voice AGC is the same for every voice mode. A radio that feeds
Codec 2 too little microphone level sounds quiet even after the AGC: a
user's DM32 (Lyra firmware, 2026-12-07) sent M17 ~30 dB under that in the
speech band, half its frames at Codec 2's lowest energy step, and played
~6 dB under its own D-STAR (docs/dev/plugin-m17.md, *A user's DM32*).

## ID separation (DoA per station)

Each transmission is a talker (`host.talker`) named by its SOURCE callsign -
the spec makes it the station transmitting (a reflector or gateway's
originator from the extended callsign data goes into the label, "from
X") - from the first frame received (the LSF, or the first stream frame of a
late join) to the last good frame; it ends at the end-of-stream frame, the
End of Transmission pattern or 1 s without frames. A source that is no
callsign (zero, broadcast, an extended address) names nobody: no talker.
Packets are talkers of their own (link setup frame + packet frames). BERT
frames carry no callsign: no talker. A GNSS position is a map point under
the same id (the originator's, when the extended callsign data names one).

## Test it

```bash
make -C kraken_doa_v2/plugins PLUGIN=m17
python3 kraken_doa_v2/plugins/m17/tools/m17_gen.py x.cf32 --at 0.3 --dur 2 \
    --src N0CALL --dst M17-M17 --text "hello"
kraken_doa_v2/plugins/m17/build/decoder --file x.cf32 --rate 48000 --audio x.wav
```

`decoder --file` prints each event with its time, then a summary: valid
frames, the facts, the talkers with their spans, the table, map points and
the audio written. `KRAKEN_M17_DUMP=1` adds one stderr line per decoding
attempt (`M17-TRY t=... kind=STREAM pol=+1 grid=1 scale=797 center=-3
err=0 chk=0 ok=1`: sync end, kind, polarity, on the frame grid or not, the
levels, the re-encode disagreements, the frame's own check) plus refused
acquisitions (`M17-ACQ`) and End of Transmission (`M17-EOT`).

`tools/m17_gen.py` writes test transmissions (an independent Python
encoder of the same spec; `--help` lists the modes: voice 3200, voice 1600
+ data, data, packet, BERT, encryption, text / GNSS / extended callsign
META, late join, signed streams, the v3 draft's TYPE). Its voice is Codec 2
through the same system library (random voice bits without it), and its
sidecar JSON lists every frame with its Codec 2 bytes. Debug playback
catalogue: `tools/testsignals.json` (`m17-three-stations`,
`m17-late-encrypted-packet`, `m17-takeover`: an encrypted station takes
over without its link setup frame - silence over it).

Tests (`tests/`, run from there with python3 + numpy; each exits 1 on a
failure): `sh run_unit.sh` (coding vectors, the TYPE table), `continuity.py`
(who is talking and whether it is clear, over random scenes of stations
taking over), `clear_calls.py`, `text_rule.py`, `round_robin.py`,
`utf8_text.py`, `sources.py`, `blocks.py` (the same output whatever the
host's block size) - what each proves: docs/dev/plugin-m17.md,
*Tests*.

Multi-antenna scenes for the per-talker DoA: `plugins/sdk/tools/uca_scene.py`
with the generator's files, then `decoder --file SCENE.cf32 --channels 5
--uca 0.12` (see plugins/SDK.md, *ID separation*).
