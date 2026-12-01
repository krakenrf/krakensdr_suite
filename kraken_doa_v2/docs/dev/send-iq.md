# Send IQ to KrakenRF

Users send KrakenRF a short IQ recording of **one antenna**: a signal they
want a decoder for, or one that helps train Signal ID (*signal-classifier.md*).
Asked for on 2026-12-02. The user's requirements:
- a "Send IQ to KrakenRF" button that records 30 s to 1 min and uploads it
  at once;
- uploading saved IQ recordings too;
- only one channel is sent: the one the user views on the spectrum, chosen
  with the antenna selector at the top of the page.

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

One antenna as a SigMF archive, built on the fly with no copy on the disk
(`prepare()`):

```
<base>/   <base>/<base>.sigmf-meta   <base>/<base>.sigmf-data
```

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
- Which stream:
  - a one-antenna recording: its own stream, whatever the spectrum shows;
  - otherwise the stream whose `spatial:channel_index` is the antenna shown;
  - else the stream at that position;
  - else it fails with "the recording has antennas 0-N".
- An interleaved multi-channel file (`core:num_channels > 1`) is refused.
- The form also carries a `recording` summary: datatype, rate, `channels:1`,
  `antenna`, `array_elements` (the meta's `spatial:num_elements`), seconds,
  `freq_hz`, `format`, and `source:"kraken_doa"`.

## Recording one antenna

`rec::start_single_iq(ant, seconds, notes, &name)` starts a **full-band**
recording of that antenna for 30-60 s (`SUBMIT_MIN_S` / `SUBMIT_MAX_S`).
- **The user's settings stay untouched:** it works on a copy with mode,
  length and name set. Location is **off**, so no station, heading or track
  is recorded at all.
- **The disk check** sees one file at 2.4 MB/s, which an SD card keeps up
  with.
- **The session** keeps `M` = files (1), `ant0` = the antenna and
  `M_array` = the array's antennas (the packets carry them all):
  - `on_packet` / `on_band_block` compare the channel count with `M_array`
    and take antenna `ant0 + k`;
  - the file names, `spatial:channel_index`, the collection's stream names
    and geometry use `ant0 + k`;
  - the descriptions say "antenna 3 of 5".
- **Every other recording** has `ant0` 0 and `M_array` = `M`: unchanged.
  Checked: a full-band and a VFO-band 5-antenna recording, each file its
  own antenna by noise level.
- **The recording stays in the list** as a normal one-antenna recording. It
  plays back (`channels: 1`) and can be sent again.

**The submission's state machine** (`submit::tick_messages`, on the 1 Hz
recorder timer):
- `recording` lasts until `rec::recording_name()` changes.
- Then `rec::last_info()` decides:
  - the same name, no error and reason `"time limit"` → the upload starts;
  - anything else ("stopped" by the Recorder's own Stop, no data, a full
    disk) → `failed` with "the recording stopped early (…) - nothing was
    sent".

## Commands and state

- **Commands:** `SUBMIT_RECORD:{seconds, ant, form}`,
  `SUBMIT_FILE:{name, ant, form}`, `SUBMIT_CANCEL`, `SUBMIT_CLEAR`.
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
  - `kind`, `name`, `ant`, `seconds`, `elapsed_s`, `sent`, `total`, `bps`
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
  - what is sent ("Antenna 2 of 5 · 433.9200 MHz · 2.4 MHz", or the
    recording and its antenna);
  - the length (30 / 45 / 60 s; for a new recording only);
  - For (Decoder request / Signal ID training);
  - About the signal; Tags; Email;
  - the terms with their tick;
  - Record and send / Send.
- **Validation** happens in the dialog and again in the receiver.
- **Remembered per browser** (localStorage `kdoa.submit.*`): the email and
  the purpose.
- **Disabled** during a playback and while a submission runs.

## Tests (2026-12-02, job scratch, not in the repo)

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
