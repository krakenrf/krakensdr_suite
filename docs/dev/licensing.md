# Licensing (developer notes)

Moved verbatim from the root `CLAUDE.md` on 2026-10-24 (that file now keeps only
what every session needs). Not loaded automatically - read it when working in
this area. Where this and the component `CLAUDE.md` files disagree, the code and
the component files win.

The binding text is `LICENSE` (root) and each part's own LICENSE file.

## Licensing (LICENSE)

Set up 2026-10-21 (the user's request): the root `LICENSE` maps the parts.
- `heimdall_v2/`, `gr-krakensdr_v2/`: GPL-3.0-or-later (`LICENSE` = the GPL
  text; GPL-2.0-only is impossible - uWebSockets is Apache-2.0)
- `kraken_doa_v2/` incl. its plugins and `plugins/lib`: the
  KrakenSDR Source Available Licence 1.1 (`kraken_doa_v2/LICENSE`; 1.0 until
  2026-12-06, see *Supported hardware* below): free for
  personal / hobbyist use and EVALUATION (2026-10-23, the user's request:
  an organisation may test it free for 180 days - the user's call, it was
  90 - trials, test / known transmitters, side-by-side comparisons - as long
  as nothing depends on it; acting on / relying on its results, providing a
  service with it, or going past the 180 days = "deployment" = Commercial
  Use, item (f)), commercial use
  needs a licence from KrakenRF (thekraken@krakenrf.com) that includes
  `kraken_doa_v2/COMMERCIAL_TERMS.md` (the B2B terms: 90-day limited
  warranty - fix / replace / refund -, as-is otherwise, no safety-critical
  use, liability capped at 12 months' fees + no consequential loss, business
  use = no consumer law as far as the law allows, GPL parts' rights kept, no
  IP indemnity unless agreed; law + courts as the order names, else the
  licence's - US law since 2026-12-06, *Licence 1.1* below). The licence's
  section 13 keeps non-excludable consumer law and takes business use out of
  consumer law; contributions grant KrakenRF relicensing rights
  (its section 5, for every part - root LICENSE). Root docs: the same
  licence. Root build / run / packaging scripts, `docker/`, `windows/`,
  `pi-image/`, `scripts/`, `.githooks/`: MIT (they are part of heimdall's GPL
  corresponding source). `tests/`: MIT (2026-12-25); a harness that includes a
  GPL plugin's source lives in that plugin's folder, under its licence
- MIT since 2026-10-22: the plugin SDK (`plugins/sdk/` incl. its tools,
  `plugins/SDK.md`) and the Windows helpers (`win/` - win_init.cpp,
  posix_compat.h, app.rc, app.manifest - in BOTH apps, still identical) -
  `plugins/sdk/LICENSE`, an SPDX line in each file. So a plugin of any
  licence can link them
- PER-PLUGIN LICENCES (2026-10-22, the user's request): a plugin folder with
  a `LICENSE` file is under THAT licence - a separate program (own process,
  the pipe protocol of kraken_plugin.hpp). `plugins/Makefile`
  (`own_licence` / `plugin_cxxflags` / `plugin_lib` / `licence_check`): built
  without `-Ilib` / `-I../include`, linked with pffft's objects instead of
  `libkrakendig.a`, and the build stops when `-MM` lists a header outside its
  folder, `sdk/`, `../external/pffft/`, `../win/` (realpath-normalised, so
  `../lib/x.hpp` is caught); its C++ generators the same (Windows prebuild
  rule, `make_testsignal.py`). `scripts/collect-licenses.sh` copies
  `plugins/sdk/LICENSE` + every `plugins/<id>/LICENSE` and lists the GPL
  ones in SOURCE.txt. The AI assistant may not edit `plugins/*/LICENSE*`
  (deny rule + its system prompt). Docs: root LICENSE, kraken_doa_v2/LICENSE
  section 6, THIRD_PARTY_NOTICES 1a, SDK.md *Licensing a plugin*, README.
  `plugins/ism` = GPL-2.0-or-later (it follows rtl_433's device decoders;
  every file names the rtl_433 decoders it follows + their authors, README
  *Licence*) - the first such plugin. `plugins/flarm` = GPL-3.0 (2026-10-23,
  the user's call): its OGN LDPC matrix is the one in the OGN project's
  glidernet/diy-tracker (GPL-3.0; LDPC_ParityCheck_n208k160 identical, 48 / 48
  rows, committed there by its author Pawel Jalocha himself, after the
  licence was added) - `ogn_ldpc_matrix.hpp` GPL-3.0-only, KrakenRF's files
  GPL-3.0-or-later. GPL-3.0 code (diy-tracker, SoftRF) may be used in flarm
  now, with its notices; the author's unlicensed tracker repos still not
- RULE for kraken_doa_v2: no GPL / AGPL / LGPL code in it or linked into it
  (LGPL only as a dynamic system library), and nothing TRANSLATED from GPL
  code (rtl_433, dump1090 forks, readsb, rs1729/RS, OP25, osmo-tetra,
  gr-lora*, srsRAN, ...) - such projects are documentation of FACTS and test
  references only; write from the standards / measurements. The ONE
  exception: a plugin folder with its own `LICENSE` that the GPL code's
  licence allows (above) - and nothing of `plugins/lib` / kraken_doa may go
  into such a plugin. Code ported from
  permissive code keeps its full notice in the file and gets a row (+ the
  licence text) in `kraken_doa_v2/THIRD_PARTY_NOTICES.md`
- The KrakenSDR Android app (krakensdr_rdf_android) is KrakenRF's own (the
  user, 2026-10-22): its log formats and DF grid ideas, used by mobile DF and
  the log replay, need no notice
- A new dependency: a row in the app's `THIRD_PARTY_NOTICES.md`; if binaries
  contain it, its licence file in `scripts/collect-licenses.sh` (run by
  `windows/package.sh` -> `licenses/` and the Dockerfile ->
  `/usr/share/doc/krakensdr/`, with `SOURCE.txt` = where the GPL programs'
  source is)
- Audit 2026-10-21, both findings settled 2026-10-22: `plugins/ism`
  (follows rtl_433's decoders one by one) = GPL-2.0-or-later, its own licence
  (above); `cells/lte_tables.hpp` (was srsRAN's AGPL transcription of the
  3GPP tables) is written by `cells/tools/lte_tables_gen.py` from the 3GPP
  Word files themselves (TS 36.212 V19.3.0 / 36.213 V19.5.0, every entry
  equal in the Release 8 versions; srsRAN's values were right - its
  "corrected" TBS[6][0] 88 back to the standard's 328). Also done in the audit:
  p25's NID BCH encoder (was Morelos-Zaragoza's non-commercial bch3.c form)
  and the TETRA scrambler / interleaver / depuncturer (osmo-tetra's form)
  rewritten from the standards - bit-identical output (all 65536 NIDs,
  random TETRA blocks)
- Audit of main's additions (2026-10-23, merged into worktree-licensing;
  token-level similarity against the open-source decoders + table checks,
  job scratch): `analog_id` (MDC1200 / FleetSync / selcall / DTMF / 1750 Hz)
  - its FleetSync block check (+ the generator's) restated Matthew Kaufman's
  GPL-2.0 `_fsync_crc` and the payload / FleetSync II assembly echoed its
  structure: rewritten as the MPT 1327 codeword check (the mpt1327 plugin's)
  and with arithmetic of their own, bit-identical results (2.5 M words, 6000
  generator streams, both catalogue scenes + 4 FleetSync variants); MDC1200,
  selcall, DTMF, bursts = own / facts. `rds`: no GPL code; redsea (MIT /
  ISC) behind its tables + call-sign rules got its full notices, a
  THIRD_PARTY_NOTICES row + text I and credits for two design ideas. Map
  search: Nominatim on Enter only (its usage policy), credit linked like the
  other OSM credits
- `dab` plugin (2026-11-16), written from the ETSI standards without
  consulting any GPL DAB implementation; third-party content: minimp3
  (CC0, `plugins/dab/minimp3.h`, commit ea99364, vendored unchanged and
  compiled into the plugin for Layer II PCM - THIRD_PARTY_NOTICES row + text
  J, `scripts/collect-licenses.sh` copies its dedication) and VisualOn
  vo-aacenc's AAC code book / scale-factor band tables (Apache-2.0,
  `plugins/dab/tools/dab_gen_aac_tables.hpp`, the test-signal generator only
  - row + text K with the full Apache text, since the Windows package
  carries the prebuilt generator). DAB+ needs Fraunhofer FDK AAC
  (libfdk-aac, FDK licence): like mbelib it is never vendored, linked or
  shipped - `audio_aaclib.cpp` dlopens the user's system library
  (`KRAKEN_AAC_LIB`); THIRD_PARTY_NOTICES section 3. The GPL receivers used
  to check the generator (welle.io, dablin, eti-stuff) ran only as black
  boxes in job scratch; their sources were not opened
- Vector maps (2026-12-16): the page's browser libraries are vendored,
  unchanged, in `kraken_doa_v2/web_vendor/` (served as `/vendor/`, never
  from another host): MapLibre GL JS 5.24.2 (BSD-3-Clause), VersaTiles
  Style 9.1.3 (MIT; its sprites CC0 1.0), Google's JavaScript Brotli
  decoder (MIT). THIRD_PARTY_NOTICES rows + texts N - R; text O lists the
  18 npm packages bundled inside MapLibre's two files - taken from the
  files' own source maps (plus quickselect and unitbezier, which the style
  spec's file inlines), versions from the release's lock file, each text
  from that package's LICENSE file - the npm `license` field is wrong for
  three: the style spec (ISC; its LICENSE: BSD-3-Clause), geojson-vt
  (ISC; MIT) and vt-pbf (MIT; also BSD-3-Clause for a Mapbox part);
  murmurhash-js has no licence file (its README's MIT text);
  `scripts/collect-licenses.sh` copies the vendored LICENSE files. On a
  library update: re-list the bundled packages from the new source maps
  AND search their sources for "copied from / ported from / taken from /
  based on / a copy of / source:" comments - texts S1 - S9 are code
  MapLibre's packages took from other projects that way (grid-index,
  polylabel, cheap-ruler: ISC; Wreck, chroma.js: BSD-3-Clause;
  JavaFastPFOR's IntWrapper / Delta / FastPFOR format and Bazel's VarInt:
  Apache-2.0, neither has a NOTICE file; feross/buffer,
  node-buffer-more-ints: MIT), each traced
  into the shipped bytes through the source maps' mappings; their licence
  files fetched 2026-12-16 (ISC files that keep the year current are
  copied as fetched). Text T: mapbox-gl-rtl-text 0.3.0 (BSD-2-Clause; its
  ICU code under the Unicode licence - both texts from its `LICENSE.md`).
- CLEAN-ROOM REWRITES (2026-10-22, the user's request): `radiosonde` v2.0
  (v1.x had code translated from rs1729/RS) and `flarm` v2.0 (v1.0 was built
  on the unlicensed OGN tracker's source) - spec writer (old code + permitted
  sources, no code in the spec) -> a separate implementer (spec only) -> a
  similarity audit vs the old plugin and the third-party code: none of their
  expression. Remaining third-party content, documented: radiosonde follows
  ra-firmware's metrology (BSD-3 notice in rs41.cpp / modem.cpp + notices
  text H) and keeps some facts the rs1729 project first published (numbers,
  layouts, rules - no code; its README lists them); flarm's
  `ogn_ldpc_matrix.hpp` (the OGN protocol's LDPC matrix, first taken from
  the unlicensed OGN tracker) is settled since 2026-10-23: the same matrix
  under GPL-3.0 from glidernet/diy-tracker, flarm a GPL-3.0 plugin (above).
  kraken_doa_v2/CLAUDE.md *Radiosonde* / *FLARM / OGN* say how;
  the specs + audits were job scratch, not in the repo
- P25 PHASE 2 (2026-11-18, `plugins/p25` 3.0: p25p2_phy, p25p2,
  p25p2_slot, tools/p25p2_gen.py; `rs64_decode_erasures` / `crc_bits` in
  `plugins/lib/dig_fec`): written CLEAN-ROOM like the rewrites above, but
  new code - a spec writer's code-free fact sheet, separate implementers who
  saw only it, a separate generator author. The fact sheet's sources:
  TIA-102.BBAC-A (slot / burst structure, sync words, ISCH / DUID codes,
  Reed-Solomon codes, bit maps), the Aeroflex / Viavi note "Understanding
  and Testing P25 Phase 2 TDMA" and M. Simon's KTH thesis (2013) for the
  modulations, measurements on public recordings. FACTS (numbers and
  layouts, no code) from other projects: SDRTrunk (GPL-3.0) - MAC PDU
  opcodes, MAC_PTT / MAC_END_PTT layouts, the MAC message length table,
  the voice channel user / grant update / MAC_RELEASE / paging layouts
  (TIA-102.BBAD-A was not available); OP25 - the CRC-12 polynomial 0x897;
  GopherTrunk (Apache-2.0) PN44 notes - the scrambler polynomial and seed
  layout, the inbound 243-step advance, the all-zero-seed rule. Most of
  them confirmed on the real recordings since (list: plugins/p25/README.md
  *Sources / limits*); in the code the SDRTrunk facts are marked
  `[GPL-fact ...]`, the two unconfirmed GopherTrunk rules `[SINGLE ...]`
  where they are used. NO similarity audit against SDRTrunk / OP25 /
  GopherTrunk code was run
- TRUNK FOLLOWING (2026-11-20; `plugins/p25` 3.1, `plugins/dmr` 2.2, the
  manager `src/trunk_follow.cpp` uses no third-party facts): written from
  the standards (TIA-102.AABC / BBAC-A, ETSI TS 102 361-1 / -2 / -4, NXDN TS
  1-A / 1-C, ETSI EN 300 392-2, MPT 1327 / 1343) and measurements. FACTS
  (layouts, no code) from GPL projects' documentation, marked in the code
  where used: P25 - Motorola MFID 0x90 opcodes 0x02 (patch voice channel
  grant; UNVERIFIED, not seen on air) and 0x03 (its update; seen once on a
  public Motorola control channel) `[GPL-fact OP25 / SDRTrunk]`
  (`p25.cpp`); Phase 2 MAC_RELEASE's layout `[GPL-fact]` (never seen on
  air) and the explicit / extended grants 0xC0 / 0xC3 / 0xC4 / 0xC6 / 0x25
  `[INFERRED]` from the MAC message length table `[GPL-fact]` (SDRTrunk)
  and their explicit siblings' fields (not seen on air) (`p25p2.cpp`).
  DMR - Capacity Plus CSBKO 0x3E octet 2 `[GPL-fact DSD-FME / SDRTrunk]`
  (its timeslot bit confirmed on a recording), the rest channel's number in
  its low nibble `[UNVERIFIED]` (`dmr_trunk.cpp`). Lists: the plugins'
  READMEs (*Sources*). No similarity audit against those projects' code was
  run
- INMARSAT (2026-11-22, `plugins/inmarsat_c` 1.0 and `plugins/inmarsat_aero`
  1.0, both source-available, written new; no GPL decoder - SatDump,
  Scytale-C, cropinghigh/inmarsatc, gr-* - was opened, none was run).
  `inmarsat_aero`: from ICAO Annex 10 Vol III Part I chapter 4 (the full
  AMSS chapter, consolidated to amendment 77). Permissive projects read for
  FACTS, no code taken: libacars (MIT) as the description of ARINC 622 / 745
  (ADS-C layouts, scaling, CRC parameters), JAERO (MIT) to confirm the C
  channel's field offsets. Code taken: libaeroambe's (MIT) 96-entry voice
  frame deinterleave table in `plugins/lib/aero_ambe.cpp`, notice kept
  (THIRD_PARTY_NOTICES text M) - a bit order like DSD's tables in
  `mbe_tables.hpp`; the Aero AMBE codec itself stays the user's library
  (libaeroambe's mbelib, dlopened; section 3 of the notices).
  `inmarsat_c`: the frame facts (unique word, interleaver, scrambler, code,
  packet lengths, sum check) were first read in an UNOFFICIAL online copy of
  the Inmarsat-C System Definition Manual (CD004, Volumes 1-3; Inmarsat does
  not publish the manual; Volume 4, the packet layouts, was not available
  and is why most packet types are only counted), then each one settled
  independently by measurement on a public recording (the table in
  `kraken_doa_v2/docs/dev/plugin-inmarsat-c.md`); the EGC codes from IMO
  MSC.1/Circ.1364 (SafetyNET manual) and IEC 61097-4. Whether that copy is
  cited / relied on is the user's call (raised 2026-11-22, open).
  CHECKED afterwards from the two authors' sessions (every fetch they made)
  and their scratch folders, not from their reports: no source file of a
  GPL project was fetched. inmarsat_c's author fetched documents only (the
  SDM copy, a Nera manual, WAVECOM's manual page, IEC 61097-4, the SafetyNET
  manual) and one decoder repository's front page, asked only for its
  licence and sample files. inmarsat_aero's author fetched source from
  JAERO (aerol.cpp / .h, oqpskdemodulator.cpp, jconvolutionalcodec.cpp),
  libacars (adsc, arinc, crc) and libaeroambe - all MIT, JAERO's LICENSE
  re-read independently; a mechanical comparison of the plugin with those
  nine files found no identical code line (30+ characters, whitespace
  removed) and only ordinary words as shared identifiers. ONE THING TO KNOW:
  while looking for a C channel voice sample - after all protocol code was
  committed (c01243d; those files did not change later) - documentation of
  three GPL-3.0 Aero decoders was downloaded and keyword-searched for
  download links (DecAero README.md + docs/DESIGN.md, OnAir docs/CODECS.md,
  InmarScope README + TESTING.md; at most 80 matching lines were shown, none
  of their source). NO similarity audit against the GPL decoders' own code
  (SatDump, Scytale-C, DecAero ...) was run
- M17 / CODEC 2 (decided 2026-12-04 by Carl; `plugins/m17`): Codec 2 is
  LGPL-2.1, so it is never vendored, statically linked, compiled against or
  copied into the repo (not even its header: `Codec2Lib` in
  `plugins/lib/dig_vocoder.cpp` declares the few functions itself and finds
  them with dlsym) - the "LGPL only as a dynamic system library" case of the
  RULE above. `install.sh` installs the distro's runtime package
  (`libcodec2-<version>`, the first of 1.2 / 1.1 / 1.0 / 0.9 apt has;
  Homebrew `codec2`), never `-dev`; none = M17 without voice, one line, no
  abort. The Docker image installs Debian's unmodified package the same way
  (its copyright file stays in `/usr/share/doc/libcodec2-*/`, the Debian
  slim image keeps `/usr/share/doc/*/copyright`; its source is Debian's - no
  collect-licenses.sh entry, like the image's other Debian runtime
  libraries). Windows: user-installed from MSYS2
  (`mingw-w64-ucrt-x86_64-codec2`: `libcodec2.dll` + the `libgcc_s_seh-1.dll`
  and `libwinpthread-1.dll` it imports), never built, fetched or bundled by
  `windows/build.sh` / `package.sh`. M17 itself is written from the M17
  specification (GPL-2.0 text: its FACTS - constants, polynomials, bit
  layouts - not its prose or code listings); the GPL implementations
  (libm17, M17_Implementations, m17-cxx-demod, OpenRTX, SDR++, dsd-fme) were
  not used at all: none was downloaded, built, run or read. The decoder was
  checked against the spec's own test vectors, a second encoder written
  independently from the spec, and one public receiver-audio sample
  (`kraken_doa_v2/docs/dev/plugin-m17.md`). THIRD_PARTY_NOTICES section 3

## Supported hardware (kraken_doa_v2/LICENSE section 2A)

Added 2026-12-06 (the user's request: only KrakenRF determines which SDRs
work with this software). Licence version 1.0 -> 1.1, commercial terms
1.0 -> 1.1.

- WHY: version 1.0 had no hardware tie. A hobbyist could port kraken_doa to
  another coherent SDR and share the fork, and - the bigger gap - nobody
  needed a fork at all: the hardware layer is heimdall (GPL), kraken_doa
  only follows the 8091 stream, so a changed heimdall or any server speaking
  8091 / 8092 put unmodified kraken_doa on another receiver.
- WHAT: section 1 defines "Receiver Hardware" (the tuners + ADCs whose
  samples the Software processes; antennas, amplifiers, filters, switches,
  frequency converters and the computer are NOT it) and "Supported
  Hardware": (a) KrakenSDR and KerberosSDR, genuine ones - unauthorised
  copies are out; (b) other RTL-SDRs as independent tuners, not as a
  coherent array (= generic RTL-SDR mode); (c) whatever KrakenRF names in a
  later licence version, in the documentation in its own repository, or
  approves in writing. Section 2A: every licence in the file (and a
  Commercial Licence unless it names other hardware) covers use with
  Supported Hardware only; without written approval nobody may (a) use it
  on samples from other hardware, however they reach it (heimdall, a
  changed heimdall, any other program), (b) change or distribute it so that
  it works with other hardware, (c) distribute it with / installed on / as
  an offer for other hardware. Only the Licensor can add hardware - editing
  the list in a fork does not.
- THE GPL PROGRAMS are untouched and the section says so: anyone may still
  port heimdall or gr-krakensdr to any receiver. 2A restricts only what
  kraken_doa may be used with. heimdall could not carry such a clause anyway
  (GPL, and it links the GPL librtlsdr).
- RECORDINGS and generated test signals of any origin stay allowed for
  study, tests and decoder development (the debug playback catalogues, the
  IQ library, `decoder --file`), unless they are a way of operating the
  software with other hardware.
- TO ADD HARDWARE later: (c) lets KrakenRF do it without a new licence
  version by naming it as supported in the documentation (README) of its
  own repository; keep the licence's summary, root `LICENSE`, both READMEs
  and `scripts/collect-licenses.sh`'s SOURCE.txt sentence alike.
- SECTION NUMBER 2A, not a renumbering: sections 4, 5 and 6 are cited by
  number in many files (section 5 by the contribution sentence in three).
- Copies someone took under 1.0 stay under 1.0: the clause binds copies
  received from 1.1 on (what 1.1 does about the old commits: *Licence 1.1*
  below).
- Open points for a lawyer, not checked by one: whether a use restriction
  tied to hardware holds everywhere (competition / consumer law; a field-of-
  use limit in a copyright licence is usual, enforceability varies);
  "copy or imitation ... without authorisation" for clones; "their original
  makers" for the KerberosSDR; whether (b) should allow a home-built
  coherent RTL-SDR array (now it does not: `--serials` with one's own
  dongles in coherent mode is outside the licence).

## Licence 1.1: the other additions, US law, older versions

Added 2026-12-06 with section 2A (the user's choice from a list of gaps;
a grant-back on distributed forks was offered and NOT taken). KrakenRF Inc.
is a US company (the user), so everything is under US law.

- ACCEPTANCE (section 2, now "Acceptance and licence grant"): installing,
  running, copying, modifying or distributing = accepting. Why: merely
  running lawfully obtained software is not always an act copyright can
  stop, so the use limits (commercial use, section 2A) need a contract.
- AFFILIATES (section 1): the 180-day Evaluation Period counts from the
  first use by the organisation or any Affiliate (control / common control)
  and does not restart for one.
- FORK NAMING (section 3(e), pointer in 8): a Modified Version is
  distributed under a clearly different name without "Kraken", "KrakenSDR",
  "KrakenRF"; "based on the KrakenSDR DoA software" is allowed, and file /
  program / identifier names inside may stay (a fork need not rename
  `kraken_doa`).
- TERMINATION (section 10): once the licence has ended and is not
  reinstated - stop, delete the copies; other remedies kept.
- ASSIGNMENT (section 14; "successors and assigns" in section 5 and in
  CONTRIBUTING.md's summary): KrakenRF may assign the licence and its
  rights, the licensee may not. The contribution SENTENCE (identical in
  three files) names no successors and was not touched. Contributions made
  before 1.1 were granted to "the Licensor and its successors" only.
- GOVERNING LAW (section 14): the laws of the State of Wyoming (where
  KrakenRF Inc. is incorporated - the user) and the federal laws of the
  United States, the state and federal courts located in Wyoming, no CISG,
  injunctions anywhere. COMMERCIAL_TERMS.md section 12 names the same when
  an order names none.
- SECTION 13, US-specific: the New Zealand CGA s 43 contracting-out and the
  CGA / Australian Consumer Law examples are gone; in their place the usual
  US sentence (some states don't allow the exclusion of implied warranties
  or of incidental / consequential damages), a jurisdiction-neutral saving
  of consumer rights that cannot be excluded - KEPT on purpose: users are
  worldwide, and in some countries (Australia) a term that claims to exclude
  such rights is itself unlawful -, business use = not a consumer, and a
  U.S. Government paragraph (commercial computer software, 48 C.F.R. 12.212
  / 227.7202; government use stays Commercial Use; "developed exclusively
  at private expense" - the user's statement, 2026-12-06).
  COMMERCIAL_TERMS.md section 9 likewise (NZ CGA / FTA and the ACL sentence
  out), section 12: the licence's law and courts when the order names none.
- VERSIONS (section 14): KrakenRF may publish new versions; a new version
  applies to everything KrakenRF publishes or makes available from that day
  - the earlier releases and the earlier COMMITS in the repository's history
  too, whatever licence file they hold - and the older version is no longer
  offered. Rights someone holds under an older version cover only the copy
  they obtained while it was current, as it then was; later code may not be
  combined with it except under the later version.
- OLDER VERSIONS, the honest state (the user asked whether a fork for
  another coherent SDR can still start from a pre-1.1 commit): YES for
  whoever obtained a copy before 1.1 was published - a licence already
  given cannot be rewritten by a later text. What limits such a fork: 1.0's
  own terms (personal / hobbyist only, free of charge, same licence, so no
  vendor may make, bundle or support it), and it is frozen - nothing
  written after 1.1 may be merged into it. For someone who first obtains an
  old commit AFTER 1.1 is published, the versions clause says 1.1 applies;
  whether that holds against a person who only saw the 1.0 file in that
  commit is uncertain (notice). NOT done, each for a lawyer or the user:
  (1) a notice ending 1.0 licences for the future - 1.0 names no term and
  is not called irrevocable, and under US law a licence given without
  consideration may be revocable, but reliance by people who already forked
  argues against, and nothing was drafted; (2) rewriting the public git
  history so that no commit holds the 1.0 file - it would change every
  commit hash, break every clone and the page's Update (fetch +
  fast-forward) on deployed receivers, and existing forks keep the old
  history anyway: not recommended. The number of public forks was not
  checked (no `gh` on the dev machine).
- Not reviewed by a lawyer. Besides the points above: the forum clause
  against consumers abroad, and whether "whatever licence file they hold"
  survives.

## Contributions (CONTRIBUTING.md, .github/)

Set up 2026-11-22 (the user's request: every pull request must give KrakenRF
the right to use the code in paid commercial software).

- THE TERMS were already there and stay where they are: root `LICENSE`
  *Contributions* (a contribution to ANY part) -> section 5 of
  `kraken_doa_v2/LICENSE`: a perpetual, irrevocable, royalty-free licence to
  KrakenRF to use, copy, modify, distribute and sublicense under any terms,
  commercial licences included, a patent licence, and the contributor's
  word that the work is theirs and third-party material is named. In
  LICENSE since e9e6c73 (2026-10-21). Section 5 (licence version 1.0) was
  NOT changed; the root paragraph was reworded the same day to close two
  gaps in how it pointed there: section 5 speaks of "the Software"
  (kraken_doa only), so the paragraph now says to read it as the part
  contributed to (GPL programs, MIT parts, own-licence plugins), and it
  spells out the commercial use ("the commercial licences and products
  KrakenRF sells, without payment to you"; the contributor keeps the
  copyright). Licence 1.1 (2026-12-06) added "and assigns" to section 5.
  Open points for a lawyer, deliberately left alone: section 5 lists no
  "communicate to the public" right next to "distribute", and states no
  consideration for the irrevocable grant.
- WHAT WAS MISSING was the contributor's agreement on record: nothing
  showed a pull request's author the terms, and GitHub's own rule
  (a contribution is under the repository's licence) gives KrakenRF only
  what everybody gets - for kraken_doa that is personal / hobbyist use, not
  commercial licensing. Section 5 as a clause of a licence file nobody
  accepted is the weak point; an agreement the author makes in the pull
  request is what closes it.
- THE AGREEMENT is one sentence ("I agree to the KrakenSDR contribution
  terms (CONTRIBUTING.md): ..."), IDENTICAL in three files - change them
  together: `.github/PULL_REQUEST_TEMPLATE.md` (an unticked box; the
  contributor ticks it - never ship it ticked, the tick is the act of
  agreeing), `CONTRIBUTING.md` (*How you agree*) and `STATEMENT` in
  `.github/workflows/contribution-terms.yml`. It repeats section 5's verbs
  and says "commercial products and licences it sells, without payment to
  me" in so many words.
- THE CHECK (`contribution-terms.yml`, check name "Contribution terms
  agreed"): fails unless the description holds the ticked sentence,
  unchanged (compared as one lower-case line with single spaces, so
  wrapping, CRLF and case don't matter; an edited sentence fails). For a
  commit GitHub attributes to another account than the pull request's
  author it wants a comment by that account with the sentence. Not asked
  for: commits whose e-mail belongs to no account (taken as the author's),
  merge commits ("Update branch"), bots, `Co-authored-by` trailers (AI
  tools write them), the repository owner. A comment doesn't start the
  check: edit the description, push, or re-run it. It reads the pull
  request through the API at run time (the event's copy is stale on a
  re-run) and fails when the API does.
- SECURITY of the check: `pull_request_target` (the base branch's workflow
  file, so a pull request can't change its own check; runs for forks
  without approval). That trigger is only safe as long as the job never
  checks out or runs the pull request's code, takes no `${{ github.event
  ... }}` text into the script and keeps a read-only token - it uses no
  action at all, only python3 and the REST API.
- A GITHUB SETTING, not in the repo: the check blocks a merge only while
  branch protection on `main` lists "Contribution terms agreed" as a
  required status check; without that it is a red mark a maintainer can
  merge past. The workflow runs from the default branch's copy, so it works
  once it is on `main` on GitHub; a pull request that was already open is
  checked at its next edit or push.
- CONTENT RULES for contributors are the ones of this file, restated for
  people in `CONTRIBUTING.md` (*What a contribution may contain*): keep the
  two alike.
- Tested 2026-11-22 (job scratch): the step's script extracted from the
  YAML and run as GitHub runs it against a fake REST API - 54 cases
  (ticked / unticked / missing / reworded, CRLF, wrapped, the template and
  CONTRIBUTING.md's line as input, other authors with and without a
  comment, paging, API errors, a bad token, a `next` link to another host);
  and read-only against the real API for pull requests #3, #4, #9, #11
  (each fails for the missing sentence, authors resolved, no false "other
  author"). NOT tested: a run on GitHub itself.
