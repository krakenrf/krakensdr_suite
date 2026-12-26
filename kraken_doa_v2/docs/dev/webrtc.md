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
  link. 30 tries, at most 500 ms apart; the page decides about going back.
- While a link is being set up, a slow connection (16 KB unsent in the kernel,
  `net_stats::unsent`, Linux) gets no spectra: the answer waits behind them.
- `NET_STATS` totals include the link's payload bytes.

## Page (`WEBRTC` section)

`rtcStart` runs with every connection when chosen. Nothing over UDP for 3 s, or
not up 10 s after the answer: `RTC_OFF`, TCP, and another try after 15 s, 30 s …
5 minutes. Live messages still queued in the WebSocket when UDP took over are
older than what the page has and are ignored (`rtcStale`). The audio keeps 80 ms
in hand instead of 150 (`setBase`), and more when the link needs it, as before.

## Measured

2026-12-26, one page, spectrum + colours + bearings + audio, 20 s each, a
simulated link between browser and receiver (`tc netem` in a network namespace).
"Late" = an audio packet against the earliest one's pace, median / 95 % / worst:

| Link | TCP | WebRTC |
|---|---|---|
| 1 ms, no loss | 20 / 26 / 29 ms | 20 / 21 / 22 ms |
| 15 ms, 2 % lost | 24 / 57 / 111 | 23 / 29 / 69 |
| 50 ms, 5 % lost (3 runs) | 47-66 / 189-246 / 336-389 | 12-31 / 53-84 / 87-421 |
| 60 ms, 10 % lost | 2692 / 5787 / 6515, 8 frames/s | 27 / 232 / 368, 16 frames/s |
| 300 kbit/s | 1640 / 3369 / 3922, 24 frames/s | 148 / 310 / 436, 10 frames/s |

At 200 kbit/s it did not come up in 110 s (the handshake waits behind what TCP
has queued) and the page stayed on TCP: about 250 kbit/s is the least. Frames/s fall over WebRTC because late ones are not
sent; the audio is not thinned (0-25 of 500 packets concealed).

CPU, Pi 5, kraken_doa beside a live receiver, TCP and WebRTC in turn: +2.6 %
cycles, 1-2 points of a core for a page. 5 more threads. Not measured on a Pi 4
(it was in use).

Tests: `tests/run.py -k page` (groups `udp` and `modes`). By hand 2026-12-26:
Chromium and Firefox 161; every page journey with WebRTC as the default; a wide
sweep (394 frames over UDP, the 8 completed ones over TCP); analog TV pictures
(52 KB, 15 a second); the port taken by another program; the receiver stopped
with a page connected; 4 pages switching, reloading and sending junk offers for
a minute under ASan / UBSan (clean) and TSan (reports only inside usrsctp's
counters and libdatachannel's teardown).
