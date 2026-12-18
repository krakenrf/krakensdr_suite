# Send IQ to KrakenRF

Users send KrakenRF a short IQ recording: a signal they want a decoder for,
or one that helps train Signal ID (*signal-classifier.md*). Asked for on
2026-12-02. The user's requirements:
- a "Send IQ to KrakenRF" button that records 30 s to 1 min and uploads it
  at once;
- uploading saved IQ recordings too;
- at first only one channel, the one the user views on the spectrum (the
  antenna selector at the top of the page). The same day, the user widened
  it: the antennas are chosen, one, some (e.g. 0 and 4) or all, for Send IQ
  as for the Recorder (*recorder.md*, "Antennas"). The antenna on the
  spectrum stays the dialog's default.

Code: `src/submit.cpp`, `include/submit.hpp`, `src/https_client.cpp`,
`include/https_client.hpp`; the recorder's one-antenna mode
(`rec::start_single_iq`, `src/recorder.cpp`); the page's "SEND IQ TO
KRAKENRF" section.

## The service

`https://submit.krakenrf.com` is a write-only Cloudflare Worker in front of a
private R2 bucket. KrakenRF owns it.
- **Code:** it is not in this repo. It lives in `~/krakensdr-submit-worker`
  on the dev machine (a local git repo with no remote). Its `README.md` holds
  the API, the dashboard setup and the tests.
- **What the Worker can do:** it only hands out presigned PUT URLs, each for
  one exact size and an object key the Worker picks. Nothing can list, read
  or delete submissions.
- **The key:** so the submit key compiled into kraken_doa (`SUBMIT_KEY` in
  `config.hpp`, `ks-2026-12`) is public by design. Retiring a release means
  removing its key from the Worker's `SUBMIT_KEYS`; that release then gets
  401 "please update".
- **The terms:** `SUBMIT_TERMS_VERSION` (`2026-12-01`) must be in the
  Worker's `TERMS_VERSIONS`. The page shows the matching text (`SUB_TERMS`),
  word for word the same as the Worker's own upload page (`WEB_TERMS`). New
  wording means a new version, in all three places.

The protocol, all over HTTPS with the certificate verified (`https_client`,
CA roots from `tls_compat`):
1. `POST /v1/submit` with the form and `X-Submit-Key`. It returns
   `{id, upload:{url}, done_url}`.
2. `PUT <url>`: the archive, streamed, with exactly the declared
   `Content-Length`. R2 refuses any other size (tested).
3. `POST <done_url>`: the Worker walks the archive's tar headers and answers
   `received`, `suspect` or `rejected`.

## What is sent

The antennas chosen, as a SigMF archive built on the fly with no copy on
the disk (`prepare()`).

One antenna:

```
<base>/   <base>/<base>.sigmf-meta   <base>/<base>.sigmf-data
```

Several antennas:

```
<rec>/   <rec>/<rec>.sigmf-collection   <rec>/<rec>_chK.sigmf-meta + .sigmf-data per antenna
```

The collection is written fresh, never copied from the original, so the
original's station, track, array commands and VFOs stay behind. It holds:
- `core:streams` with each sent meta's SHA-512;
- the antennas' `spatial:element_geometry` points;
- `krakensdr:antennas`, `krakensdr:format` and `krakensdr:channels`.

- `<base>` is the stream's name, e.g. `iq_…_433_920MHz_ch3`.
- The data part is the stream's samples alone: a file range of the folder's
  `.sigmf-data`, or of the member inside a `.sigmf` archive.
- The metadata is that stream's `.sigmf-meta`, parsed (`geo::Json`) and
  re-serialised without:
  - `core:geolocation`, `core:author` (the station ID), `core:collection`
    (not sent), `krakensdr:station` and `krakensdr:track`;
  - each capture's `spatial:aperture_azimuth` (the heading);
  - `core:dataset`, `core:trailing_bytes` and `core:header_bytes`, because
    only the samples are sent. If any of these was there, `core:sha512` goes
    too, since it no longer matches.
  - Integers are written exactly, so sample counts survive.
- **The form, in the metadata** (2026-12-15; see below): every metadata
  file sent, and the collection, get `krakensdr:submission` and the note at
  the end of `core:description`.
- Which streams:
  - a one-antenna recording: its own, whatever was asked;
  - otherwise each antenna asked for: the stream whose
    `spatial:channel_index` it is, else the stream at that position;
  - an antenna the recording lacks fails with "the recording holds antennas
    0, 4 - antenna 2 is not in it".
- An interleaved multi-channel file (`core:num_channels > 1`) is refused.
- The form also carries a `recording` summary: datatype, rate, `channels`,
  `antennas` (and `antenna`, the first), `array_elements` (the meta's
  `spatial:num_elements`), seconds, `freq_hz`, `format`, and
  `source:"kraken_doa"`.

## The form in the metadata (2026-12-15)

The user's report: "some sigmf recordings sent to krakenrf [do not] have the
full meta data description about the signal in the sigmf tar. The .json file
that gets uploaded alongside the sigmf file contains extra description
information. I want that description info in the sigmf archive metadata
too."

**What it was.** The form went only into the `POST /v1/submit` body, which
the service keeps as `<id>.json` next to the archive. The archive's metadata
was the recording's own:
- **Record and upload** passed the description to the recorder as notes, so
  `core:description` ended in " - For KrakenRF: " + its first 300
  characters. Tags and the purpose were nowhere.
- **Send** (a recording from the list) added nothing: the five D-STAR / M17
  submissions of 2026-12-07 that showed it were ordinary recordings of
  13 - 19 s, sent a quarter of an hour later.

**Now** `prepare()` gets the form (`add_submission`, `submission_json`,
`with_note`), for both paths:
- `krakensdr:submission` in each metadata file's `global` and in the
  collection: `{"purpose", "description", "tags", "contact", "terms",
  "app_version"}`. The description is the whole text (up to 4000 characters,
  newlines kept), exactly what the form carries. `contact` is the email
  address, there only when the user gave one.
- `core:description` ends in " - For KrakenRF: <the description on one line,
  300 bytes at most>", for readers that know the core keys only.
  - A note that is there already (Record and upload; a recording sent
    before) is replaced, never doubled: a recording sent again says what the
    form said last.
  - Everything before the note stays, so an older band recording keeps the
    "VFO D<n> band <x> kHz" its playback reads.
  - A description that is empty becomes the note alone.
- A metadata file that does not name the `krakensdr` extension (a recording
  made elsewhere) gets it in `core:extensions`, optional. A version named
  there already is left alone.
- **The contact address is in the archive** (the user, 2026-12-15: "Put the
  email into the archive too"; the first version left it with the service).
  So a submission's archive holds a person's email address: take
  `krakensdr:submission.contact` out before an archive is handed on (a test
  signal, a decoder's author) or goes into a repo.
- The recording on the receiver's disk is not changed: the user's own files
  get neither the form nor the address.
- A new line in the description is a space in the note (it was dropped:
  "first line" + "second" gave "first linesecond").

The service needs no change: it checks the archive's member names only. The
`krakensdr:submission` of an archive sent by a receiver older than this is
absent; its description is in the service's `<id>.json` only.

## Recording the antennas chosen

`rec::start_iq_antennas(ants, seconds, vfo, notes, &name)` starts a recording
of those antennas for 30-60 s (`SUBMIT_MIN_S` / `SUBMIT_MAX_S`):
- **the full band** (`vfo` = `rec::SINGLE_FULL_BAND`): cu8 at 2.4 MS/s;
- or **one VFO's band** (the user's request, 2026-12-02: "Send IQ to
  KrakenRF should also allow the option to send one VFO's band"): `vfo` = the
  VFO's id (-1 = the one listened to, as `RECORDER_BAND_VFO:-1`). This is the
  Recorder's band mode: ci16_le at 2.4 MHz / D, `krakensdr:format` band.
  The recorder refuses a VFO as wide as the full band, or a missing VFO
  ("no VFO D99"). A bandwidth change during the recording stops it, and
  then nothing is sent ("stopped early (the VFO's bandwidth changed)").
  - The samples are at the tuner's level: `krakensdr:iq_scale` 8192 counts
    = the tuner's full scale, the VFO's gain divided out and named in
    `krakensdr:vfo_gain`, the width in `krakensdr:bandwidth_hz`
    (*recorder.md*, "Band scale"; SIGMF.md, "VFO band levels"). Each
    stream's own keys go as they are, so a band recorded before 2026-12-05 is
    sent without `vfo_gain`: its samples are 16384 x the VFO's own (x 2.4
    MHz / bandwidth the tuner's level) and may be clipped - the submission
    from 2026-12-04 that found this was a 24 kHz band with 99 % of its
    samples at +-32767. The receiver's playback divides the gain out of
    such a file again (its width from the metadata; what clipped stays
    clipped).
  - A band recording of several antennas: the collection written for the
    archive keeps `krakensdr:band` (`offset_hz`, `tuner_hz` and, since
    2026-12-05, `bandwidth_hz`), the band's place in the spectrum.
- **The user's settings stay untouched:** it works on a copy with mode,
  length and name set. Location is **off**, so no station, heading or track
  is recorded at all.
- **The disk check** sees one file per antenna at 4.8 MB/s each (2.4 MS/s
  cu8). One antenna is easy for an SD card; all five (24 MB/s) go through
  the recorder's memory buffer like any full-band recording.
- **The session** is the Recorder's own antenna list (*recorder.md*,
  "Antennas"). The recording stays in the list as a normal recording of
  those antennas: it plays back (one antenna: `channels: 1`; several: their
  positions as a custom array) and can be sent again.

**The submission's state machine** (`submit::tick_messages`, on the 1 Hz
recorder timer):
- `recording` lasts until `rec::recording_name()` changes.
- Then `rec::last_info()` decides:
  - the same name, no error and reason `"time limit"` → the upload starts;
  - anything else ("stopped" by the Recorder's own Stop, no data, a full
    disk) → `failed` with "the recording stopped early (…) - nothing was
    sent".

## Commands and state

- **Commands:** `SUBMIT_RECORD:{seconds, ants, band, vfo, form}`,
  `SUBMIT_FILE:{name, ants, form}`, `SUBMIT_CANCEL`, `SUBMIT_CLEAR`.
  - `ants` = antenna numbers `[0, 4]`, sorted, duplicates dropped, each below
    MAX_CHANNELS. The older `"ant": 2` is still taken, and the page sends both
    so an older receiver keeps working.
  - `band` = `"full"` (also when it is absent: an older page) or `"vfo"` with
    `vfo` = the id. An older receiver ignores both and records the full band.
  - `form` = `purpose` (`decoder` | `sigid`), `description` (3-4000 chars),
    `contact` (optional email), `tags` (≤ 10), `consent: true`, `terms`.
- **Taken from a page's own socket only:** `apply_command`'s `from_page`, as
  for POWER / ANT_BIAS / UPDATE.
  - Never from the settings replay, the scanners or the AI assistant
    (`ai_mcp.cpp` refuses it by name).
  - Never persisted or echoed.
  - Refused during a playback (*debug-playback.md*'s sandbox: nothing
    outward).
- **Other refusals:** the user's own recording running, another submission
  running, a bad form, an antenna not in use, a recording that is still
  being written.
- **Refusals reach the pages** as the state's `notice` + `notice_seq`. Only
  the page that asked in the last 15 s shows it (`uiAlert`).
- **The state** `{"submit":{...}}` goes out on change, every second while
  something runs, and in the connect sync:
  - `phase`: idle | recording | uploading | done | failed | cancelled;
  - `step`: recording | preparing | requesting | uploading | retrying | checking;
  - `kind`, `name`, `ants` (and `ant`, the first), `band` + `vfo`, `seconds`, `elapsed_s`, `sent`, `total`, `bps`
    (smoothed), `id`, `status`, `reason`, `error`, `terms`, `min_s`, `max_s`.
- **Upload robustness:**
  - the PUT is tried 3 times on a broken connection (after 5 and 10 s, on the
    same URL while it is under 50 min old); an HTTP refusal is not retried;
  - Cancel is checked between 1 MB blocks;
  - a send that makes no progress times out after 60 s;
  - `submit::shutdown()` cancels and joins the upload thread at exit.
- **Lock order:** `submit::g_mu` may be held while the recorder's lock is
  taken (the tick), never the other way round. `refuse()` takes `g_mu`
  itself: calling it inside a `g_mu` scope deadlocked the uWS loop once
  (found in testing).

## The upload log (2026-12-02)

The user's request: an uploaded recording says "Uploaded to KrakenRF on DATE
TIME" in the list, and the dialog warns before a recording is uploaded again.
The button was renamed then to **Upload IQ to KrakenRF**, and the texts with
it: "Record and upload" / "Upload", "Uploading n %", "Uploaded to KrakenRF",
"Not uploaded". The list's per-recording button stays **Send**, because the
header's **Upload** already means "upload a .sigmf from this computer".

- **The file** is `<recordings folder>/.krakenrf_uploads.json`, hidden: the
  list, the downloads and the archives skip dot files. It holds
  `{"<recording>":[{"t", "id", "status", "ants", "format"}, ...]}`, oldest
  first, at most 20 per recording.
  - It travels with the folder (a USB drive keeps its notes).
  - The recorder owns it: `rec::note_upload` is called by the upload thread
    after a `received` or `suspect` answer, never after a failed or
    `rejected` one. `RECORDER_DELETE` drops the recording's entries.
- **Reading it** (`uploads_load_locked`): each entry is rebuilt from its
  parsed fields, so a hand-edited file can't put arbitrary text into the
  list. Bad entries, names that aren't recording names, and antennas out of
  range are dropped.
- **The list's items** carry `uploads`.
  - The page shows "Uploaded to KrakenRF on <date time>" (and "(n times)"),
    with each upload's time, antennas and reference id in the tooltip.
  - The dialog for that recording shows "Already uploaded to KrakenRF on
    <date time> (antennas …) … Upload it again only if something is
    different." It is a warning only; the upload is still allowed.
- **Notes:** a new recording made here is noted "For KrakenRF: <the
  description>" (it said "Sent to KrakenRF" before anything was sent).

## The page

- **In the Recorder box**, under Start Recording: "Send IQ to KrakenRF" with
  a `?`, and the status block `#sub-cur`:
  - recording n / 30 s with Cancel;
  - sending n % with MB, Mbit/s and time left, then Cancel;
  - "Sent to KrakenRF" with the reference id, which users quote when they
    write;
  - not sent: the error; dismissed with ×.
- **In the recordings list:** every IQ recording gets a **Send** button.
- **The dialog** `#sub-dlg`:
  - what is sent (the frequency and the array, or the recording's name);
  - **Antennas**: All, then the array's antennas (a new recording) or the
    recording's (`antennas` of its list item). The default is the antenna
    shown on the spectrum, else the recording's first. As in the Recorder,
    a number tapped while All is on picks just that antenna.
  - **Band** (a new recording only): Full band / VFO band. The latter shows
    a menu of the VFOs (`decimatorInfo`, as the Recorder lists them). The size
    line follows: "1 antenna · 240 kHz · 29 MB" (`n × 4 × bwRateHz(decBwHz(d))
    × length`), "1 antenna · 2.4 MHz · 144 MB". A VFO as wide as the full band
    is refused in the dialog. The band and the VFO are remembered per
    browser (`kdoa.submit.band` / `.vfo`). The status block says "VFO D0
    band". Below it, "2 antennas ·
    288 MB": `n × 4.8 MB/s × length`, or a share of the recording's size;
  - the length (30 / 45 / 60 s; for a new recording only);
  - For (Decoder request / Signal ID training);
  - About the signal; Tags; Email;
  - the terms with their tick;
  - Record and send / Send.
- **Validation** happens in the dialog and again in the receiver.
- **Remembered per browser** (localStorage `kdoa.submit.*`): the email and
  the purpose.
- **Disabled** during a playback and while a submission runs.

## Tests (job scratch, not in the repo)

**The form in the metadata (2026-12-15, 59 checks).** A TEST build (ports
3848x / 3849x), a fake service over HTTPS with its own CA, commands over a
page socket; each archive that arrived was read back.
- **Send, a real one-antenna submission** (the M17 one of 2026-12-07, 82 MB,
  no note in it):
  - `krakensdr:submission` holds the whole description (two lines, quotes, a
    backslash, UTF-8), the purpose, tags, contact, terms and version - those
    six keys; the address is nowhere else in the metadata;
  - `core:description` = the recording's + the note;
  - every other key, the captures and the samples are unchanged;
    `core:sha512` still matches; the archive has the declared size; the
    form is as before.
- **Send, antennas 0 + 4 of a folder recording** with an older note and a
  station, no email given: the collection and both metadata files carry the
  new form without a `contact` key, the
  older note is gone, the collection's hashes are the sent metadata's, no
  station / position / heading anywhere, the extensions list is not doubled.
- **Antenna 4 alone**, a 3,900-character description: whole in
  `krakensdr:submission`; the note is its first 300 bytes, cut at a
  character boundary.
- **A recording made elsewhere** (no description, no extensions): the note
  alone, the extension declared, its own keys kept.
- **The archive that arrived** is listed by the receiver as an IQ recording,
  its description with the note.
- **Record and upload** (a fake heimdall, antenna 2, 30 s): the note once,
  the two lines joined by a space; `krakensdr:submission` complete, with the
  contact; the recording on the disk as the recorder wrote it (no form, no
  address). Sent again from the list
  with another description: the note replaced.
- A 2-character description is refused as before.

Not run: the page (it is unchanged), a VFO-band recording (the same code
path writes its metadata), the Windows (MinGW) and Linux-glibc (zig) syntax
checks (neither tool is on the dev machine; the change is plain C++ on
`geo::Json`).

## Tests of 2026-12-02

**Upload log (13 checks):**
- After an upload, the list item's `uploads` holds the id, status, antennas
  and format; the file is hidden and keyed by the recording.
- A second upload gives two entries; a refused upload adds none.
- A hand-edited log is rebuilt safely.
- The page shows the note and its tooltip, and the dialog's warning (none
  for a recording never uploaded, none for a new recording).
- Deleting the recording drops its entries.

Page (29), band (18) and record (15) were run again with the new wording.

**One VFO's band (18 checks):**
- VFO D0's band of antennas 1 + 3, recorded and sent: ci16_le at 2.4 MHz /
  integer, 30 s each, `krakensdr:band` in the collection, no station.
  - The two antennas' power ratio matches antenna 3 / antenna 1 (1.117: the
    CW plus a tenth of each antenna's noise).
- Refusals: VFO D99, a bad band. No `band` = the full band.
- The dialog: the Band row, the VFO menu, the sizes, record and send, and
  the choice remembered.

The antenna (35) and page (29) suites were run again.

**Antenna choice (35 checks):**
- The Recorder with antennas 0 and 4:
  - only `_ch0` / `_ch4` are written, each holding its own antenna by noise
    level;
  - the collection has 2 streams, the whole array's points 0 and 4, no array
    commands, and the station kept (location on);
  - playback uses a custom array of the two.
- Refusals: antenna 5 of 5, a bad value. The setting is persisted.
- Send IQ: record antennas 0 + 4; send antennas 1 + 3 of a 5-antenna
  recording; send antenna 4 of the 0 + 4 recording.
  - Checked: the collection's hashes, the samples per antenna, no station.
- The older `"ant"` still works; a missing antenna fails with the antennas
  the recording holds.

**The page (28 checks):** the Antennas row, including quick taps; the dialog's
antennas and sizes; record and send of antennas 2 + 4.

The single-antenna checks below were run again: 51 / 51, and the
regression 5 / 5.

**First round (one antenna):**

**The TEST build**
- Ports 2808x / 2829x, run as `kraken_doa_test`.
- A fake heimdall: 5-antenna UCA, each antenna its own noise level (2, 4,
  8, 12, 16 counts), and a CW.
- A fake service over HTTPS with its own CA (`SSL_CERT_FILE`,
  `KRAKEN_SUBMIT_URL`), with fault modes: drop the first PUT, drop every
  PUT, slow, refuse.

**51 protocol checks**
- Record and send antenna 3: the samples are antenna 3's by noise level; no
  position, author or heading in the metadata; `core:sha512` matches; the
  form and the summary are right; one PUT of the declared size.
- Antenna 4 of a folder recording, antenna 1 of a `.sigmf` archive, and a
  one-antenna recording while antenna 0 is shown.
- 13 refusals; Cancel during recording and during the upload; the user's own
  Stop.
- A dropped PUT retried (then three drops → failed); progress and speed seen.
- A service refusal and its message; the playback refusal.

**The page:** 19 checks in headless Chromium with real clicks, covering the
dialog, its validation, record and send, the status, the reference, the list's
Send and Escape, with no console errors.

**Recorder regression:** a VFO-band recording of 5 antennas; the playback of
a one-antenna recording.

**Live:** one real submission to `https://submit.krakenrf.com`, 9.6 MB at
~3 MB/s, `received` (reference
`20261201-36ed4742-0eec-4e28-be6e-6f533b705cab`, marked "TEST … delete me").

**Not run here:** the Windows (MinGW) and Linux-glibc (zig) syntax checks.
Neither tool is on the dev machine. The code uses the compat layers only:
`sock_*`, `tls_load_system_roots`, `pread` via `sigmf::read_at`, and
`posix_fadvise` under `#ifdef`.
