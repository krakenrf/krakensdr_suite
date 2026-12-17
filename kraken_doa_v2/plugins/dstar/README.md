# D-STAR decoder plugin

D-STAR (JARL) digital voice, GMSK 4800 bit/s: the RF header (scrambler,
24-column interleaver, rate-1/2 K=3 code, CRC-16/X.25: MY / UR / RPT1 / RPT2
callsigns, flags), the slow data of the voice frames (text message, GPS /
DPRS -> map points, header copy), the end pattern. Voice: AMBE through a
user-installed mbelib (README "Digital voice codecs"). Details:
`kraken_doa_v2/docs/dev/digital-decoders.md`.

## ID separation (DoA per callsign)
Each transmission is a talker (`host.talker`): the MY callsign of its RF
header (or of the header copy in the slow data on a late entry), from the
header to the end pattern / the last data sync in the 420 ms cadence; label
"/suffix to UR via RPT1". Every callsign gets its own bearing from its own
transmissions. On a repeater's output every callsign's bearing is the
repeater's.

A header 756 bits before a data sync always starts a new transmission (since
2026-10-15): before, a transmission that began within two superframes of one
that ended without its end pattern was taken for a false sync inside the old
one and came up without a talker. An end pattern in noise long after a
transmission no longer logs "End of transmission".

## Valid frames (Auto detect, Digital squelch)
`valid()` for: an RF header whose CRC passes (its span), a header copy in
the slow data whose CRC passes, and a data sync in the 420 ms superframe
cadence (+-3 bits) of the previous data-sync peak or of a confirmed sync of
the last two superframes, or 756 bits after a CRC-passed header (the span
since that sync / header, at most two superframes: the voice frames
between two syncs carry no check of their own, the standard's sync period
covers them). Since 2026-12-17 checked when the sync is seen (before: 0.4 s
later, when its superframe's bits were in, so the last superframe before
the end pattern never counted) and continued past a false correlation peak
between two syncs (DM32 and ID-5100 voice has some at 0.81-0.86; one
before a key-up made dstar_710e's first real sync fail). Not against any
peak: DMR's 60 ms frames put its sync-like peaks 420 ms apart (a library
DMR recording gave a valid frame that way). On the user's recordings valid
spans now cover the header to the last data sync without a hole; in Auto
detect D-STAR leads at its second checked frame (header + first sync,
~0.16 s after the header) and plays as early as chosen by hand.

## Voice and slow data: one superframe per superframe on the air
A data-sync peak starts a superframe (its 21 voice frames and its slow
data) only when the sync is confirmed: 756 bits after a header whose CRC
passed (at once, or when the CRC comes later); in the 420 ms cadence
(+-3 bits) of a confirmed sync of the last two superframes (at once); with
no reference yet (a late entry) it is held and handed out when the next
peak one superframe later confirms it, else dropped. A peak that fits none
of these while a chain runs starts nothing; after the end pattern nothing
until a new header or chain. `valid()` keeps its own checks (above). Until
2026-12-17 every data-sync peak started one: the false peaks inside a
DM32's / ID-5100's voice played 21 frames of noise each (3 per
transmission on dstar_30ca / 710e, and more in the noise after it: chosen
by hand up to 2.5 s more voice than the transmission), corrupted the slow
data (header copies with a good CRC now 14 instead of 3 on 30ca, 18
instead of 0 on 710e), and noise gave 3 superframes a minute. Measured (job a777883c, offline): voice superframes at air syncs
the same on a generated transmission (clean, CNR 30 .. 0 per 48 kHz,
offsets to 2 kHz, a fade over one sync, a late entry), the user's
recordings, the catalogue scene and dsdcc's samples; 0 on noise, analog
FM scenes and the other modes' catalogue entries. Limits: a late entry
hands out its first superframe one period late (none lost); a sync missed
in a fade loses its superframe (no flywheel), and below the header's
threshold (CNR -2 .. -6) an isolated sync whose neighbours were missed is
dropped (1-2 of 21 superframes there); two false
peaks exactly one period apart still pass.

## Tests
Generator `tools/dstar_gen.py` (preamble, frame sync, RF header with real
FEC / CRC, voice frames with data syncs and scrambled slow data, end
pattern). Scene: the real F1NSR transmission of dsdcc's `dstar_f1zil_1.dis`
(FM-modulated) at 60°, then generated ZL1ABC (200°), ZL2XYZ (310°) and ZL1ABC
again, back to back: 60.0 / 200.0 / 310.0° offline (`--channels 5 --uca
0.12`) and through kraken_doa (also with the FFT squelch at 10 dB and with
the Digital squelch). dsdcc's samples decode as before. Generator through an
independent decoder (2026-10-16): dsdcc's `dsdccx` (f4exb, GPL - built in
scratch, run only; `-fd`, FM-demodulated to 48 kHz at 25 dB SNR) reads the
generated headers exactly - `DST>ZL1ABC  /ID51>CQCQCQ  |ZL1XYZ B>ZL1XYZ G|`
(MY / suffix / UR / RPT1 / RPT2) and the second transmission's `ZL2DEF
/9000` - and follows the voice frames (data syncs) to the end pattern.
