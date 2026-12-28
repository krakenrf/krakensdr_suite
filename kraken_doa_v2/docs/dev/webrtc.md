# WebRTC: the live data over UDP

⚙ Setup Settings → Connection → Live data: **TCP (WebSocket)**, the default, or
**WebRTC (UDP)**. The user's request (2026-12-26): the spectrum, the audio and
other suitable streams over UDP, chosen under the cog. Per browser
(localStorage `kraken_stream`); the receiver has no setting.

Why: over TCP one lost packet holds back everything behind it, and a slow link
fills a queue (up to 256 KB in kraken_doa and more in the kernel) that the audio
then waits in. Over WebRTC what is late is dropped. It saves no CPU and on a good
network there is nothing to notice.

## What goes where

| Over WebRTC | Always over the WebSocket |
|---|---|
| spectrum (type 7), its bearing colours (9), beams (4), live sweep (10), bearings (3): lane `live` | every command, all JSON, decoder results |
| audio (1): lane `audio` | a completed sweep's frame when sweeps take > 300 ms, its full set (10, 11), bearing-history rows (12): they have to arrive |
| decoder pictures (8): lane `video` | a message above the browser's limit (256 KB) |

## Protocol

Transport level, after the AUTH gate, this connection only; an older receiver
ignores the commands, an older page never sends them.

- `RTC_OFFER:<id>:<1 = the page inflates>:<SDP>` → `{"rtc":{"id","port","answer"}}`
  or `{"rtc":{"id","port","error"}}`; `{"rtc":{"id","port","closed"}}` when the
  link ends later. `id` = the page's number of the attempt. A new offer replaces
  the old link.
- `RTC_ON:<id>`: the page's three channels are open. The receiver switches once
  its side has all three too (`rtc_go`; the order differs when a channel's
  opening message is lost). `RTC_OFF`: back to the WebSocket.
- Channels opened by the page, unordered, each message with a lifetime
  (`RTC_LANES`: live 200 ms, audio 120, video 500).
- A message: u8 flags, u8 0, u16 LE sequence number of its lane, then a message
  as on the WebSocket. Flag 1: the rest is one zlib stream (a spectrum then
  fits one packet or two). Flag 2: audio, u16 LE length, this packet, the packet
  before it - one loss is not heard; for more the page runs the Opus decoder's
  concealment (`audioConceal`). Flag 4: nothing follows, "still here", twice a
  second.
- Back on `live` and `video`: u16 LE, the newest sequence number the page has.

## Receiver (`rtc_link.hpp`, `src/networking/rtc_link.cpp`)

- libdatachannel v0.24.9 (`rtc.mk`: static, no media, no WebSocket part; MPL-2.0
  with libjuice MPL-2.0, usrsctp BSD-3-Clause, plog MIT). Its headers stay in
  `rtc_link.cpp`, which has a Makefile rule of its own.
- One UDP socket for all pages, the web port's number (8080/udp;
  `KRAKEN_WEB_PORT`), opened with the first offer. No STUN / TURN server: nothing
  outside is contacted, so it works in the same network, over a VPN, or with
  8080/udp forwarded beside the TCP port.
- The page's own candidates are removed from the offer: the browser opens the
  connection, and the receiver sends nothing to an address an offer names. The
  page adds the address it was loaded from as a candidate (Docker, a forward).
- The library's threads only post to the uWS loop (`loop->defer`); every send is
  on the loop. A link is found by page number and attempt, so late news of an
  old one is ignored.
- `Flight`: SCTP takes 256 KB before it says it is full, 7 s at 300 kbit/s. So a
  lane is *behind* when the oldest message the page has not confirmed is 150 ms
  older than a confirmation takes on this link when idle; frames are then
  skipped, never the audio.
- SCTP gives up after 5 tries by default: a second of heavy loss ended the
  link. 30 tries, 500 ms apart; the page decides about going back.
- The 500 ms are also the least (the default: 200), and 32 packets may be on
  their way (10): see *On the Pis*.
- The packets carry no DSCP mark. libdatachannel sets AF11, which WiFi queues as
  "background", behind all other traffic, TCP's too. `rtc_no_dscp.h` is
  force-included into the C libraries (`rtc.mk`), whose files stay unmodified -
  not on Windows, where it does nothing and its `/d/...` path (MSYS2) stopped the
  build. A
  change of the build's options needs another number at the end of `RTC_BUILD`
  (also in `scripts/autobuild.sh` and `CMakeLists.txt`): old builds stay otherwise.
- While a link is being set up, a slow connection (16 KB unsent in the kernel,
  `net_stats::unsent`, Linux) gets no spectra: the answer waits behind them.
- `NET_STATS` totals include the link's bytes with 65 bytes of DTLS / SCTP framing
  a piece, as TCP's have TLS in them (against the wire: 36 and 40.5 kB/s, the rest
  IP headers and SCTP's acknowledgements).

## Page (`WEBRTC` section)

`rtcStart` runs with every connection when chosen. Nothing over UDP for 3 s, or
not up 10 s after the answer: `RTC_OFF`, TCP, and another try after 15 s, 30 s …
5 minutes. Live messages still queued in the WebSocket when UDP took over are
older than what the page has and are ignored (`rtcStale`). The audio keeps 80 ms
in hand instead of 150 (`setBase`), and more when the link needs it, as before.

Under the choice: the share lost over the last 10 s, and the total since the page
opened (`rtc.got`, `rtc.lost`, over every link). "Packets" are messages: a
spectrum frame or an audio packet each; a picture of many datagrams counts as one.
What came too late, or the receiver dropped as too old, counts as lost; frames it
skipped because the link was behind were never numbered and don't.

## Measured

2026-12-26, one page (spectrum, colours, bearings, audio: ~31 kB/s), 20 s each
once settled, a simulated link between browser and receiver (`tc netem` in a
network namespace; real packets - `gso_max_segs 1`, without it lo queues 64 KB
super-packets and a slow link looks 10 times slower - and a queue a direction).
"Late" = an audio packet against the earliest one's pace, median / 95 % / worst:

| Link | TCP | WebRTC |
|---|---|---|
| 1 ms, no loss | 2 / 21 / 30 ms | 1 / 21 / 22 ms |
| 15 ms, 2 % lost | 7-20 / 43-67 / 108-168 | 5-24 / 10-29 / 50-68 |
| 50 ms, 5 % lost (2 runs) | 62-85 / 254-282 / 419-474 | 25-28 / 75-77 / 136-146 |
| 60 ms, 10 % lost | 797 / 1631 / 1985 | 47 / 253 / 651; since 2026-12-28 27-39 / 107-120 / 175-214 |
| 300 kbit/s: the stream fits | 39 / 109 / 161 | 80 / 152 / 191 |
| 200 kbit/s: it doesn't | 1160 / 2090-2150 / 2270, 17 frames/s | 550-840 / 890-1260 / 970-1380, 6 frames/s |

(A first table here had TCP 3.4 s late at 300 kbit/s: super-packets, and the
lists below going out uncompressed.) Frames/s fall over WebRTC because late ones
are not sent; the audio is not thinned (0-38 of 590 packets concealed).

**200 kbit/s did not connect at first** (the user asked why, 2026-12-26). TCP had
430 KB queued in the kernel, 17 s; the answer waited behind it, the handshake then
shared the link with it, and after 30 s uWS dropped the socket, its pings being
stuck there too. Now: text messages from 2 KB are deflated (`big_text`: the
test-signal catalogue was 180 KB and the plugin list 70 at every connect); the
offer goes out before any list is asked for, the catalogue once the link is up;
no answer in 4 s = the queue is there, and the page connects again once
(`rtcUnclog`: the queue goes with the old socket); once ICE is through the
handshake has 45 s. Up in 14 s when switched on over a clogged link, 1 s at 300 kbit/s.

**On the Pis** (2026-12-28; browser on a PC in the same network, a TCP page beside
the WebRTC one). Nothing was lost, but the audio stalled where TCP's did not:
~250 ms every few seconds on a Pi 5 on WiFi, 110 - 160 on a cabled Pi 4. Two causes:
- The AF11 mark (the Pi 4's stalls; its way to the PC probably has a radio hop). Changed while
  the same receiver ran, 5 x 15 s each: longest gap 113 ms with it, 66 without,
  78 with AF41, TCP 70.
- On the Pi 5 the page's acknowledgements came 200 - 360 ms late 19 times in 60 s
  (probably its WiFi's power saving, which is on). SCTP's 200 ms timer took each for a dead link and cut its
  window to one packet, which then grew by one an answer: the receiver sent
  nothing for up to 146 ms. TCP's window stays.

Longest audio gap, median of 3 x 15 s, two runs in opposite order (TCP beside: 57 - 98):

| | before | no mark | + timer 500 ms | + 32 packets |
|---|---|---|---|---|
| Pi 4, real array, cable | 162, 136 | 74, 73 | 60, 66 | 62, 79 |
| Pi 5, simulated, WiFi | 260, 252 | 281, 244 | 219, 72 | 62, 71 |

The committed build, WebRTC / TCP beside: Pi 4 (6 x 20 s) 62 - 72 / 55 - 69 ms in
every window. Pi 5 (11 windows): mostly level, but a gap of 158 - 304 ms in 5 of
them, in 1 of TCP's. The log of one such spell: it went on sending through silences
of up to 361 ms, then stopped at ~100 ms for four in a row (the window had shrunk;
probably a packet really lost). TCP stays the steadier choice on such a WiFi.

At 200 kbit/s (3 runs each, old / new) the median went from 415 - 1589 to
176 - 336 ms, the worst stayed 0.6 - 2.7 s.

CPU of kraken_doa, TCP -> WebRTC in turn: Pi 4 90 -> 94 % of a core, two pages 91.5
-> 97, heimdall unchanged; Pi 5 +4 % cycles. 5 more threads, ~2 MB.

Tests: `tests/run.py -k page` (groups `udp` and `modes`). By hand 2026-12-26:
Chromium and Firefox 161; every page journey with WebRTC as the default; a wide
sweep (394 frames over UDP, the 8 completed ones over TCP); analog TV pictures
(52 KB, 15 a second); the port taken by another program; the receiver stopped
with a page connected; 4 pages switching, reloading and sending junk offers for
a minute under ASan / UBSan (clean) and TSan (reports only inside usrsctp's
counters and libdatachannel's teardown).
