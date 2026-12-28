# Heimdall DoA Client — Native App / WebSocket API

This document is for developers building a native client (Android/iOS app,
desktop tool, script) that controls the DoA client and consumes its live
streams. **The native API is the same WebSocket the browser UI uses — there is
no separate port or protocol.** Anything the web UI can do, a native client can
do by speaking this protocol.

- **Endpoint:** `wss://<host>:8080/ws` (TLS/WSS, binary + text frames)
- **Direction:** text commands go *up*; binary stream frames + JSON status come
  *down*.
- **State model:** the backend is the single source of truth. Every
  state-changing command is echoed to *all* connected clients as
  `{"sync_cmd":"<command>"}`, so multiple clients (e.g. the browser and your
  app) stay in sync automatically.

---

## 1. TLS / certificate (pin the key or the receiver's CA)

Port 8080's certificate is signed by the receiver's own small certificate
authority (`docs/dev/https-certificate.md`): `krakensdr-ca.crt` (CN
`KrakenSDR <host> CA <date>`, `O=KrakenSDR receiver`, name-constrained to
the receiver's names) signs `server.crt` (`CN=<host>`, `O=KrakenSDR
receiver`; the file holds the server certificate followed by the CA).

- Both are made per receiver (no key is shipped), so there is no fixed pin
  to put in the app: use **trust-on-first-use (TOFU)** - accept on the first
  connect, remember, compare from then on (the SSH model).
- **Remember the server key or the CA, never the server certificate.** The
  server certificate is re-issued whenever the receiver's names / addresses
  change or it gets old (825 days, renewed 60 days before), always for the
  SAME key (`server.key` is kept). Its fingerprint therefore changes; these
  don't:
  - the **SPKI pin**: SHA-256 of the server certificate's
    SubjectPublicKeyInfo - the same across every re-issue:
    `openssl x509 -in server.crt -noout -pubkey | openssl pkey -pubin -outform DER | openssl dgst -sha256 -binary | base64`
    (the HPKP / OkHttp `CertificatePinner` "sha256/..." form);
  - or the **CA certificate**: `GET https://<host>:8080/krakensdr-ca.crt`
    (no token, `application/x-x509-ca-cert`), trusted as the only anchor
    for this receiver. It changes only when the receiver makes a new CA (a
    new host name, the narrow / wide scope switched, about every nine
    years, or by hand) - the user then installs the new one on every device
    as well, so treat a new CA like a first connect (ask the user).
  A changed SPKI with the same CA means the receiver's key was replaced
  (rare: deleted by hand); a changed SPKI and CA = treat as a different
  receiver.
  - **iOS:** add an ATS exception for the host and implement
    `URLSessionDelegate urlSession(_:didReceive:completionHandler:)`: compare
    the SPKI hash of the leaf (`SecTrustCopyCertificateChain`,
    `SecCertificateCopyKey`, `SecKeyCopyExternalRepresentation` + the SPKI
    header for the key type), or set the stored CA as the only anchor
    (`SecTrustSetAnchorCertificates` + `SecTrustSetAnchorCertificatesOnly`)
    and evaluate.
  - **Android:** OkHttp `CertificatePinner` with the `sha256/` SPKI pin, or a
    `network-security-config` / custom `X509TrustManager` whose trust anchor
    is the stored CA.
- Host name checks: the certificate names `<host>`, `<host>.local`,
  `<host>.<search domain>`, `localhost` and, in the receiver's wide scope
  only, its private LAN addresses; connecting by IP in narrow scope fails a
  normal host name check (with a pin, skip the host name check, not the pin).

---

## 2. Connection handshake

```
1. Open WSS to wss://<host>:8080/ws   (binaryType = arraybuffer)
2. AUTH      (only if a token is configured — see below)
3. SUBSCRIBE (optional — choose which streams you receive)
4. ... send commands / receive frames ...
```

### 2a. Authentication (`AUTH:`)

Auth is **optional and fail-open**: if the server has no token configured, no
authentication is required and you may skip this step entirely.

- On connect, if a token is required the server sends
  `{"auth_required":true}`.
- Send **`AUTH:<token>`** as your **first** text message (before any command).
- On success: the server subscribes you and replays current state (see §3); no
  explicit "ok" is sent — the state replay is your signal.
- On failure: the server sends `{"auth_error":"invalid token"}` and closes the
  socket with code **1008** (policy violation).

If no token is configured, sending `AUTH:<anything>` is a harmless no-op.

With a token configured: send `AUTH:` within **10 s** of connecting (the
socket is closed otherwise); at most 8 connections may be waiting to
authenticate at once (`1013` otherwise); and an IP that sends 5 wrong tokens
within 60 s is refused (`1008 too many failed attempts`) for the rest of that
window.

Every connection must address the device by an IP, `localhost`, its hostname
(`<host>`, `<host>.local`, ...) or a name in `KRAKEN_ALLOWED_HOSTS`, and a
browser connection's `Origin` must match its `Host` - otherwise the upgrade is
answered `403`.

> The token is configured server-side via the `KRAKEN_API_TOKEN` environment
> variable or an `api_token` file next to the binary. Use a long random
> alphanumeric token. It is NOT embedded in the served page (anyone who can
> reach port 8080 could read it there): the browser UI asks the user for it
> once when the server sends `auth_required` and remembers it in that
> browser's localStorage.
>
> With a token configured, `GET /recordings/<file>` also requires it, in an
> `X-Kraken-Token: <token>` request header (401 otherwise).

### 2b. Stream subscription (`SUBSCRIBE:`)

By default a client receives **all** streams. To save bandwidth (e.g. a phone
that doesn't need the spectrum at all), send:

```
SUBSCRIBE:FFT,AUDIO,DOA      # any subset; or "ALL"; or empty for control-only
```

- Selectable streams: **`FFT`**, **`AUDIO`**, **`DOA`**.
- The control channel (`sync_cmd` echoes, scanner/DoA state, `system_status`)
  is **always** delivered regardless of subscription — it's required for
  correct multi-client state sync.
- The server acks with `{"subscribed":{"fft":<bool>,"audio":<bool>,"doa":<bool>}}`.
- You may re-`SUBSCRIBE` at any time to change the set.
- A client with a WebRTC stack can take these streams over UDP instead
  (`RTC_OFFER:`; `docs/dev/webrtc.md` has the protocol). It never happens unasked.

---

## 3. State replay on (re)connect

Immediately after subscribing (on connect when fail-open, or right after a
successful `AUTH`), the server pushes the current state so your UI can
initialize:

- `{"scanner_sync":{...}}` — current scanner state.
- A series of `{"sync_cmd":"<command>"}` messages — the latest value of each
  replayed setting (topology, radius, MUSIC params, FM/DoA toggles, etc.).

Apply these the same way you'd apply a user action. Frequency/gain/channel and
averaging are *not* replayed here — they arrive continuously in the FFT frame
header (§5.1).

---

## 4. Control commands (text, sent up)

Send commands as plain UTF-8 text frames. Format is `KEY:value` (or a bare
keyword for actions). All settings exposed in the web UI are covered. Numbers
are decimal; booleans are `1`/`0` unless noted.

### Tuning / RF
| Command | Meaning |
|---|---|
| `FREQ:<MHz>` | Set center frequency (float MHz). Exits wideband mode if active. |
| `WIDEBAND_FREQ:<MHz>` | Set center frequency while staying in wideband mode. |
| `GAIN:<dB>` | Set RF gain (float dB) for the active channel. |
| `CHANNEL:<n>` | Select active channel (display + FM), `0..MAX_CHANNELS-1`. |
| `FREQ_OFFSET:<kHz>` / `FREQ_OFFSET_1:<kHz>` / `FREQ_OFFSET_2:<kHz>` | Per-decimator offset by position. |

### Demodulation / audio
| Command | Meaning |
|---|---|
| `FM:<0\|1>` | Enable/disable FM audio. |
| `DEMOD_MODE:<mode>` | Global demod mode (per-decimator form is `SET_DECIMATOR_DEMOD`). |
| `BANDWIDTH:<idx>` | Global bandwidth index (per-decimator form is `SET_DECIMATOR_BW`). |
| `AVG:<alpha>` | FFT averaging coefficient (0..1). |

### Decimators
| Command | Meaning |
|---|---|
| `ADD_DECIMATOR` | Add a decimator. |
| `REMOVE_DECIMATOR:<id>` | Remove decimator by id. |
| `SET_DECIMATOR_FREQ:<id>:<kHz>` | Set a decimator's frequency offset from the center (kHz, float). |
| `SET_DECIMATOR_BW:<id>:<idx>` | Set a decimator's bandwidth (index into `BANDWIDTH_OPTIONS`). |
| `SET_DECIMATOR_DEMOD:<id>:<mode>` | Set a decimator's demod mode. |
| `SET_FM_DECIMATOR:<id>` | Choose which decimator feeds FM audio. |
| `GET_DECIMATOR_INFO` | Query → replies `{"decimator_info":[...]}`. |

### DoA / array geometry
| Command | Meaning |
|---|---|
| `DOA:<0\|1>` | Enable/disable MUSIC DoA. |
| `DOA_DEBUG:<0\|1>` | Debug: DoA (type 3, the bearing spectrum, DOA_value.html) keeps running while heimdall's noise source is on - for testing. One flag for every client, echoed as a `sync_cmd` (also on connect); never saved, off at every start. The DoA log, web mapper and the other bearing stores keep their hold. |
| `TOPOLOGY:<UCA\|ULA\|CUSTOM>` | Array topology. |
| `RADIUS:<mm>` | UCA radius. |
| `SPACING:<mm>` | ULA element spacing. |
| `CUSTOM_POSITIONS:<...>` | Custom element positions. |
| `ELEVATION_RESOLUTION:<deg>` | Elevation scan resolution (3D arrays). |
| `MUSIC_NUM_SNAPSHOTS:<n>` / `MUSIC_SNAPSHOT_LENGTH:<n>` | Covariance snapshots / length. |
| `MUSIC_SIGNAL_SOURCES:<n>` | Expected number of signal sources (signal-subspace dim). Clamped to `0..elements-1`; `0` = automatic per-frame estimation (an eigenvalue counts as a source when ≥6 dB above the noise-eigenvalue mean AND within 12 dB of the dominant eigenvalue, with 3-frame hysteresis) (the live estimate is reported as `est_sources` in `system_status.decimator_squelch`). |
| `ULA_MODE:<FORWARD\|BACKWARD\|BOTH>` | ULA front/back truncation. Resolves the linear-array mirror ambiguity by zeroing one half-plane of the pseudospectrum (forward = within ±90° of 0°). No effect unless topology is `ULA`. Default `BOTH`. |
| `ARRAY_OFFSET:<deg>` | Array orientation offset (0–359) added to the reported bearing; rotates the pseudospectrum so it aligns with the array's physical mounting. Applies to all topologies. Default `0`. |
| `MUSIC_FB_AVERAGING:<0\|1>` | Forward-backward covariance averaging. Doubles the effective snapshot support and partially decorrelates coherent multipath. Only valid for a centro-symmetric array, so it is applied only while topology is `ULA` (inert otherwise). Default `0`. |
| `EDU_DOA:<0\|1>` | Educational mode: every VFO's MUSIC also computes Bartlett, Capon (MVDR) and MEM from the same covariance, sent as the type 3 frame's trailer (§5.4) - for comparing the methods on the page; nothing operational uses them. Saved, echoed and replayed; off by default; `system_status.edu_doa` carries the state (an older receiver has no such key). |
| `EDU_STATS:1` | Educational mode: the raw-sample statistics for the next 10 s (renew it every few seconds): ~25 times a second `{"edu_xc":{n, channels, noise, significance, ch:[{lag, peak, phase, l0, c, w0, ws, w}]}}` (each channel's cross-correlation with CH0: `c` = \|c(l)\| for l = l0 .. l0 + 64 around its peak; `w[k]` = the largest \|c\| of the `ws` lags from w0 + k ws, in thousandths, from lag 0 to the peak with a margin), 10 times a second `{"edu_hist":{n, channels, noise, ch:[{lo, mean, std, i, q}]}}` (the I / Q byte histograms: `i[k]`, `q[k]` = the count of byte `lo` + k), once a second also `{"edu_stats":{n, channels, noise, significance, ch:[{hist_i, hist_q, i, q, clip, lag, peak, phase}]}}`, to every page (`include/signal_processing/edu_stats.hpp` holds the definitions; `lag` > 0 = the channel runs behind CH0). Not saved or echoed; `EDU_STATS:0` is accepted and does nothing. |
| `EDU_SMOOTH:<0\|2..8>` | Educational mode, ULA: spatial smoothing with L-element subarrays for the educational curves and estimates (trailer bit 6); 0 = off. Saved and replayed. |
| `EDU_OFFSET:off` / `EDU_OFFSET:on=1;err=<0\|1>;bearing=<deg\|none>;sim=<0\|1>;snr=<dB>;phase=<p0>,...;gain=<g0>,...;paths=<deg>:<dB>:<phase>:<coherence>\|...` | Educational mode only: `sim=1` puts a simulated signal from `bearing` in place of the received one (`snr` per antenna, ±60 dB), with up to 4 multipath arrivals (level and phase against the direct path, coherence 0..1); then per channel the phases and heimdall's measured gains (`gain`, ±40 dB, corrected; not on a simulated signal) unless `err=0`. `bearing` is MUSIC's azimuth with the array offset (counter-clockwise; compass = 360 − azimuth), `none` = no simulated signal; every key optional. Not saved or replayed; switched off with Educational mode; the state goes to every page as `{"edu_offset":{"on","bearing","phase_deg","gain_db","errors","sim","snr","paths":[{"bearing","level","phase","coh"}]}}`. Those frames are marked like noise-source frames: the DoA log, map and web mapper skip them, and so does the 8081 page unless Debug is on. |
| `MUSIC_COVARIANCE_ALPHA:<a>` | Temporal covariance smoothing across updates: `R_avg = (1-a)*R_avg + a*R_frame`. `a` is the newest-frame weight, clamped to `0.05..1.0`; `1.0` = off (default). The average resets on retune/topology/config changes. |
| `EDGE_CLIP:<pct>` | Wideband stitch edge clip. |

### Bearing history = the DoA recording (`docs/dev/bearing-history.md`)
Every VFO's bearings kept on the receiver (`bearing_history.sqlite`) for hours
to days, always (no start / stop): the per-second history the Bearings panel
draws, and the DoA rows of the legacy recording formats (the `DOA_value.html`
row) at the row interval, exportable for any span. Times are the receiver's
epoch seconds, bearings compass degrees (clockwise from north; the array frame
in compass sense when the station has no heading). A receiver without the
bearing history sends no `brg_hist` status and answers none of these: treat its
absence as "not available".

| Command | Meaning |
|---|---|
| `BRG_HIST:<0\|1>` | Since 2026-12-21 the recording is always on in coherent mode (status `"always":true`): `1` changes nothing, `0` is refused ("DoA recording is always on"). An older receiver: record on / off (default 1, persisted). |
| `BRG_HIST_MB:<MB>` | Size limit of the store, 20-100000 (default 500, persisted): past it the oldest data, in recording order (not by timestamp), moves into the archives (protocol 3, below; with archives off it is deleted); never the last 600 seconds recorded (the store can exceed the limit by what those add), whatever the wall clock does. A lowered limit that deletes (archives off) does so 10 min after the last change. |
| `LOG_INTERVAL:<s>` | The period of the stored DoA rows' time mode, 0.1-3600 s (default 1, persisted; a value outside is clamped into it, a saved value below 0.1 loads as 0.1). Since 2026-12-17 a row is a DATA POINT: one window of the VFO's recording gate - by distance (`LOG_GATE:distance`, the default, while the station has a GPS course or a compass) or by time (`LOG_GATE:time`, and always at a static location, with a typed heading or with no position). Before: one row per VFO and interval, 0.001-60 s (a receiver without `brg_hist.gate`). (The per-second history is not affected.) |
| `LOG_GATE:<distance\|time>` | What makes a data point (default `distance`, persisted; anything else is refused - not saved, not echoed). The mode in use is `brg_hist.gate.eff`. |
| `LOG_GATE_M:<m>` | By distance: a point every `m` metres driven, 5-1000, or `0` = automatic (15-60 m from the distance to the estimated transmitter, about 52 m before there is one). Default 0, persisted; anything else is refused. |
| `BRG_HIST_EXPORT:<t0>:<t1>:<track\|-1>:<csv\|sqlite>:<name>` | Write the stored rows of `[t0, t1)` (epoch s, decimals allowed) of one track (`vfos[].track` of the status) or of every VFO (`-1`) into `doa_recordings/<name>` in a legacy format (below). A new file only (an existing name is refused), one export at a time; progress and the result in the status' `export`, the recordings list (`log_list`) is sent again when it is there. |
| `BRG_HIST_EXPORT:<t0>:<t1>:<track\|-1\|L<vfo>>:zip:<name>` | (2026-12-21; a receiver whose `brg_hist.rec` has `"xzip":1`) The span as ONE zip in the layout of a saved recording (`BRG_REC_SAVE`): `bearings.sqlite` (the SQLite export's rows of the same span and VFO), `audio/track<T>_....opus` (the audio of the chosen track, or of every track, in the span) and `manifest.json` with `"kind":"export"`, `"track"`, `"vfo"` (-1: all), `"id":0`. `.zip` is added to the name; an empty name is `bearings_<t0 UTC>.zip`. One job at a time with an export and a Save as one file (each refuses the other); progress and the result in the status' `export` (`fmt` `"zip"`, `pct` the job's, `rows` the bearings' rows); a span with nothing stored is refused ("nothing recorded in this span"). An older receiver refuses `zip` ("format must be csv or sqlite") and writes nothing. |
| `BRG_HIST_EXPORT_CANCEL` | Stop the running file export, a zip one too (its partial file is removed; `export.state` = `cancelled`). |
| `BRG_HIST_DELETE:<vfo\|-1\|T<track>>` | Delete the history of the VFO's frequency (-1: everything; `T<track>`: that track's - a frequency of `BRG_HIST_TRACKS`, refused when it does not exist), its rows too, in the archives as well. Refused during a playback. |
| `GET_BRG_HIST` | The `brg_hist` status now. |
| `BRG_HIST_SEL:...` | Ignored (a command of the first bearing-history pages, before 2026-11-22; such a page still sends it). |

`GET /bearing_history/export?t0=<s>&t1=<s>&track=<id|-1>&fmt=<csv|sqlite>` with
the request header **`X-Kraken-Export: 1`** (behind the same Host / Origin
checks as every route; with a token configured it also needs `X-Kraken-Token`,
as `/recordings/`): the same rows as a download - what the page's map replay
loads. The custom header keeps other sites from starting exports (they cannot
send it without a CORS preflight, which this server never grants). `200` + the file (`Content-Disposition:
attachment; filename="bearings_<t0>-<t1>[_track<id>].<csv|sqlite>"`, headers
`X-Kraken-Rows` = rows, `X-Kraken-First` = the first row's epoch s); `400` a bad
parameter; `401` no / a wrong token; `403` no `X-Kraken-Export: 1`; `404` no
rows in the span; `500` a read / write error; `410` the span
lies wholly before what the size limit deleted (`trimmed` in the status); `413`
more than 400,000 rows (pick a shorter span or one track); `503` busy (one
prepared at a time, 4 waiting; a request whose client went away ends at once and frees its place) / stopping; `507` not enough disk for the temporary
file. The body of an error is its reason as text. It is written to a temporary
file first: the answer starts when the file is complete (~0.1 s per 1000
rows on x86).

Optional `&max=<rows>` (1000 - 400,000; else `400`): when the span holds more
rows than that, k = ceil(rows / max) and of each k consecutive rows of one VFO
and frequency the one with the highest confidence is sent (each track thinned
alike, also with `track=-1`; time order kept; about `max` rows, at most one
more per track), and the answer carries `X-Kraken-Every: k` (1 = every row;
also sent without `max`). With `max` the span may hold at most 2,000,000 rows
(they are all read; else `413`). The page's replay asks for at most 120,000.
Closing the request stops the export.

Optional `&id=<handle>` (2026-12-20; the status' `brg_hist.ids.heat` = 1): one
ID's seconds only - `I<track>.<hex>` (on that frequency) or `X<plugin>.<hex>`
(on every frequency), the handles of `BRG_HIST_AT`; `track` is then not read,
`&spans=` and `&max=` work as above (`max`: of each k consecutive seconds the
most confident), with `&arch=` or a malformed handle `400`, none of its seconds
in the span `404`, a span over `span_max` or more than 2,000,000 of its points
`413`. Each second is a data point row (`row_flags` as above): its own DoA lobe
(a second recorded without one: its bearing as a one-degree lobe) blurred by
the heat map's bearing sigma of that second's heading - hypot(2, static or
typed 1 | compass 4 | GPS course 5.5) - at its heading; `freq_hz` the frequency
of most of its seconds on every row, `decimator_id` 0, `power_db` 0. The answer
carries `X-Kraken-Id: <the handle>`. A receiver before ignores `&id=` and
sends the whole frequency's rows without that header: a client checks the
header before taking the rows as the ID's.

The legacy formats (the KrakenSDR Android app's; `docs/dev/log-replay.md`):
CSV = one `DOA_value.html` line per row, SQLite = `entries` + `meta`
(`format_version` 1, `app` kraken_doa_v2). Rows in time order, every VFO's
interleaved (SQLite `decimator_id` = the VFO). A data point (rows since
2026-12-17) carries its facts: CSV field 14 is `P<flags>` (decimal; a frame's
row from before keeps `R`), SQLite `entries.row_flags` (NULL for a frame's row):
bit 1 a data point, bit 2 a bearing of the heat map (off: no usable heading,
or a stretch a stop / a turn / a Reset / a settings change ended), bits 3-5 the
heading's source (1 GPS course, 2 compass, 3 static, 4 typed), bit 6 by time,
bits 8-17 the frames in its lobe, 18-27 all its frames, bit 0 compass. A data
point with no frame in its lobe (bits 8-17 = 0) has no usable heading: its
heading fields are 0 (not north) and its spectrum / bearing are in the array
frame - read the flags before the heading; its kind bits then name the
station's heading source, not a usable heading. How the
Android app takes `P<n>` / `row_flags` is not known (not tested). Spans from before 2026-11-22's
store format (the bearing history before it kept the DoA rows: the status'
`since`) are rebuilt from the per-second history: one row per second with
frames, the spectrum from the second's mean lobe (its dynamic range ~27 dB),
power `-100` / `power_db` 0, VFO 0, the antenna type and station ID of the
export's time. On Windows the CSV's lines end in CR LF (the file is written in
text mode, as the old logger's was); elsewhere they are `DOA_value.html`'s
bytes.

The legacy DoA Recording commands (an older page's DoA Recording box, or
automation) still work on top of it: `LOG_FORMAT:<csv|sqlite>` (persisted),
`LOG_FILE:<name>` (a name in `doa_recordings/`), `LOG_START` (makes sure
`BRG_HIST` is on; from then on every stored row also goes into the file - an
existing file is added to, CSV is never written into an SQLite file; refused
when the store cannot record or a file export writes that name; it never waits:
`LOG_STOP` / `LOG_FILE:` / `LOG_START` in a row rotate files back to back),
`LOG_STOP` (the rows up to now are written, the file closed - within a second),
`LOG_LIST` (`{"log_list":{dir, files:[{name, size, mtime}]}}`),
`LOG_DELETE:<name>` (not a file a session or a file export writes).
`system_status.recording` = `{running, format, file, bytes, entries,
interval_ms, error}` as before (`bytes` / `entries` of the session's file;
`running` stays true until the file is complete after `LOG_STOP`; `error` = a
write / sync / close error of the file or the store's write error, or "N rows
dropped: the file can't keep up (its medium is too slow)").

Per connection (answered to that connection only, not through the settings sync):

| Command | Answer |
|---|---|
| `BRG_HIST_Q:<req>:<vfo>:<t0>:<t1>:<rows>` | Binary type `12` sub `1` (10 and 11 are sweep mode's): the time x bearing histogram of `[t0, t1)`, `rows` (1-2000) time bins x 360 bearing bins. |
| `BRG_HIST_AT:<req>:<vfo>:<t0>:<t1>:<bearing\|-1>` | `{"brg_hist_at":{req, vfo, track, found, t, mhz, nf, conf, peak, north, static, hdg_ok, hdg, lat, lon, snr, lobe}}`: the stored second in `[t0, t1]` whose lobe is strongest at the bearing (-1: the one nearest the middle); `lobe` = base64 of 360 u8 (north frame, 1 deg bins, linear min..max). |
| `BRG_HIST_LIVE:<vfo\|-1>` | Binary type `12` sub `2`, one per MUSIC frame of that VFO (first the last <= 600 kept), until `-1`. |
| `BRG_HIST_TRACKS:<req>` | `{"brg_hist_tracks":{req, ver, ready, tracks:[{track, mhz, first, last, vfo}]}}`: every frequency with a stored history (store or archives; talkers' tracks not listed), by frequency then track; `vfo` = the VFO on it now, -1 none (an "earlier frequency"); `ver` = the status' `tracks_ver` it belongs to; `ready` false (and `tracks` empty) until the receiver has read its store once after a start. Ask again when the status' `tracks_ver` differs from the `ver` held, while the list is needed (the web page: at most once per 3 s while it moves). A track number belongs to one store: keep its `mhz` with it. |

Earlier frequencies (2026-12-04; a receiver with `brg_hist.tracks_ver` has
them): in `BRG_HIST_Q` and `BRG_HIST_AT` the `<vfo>` may be `T<track>` (a
track of `BRG_HIST_TRACKS`, digits only after the T): the history of that
frequency whatever VFO is or was on it. The answers then carry `vfo` -1 and
that `track` (`brg_hist_at` names its `track` always now). A receiver
without them drops such a question (no answer) and refuses
`BRG_HIST_DELETE:T<track>` as malformed (this receiver refuses any `T` form but 1-19 digits that fit an int64 the same way). Questions by track share one place
in the per-connection queue (one waiting `BRG_HIST_Q` and one `BRG_HIST_AT`
by track, beside one per VFO).

IDs in the history (2026-12-05; a receiver whose `brg_hist` status has
`ids` = `{v:1, on, span_max:604800, dropped}` has them - later keys: `across`, `lobe`, `lobes_lost`, `heat` (the export route's `&id=`, 2026-12-20); full contract:
`docs/dev/bearing-history.md`, "IDs in the history"): every ID a decoder
names (a P25 unit, an aircraft's ICAO address ...; transmission and packet
talkers, not spatial / unnamed / volatile ones) gets a bearing per second on
its frequency's track. An ID's handle is `I<track>.<the ID text's UTF-8 as
lowercase hex>`. `<subject>` = a VFO number or `T<track>`; frames as below
(0 as recorded .. 4 fixed). Bounds: `BRG_HIST_IDT` and an ID's own
`BRG_HIST_Q` at most `span_max` s; an ID's `BRG_HIST_AT` and the moment's IDs
(`BRG_HIST_AT ...:1`) at most 3600 s (longer: refused with
`{"brg_hist_ids_err":{req, q, err}}`); `BRG_HIST_IDQ` over `span_max` (or
`0:0`) is not refused: it answers from the directory (`mode` "dir"). Every
question reads at most 64 MiB of the recording (an ID traces answer whose
IDs are picked may read the same part twice: at most 128 MiB), newest first;
where the next part would pass that, its answer is cut and says so (`cut` /
`ids_cut` true, binary flag 16). A cut answer is the NEWEST part of the span,
whole, and nothing older: rows from row 0 (the newest) up to where reading
stopped are as uncut, that row partly, older rows empty; a list's `l` / `brg`
and the moment's IDs are each ID's latest point (counts: the part read; an ID
heard only before it is missing); an ID's moment is the point nearest the
bearing among the part read. Never an ID without points. Malformed
questions (a space, a sign, trailing text in a number field) get no answer.
A bearing is never 0 for "none": results that cancel give no point / null /
0xFFFF.

| Command | Meaning |
|---|---|
| `BRG_HIST_IDS:<0\|1>` | Record IDs (default 1, persisted); 0 keeps what is stored readable. |
| `BRG_HIST_IDQ:<req>:<subject>:<t0>:<t1>:<max 1-500>:<frame>[:<hex filter>]` | `{"brg_hist_ids":{req, vfo, track, t0, t1, frame, mode, total, n, arch, ok, cut, ids:[{h, id, label, plugin, packet, first, last, recorded, pts, f, l, brg, conf}], ms}}`. `mode` "span": the IDs with points in `[t0, t1)`, most points first; `pts` / `f` / `l` = points / first / last second in the span, `brg` / `conf` its latest point there; `first` / `last` / `recorded` the whole recording's (the directory). `0:0` or a span over `span_max`: `mode` "dir", the directory: `pts` / `f` / `l` the whole recording's (= `recorded` / `first` / `last`), `brg` and `conf` null. The filter: text as hex, ID or label containing it. |
| `BRG_HIST_IDT:<req>:<subject>:<t0>:<t1>:<rows 1-2000>:<frame>:<max 1-64>[:<h1>,<h2>..]` | Binary type `12` sub `3` (5.5): per ID and row (the `BRG_HIST_Q` grid, ends included) the circular mean of its points' bearings in the frame (each by its own second's heading) and its points; those handles, else the IDs with most points. |
| `BRG_HIST_Q:<req>:I<track>.<hex>:<t0>:<t1>:<rows>[:<frame>]` | One ID's own history: type `12` sub `1` as a track's (vfo -1); trailer flag 16 = cut by the read limit. |
| `BRG_HIST_AT:<req>:I<track>.<hex>:<t0>:<t1>:<b>[:<frame>]` | `{"brg_hist_at":{req, vfo:-1, track, id, tid, found, t, brg, rec, conf, n, north, static, hdg_ok, hdg, lat, lon, arch, hdgs, cut}}`: the ID's point nearest the bearing (b < 0: the middle); `lat` / `lon` the station's position that second (deg, as a VFO's moment; null: not known). |
| `BRG_HIST_AT:<req>:<subject>:<t0>:<t1>:<b>:<frame>:1` | As without `:1`, plus `ids:[{h, id, label, plugin, packet, t, brg, conf, n}]`, `ids_total`, `ids_ok`, `ids_cut`: the IDs with a point in `[t0, t1]` (<= 200, newest first). |

An ID's lobe (2026-12-20; the status' `brg_hist.ids.lobe` = 1): a found
`BRG_HIST_AT` of an `I` / `X` handle, and each `I` / `X` entry of
`BRG_HIST_ATS`, also carries `lobe` - base64 of 360 u8, as a VFO moment's
(1 deg bins, linear min..max, in the frame of `north` / `hdg`): the mean of
that second's DoA spectra of the ID's own packets. No `lobe` key: none kept
(an older receiver or recording, or `brg_hist.ids.lobes_lost` counted it) -
draw the bearing line. Trace answers (`BRG_HIST_Q`, `BRG_HIST_IDT`) never
carry lobes.

`BRG_HIST_DELETE` deletes a track's / VFO's / every ID with its rows (no
per-ID delete). An older receiver gives no answer to `BRG_HIST_IDQ`,
`BRG_HIST_IDT` and the `I...` forms and answers `BRG_HIST_AT ...:1` as
without it.

An ID on every frequency, jumping to activity (2026-12-06; the status'
`brg_hist.ids.across` = 1 has the X handle and `BRG_HIST_IDW`, `brg_hist.nav`
= 1 has `BRG_HIST_NEXT` / `BRG_HIST_ACT`; full contract:
`docs/dev/bearing-history.md`, "An ID on every frequency, jumping to
activity"). One ID across frequencies = the same ID text AND plugin (a P25
unit on every voice channel it was granted). Its handle
`X<plugin>.<the ID text's UTF-8 as lowercase hex>` (`X.<hex>` = no plugin)
is a subject wherever an `I` handle is, over at most 64 of its tracks (those
whose directory entry's first..last meets the span - by the newest `last`,
forwards NEXT by the oldest `first` - and among tracks alike those with the
most points; more: `cut_cap` / flag 4 or 64) with the same bounds and the
read limit over all of them together; it reads only the points its plugin
reported. Limits: the directory keeps ONE plugin per text and track - the
latest - so a text heard on one frequency under two decoders in turn is
listed (IDW) and found (X) under the later one only; and the filter works
per ID per MINUTE (a minute's piece keeps the latest non-empty plugin
reported in it): a text under two decoders within one minute counts that
minute under the later one, and points reported with no plugin count under
the decoder that named itself in the same minute, in a minute of their own
under none. The `I` handle of that track is the text under any plugin. "Heard": an ID / X - a second with a point of it (a
second on two tracks once); a VFO / track - a second with a MUSIC frame
(`nf` > 0, `BRG_HIST_Q`'s heard row). A VFO number 16 or more: refused
(`brg_hist_ids_err`, "no such VFO: .."). Times beyond 2^53 (every
`BRG_HIST_*` form): malformed, no answer. The questions wait in a queue per
page: a newer question of the same kind and slot (the VFO; every `T<track>`
one slot; every `I` / `X` handle and `BRG_HIST_IDW` another) replaces a
waiting one - a replaced question gets no answer.

| Command | Meaning |
|---|---|
| `BRG_HIST_IDW:<req>:<plugin [a-z0-9_]*>:<hex>` | `{"brg_hist_idw":{req, id, plugin, total, n, tracks:[{track, mhz, vfo, h, label, packet, first, last, recorded}], ms}}`: every track the ID (text + plugin) was heard on - the directory, the whole recording; newest `last` first, at most 64 (`n`; `total` all); `vfo` the VFO on it now (-1 none); `h` its `I` handle. |
| `BRG_HIST_Q:<req>:X<plugin>.<hex>:<t0>:<t1>:<rows>[:<frame>]` | As an `I` handle's, every track's points together (a second on two tracks: both points); header vfo -1, track 0; `RHT3` trailer flag 64 = more than 64 tracks. |
| `BRG_HIST_AT:<req>:X<plugin>.<hex>:<t0>:<t1>:<b>[:<frame>]` | As an `I` handle's; `id` = the X handle, `track` / `mhz` those of the point found (none: `track` 0, `mhz` null), `plugin`, `cut_cap`. |
| `BRG_HIST_IDT:<req>:X<plugin>.<hex>:<t0>:<t1>:<rows>:<frame>:<max 1-64>` | Sub `3`, an entry per TRACK: the handle `I<track>.<hex>`, then the frequency in Hz as text ("460125000"); newest heard first; `total` the tracks with a point in the span; header vfo -1, track 0. |
| `BRG_HIST_NEXT:<req>:<subject>:<t>:<-1\|1>:<gap 1-86400>` | `{"brg_hist_next":{req, vfo, track, h, t, dir, gap, found, t0, t1, n, to, arch, ok, cut, ms}}` (+ `cut_cap` for X): the nearest run of heard seconds before (-1) / after (1) `t` (epoch s; a fraction floored), extended while neighbours are <= `gap` s apart; `t0` / `t1` its first / last second, `n` its heard seconds. `to` (2026-12-07): the second the search reached - dir -1: [`to`, `t`) searched, 1: (`t`, `to`]; `found` true: the run's far end; `cut` + `found` false: where to ask again from (never `t`); neither: the recording's edge. `cut`: the read limit reached (6 MiB counted, each thing read charged by its measured time - ~80-125 ms here at worst, except an X handle over many busy archived frequencies - about frequencies x IDs a minute > 6,400 -, whose first block of every frequency is read past the limit: 214-286 ms a step at 64 x 300; a step always gets past its first minute) - `found` false = nothing heard back to (forwards: up to) `to`: ask again from `to`; `found` true = the run as far as read (`t0` / `t1` heard seconds, `n` the heard seconds between them): ask again from `to` - an answer whose run reaches within `gap` of the far end continues it (add `n`, nothing twice), one with nothing within `gap` of it ends it. Asking again with `t` = `to` while `cut` finds exactly what one unbounded search finds. `ok` false: a file the search reached could not be read, or a heard minute it read has none of its seconds (a damaged store). |
| `BRG_HIST_ACT:<req>:<subject>:<t0>:<t1>:<rows 1-2000>` | Binary type `12` sub `4`: heard seconds per row on the `BRG_HIST_Q` grid (row 0 the newest); `0:0` = the whole recording (whole minutes). |

Sub `4` (after `BRG_HIST_ACT`), 64-byte header: `type` 12, `sub` 4, `req`
uint32, `vfo` int32 (-1 none), `track` int64 (0 for X), `t0` f64, `t1` f64,
`rows` uint32, `flags` uint32 (1 archives, 2 something the answer needed
unreadable, 8 per-minute rows - a minute in the row of its middle (where
`BRG_HIST_Q` puts each point in its own second's row), 16 cut by the read
limit, 64 more than 64 tracks; 32 is no longer sent), `c0` f64, `c1` f64
(the part of the span the counts cover: older rows unknown); then `rows`
uint16 (saturating). Rows under a minute count every heard second in its
own row, as `BRG_HIST_Q`'s heard rows - except a second whose middle lies
exactly on a row edge, which the two may put a row apart (ACT computes rows
in integers, Q in floating point; never when a row is a whole number of
seconds). A VFO / track: from its seconds, within 10 MiB counted (NEXT's
charges, ~150 ms here) - beyond, cut, flag 16; 33 h x 2000 is whole except
for a signal archived heard most, but not all, seconds of every minute
(from roughly 55 % duty with noisy bearings: 40 s of 60 cut at ~82 %, 58 s
of 60 at ~57 %, the newest ~19 h). A VFO / track also counts the
open minute's stored seconds (as `BRG_HIST_NEXT` finds them); `0:0` holds a
file not readable now (its days uncovered, flag 2). An ID / X at most the
newest `span_max`. An older receiver answers none of these.

Lanes by decimator, a moments window (2026-12-15; the status' `brg_hist.lanes`
= 1 has `BRG_HIST_LANES` and the `L<vfo>` subject - it appears once an older
store's rebuild has finished -, `brg_hist.play` = 1 has `BRG_HIST_ATS` and
`pos`; full contract: `docs/dev/bearing-history.md`, "Lanes by decimator, a
moments window"). The store keeps which decimator recorded which frequency
when (runs, kept with the recording; a store from before is rebuilt from its
rows, what stays unknown is the `earlier` lane). `L<vfo>` (0-15) is a subject
of `BRG_HIST_Q` / `_AT` / `_NEXT` / `_ACT` / `_IDQ` (span mode only) / `_IDT`
and of the export (`track=L<vfo>`, that decimator's DoA rows): the decimator
across its retunes. Binary answers carry vfo -1 / track 0; JSON ones `"vfo":-1,
"h":"L<v>"` with the track of the second found. Plain `<vfo>` is unchanged.
A lane's `BRG_HIST_Q` and `BRG_HIST_AT` are read newest first within a read
limit: Q's trailer flag 16 = cut; after the trailer a lane's Q carries
`uint32 0x31464C52` ("RLF1") + `float64 from` (epoch s, where reading stopped;
t0 when not cut): rows newer than `from` whole, the row holding it partial,
older rows empty - draw them as unknown. AT carries `cut` and `ok`. A span whose
lanes are not known (an older store's rebuild could not read an archive
there, retried later; or the rebuild has not reached it yet) is `--` in
every lane of `BRG_HIST_LANES` (the `earlier` lane present, maybe without
blocks), flag 2 / `ok` false in the `L` forms. `BRG_HIST_AT` of `I` / `X`
also carries `ok` (false: the points' archive could not be read).

| Command | Answer |
|---|---|
| `BRG_HIST_LANES:<req>:<t0>:<t1>:<cols 16-2000>` | `{"brg_hist_lanes":{req, t0, t1, cols, from, lanes:[{vfo, now, track?, mhz?, blocks:[{t0, t1, track, mhz[, k]}], act, aud?}], earlier?:{blocks, act, aud?}, blocks, cut, ok, ms}}`: per decimator (those existing now first) the blocks of time it fed one frequency (`t1` exclusive; neighbouring blocks narrower than a column merged: `track` 0, `mhz` null, `k` how many; at most 4000 over all lanes, the newest kept, `from` = where the answer is complete), `act` / `aud` = per column (oldest first, `[t0 + i*w, t0 + (i+1)*w)`) the share of its seconds heard / with stored audio, 2 hex digits (`ff` all), `--` = not known (before `from`, a part that could not be read, lanes not known - `ok` false; `aud` also `--` where `act` is, and where the audio store could not be read). Blocks of one lane never overlap (where runs overlap by 10 s or more, only the overlap is a block with `track` 0, `mhz` null, `k` 2; a shorter overlap - a live retune - starts the newer block where the older ends). `track` / `mhz` only while the decimator records now. `aud` absent when there is no audio store; all `--` when an audio store exists and could not be opened (the recording on or off); a newer LANES question of the page supersedes one still waiting for its audio columns (that one gets no answer). Over 400 days: `brg_hist_ids_err`. |
| `BRG_HIST_ATS:<req>:<subject>:<t0>:<t1>[:<frame>]` | `{"brg_hist_ats":{req, h, t0, t1, at:[...], n, cut, ok, ms}}`: at most 120 s (else `brg_hist_ids_err`); `at` = for every stored second with a lobe (VFO / T / L) or a point (I / X), oldest first, exactly what `BRG_HIST_AT` answers for that second with bearing -1, without `req`. |

Every found moment answer (`BRG_HIST_AT` of a VFO / T / L / I / X, `BRG_HIST_ATS`)
also carries `"pos":{"lat","lon"}` (the station's place then) or null. An
older receiver answers none of these and has no `lanes` / `play` key.

A segmented time axis, heard runs, the lanes' bearings (2026-12-15; the
status' `brg_hist.axis` = 1 has all three; full contract:
`docs/dev/bearing-history.md`, "A segmented time axis, heard runs, the
lanes' bearings"). A segment list `S<a>_<b>_<n>,<a>_<b>_<n>,...` (1-256
segments `[a, b)` of integer epoch seconds, in order, not overlapping, `n`
1-4 digits) replaces `<t0>`, and `S` replaces `<t1>`, in `BRG_HIST_Q`,
`BRG_HIST_IDT` and `BRG_HIST_LANES`; the rows / cols field is the sum of the
`n` (at most 2000). Each segment is answered as the uniform question of
`[a, b)` with `n` rows (a segment with more rows than seconds repeats each
second's row), the segments read newest first within one read bound
(a segment past it: not answered).

| Command | Answer |
|---|---|
| `BRG_HIST_RUNS:<req>:<subject>:<t0>:<t1>:<gap 1-86400>:<max 1-400>` | `{"brg_hist_runs":{req, h, vfo, track, t0, t1, gap, gap_used, res, n, total, runs:[[a, b, n]], unk:[[a, b]], ok, cut[, cut_cap], arch, ms}}`: the heard runs (oldest first; `b` the last heard second + 1; `n` heard seconds), joined across the shortest silences when more than `max` (`gap_used`); `res` 1 = to the second, 60 = whole minutes (a long, partly heard span); `unk` = not known (never silence). At most 400 days, else `brg_hist_ids_err`. |
| `BRG_HIST_Q:<req>:<subject>:S<segments>:S:<rows>[:<frame>]`, `BRG_HIST_IDT:<req>:<subject>:S<segments>:S:<rows>:<frame>:<max>[:<handles>]` | Binary type `12` sub `5`: `uint32` 12, 5, req, form (1 Q, 3 IDT), segments, rows, flags (1 = a segment not answered), 0; per segment (oldest first) `float64 a, float64 b, uint32 n, uint32 len` + `len` bytes: the uniform answer (sub 1 / sub 3) of that segment, each normalised on its own; `len` 0 = not answered (not known: the read bound, or the answer's 2 MiB bound - the whole container is at most 2,097,152 bytes, the newest segments first). Hull: I / X at most 7 days (else `brg_hist_ids_err`); a VFO / track / lane Q over 400 days, or `L16` and up, gets no answer, as the uniform form. |
| `BRG_HIST_LANES:<req>:S<segments>:S:<cols>[:P<frame>[.<vfo>]]` | As the uniform answer with `t0` / `t1` the hull, `seg:[[a, b, n, from]]`, the blocks time-based over the hull, `act` / `aud` (/ `pk`) the segments' columns concatenated. |
| `BRG_AUD_ENV:<req>:<track \| L<vfo>>:S<a_ms>_<b_ms>_<n>,...:S:<cols>` (status `brg_hist.audio.env` 2) | The envelope (`docs/dev/bearing-audio.md`, section 4) per segment - times in MILLISECONDS, as its uniform form (`BRG_AUD_ENV:<req>:<track \| L<vfo>>:<t0_ms>:<t1_ms>:<cols 1-2000>`, status `env` 1): `{"brg_aud_env":{req, h, seg:[[a, b, n]], cols, res:[per segment], final, lvl (the segments' columns joined), avg (env 3), pk (env 3), sok:[per segment], ok, ms}}`. `lvl`: per column 2 characters - `--` not known, `00` no audio, `01` recorded without a level, `02`-`ff` the column's PEAK (2 + 253 x (dBFS + 60) / 60). `avg` (status `env` 3): the same length and coding, the column's MEAN level - the power mean (RMS) of its 20 ms packets' RMS levels (linear, back to a code); audio recorded before the receiver kept the RMS (2026-12-16): the mean of its packets' peak amplitudes; `--` also where the mean is not known yet (`ok` false: ask again). `pk`: `[[first, last], ...]` the column runs (indices, inclusive) whose `avg` is made from peaks only. |
| `BRG_AUD_ENV:<req>:M<lane>.<lane>...:<t0_ms>:<t1_ms>:<cols>` or `...:M<lane>...:S<a_ms>_<b_ms>_<n>,...:S:<cols>` (status `brg_hist.audio.env` 4) | Several lanes' envelopes in one question (2026-12-17): a lane is a VFO id 0-15 or `E` (the Earlier lane), 1-17 of them, dot-separated, none twice. Each lane answered as its one-lane question (`L<vfo>` / `E`): `{"brg_aud_env":{req, h, (seg,) cols, res, final, "lanes":[{"l":"L<vfo>"\|"E", lvl, avg, pk(, sok), ok}], ok, ms}}`. A receiver below `env` 4 gives no answer. |
| `BRG_HIST_LANES:<req>:<t0>:<t1>:<cols>:P<frame>[.<vfo>]` | The uniform answer plus `pkf` (`pkl`) and `pk` - in every lane and `earlier` without `.<vfo>`; with `.<vfo>` in that lane only (not `earlier`): 3 hex digits a column = the dominant bearing in whole degrees (the peak bin of the lane's `BRG_HIST_Q` row in that frame), `---` = nothing heard / not known. The lanes' bearings are read within ONE bound for the question (a lane's own Q's), shared by the lanes in order: past it a lane's oldest columns are `---` and `cut` is true. |


**Protocol 3 (`brg_hist.v` = 3, 2026-11-25): archives and the bearing frames.**
The full contract with examples is `docs/dev/bearing-history.md`, "Protocol 3".
When the store reaches `BRG_HIST_MB` its oldest data moves into compressed
archive files (`bearing_archive/<UTC day>.bha`, one per day of data, in
recording order) instead of being deleted; the archives have their own limits,
past which the oldest archive files are deleted. Spans, histograms and lobe
queries read through the archives. Bearings can be asked for in a frame:
relative (the array's front) or from north by a named heading.

| Command | Meaning |
|---|---|
| `BRG_ARCH_MB:<MB>` | Archive size limit, 0 (archives off: the oldest data is deleted, as before) or 20-1000000; default 1000, persisted. A lowered limit deletes 10 min after the last limit change. |
| `BRG_ARCH_DAYS:<n>` | Keep the archives of the newest n days recorded, 0 (no day limit, default) or 1-36500, persisted. |
| `BRG_TOTAL_MB:<MB>` | (2026-12-28) By size: ONE limit for the bearings, their archives, the audio and the spectrum, 100-1000000 (default 1000, persisted); past it the oldest of all goes. A lowered limit deletes 10 min after the change. Then `BRG_HIST_MB` only says when the store's oldest is archived (at most half the total), and `BRG_ARCH_MB`, `BRG_AUD_MB`, `BRG_SPEC_MB` are saved but act no more. In the status: `brg_hist.total` `{mb, live}`; without it: an older receiver, the separate limits. |
| `BRG_KEEP_H:<h>` | (2026-12-21) The limits by time: keep the last h hours recorded (1-876000), bearings (store and archives) and audio; older goes, oldest first. 0 = by size (default: the MB limits). Persisted; a change that deletes more waits 10 min. |
| `BRG_ARCH_LIST` | `{"brg_arch":{ver, dir, files:[{name, day, seq, t0, t1, bytes, rows, secs, raw, tracks:[{track, mhz, tid, rows, secs}], open, ours, ok, err, damaged, store, dayref, part, parts}], days:[{ref, store, day, ours, open, parts, files, t0, t1, bytes, rows, secs, raw}]}}` to every page (a day = one store's files of one day label, often several parts: `dayref` = `<day>@<store>`); the archive folder is rescanned first (a file restored, removed or replaced by hand is listed as it is now), `ver` changes only when the list does. |
| `BRG_ARCH_DELETE:<name>` | Delete one archive file; `<day>@<store>`: every part of that day, all or nothing (refused with the reason). |
| `BRG_ARCH_EXPORT:<name>:<csv\|sqlite>[:<file>]` | One archive's rows as a legacy file in `doa_recordings/` (progress in `brg_hist.export`); `<day>@<store>`: a whole day, its parts read together. |

Status additions: `brg_hist.v` (3), `brg_hist.arch` = `{mb, days, bytes,
files, oldest, newest, ver, busy, pct, grace, err, last:{id, cmd, ok, msg}}`
(`last` carries the answer or refusal of the newest `BRG_ARCH_*` command),
`brg_hist.hdg` = `{used, gps, gps_ok, compass, fixed}` (the headings now);
`brg_hist.trimmed` now means nothing before it is stored anywhere (store or
archives); 2026-12-21: `brg_hist.keep_h` (0 = by size), `rate` (bytes the
bearings write an hour, over the last hour or since the start; -1 measuring),
`rate_s` (its window, s), `rec_s` (seconds recorded in the store), `free`
(free disk bytes), with `keep_h` > 0 `keep` = `{s, cut, short}` (the seconds
kept, the first kept, `short` true when the disk cut them below `keep_h`; `s`
-1 until known), `arch.rec_s` (seconds recorded in the archives), and
`audio.rate_h` / `rate_hs` (the audio's bytes an hour over the last hour),
`audio.by_time`, `audio.keep_cut` (audio ending before it goes), `audio.disk_s`
(when the disk last deleted audio early); `brg_hist.arch.err` is a text to show as it is (e.g. "the disk is
nearly full: the oldest recording is deleted, not archived", "cannot write
the archive (...): the oldest recording is deleted, not archived"). Routes:
`GET /bearing_archive/<name>` (a consistent copy of the archive file, made
between two rotation steps; 503 when busy, 507 without room for the copy;
token as `/recordings/`), and `/bearing_history/export` takes `&arch=<name>`
(only that archive's rows; `&arch=<day>@<store>`: a whole day of one store, every part, rows once in recording order) and `&spans=<a>-<b>,...` (<= 64 timeframes: only
the rows inside them). `BRG_HIST_Q` and `BRG_HIST_AT` take an optional last
field `<frame>`: 0 as recorded (default), 1 relative, 2 GPS course (true
north), 3 compass (magnetic north, as the device reports it - no declination
is applied), 4 the static location's fixed heading. The binary answers gain a
trailer (5.5); `brg_hist_at` gains `arch` and `hdgs`. One `BRG_HIST_Q` and one
`BRG_HIST_AT` per connection and VFO wait at a time: a newer one replaces one
still waiting, which gets no answer - send the next when the last is answered.

### Bearing audio (`docs/dev/bearing-audio.md`)
Optional audio of each recorded VFO, stored beside the bearing history and
stamped on the receiver's wall clock; paired with the track its bearing rows
went under at each moment.

| Command | Meaning |
|---|---|
| `BRG_AUD:<0\|1>` | Record audio with the bearing history (default 0, persisted). |
| `BRG_AUD_MB:<MB>` | Size limit of the audio store, 20-100000 (default 500, persisted, clamped): past it the oldest audio is deleted, never the last 60 s. |
| `BRG_AUD_KBPS:<kbit/s>` | Audio quality (2026-12-18): the Opus bitrate of what is recorded from now on - a whole number 6-64 (default 16, persisted; anything else refused with a reason, not clamped). Applies at once, also to a VFO whose squelch is open (from its next 20 ms packet); audio already stored keeps its bitrate - a stretch may change bitrate from one packet to the next (every Opus packet is self-describing: a decoder needs nothing). The page offers 8, 12, 16, 24, 32, 64. |
| `BRG_AUD_DELETE` | Delete all audio recorded before the command (also what is still on its way to the store). Refused during a playback. `BRG_HIST_DELETE` also deletes the audio of the tracks it deletes. |
| `BRG_SPEC:<0\|1>` | Record the main display's spectrum for the Timeline (default 1, persisted; `docs/dev/timeline-spectrum.md`). |
| `BRG_SPEC_MB:<MB>` | Its own size limit until 2026-12-28, 20-100000 (default 500, persisted, clamped); acts no more: `BRG_TOTAL_MB`. |
| `BRG_SPEC_RATE:<n>` | Lines a second: 1, 2, 5, 10 or 20 (default 5, persisted; anything else refused). A line is the largest value of every 50 ms tick since the line before. |
| `BRG_SPEC_RAM:<0\|1>` | Keep the last 30 minutes at 20 lines a second in memory (default 0, persisted; lost at a restart or when switched off). |
| `BRG_SPEC_DELETE` | Delete every line, stored and in memory. Refused during a playback. `BRG_HIST_DELETE:-1` does it too. |
| `BRG_AUD_Q:<req>:<track>:<t0_ms>:<t1_ms>` | `{"brg_aud":{req, track, t0, t1, res, final, runs:[[a_ms, b_ms], ...]}}` to this connection: where audio of the track exists in `[t0, t1)` (<= 2000 entries, stretches closer than `res` ms merged). One question per connection waits; a newer one replaces it. A malformed question gets no answer. |

The `brg_hist` status has `spectrum` where the receiver knows `BRG_SPEC*`
(`docs/dev/timeline-spectrum.md`, section 3). It gains `audio`: `{on, mb, bytes, oldest, newest (epoch
s), rec: [VFO ids being recorded], dropped, err, final, env}`; a receiver without
it has no bearing audio. `kbps` (2026-12-18, last member): the Audio quality in force (`BRG_AUD_KBPS`) - absent: a receiver
without the setting (16 kbit/s, fixed). `env`: 1 the receiver answers `BRG_AUD_ENV`, 2 also its
segmented form, 3 (2026-12-16) its answers carry `avg` (the RMS level) and `pk`,
4 (2026-12-17) it takes several lanes in one question (`M<lane>.<lane>...`).
- `final` (epoch ms, also in every `brg_aud` answer): the store is complete
  up to it - audio stamped before it is never added later (audio is held
  back until its stamp is certain: ~3 s normally, longer while a late
  stretch of the stream is judged). Treat "no audio here" as true only
  before `final`; after it, ask again. It goes back only with the wall clock.
- `dropped`: chunks (about 1 s each) recorded but not stored since the start
  - a full queue, an overloaded audio thread, a store that cannot be
  written, a moment the pairing could not resolve, and every stretch of 200
  ms or less (10 packets or fewer: such a run is not stored; only stream
  faults make them). Audio of a moment with no bearing row is not stored and
  not counted.
- `err`: empty, or why audio is not being stored (the store cannot be
  opened or written, the disk below its 100 MiB reserve, the audio thread
  overloaded); it clears by itself when the cause goes.
- The counters (2026-12-17; absent from an older receiver - show `bytes` of
  `mb` only): `rate` the bytes the audio's writes took in the store per hour
  over the last `rate_s` seconds (up to 600; the window starts again when
  recording is switched on; `-1` = not known: not recording, or less than a
  minute since it began); `wrote` / `wrote_s` the bytes written and the
  seconds recording was on since the receiver started; `last_w` the epoch s
  of the last write (0 = none since the start: a rate while `now - last_w`
  is long describes the past); `free` the free bytes of the disk holding the
  store (-1 unknown), `reserve` what the receiver keeps free (below it
  nothing is written); `cut` the epoch s the size limit last deleted audio
  (0 = never since the start).
- `armed` (2026-12-18; absent from an older receiver): the VFOs whose audio
  is recorded when their squelch opens (fed to the recorder within the last
  2 s - DoA on, recording on); `rec` stays what it was, those being
  recorded now (squelch open).
- `packed` (2026-12-19, last member; absent from an older receiver): how
  many times since the start an older store was packed into smaller pages
  and put in its place - its `bytes` fall then (~40 % at 16 kbit/s) with
  nothing deleted. A client that reads a fall of `bytes` as a deletion skips
  that rule when `packed` changed (`oldest` still tells a deletion). It
  happens once per older store, a few minutes after a start.

Recordings (2026-12-18; `brg_hist.rec` - absent from an older receiver; the
whole contract in docs/dev/bearing-history.md "Recordings"): every moment
belongs to one recording; `rec` = `{"v":1,"ver","n","cur":{"id","name",
"t0" ms (0: the first - from the oldest data)},"save"?,"del"?}`. Commands
`BRG_REC_NEW:<name>`, `BRG_REC_NAME:<id>:<name>`, `BRG_REC_DELETE:<id>` (not
the present one; an older receiver refuses it until 230 s after its end),
`BRG_REC_SAVE:<id>` (a zip into the recordings folder: bearings.sqlite,
audio/*.opus, spectrum/*.ksp, manifest.json), `BRG_REC_SAVE_CANCEL`; questions answered to the
asking socket:
`BRG_REC_LIST` -> `{"brg_rec":{..,"recs":[..]}}` (newest first, at most 500),
`BRG_REC_DELQ:<id>` -> `{"brg_rec_delq":{..}}` (what a delete leaves in the
archives). A page's own BRG_REC_ command is answered with the list and
`"ack":{"cmd","err"}`.

Continue writing a loaded file (2026-12-21, W21; a receiver whose `brg_hist`
status carries `"append":{"v":1,..}` - an older one has no member and
offers read only): `BRG_REC_APPEND:<file>` - a file of `doa_recordings/`
(a DoA log `.sqlite` / `.db`, a `.csv` of this receiver's layout, a saved
recording's or an export's `.zip` of manifest version 1) gets every new
bearing row from now on (a zip also the audio of the same span), beside the
store's own recording. One file at a time; refused with a reason in the ack
(`"err"`): not in coherent mode, during a playback, Rec DoA off, another
file being written, a DoA Recording session running, a file that can only be
read ("an older CSV layout", "another receiver version", "not a DoA log").
`BRG_REC_APPEND_STOP` - the last rows (a zip: its last commit), then closed.
Not persisted, not echoed; a receiver restart stops it (the file stays
valid). The status' `append`: `{"v":1,"id","state"
("opening"|"writing"|"stopping"|"done"|"error"),"name","kind"
("sqlite"|"csv"|"zip"),"since","t1" (ms),"rows","bytes","ver" (+1 each time
the file on disk changed: read it again),"commit_ms","commits","every_s",
"err"}` - the members after `v` only once a file was written.

A Delete taken at any time (2026-12-18, W7; a receiver whose `rec` carries
`"dw":n` - the number waiting): `BRG_REC_DELETE:<id>` of a recording that
cannot be deleted at once (it ended less than 230 s ago, its save runs,
another delete runs or waits) is accepted and the recording marked "to be
deleted" (in the marks file before the answer); the receiver begins it by
itself once it can - one at a time, the oldest first, with no client
connected, also after a restart. `BRG_REC_DELETE_CANCEL:<id>` takes the mark
back (refused once the delete has begun). The list (`"dw":n` at its top) marks
such a row `"del_wait":<ms asked>` with `"del_at"` (when it can begin),
`"del_after":<id>` (behind that recording's delete), `"del_hold":"save" |
"playback"` (what else it waits for); a delete that was refused or could not
begin says why in the row's `"del_why"` (until the next Delete / cancel of it).

Route (same protections as `/bearing_history/export`: Host / Origin, the API
token, header `X-Kraken-Export: 1`):
`GET /bearing_audio?track=<id>&t0=<ms>&t1=<ms>` - the stored Opus packets
(format KBA1: header, then chunks of up to 50 packets of 20 ms, `next_ms` to
continue past 60 s; the layout is in the contract, section 4). An unknown
track or a range without audio is an empty answer (`n_chunks` 0), not an
error. `&fmt=ogg` - the same audio as one Ogg Opus file (attachment, pauses
dropped); 404 when the range holds no audio (never a file with headers
only), 413 when it holds more than 6 h.
Errors: 400 malformed; 401 / 403 as the export route; 503 when 8 requests
already wait for the audio reader ("busy: too many audio requests waiting")
or the receiver is shutting down - try again after ~1 s (after a restart for
the latter); 404 / 413 / 500 are not worth retrying.

`GET /bearing_spectrum?t0=<ms>&t1=<ms>[&src=auto|disk|ram]` (the same
protections; a receiver whose `brg_hist` status has a `spectrum` member) - the
spectrum recorded for the Timeline in at most 6 hours: format KSP1, chunks
KSC1 of one tuning each, with the VFOs and their squelches
(`docs/dev/timeline-spectrum.md`, section 4: the layout). About 4 MB an
answer: `next_ms` in its head is where to ask on, 0 the end. `auto`: the
memory's lines where it has the time, the store's elsewhere. Nothing
recorded: 200 with 0 chunks. 400, 401 / 403 and 503 as above.

### Beamforming
| Command | Meaning |
|---|---|
| `BEAMFORMING:<0\|1>` | Enable/disable. |
| `BEAMFORMING_MODE:<DAS\|FREQ_DAS\|MVDR\|DIVERSITY>` | Mode. |
| `MVDR_DIAGONAL_LOADING:<a>` / `MVDR_SNAPSHOTS:<n>` | MVDR regularization (0.01-1) / snapshots (64-4096). |
| `MANUAL_STEERING:<0\|1>` / `STEERING_ANGLE:<deg>` | Manual steer on/off + angle: a bearing in the DoA spectrum's own angles (counter-clockwise, `ARRAY_OFFSET` included), like `beamforming_status.steering_angle`. |

### Squelch
| Command | Meaning |
|---|---|
| `DEC_SQUELCH_ENABLE:<id>:<0\|1>` / `DEC_SQUELCH_LEVEL:<id>:<v>` | Per-decimator squelch enable / FFT-peak threshold (dB). |
| `DEC_SQUELCH_METHOD:<id>:<FFT\|EIGEN\|EIGEN_AUTO>` | Per-decimator squelch method: FFT peak, eigenvalue ratio with manual threshold, or auto eigenvalue (self-learned threshold = idle-λ floor × 2.5, min 1.3; floor learning is FFT-gated — frozen while an in-band FFT peak ≥ 7 dB above the normalized noise floor is visible (DC bins excluded, and only when valid FFT data exists) — so landing on a continuous transmission keeps the threshold unlearned (0 = open) until the first quiet moment, while elevated coherent noise floors with no FFT peak are learned and squelched; relearns whenever the VFO frequency moves). The λ ratio comes from that decimator's MUSIC covariance. While the squelch is CLOSED the published DoA output freezes at the last open frame for every method, including with beamforming active (FFT skips MUSIC; the eigen modes keep computing the ratio but suppress the pseudospectrum/peak/stamp update, with ~1 dB hysteresis so a ratio hovering at the threshold can't flutter the display; under beamforming MUSIC keeps computing and steering holds the last open bearing). The DoA output is also hard-frozen — all methods, squelch on or off — while heimdall is calibrating (noise source active + settle hold), unless `DOA_DEBUG:1`. |
| `DEC_SQUELCH_EIGEN:<id>:<v>` | Per-decimator eigenvalue-ratio threshold (linear, clamped `1..1e6` — strong signals reach ratios of 1e4–1e5). |

### FFT display
| Command | Meaning |
|---|---|
| `FFT_SIZE:<n>` | FFT size (power of 2, 1024–65536): the finest spacing a zoomed view can reach is 2.4 MHz / n. |
| `FFT_VIEW:<display>:<seq>:<lo Hz>:<hi Hz>:<points>` | Ask for your own spectrum frames (type 7, §5.2) instead of type 0 / 6: `display` 0 = the main spectrum, 1 + ch = tuner ch in independent mode; `lo` / `hi` = the window in Hz from that display's centre (`lo >= hi` = the whole band); `points` = how many you want (your plot's width in pixels; 0 = 2048; at most 4096 are sent). `seq` is echoed in the frames. Per connection, not echoed or saved; the first one switches the connection to type 7. **The bandwidth lever:** fewer points = fewer bytes. |
| `FFT_DECIMATION:<n>` | Removed (was the "Downsampling" setting). Accepted and ignored - use `FFT_VIEW`'s points. |
| `LOAD_SAVE:<0\|1>` | Load saving (default off): while the computer can't keep up, spectrum frames, Signal ID, heat maps and live text slow down. `system_status.load` = `{"on":true,"level":0..3,"why":"behind"\|"cpu"\|"memory"\|""}` |
| `BIN_DOA:<0\|1>` | Bearing spectrum ("Bearing colours"): the receiver estimates a bearing for every point of the main spectrum view (type 9, §5.2b). Saved, echoed and replayed like other settings; off by default. Costs receiver CPU while on and a connection takes it. |
| `BIN_DOA_VIEW:<0\|1>` | This connection takes type 9 frames (sent just before each main type 7 frame while `BIN_DOA` is on). Per connection, not echoed or saved; answered with `{"bin_doa":{...}}` (§6). An older receiver doesn't answer (it echoes it as a `sync_cmd`). |
| `GET_FFT_SETTINGS` | Query → replies `{"fft_settings":{"fft_size":n}}`. |

### Wideband / scanner
| Command | Meaning |
|---|---|
| `WIDEBAND_MODE:<0\|1>` / `WIDEBAND_BASE_FREQ:<MHz>` | Wideband enable / base freq. |
| `SCANNER_LOAD_CONFIG:<...>` / `SCANNER_GET_CONFIG` | Scanner config load / query. |
| `SCANNER_START` / `SCANNER_STOP` / `SCANNER_NEXT` | Discrete scanner control. |
| `SCANNER_SET_SQUELCH:<v>` / `SCANNER_SET_DWELL:<ms>` | Discrete scanner params. |
| `CONTINUOUS_SCANNER_START` / `CONTINUOUS_SCANNER_STOP` / `CONTINUOUS_SCANNER_STATUS` | Continuous scanner control. |
| `CONTINUOUS_SCANNER_SQUELCH:<v>` / `CONTINUOUS_SCANNER_DWELL:<ms>` / `CONTINUOUS_SCANNER_DECAY:<s>` | Continuous scanner params. |
| `CONTINUOUS_SCANNER_WIDEBAND:<0\|1>` / `CONTINUOUS_SCANNER_WIDEBAND_RANGE:<start>:<end>` | Continuous scanner wideband. |

### Browser-only display prefs (`UI:`)
`UI:WF_COLORMAP`, `UI:WF_MIN`, `UI:WF_MAX`, `UI:WF_SPEED`, `UI:WF_AUTO`,
`UI:FFT_Y` are **client-side display preferences**. The backend does not
interpret them — it only relays them to other browsers for display sync. A
native app renders its own display and does not need these; you may send them to
keep open browsers in sync, but they have no backend effect.

---

## 5. Stream frames (binary, received down)

All binary frames are **little-endian**. The first `uint32` is the message
**type**. Frames are self-delimited by the WebSocket framing itself (one logical
message per WS binary frame).

### 5.1 FFT — type `0` (topic `fft`, ~20/s)
Sent to connections that never sent `FFT_VIEW` (prefer type 7, §5.2: ~12x
fewer bytes). 2048 points per tuner band (FFT size / 2048 bins each).
Header, then arrays:

| Field | Type | Notes |
|---|---|---|
| type | uint32 | `0` |
| num_channels | uint32 | active channel count |
| decimation_factor | uint32 | RF decimation in effect |
| center_freq | float32 | MHz |
| gain | float32 | dB |
| averaging_alpha | float32 | 0..1 |
| channel_marker | uint32 | `0x80\|ch` = compressed single channel; `ch` = uncompressed; `0xFE` = wideband compressed; `0xFF` = wideband uncompressed |
| num_bins | uint32 | may be `0` when no data — then no arrays follow |
| frequencies | float32 × num_bins | per-bin center frequency (MHz) |
| min_envelope | uint8 × num_bins | compressed magnitude (min of bin group) |
| max_envelope | uint8 × num_bins | compressed magnitude (max of bin group) |

**Magnitude decompression:** `dB = value * (120.0 / 255.0)` (the encoder maps
dB range `[0,120]` → `uint8 [0,255]`). Each bin carries both the min and max
magnitude within its decimation group (draw as a vertical span).

### 5.2 Spectrum view — type `7` (~20/s per display, after `FFT_VIEW`)
One display's window (`FFT_VIEW`), max-pooled from the full-resolution FFT to
about the points asked for (each point = the max of its bins, so narrow peaks
survive): zoomed in, the same points cover less spectrum, down to one FFT bin
each. Independent mode: one frame per tuner (display 1 + ch). 64-byte header:

| Field | Type | Notes |
|---|---|---|
| type | uint32 | `7` |
| display | uint8 | 0 = main, 1 + ch = tuner ch |
| marker | uint8 | display 0: `0x80\|ch` coherent, `0xFE` wideband scan; else ch |
| channels | uint8 | active channel count |
| flags | uint8 | bit 0 = the frame is the requested window (else the whole band) |
| seq | uint32 | the `FFT_VIEW` it answers |
| center | float64 | display centre, Hz |
| band_lo / band_hi | float64 × 2 | first / last bin of the whole spectrum, Hz |
| start | float64 | frequency of point 0, Hz |
| step | float64 | point spacing, Hz (point i at start + i × step) |
| gain | float32 | dB |
| averaging_alpha | float32 | 0..1 |
| n | uint32 | points |
| levels | uint8 × n | `dB = value * (120.0 / 255.0)`, noise floor = 0 dB |

Frames are permessage-deflate compressed when the client offers it (most
WebSocket libraries do). A connection whose send buffer holds > 256 KB skips
frames instead of queueing them.

### 5.2a Beamformed FFT — type `4` (topic `fft`, or with the type 7 frames)
One per VFO, only while beamforming is enabled. Point spacing follows the
connection's main type 7 frame (zoomed in = finer), else that of type 0.

| Field | Type | Notes |
|---|---|---|
| type | uint32 | `4` |
| decimator_id | uint32 | the VFO |
| center_freq | float32 | MHz |
| bandwidth | float32 | MHz |
| n | uint32 | points, evenly over the band: point i at center - bw/2 + i × bw / n |
| steering_angle | float32 | degrees |
| snr_boost | float32 | dB |
| levels | uint8 × n | as type 7 |

### 5.2b Bearing spectrum — type `9` (with the main type 7 frame, after `BIN_DOA_VIEW:1`)
Coherent mode only, while `BIN_DOA:1` and not paused (calibration, retune,
stale calibration - the `bin_doa` state says why). Sent just before the main
display's type 7 frame and covering the same points (same `seq`, `start`,
`step`, `n`): point j's bearing, from the summed cross-spectral covariances
of the FFT bins behind it. 32-byte header:

| Field | Type | Notes |
|---|---|---|
| type | uint32 | `9` |
| display | uint8 | `0` (the main spectrum) |
| flags | uint8 | bit 0 = a ULA without a half-plane setting: the front half assumed; bit 1 = a 3D custom array: bearings at the horizon; bit 2 = every point's azimuth is its bearing (confidence 0 too; always set by this receiver) |
| elements | uint8 | antennas |
| topology | uint8 | 0 UCA (also the Wideband topology), 1 ULA, 2 custom |
| seq | uint32 | the `FFT_VIEW` it answers (as the type 7 frame) |
| n | uint32 | points |
| start | float64 | frequency of point 0, Hz |
| step | float64 | point spacing, Hz |
| confidence | uint8 × n | 0..255 = 0..1, informational: how far the point's coherent part stands above noise. The page does NOT use it - it colours every point at full strength (the user's choice); a client may use it to dim noise |
| azimuth | uint16 × n | × 360 / 65536 degrees: MUSIC's azimuth (counter-clockwise from ANT0, the array offset added - type 3's convention; compass = 360 − azimuth); every point has one (flag bit 2) |

Match points by frequency (`start + j × step`), not by index, if you redraw
a frame for another zoom.

### 5.3 Audio — type `1` (topic `audio`, ~25/s)
| Field | Type | Notes |
|---|---|---|
| type | uint32 | `1` |
| sample_count | uint32 | PCM samples this packet represents (1920) |
| sample_rate | float32 | 48000 |
| opus_size | uint32 | bytes of Opus payload |
| opus_data | uint8 × opus_size | Opus packet — mono, 48 kHz, 40 ms frames |

Decode with any Opus decoder (the browser uses `opus-decoder`). VBR ~32 kbps.

### 5.4 DoA — type `3` (topic `doa`, ~5/s)
| Field | Type | Notes |
|---|---|---|
| type | uint32 | `3` |
| decimator_count | uint32 | number of blocks following |

Then, repeated `decimator_count` times:

| Field | Type | Notes |
|---|---|---|
| id | uint32 | decimator id |
| freq_offset_khz | float32 | |
| bandwidth_index | uint32 | index into `BANDWIDTH_OPTIONS` |
| num_angles | uint32 | e.g. 360 |
| array_radius | float32 | |
| blocks_processed | uint32 | cumulative |
| resolution | float32 | degrees/bin (fixed at 1.0 — the grid is always 360 bins; sub-degree bearings come from peak interpolation) |
| pseudospectrum | float32 × num_angles | **linear** magnitude per azimuth bin |
| is_3d | uint32 | 0 = 2D (azimuth only), 1 = 3D |
| *(if is_3d=1)* num_elevation | uint32 | |
| *(if is_3d=1)* elev_resolution | float32 | degrees |
| *(if is_3d=1)* peak_elevation | int32 | degrees |
| *(if is_3d=1)* elev_spectrum | float32 × num_elevation | linear magnitude |

Peak azimuth = argmax of `pseudospectrum`; map to your display convention (the
browser/Android compass page uses `(360 - bearing) % 360`). For a sub-grid
readout, refine the argmax with a 3-point parabolic fit on
`ln(pseudospectrum)` around the peak (circular indexing; skip if a neighbor
bin is `0.0` from ULA masking) — this is what the backend does for the bearing
it logs and serves on `DOA_value.html` (one-decimal degrees).

The `pseudospectrum` already reflects `MUSIC_SIGNAL_SOURCES`, `ULA_MODE`, and
`ARRAY_OFFSET`: the array offset is baked into the bin angles (bin `i` →
`i * resolution` degrees in world frame), and ULA forward/backward truncation
zeroes the masked half-plane (those bins arrive as `0.0`). No client-side
correction for these settings is needed.

**Educational mode's trailer** (only while `EDU_DOA:1`, only for the VFOs that
have the extras; a reader that stops after `decimator_count` blocks never sees
it). After the last block:

| Field | Type | Notes |
|---|---|---|
| magic | uint32 | `0x31554445` ("EDU1") |
| count | uint32 | VFOs following |

Then, repeated `count` times:

| Field | Type | Notes |
|---|---|---|
| id | uint32 | decimator id (its block above) |
| n | uint32 | bins, as `num_angles` |
| elements | uint8 | M |
| topology | uint8 | 0 UCA (also the Wideband topology), 1 ULA, 2 custom |
| half_plane | uint8 | 0 both, 1 forward, 2 backward (the mask in force; masked bins are `0.0`) |
| flags | uint8 | bit 0: a 3D custom array - each azimuth is the maximum over elevation, as MUSIC's; bit 1: the channel phases follow the MEM curve; bit 2: computed from noise-source samples (no payload); bit 3: the covariance is in the EDX1 block; bit 4: a simulated signal, phase errors or gain corrections are in R (EDU_OFFSET; synthetic: not a real bearing; no payload); bit 5: the parametric estimates are in the EDX1 block; bit 6: ULA spatial smoothing - the three curves are from the smoothed R, its MUSIC is in the EDX1 block |
| signal_dim | int8 | the signal-subspace dimension MUSIC used for this frame |
| est_sources | int8 | the automatic estimate (`MUSIC_SIGNAL_SOURCES:0`), -1 with a set number |
| reserved | uint16 | 0 |
| offset | float32 | the array offset baked into the bins (degrees, counter-clockwise: -`ARRAY_OFFSET`) |
| eigenvalues | float32 × M | of the trace-normalised covariance, largest first |
| bartlett | float32 × n | aᴴ R a, linear |
| capon | float32 × n | 1 / (aᴴ R⁻¹ a), linear |
| mem | float32 × n | 1 / \|e₁ᴴ R⁻¹ a\|², e₁ = ANT0, linear |
| phase | float32 × M | flags bit 1 only: arg R[i,0] - channel i against ANT0, degrees (−180..180; ANT0 = 0) |
| coherence | float32 × M | flags bit 1 only: \|R[i,0]\| / √(R[i,i] R[0,0]), 0..1 |
| expected | float32 × M | flags bit 1 only: arg(aᵢ a₀*) of the steering vector at MUSIC's peak - the phases a plane wave from MUSIC's bearing gives (degrees; NaN: none) |

After the `count` entries, when some entry has bits 3, 5 or 6 set, the
**EDX1 block** (its own block so that a reader knowing only bit 1's payload -
every page before it - walks the entries right and stops before it):

| Field | Type | Notes |
|---|---|---|
| magic | uint32 | `0x31584445` ("EDX1") |
| count | uint32 | entries following |

Then, repeated `count` times: uint32 id (the EDU1 entry's), uint32 bytes (the
payload's length: skip what you don't read), then in this order, each only
with its EDU1 flag bit:

| Field | Type | Notes |
|---|---|---|
| covariance | float32 × 2M² | bit 3: MUSIC's R (forward-backward averaged, trace-normalised, time-averaged), row-major, re then im per entry |
| estimates | u8 count, 3 × u8 0, then 12 bytes each | bit 5: u8 method (1 ESPRIT, 2 Root-MUSIC, 3 UCA-ESPRIT), u8 source, u8 flags (1 visible, 2 mirror, 4 biased, 8 alias), u8 0, float32 azimuth (as type 3's), float32 quality; at most 32 |
| smoothed MUSIC | u8 L, 3 × u8 0, float32 × n | bit 6: ULA spatial smoothing with L-element subarrays: MUSIC from the smoothed R |

All three come from the same R, eigendecomposition and steering vectors as
this frame's `pseudospectrum`, with the same half-plane mask and offset;
normalise each to its own peak to compare them (`docs/dev/educational-doa.md`).

---

### 5.5 Bearing history — type `12` (this connection only, after `BRG_HIST_Q` / `BRG_HIST_LIVE`)
Common header: `type` uint32 = 12, `sub` uint32.

Sub `1`, a histogram: `req` uint32, `vfo` int32, `track` int64, `t0` f64, `t1`
f64 (epoch s), `rows` uint32, `cols` uint32 (360), `vmax` f32 (the largest
cell, confidence-weighted frames), `src_s` uint32 (1 = from the seconds, 60 =
from the minutes), `north` uint32 (1 = bearings from north), then `rows x cols`
u8 cells (row 0 = the newest, `255 * ln(1 + 4 v) / ln(1 + 4 vmax)`), `rows` u8
watched fraction, `rows` u8 fraction with frames (the signal there), `rows`
int8 SNR dB (-128 none), `cols` f32 the bearings of the whole span (frames).
Protocol 3 appends a trailer (a reader that stops after the marginal is
unaffected): `magic` uint32 0x33544852, `frame` uint32 (as applied: 0 as
recorded, 1 relative, 2 GPS course, 3 compass, 4 fixed), `flags` uint32 (1
some rows came from archives, 2 an archive of the span could not be read - for
an ID's own history also a stored row this receiver cannot decode -, 4
some rows lack the frame's heading, 16 a lane's answer cut by its read
limit), `arch_t1` f64 (the newest archived second, 0 none), `trimmed` f64,
then `rows` u8 coverage (the share of the row's seconds with frames that had
the frame's heading, 255 = all). A lane's answer (`L<vfo>`, section 4) then
carries `magic` uint32 0x31464C52 ("RLF1") and `from` f64 (epoch s, where
reading stopped; `t0` when not cut): rows newer than `from` whole, the row
holding it partial, older rows empty - draw them as unknown. Check the
length (`>=`) before reading it: other answers end at the coverage bytes.

Sub `2`, a live frame: `vfo` int32, `seq` uint32, `t_ms` f64, `freq_hz` f64,
`peak` f32 (deg), `conf` f32, `hdg` f32 (NaN = none), `flags` uint32 (1
position, 2 north-referenced, 4 static location, 8 compass, 16 heading good
for the heat map, 32 a debug playback's, not stored), `lat` f64, `lon` f64
(NaN = none), then 360 u8 (the lobe, linear min..max, 1 deg bins clockwise
from north - as recorded: by the heading used, or relative without one).
Protocol 3 appends `gps` f32, `compass` f32, `fixed` f32 (the headings of the
frame's moment, NaN = none) and `hflags` uint32 (1 GPS course present, 2 it
passes the heat map's gate, 4 compass present, 8 fixed heading present).

Sub `3`, ID traces (after `BRG_HIST_IDT`): `req` uint32, `vfo` int32,
`track` int64, `t0` f64, `t1` f64, `rows` uint32, `frame` uint32, `nids`
uint32, `total` uint32 (IDs found before the cap), `flags` uint32 (1 some
from archives, 2 a piece of the span could not be read - an archive, or a
stored row this receiver cannot decode -, 4 cut by the cap, 8 per-minute
rows, 16 cut by the read limit: the newest rows from row 0 answered, the older
ones empty), `ms` uint32 (64 bytes with type and sub); then per ID: uint16 length
+ the handle, uint16 length + the ID text (UTF-8), `rows` uint16 bearings
(0.1 deg, 0xFFFF none - also when the row's points cancel; row 0 the newest),
`rows` u8 points in the row (with that frame's heading known).

## 6. Control/status messages (JSON text, received down)

Delivered on the always-on control channel:

- `{"auth_required":true}` — send `AUTH:` (handshake).
- `{"auth_error":"..."}` — bad token; socket closing.
- `{"subscribed":{"fft":..,"audio":..,"doa":..}}` — `SUBSCRIBE` ack.
- `{"sync_cmd":"<command>"}` — another client (or this one) applied a command;
  re-apply to your UI to stay in sync.
- `{"scanner_sync":{...}}`, `{"doa_state":{"enabled":bool}}` — state pushes.
- `{"system_status":{...}}` (~2/s) — `hw` (cpu_temp, cpu_pct, ram), squelch
  state (`decimator_squelch[]` with per-decimator `id`, `open`, `est_sources` and
  `power_dbfs` — the VFO passband's FFT peak in dBFS, clamped to [-100, 0], the
  same value as field 4 of `DOA_value.html`; the "power" for a client's signal
  strength readout. `eigen_ratio` / `eigen_peak` / `eigen_thr` were dropped
  2026-10-10 with the eigenvalue squelch methods), `beamforming_status`, phase
  state, etc.
- `{"decimator_info":[...]}` — reply to `GET_DECIMATOR_INFO`.
- `{"bin_doa":{"on":bool,"state":"off|idle|running|parked","reason":"..","fft":n,"elements":m,"coverage":pct}}`
  — the bearing spectrum (`BIN_DOA`): `parked` = paused (reason: not coherent
  mode, calibrating, settling after a retune, calibration stale, array not set
  up), `idle` = nothing to do (no connection takes type 9, no data), `fft` =
  its FFT size, `coverage` = % of the samples used (below 100 when its CPU
  limit is reached). Sent on every change and in answer to `BIN_DOA_VIEW`:
  only the answer to `BIN_DOA_VIEW:1` has `"view":true` (this connection takes
  type 9 now); without it, ask again.
- `{"brg_hist":{on, mb, bytes, file, oldest, sandbox, err, now, interval_ms,
  gate, since, trimmed, export, log, vfos:[{vfo, track, mhz, first, last, live}]}}` —
  (`gate` since 2026-12-17: `{mode, m, s, eff, why}` - `LOG_GATE` / `LOG_GATE_M` /
  the period, the mode in use, why = `"fixed"` / `"no_position"` / null) —
  the bearing history (when it changed, at least every 5 s; `now` = the
  receiver's clock; since 2026-12-19 also right after a command that changes it - the `BRG_HIST*` /
  `BRG_AUD*` / `BRG_SPEC*` / `BRG_ARCH_*` / `BRG_REC_*` settings and marks, `LOG_INTERVAL` / `LOG_GATE` / `LOG_GATE_M`,
  `LOG_START` / `LOG_STOP`, the station's place and heading: at most one each 100 ms, after the command's
  `sync_cmd` echo - so for an echoed command the first `brg_hist` after its echo says what became of it
  (an older receiver: the next within a second);
  what another thread does a moment later - a deletion, an archive job, the audio's `armed` VFOs - within
  200 ms of it for 3 s after a command, then at the usual 1 s; `docs/dev/bearing-history.md` "The status
  after a command"): `mb` the limit, `bytes` used, `file` the file's size,
  `oldest` its first second, `interval_ms` the row interval, `since` the first
  second with stored DoA rows (before: rebuilt), `err` (the store can't open
  its file, or its last write failed), `trimmed` (0, or after the
  size limit deleted: the epoch s before which nothing is stored - never later
  than `now`), `export` (null or the last
  file export: `{id, state: running|done|error|cancelled, name, fmt, t0, t1,
  track, rows, total, pct, bytes, first, err}`), `log` (the LOG_START
  session: `{running, finishing, file, fmt, t0, t1, entries, bytes, err}`),
  `tracks_ver` (a number that changes whenever `BRG_HIST_TRACKS`' list
  would: a frequency's history added or gone, a VFO onto or off a track, an
  earlier frequency's first / last second; not for a watched track's
  growing `last`).
- `{"rdf":{on, range_km, state, station, vfos:[...], talkers:[...]}}` — the
  heat map's status, 2 Hz (`docs/dev/mobile-df.md`). Per map (VFO or
  talker) `frames` = the open window's frames in its lobe, the ones that go
  toward the map's next bearing (0 while the window has none: a parked
  GPS-course station, a typed heading's station moving); `frames_all`
  (since 2026-12-17) = every frame of the open window, lobe or not.
- `{"rdf_grid":{vfo, tid, mhz, records, range_km, nats, coarse, fine,
  one_place, est, lines}}` — a heat map when it changed (at most every 2 s
  a map; every map after `GET_RDF`). `coarse` / `fine` (or `null`) hold `n`,
  the window (`nw`, `se`, `c`, `half`, `rot`) and `data`: base64 of n x n
  bytes, row 0 north, 255 = the peak. After `RDF_GRID_VIEW:png` on this
  connection (since 2026-12-19; per connection, not echoed or saved;
  `RDF_GRID_VIEW:raw` goes back) they hold `png` in place of `data`: base64
  of an n x n greyscale PNG (64 levels in an 8-bit picture; 16 in a 4-bit
  one on 2026-12-19 only - take the depth from the picture). An older receiver ignores the
  command (it echoes it as a `sync_cmd`) and keeps sending `data`: read
  whichever key is there.

---

## 7. Quick test (websocat)

```bash
# Fail-open (no token): stream control-plane only, then enable DoA
websocat --insecure wss://<host>:8080/ws <<<'SUBSCRIBE:DOA'

# With a token:
printf 'AUTH:%s\nSUBSCRIBE:FFT,DOA\nDOA:1\n' "$TOKEN" \
  | websocat --insecure wss://<host>:8080/ws
```

(`--insecure` skips the certificate check for testing — a real app pins the
server key or the receiver's CA, section 1.)

---

## 8. Trunk following

Commands `TRUNK_FOLLOW:0|1`, `TRUNK_MAX_VFOS:n`, `TRUNK_ENCRYPTED:0|1`,
`TRUNK_UNIT:0|1`, `TRUNK_AUDIO:0|1`, `TRUNK_HANG:s`, `TRUNK_ALL_SITES:0|1`,
`TRUNK_RETUNE:0|1`, `TRUNK_RETUNE_CAL:0|1`, `TRUNK_RETUNE_MAX:s`, `TRUNK_RETURN`,
`TRUNK_TUNERS:<list>`, `TRUNK_SEARCH:{..}`, `TRUNK_SEARCH_STOP`, `GET_TRUNK_CC`
(-> `{"trunk_cc":{...}}`), `TRUNK_CC_NAME:` / `_DEL:` / `_SET:` / `_FOLLOW:{..}`,
`TRUNK_CC_CLEAR`,
`TRUNK_END:id`, `TRUNK_HOLD:{..}`, the system edits `TRUNK_SYS_SET:` /
`TRUNK_TG_SET:` / `TRUNK_CH_SET:` / `TRUNK_RULE_SET:` (+ `_DEL`), `GET_TRUNK`,
`GET_TRUNK_SYS:<id>`; replies `{"trunk":{...}}` (status), `{"trunk_sys":{...}}`
(a system's lists), `{"trunk_error":{"cmd","error"}}`. A voice VFO carries
`"trunk":{"role":"voice",..}` in `decimator_info` (a control VFO
`"role":"control"`); its live state is in the status' `vfos`. Exact syntax
and every field: `docs/dev/trunk-following.md`.
