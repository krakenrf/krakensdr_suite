# KrakenSDR Suite V2

Software for the 5-channel KrakenSDR, the 4-channel KerberosSDR and the
KrakenSDR Wideband: radio direction finding, a live spectrum with as many
receivers (VFOs) as you need, audio, a map, and decoders for digital voice,
aircraft, ships, pagers, sensors and more.

V2 is written in C++ instead of Python. It is fast enough to show the
spectrum, play audio and run MUSIC direction finding at the same time on a
Raspberry Pi 4 or 5.

**The suite is in beta.**

It is made of two programs:

| Program | What it does | Web page |
|---|---|---|
| **Heimdall** | Reads the tuners and keeps them coherent (sample and phase calibrated) | `http://krakensdr.local:8070` |
| **KrakenSDR DOA** | Everything you use: spectrum, VFOs, audio, direction finding, decoders, map, recorder | `https://krakensdr.local:8080` |

It runs on the Raspberry Pi 4 / 5 (the main target), x86_64 Linux, Windows
10 / 11 and macOS, natively or (on Linux) in Docker.

## Contents

- [Install](#install)
- [Run](#run), and the [HTTPS certificate](#https-certificate) (once per device)
- [Features](#features)
- [Optional setup](#optional-setup): voice codecs, Voice to Text, the AI assistant, plugins
- [More documentation](#more-documentation)
- [Licence](#licence)

## Install

### Raspberry Pi and Linux

```
git clone https://github.com/krakenrf/krakensdr_suite
cd krakensdr_suite
./install.sh
```

This installs the packages it needs and builds both programs and every
decoder. You may need to reboot afterwards. `WHISPER=1 ./install.sh` also
sets up [Voice to Text](#voice-to-text).

### Docker (Linux)

Use this instead of `install.sh` / `run.sh`:

```
# Docker + Compose (Raspberry Pi OS / Debian trixie; on Bookworm or Ubuntu use
# "curl -fsSL https://get.docker.com | sudo sh" instead)
sudo apt-get install -y docker.io docker-compose
sudo usermod -aG docker $USER          # then log out and back in

# Keep the DVB-T kernel driver off the dongles
echo 'blacklist dvb_usb_rtl28xxu' | sudo tee /etc/modprobe.d/blacklist-dvb_usb_rtl28xxu.conf
sudo modprobe -r dvb_usb_rtl28xxu

git clone https://github.com/krakenrf/krakensdr_suite
cd krakensdr_suite
docker compose up -d                   # first run builds the image (~5 min on a Pi 5)
```

The containers then start at every boot. Don't run the native install
(`run.sh` or its boot service) at the same time. Settings, hardware variants
and troubleshooting are in [DOCKER.md](DOCKER.md).

### Windows 10 / 11

```
git clone https://github.com/krakenrf/krakensdr_suite
cd krakensdr_suite
build_windows.bat                      # installs MSYS2 (the compiler) if needed, builds everything
run.bat                                # starts both programs (run.bat stop stops them)
```

The tuners need the WinUSB driver, installed once with Zadig (one tuner is
enough: Windows applies it to all with the same USB ID). The driver step, options
and troubleshooting are in [WINDOWS.md](WINDOWS.md).

### macOS

Tested on an Intel Mac with macOS 12. It needs the Xcode command line tools
and [Homebrew](https://brew.sh).

```
git clone https://github.com/krakenrf/krakensdr_suite
cd krakensdr_suite
./install.sh                           # Homebrew packages and both programs
./run.sh
```

There is no driver step. The Mac doesn't idle-sleep while the receiver runs
(the display still may). Docker doesn't work on macOS, because its
containers can't reach the Mac's USB devices.

## Run

Connect and power the KrakenSDR, then in any terminal:

```
./run.sh          # both programs in a split terminal (tmux)
./run.sh stop     # stop them
```

Then open the web pages from any computer on the network:

- **KrakenSDR DOA:** `https://krakensdr.local:8080` or `https://PI_IP_ADDR:8080` (note the `s` in https;
  install the receiver's [HTTPS certificate](#https-certificate) once per device, or the browser warns)
  On weak WiFi or a mobile link choose ⚙ Setup Settings → Connection → **WebRTC (UDP)**: the audio and spectrum
  then drop late data instead of falling behind. From outside your network this needs UDP port 8080 forwarded too.
- **Heimdall:** `http://krakensdr.local:8070` or `http://PI_IP_ADDR:8070`

Options:

| Option | Use |
|---|---|
| `--wideband`, `-w` | KrakenSDR Wideband (downconverter) |
| `--kerberos` | KerberosSDR. Calibration is manual: disconnect the antennas and start it from Heimdall's web page |
| `--kerberos_sw` | KerberosSDR with antenna switches, for automatic calibration |
| `--ext_noise` | Add-on antenna array with its own noise source on the CH0 bias tee |
| `NO_TMUX=1 ./run.sh` | No terminal dashboards; log to `logs/` instead |
| `NO_AUTOBUILD=1 ./run.sh` | Don't build first (see below) |
| `USB_RESET=0 ./run.sh` | Don't reset a dongle that stops sending samples (Linux) |

**Automatic build.** If a program isn't built yet, was built for another CPU
(an SD card moved from a Pi 5 to a Pi 4) or is older than a `git pull`,
`run.sh` builds it first. That takes 10-30 minutes on a Pi the first time.
Meanwhile the web addresses above show a progress bar, and they switch to
the real page when it is ready. The build log is `logs/build.log`. If the
build fails, an older working build is started with a warning, or the page
shows the error (for missing packages, run `./install.sh` once).

**Start at boot (Pi).** `./install-pi-service.sh` installs a service that
runs `run.sh` at every boot; `./install-pi-service.sh --uninstall` removes
it. For a hardware variant: `VARIANT_FLAGS=--wideband ./install-pi-service.sh`.

**Version.** The bottom of the KrakenSDR DOA sidebar and the top right of
Heimdall's page show the version of the code, e.g. `r294 · 63a4917` (commit count and commit;
`· modified` = files changed locally; hover for the date and branch). It
follows every `git pull` by itself; `heimdall_v2/heimdall --version` prints it
too. Please include it when you report a problem.

**Restart and shut down from the web page.** At the bottom of the DOA
page's sidebar, **Restart** restarts the software (both programs) or
reboots the computer, and **Shut down** powers it off - unplug a Pi once
its green LED has stopped blinking. Recordings are finished and settings
saved first. What your installation can't do is shown greyed out, with
the reason (Setup Settings → System lists all three): the software restart
needs `run.sh` (or Docker / `krakensdr.exe`); rebooting and shutting down
need the permission `install-pi-service.sh` sets up (on a desktop, a
logged-in user usually has it already; not in Docker). To give only that
permission, without the boot service (e.g. a desktop PC started with
`run.sh`), run `./install-pi-service.sh --power-only` (it asks for your sudo
password once; `--power-only --uninstall` takes it away again), then
restart the software. `KRAKEN_NO_POWER=1 ./run.sh` hides the buttons.

**WiFi country (Raspberry Pi).** Setup Settings → **System** → WiFi country:
pick the country you are in and press **Set** (it decides which WiFi channels
and power the Pi may use). On a Pi set up before this existed, the page shows
the command to run once: `./install-pi-service.sh --wifi-only`.

**Update from the web page.** Setup Settings (the ⚙ at the top right of
the DOA page) → **Update** shows the version running. **Check for
updates** asks GitHub (the branch your clone follows, normally
`origin/main`) what is new and lists the new commits; **Update** downloads
them into the receiver's folder - the same as a `git pull` in a terminal,
but only ever a fast-forward: files you changed on the receiver are kept,
and if the update would overwrite one, or your clone has commits of its
own, the page says so and changes nothing (update in a terminal then). The
new version is built (the automatic build above, with its progress page)
the next time the software starts: right away with **Restart and build**,
or at the next boot with the boot service. Not in Docker (on the host: `git
pull`, `docker compose build`, `docker compose up -d`); on Windows, build
with `build_windows.bat` after updating. `KRAKEN_NO_UPDATE=1 ./run.sh`
hides it.

**Antenna bias tees from the web page.** The **Bias tee** button in the DOA
page's top bar, right of Mode, opens a switch per antenna (and All): DC on
that antenna port for an active antenna or an LNA - only for antennas that
take it. The button turns amber and shows how many are on ("2/5"). heimdall
keeps the setting across restarts (its own page on port 8070 has the same
switches). Not with generic RTL-SDRs or the KrakenSDR Wideband. After
updating, rebuild and restart **both** programs (`./run.sh stop`, then
`./run.sh`): a heimdall that is still running has the old control port, and
the button then says "heimdall is too old for this".

### HTTPS certificate

The DOA page is HTTPS only: browsers allow audio and the microphone only on
a secure page. Each receiver makes its own small certificate authority the
first time it starts and signs the page's certificate with it. Until a
device trusts that authority, its browser warns about the page. **Install
the receiver's certificate once on each device** and the warning is gone,
also after the receiver renews its certificate or gets a new address.

Get the file on the device itself: on the DOA page, click the **⚙** at the
top right (Setup Settings) → **Certificate** → Download CA certificate, or
open `https://krakensdr.local:8080/krakensdr-ca.crt` (your receiver's name;
click through the warning this once). On the receiver it
is `kraken_doa_v2/krakensdr-ca.crt` (`docker-data/kraken_doa/` in Docker).
**Before trusting it, compare its SHA-256 fingerprint** (the device shows it
while installing, or in the certificate's details) with the one the
receiver prints where only you see it: `run.sh`'s and `install.sh`'s
terminal and log, `docker compose logs kraken_doa`, kraken_doa's start
("HTTPS certificate: ... SHA-256 ..."). A page reached through someone
else's network could hand you another one. Then:

- **Windows** (Edge, Chrome): open the file → Install Certificate → Current
  User → *Place all certificates in the following store* → Browse →
  **Trusted Root Certification Authorities** → Finish → Yes. Restart the
  browser.
- **macOS** (Safari, Chrome): double-click the file (Keychain Access adds it
  to the login keychain), double-click **KrakenSDR … CA …** in it → Trust →
  *When using this certificate*: **Always Trust**; close and enter your
  password.
- **iPhone / iPad**: open the link in **Safari** → Allow. Settings →
  *Profile Downloaded* (or General → VPN & Device Management) → Install.
  Then Settings → General → About → **Certificate Trust Settings** → switch
  on **KrakenSDR … CA …**. Without this last step iOS installs the
  certificate but doesn't trust it for websites.
- **Android**: Settings → Security → More security settings → Encryption &
  credentials → Install a certificate → **CA certificate** → Install anyway
  → pick the file (the menus differ between makers; search Settings for
  "CA certificate"). Chrome trusts it then. Firefox for Android only after
  Settings → About Firefox → tap the Firefox logo five times → back in
  Settings → Secret Settings → **Use third party CA certificates**.
- **Firefox** (Windows, macOS, Linux) keeps its own list: Settings → Privacy
  & Security → Certificates → View Certificates → Authorities → Import →
  tick **Trust this CA to identify websites**.
- **Linux** (Chrome, Chromium): Settings → Privacy and security → Security →
  Manage certificates → import it as a trusted authority, or
  `certutil -d sql:$HOME/.pki/nssdb -A -t "C,," -n "KrakenSDR CA" -i krakensdr-ca.crt`
  (package `libnss3-tools`). For curl and other programs:
  `sudo cp krakensdr-ca.crt /usr/local/share/ca-certificates/ && sudo update-ca-certificates`.

Open the page by the receiver's name: the certificate names its host name,
`<name>.local`, `<name>.lan` / `.home` / `.localdomain` / `.home.arpa` when
your network uses that search domain, and `localhost`; any other domain
only through `KRAKEN_CERT_NAMES` (below).

**Narrow or wide.** By default (narrow) the receiver's certificate
authority can vouch only for this receiver's own names: even if its key
leaked, it couldn't impersonate any other site to your devices. Opened by
IP address, the page then still warns (click through). **Wide** (Telemetry
sheet → HTTPS certificate) also covers the receiver's private LAN addresses,
so `https://192.168.1.50:8080` is trusted too - at a price: a leaked key
could then impersonate any `.local` / `.lan` name and any private address
(your router, a NAS) to the devices that installed it. The choice applies at
the next start.

**When devices must install it again**: only when the receiver makes a new
certificate authority - after a new host name, a switch between narrow and
wide, after about nine years, or when you ask for one (⚙ Setup Settings →
Certificate → **New certificate authority**, or `scripts/make-cert.sh
kraken_doa_v2 --new-ca`). `run.sh` then prints a warning, and the
Certificate tab names the old certificate to remove (in the same place it
was installed). A new IP address, another network or a renewal needs
nothing: a name the authority doesn't cover is left out of the certificate
and named in the Certificate tab. That is also what happens when two
receivers on a network are both called `krakensdr` and mDNS announces the
second as `krakensdr-2`: rename one of them. A receiver whose clock is far
behind (a Pi without a clock and no network yet) keeps its certificate
authority and says so in the Certificate tab.

**Your own certificate**: a `kraken_doa_v2/server.crt` (followed by its
chain) + `server.key` the receiver didn't make, or a symlink, is never
touched. More names: `KRAKEN_CERT_NAMES=sdr.example.org ./run.sh`
(comma- or space-separated) - set before the first start, or added later
together with a new certificate authority (the button above), since the
existing one doesn't cover them. A new certificate authority on purpose (say
the old key may have been copied): the same button, or `scripts/make-cert.sh
kraken_doa_v2 --new-ca`, then restart.
Details: `kraken_doa_v2/docs/dev/https-certificate.md`.

## Features

Everything below is on the KrakenSDR DOA page. Each feature has a detailed
description, linked under [More documentation](#more-documentation).

The **top bar** has no captions; an icon marks each control, and its name
shows when the mouse rests on it (on a touch screen: the **?** button, then
tap the control). Left to right: the frequency; **Gain** (an amplifier
triangle, then the gain bar); **Audio** (the speaker button - blue while the
audio is on, a crossed speaker while it is off - then the volume bar). The
gain and volume bars show their value inside and fill up to it: drag in the
box, or turn the mouse wheel over it; **Step**, the tuning step (two marks with a
double arrow); **Mode** (a ring of dots); the **Bias tee** button. With the
KrakenSDR Wideband the **mixer** (a circle with a cross) follows the
frequency. On a phone,
Gain, Audio and Step are in the sidebar drawer, with their names.

### Modes

The **Mode** selector in the top bar (the ring-of-dots icon) picks how the tuners are used:

| Mode | Tuners | Use |
|---|---|---|
| **Coherent** (default) | One phase-calibrated antenna array | Direction finding, beamforming, the web mapper, DoA logging |
| **Wideband** | Side by side, one stitched spectrum (about 5 x 1.9 MHz on a KrakenSDR) | A wide view and the discrete scanner. No direction finding |
| **Independent** | Each its own receiver with its own frequency and gain | One spectrum and waterfall per tuner. No direction finding, no calibration |
| **Sweep** | The chosen tuners step through a frequency range | One spectrum and waterfall of the whole range, up to 24 - 1765 MHz. Not live: no audio, no decoders, no direction finding |

The mode is remembered across restarts. Switching back to Coherent retunes
every tuner to the common frequency and recalibrates. The KrakenSDR Wideband
hardware only has Coherent mode.

**Sweep mode.** The top bar's frequency is replaced by the range, **Start**
and **Stop**, and a button for each tuner. The tuners that are pressed step
through the range together, about 1.9 MHz per tuner and step, and the page
draws one spectrum of the whole range, with a waterfall line for every
completed sweep. More tuners make the sweep faster: the whole 24 - 1765 MHz
takes roughly 4 seconds with five tuners and 20 seconds with one, the FM
broadcast band is swept about ten times a second (measured on a PC and on a
Raspberry Pi 5, which are equally fast at it; the tuners are retuned one
after another on Windows, which is slower). Every tuner that takes part
needs its antenna connected - each covers its own part of the range, and a
tuner without an antenna shows only noise in its part. The **Sweep** box in the
sidebar sets the resolution (Auto picks one from the width of the range and
the dwell, so that every step is still averaged; a finer one can be chosen by
hand - down to 146 Hz for the whole range, which takes about 50 MB more
memory and no more time, and 73 or 37 Hz for a narrower range with a longer
dwell; the list shows which are possible), how long each step is measured
(Dwell, 5 ms at first: longer is smoother and slower, and lets Auto use a
finer resolution; at the finest resolutions a step is a single measurement,
so the trace is noisy until the dwell is raised), and pauses the sweep. The
mouse wheel zooms in as far as the resolution goes, dragging moves the view,
and the waterfall keeps the whole range of every sweep, also of those made
while zoomed in; a change of its colours repaints the lines already there.
**Display resolution** in the Display box sets how much of each completed
sweep is sent to this browser. Fit to the plot (the default) sends only as
many points as the plot is wide. A spacing (for example 37.5 kHz) or Full
(every point) sends the whole range at that detail: a zoom is then sharp at
once, down to that spacing, and the waterfall's lines keep their detail when
they are zoomed into later. The finer, the more network and browser memory it
costs (Full: about 1.8 MB a second for the whole range at 146 Hz, 0.06 MB a
second at Auto - the sets travel compressed, without loss, to about 60 % of
their size; up to 256 MB in the browser). The choice is kept per browser,
and Slow link switches it off. A change affects only the lines that come
after it; the lines already on the waterfall keep their detail. In every
mode, **Data rate** under "Points sent" in the Display box shows how fast
this browser's connection brings data (KB/s or MB/s, over the last 5 seconds;
in sweep mode over whole sweeps, since a sweep's data comes in one burst),
so the cost of a setting can be seen at once. A Linux receiver measures it
itself; elsewhere the page counts what it receives after decompression and
shows it as an upper bound ("≤ 291 KB/s": the link carries less, often about
half).
The pointer shows the frequency and level under it. Gain is one setting for all
tuners - or a gain per **region** of the range, set on the line under the
spectrum: double-click it (on a touch screen: double-tap) to cut the range
there - both parts keep the gain they had -, drag a border left or right to
move it (borders sit between the sweep's steps), right-click a border (press
and hold) to remove it. Click a region (tap) to pick it: the top bar's Gain
then sets that region only, and the line shows each region's gain. So a
broadcast band can stay at the maximum while a busy band next to a strong
transmitter - which at full gain fills with false signals and squashes the
weaker ones, even when the transmitter is just outside it - is turned down.
Removing the last border makes the remaining gain the Gain of every step
again. The Sweep box says what the sweep's gain is ("3 regions, 16.6 - 49.6
dB"), and the pointer shows the gain of the step under it. The Sweep box's
**Levels** chooses how regions of different gain are drawn: *Over noise* (the
default) puts every region's noise at 0 dB, as the live spectrum does, so a
signal's height is how far it stands over the noise of its own region; *One
scale* draws every region on the scale of the highest gain, so a signal keeps
its height across regions and a region turned down shows a higher noise floor -
the sensitivity given up there. The regions are kept by
frequency when the range changes, and are the same for every browser on the
receiver. Nothing is demodulated in this mode; the VFOs and their settings are
kept and come back with the other modes. Going back to Coherent after a sweep
recalibrates the array's phases, which takes a second or two (about half a
minute with an older librtlsdr, whose retunes shifted the tuners' samples
against each other; `./run.sh` brings an older `librtlsdr` clone up to the
fork's latest when it can, and says so when it can't - offline, say -, as
does `./install.sh`).

**Ordinary RTL-SDR dongles.** Without a KrakenSDR or KerberosSDR, the suite
also runs on one or more ordinary RTL-SDR dongles (any serial numbers): just
plug them in and use `./run.sh` without options. Heimdall then starts in
Independent mode, every dongle its own receiver (Wideband too, with two or
more). Coherent mode, direction finding and calibration need a KrakenSDR /
KerberosSDR and are not available, and Heimdall never switches a dongle's
bias tee. Heimdall's page and terminal say "generic RTL-SDR" when this is
the case.

In every mode the mouse wheel zooms the spectrum (up to 32x), and the bar
between spectrum and waterfall can be dragged to change the split. The
**View** button on the spectrum's header opens its display settings: the
dB scale, zoom, and the waterfall's speed, colours and contrast (Auto, or Min
/ Max: the levels shown as the darkest and the brightest colour). In
Independent mode every tuner pane has its own View button, and its
settings are that tuner's own (kept in the browser); the header's View
button then sets all tuners at once. The header's **T0**, **T1**, ...
buttons choose which tuners' panes are shown (Shift-click: only that one;
**All**: every one), and the shown panes get the room. A hidden tuner keeps
running, and the browser remembers the choice. A change of the colours or the
contrast recolours the whole waterfall, the lines already there too. The
camera button next to View saves a picture (PNG) of the spectrum and the
waterfall as shown, with a caption line (mode, frequencies, FFT size, gain,
date and time); in Independent mode each pane has one too. Levels
are drawn in dB above the receiver's noise floor. The receiver remembers
that floor, so a signal that fills the whole band (DVB-T, LTE) still shows
at its real height.

### VFOs and audio

A VFO is one receiver inside the band, from 1 kHz to 2.4 MHz wide. Add as
many as you need: each one demodulates NBFM, AM, WBFM, USB, LSB or CW for
listening in the browser, has its own squelch, and can run a digital decoder.
For USB / LSB put the VFO on the suppressed carrier (the dial frequency); for
CW put it on the signal - it is heard at the CW pitch (700 Hz by default)
through the CW filter (500 Hz), both set on the card of a CW VFO. In Independent
mode a VFO can sit on any tuner's pane.

Point at a VFO's bar to see its signal level in dBFS, its signal-to-noise
ratio and an estimate in dBm at the receiver input.

### Decoders

Tick **Digital decoder** on a VFO and pick a decoder, or **Auto detect**.
Each decoder in use has a tab in the panel under the waterfall (the
**Decoders** button) with its settings, the decoded data and an event log;
**All decoders** at the end of the tabs lists every installed decoder (type
to filter) and shows the one you pick. A tab whose decoder no VFO is running
has an **X** that closes it (nothing is cleared); it comes back when a VFO
runs that decoder, when it has something new, or from **All decoders**. Any
number of VFOs can decode at once.

| Decoder | What you get |
|---|---|
| [P25 Phase 1 and Phase 2](kraken_doa_v2/plugins/p25/README.md), [DMR](kraken_doa_v2/plugins/dmr/README.md), [D-STAR](kraken_doa_v2/plugins/dstar/README.md), [NXDN](kraken_doa_v2/plugins/nxdn/README.md), [Yaesu System Fusion](kraken_doa_v2/plugins/ysf/README.md), [TETRA](kraken_doa_v2/plugins/tetra/README.md) | Networks, talkgroups, radio IDs, callsigns, call activity, GPS positions (DMR, D-STAR), and the voice (see [Digital voice codecs](#digital-voice-codecs)) |
| [M17](kraken_doa_v2/plugins/m17/README.md) (amateur radio digital voice) | Callsigns of each transmission and the voice (Codec 2: see [Digital voice codecs](#digital-voice-codecs)) |
| [MPT1327](kraken_doa_v2/plugins/mpt1327/README.md) | Analogue trunking control channels |
| [Analog FM IDs](kraken_doa_v2/plugins/analog_id/README.md) | CTCSS / DCS tones, MDC1200, FleetSync, 5-tone selcall, DTMF, 1750 Hz tone bursts |
| [Pagers](kraken_doa_v2/plugins/pagers/README.md) | POCSAG and FLEX at every speed. Street addresses in the pages become incidents on the map |
| [APRS](kraken_doa_v2/plugins/aprs/README.md) | Stations, objects, positions, messages |
| [ADS-B](kraken_doa_v2/plugins/adsb/README.md) (1090 MHz) | Aircraft with position, altitude, speed, squawk; a sortable table of all aircraft |
| [UAT](kraken_doa_v2/plugins/uat/README.md) (978 MHz, United States) | Aircraft, rebroadcast traffic, ground stations and their weather / NOTAM text |
| [SSR / Mode S / TCAS interrogations](kraken_doa_v2/plugins/ssr1030/README.md) (1030 MHz) | Spectrum management and interference hunting on 1030 / 1090 MHz: the radars, multilateration stations and aircraft that ask the questions ADS-B answers, each with its interrogation rate and bearing |
| [ACARS](kraken_doa_v2/plugins/acars/README.md), [VDL Mode 2](kraken_doa_v2/plugins/vdl2/README.md) | Aircraft datalink messages: registration, flight, label, text; VDL2 ground stations on the map |
| [Inmarsat Classic Aero](kraken_doa_v2/plugins/inmarsat_aero/README.md) (L-band satellite, 1545-1555 MHz; aircraft at 1626-1660 MHz) | The satellite datalink to aircraft (P channel, every rate, found automatically): log-ons, channel assignments, ACARS messages, ADS-C positions on the map; C channel voice (see [Digital voice codecs](#digital-voice-codecs)); the aircraft's own bursts with a bearing per aircraft. Its **All channels in the spectrum** option decodes every channel of the tuner's whole 2.4 MHz at once and plays every call in it (the VFO is then locked on the band, as for ADS-B) |
| [FLARM / OGN](kraken_doa_v2/plugins/flarm/README.md) (868 / 915 MHz) | Gliders and light aircraft. OGN trackers give a position; FLARM is encrypted, so only its ID and bearing |
| [DME / TACAN](kraken_doa_v2/plugins/dme/README.md) (962-1213 MHz) | Morse ident, channel and its VOR / ILS pairing, TACAN bearing, aircraft interrogations |
| [ILS / VOR / markers](kraken_doa_v2/plugins/ils/README.md) | Localizer and glide slope deviation, VOR radial, marker beacons, Morse idents |
| [Pulse radar](kraken_doa_v2/plugins/radar/README.md) (1215-1400 MHz and others) | Spectrum management and interference hunting: each radar's pulse width, chirp, PRF and PRI pattern, antenna rotation, beam width and bearing |
| [AIS](kraken_doa_v2/plugins/ais/README.md) (162 MHz) | Ships, base stations, aids to navigation |
| [406 MHz distress beacons](kraken_doa_v2/plugins/beacon406/README.md) | EPIRB / ELT / PLB: beacon ID, country, type, position. Self-tests are shown as tests |
| [121.5 / 243 MHz distress beacons](kraken_doa_v2/plugins/beacon121/README.md) | ELT / EPIRB / PLB swept-tone homing, also 406 MHz beacons' homers: carrier, sweep, rate, pauses, Morse letter, a bearing per beacon. AM voice and plain carriers are not beacons |
| [Inmarsat-C / STD-C](kraken_doa_v2/plugins/inmarsat_c/README.md) (L-band satellite, 1530-1545 MHz) | The NCS common channel and the LES TDM channels: network and station identity, EGC SafetyNET / FleetNET messages (navigational and weather warnings, search and rescue, group calls) put together from their packets, repeats shown once |
| [GNSS](kraken_doa_v2/plugins/gnss/README.md) (L1 1575.42 MHz; BeiDou B1I, GLONASS G1 or NavIC L5 by its Band option) | GPS, Galileo, BeiDou, GLONASS, QZSS, SBAS and NavIC satellites: navigation data, a position and time fix, a bearing per satellite; jammers (kind, strength, bearing) and spoofing checks, Galileo OSNMA authentication too. Needs active GNSS antennas on the bias tees |
| [Radiosondes](kraken_doa_v2/plugins/radiosonde/README.md) (400-406 MHz) | Weather balloons (RS41, DFM, M10 / M20, iMet, LMS6, MRZ): position, weather data, flight track, a sounding |
| [ISM devices](kraken_doa_v2/plugins/ism/README.md) (315 / 345 / 433 / 868 / 915 MHz) | About 140 device models: weather stations, tyre pressure sensors, key fobs, alarm sensors, energy meters |
| [LoRa / Meshtastic / LoRaWAN](kraken_doa_v2/plugins/lora/README.md) | Meshtastic's public default channel (text, node names, positions) and the private channels you enter a key for; the clear headers of everything else |
| [Wildlife collars and tags](kraken_doa_v2/plugins/wildlife/README.md) | Each pulsing transmitter by frequency and pulse rate, with mortality and activity changes |
| [RDS / RBDS + SCA](kraken_doa_v2/plugins/rds/README.md) (FM broadcast) | Station name, RadioText, programme type, alternative frequencies; SCA subcarriers, with audio |
| [DAB / DAB+](kraken_doa_v2/plugins/dab/README.md) (digital radio, Band III) | The ensemble, its services and their programme types, date and time; one programme's audio and dynamic label (DAB+ audio: see [Digital voice codecs](#digital-voice-codecs)); every transmitter of the single frequency network by its TII code, with a bearing each |
| [Digital TV](kraken_doa_v2/plugins/dtv/README.md) | DVB-T / T2, ISDB-T, ATSC, DTMB: standard, mode, transmission parameters, an echo profile, a bearing per path |
| [LTE / 5G NR cells](kraken_doa_v2/plugins/cells/README.md) | Each cell's operator, tracking area, cell identity, band and the system information it broadcasts |
| [V.23 telemetry](kraken_doa_v2/plugins/v23_telemetry/README.md) | 1200 bit/s AFSK telemetry frames |

Things to know:

- **Decoders that tune for you.** ADS-B, UAT, the 1030 MHz decoder, AIS,
  GNSS and the 406 MHz and 121.5 MHz beacon decoders put the VFO on their own frequency when picked.
- **Whole-band decoders.** ISM, FLARM, LoRa, pulse radar, Digital TV, DAB
  and LTE / NR cells use the tuner's full 2.4 MHz: tune the receiver to the
  band (DAB: to the block, e.g. 12C = 227.360 MHz). Auto detect leaves out ADS-B and any decoder that needs a wider VFO
  than the one it runs on.
- **Only what is sent in the clear is decoded.** Encrypted calls are shown
  and muted. No keys are guessed or broken: Meshtastic private channels
  (unless you enter the key, below), LoRaWAN payloads and FLARM packets stay
  unread, and of LTE / NR only the
  broadcast system information is read, never anything addressed to a phone.
- **Your own Meshtastic private channels.** For a private channel you are
  authorized to use, the LoRa decoder's **Private channels** setting takes
  the channel's name (a channel without one: its preset's, e.g. LongFast)
  and its key as the Meshtastic app shows it (base64), or the channel's URL.
  The key is kept on the receiver only, hidden, and never shown again; it is
  tried only on that channel's packets. What it decodes is shown live; turn
  **Keep** on for that entry to also write it to the decoder log (off by
  default; a URL's channels share one). The public default key is not taken
  as a private one (its traffic is decoded anyway), and channels with
  authenticated encryption (AES-CCM) are not supported yet. Direct messages
  stay unread.
- **Distress beacons.** If you hear a real 406 MHz beacon, report it to
  your rescue coordination centre with its ID, time, frequency and bearing
  (a 121.5 MHz beacon: its time, frequency and bearing - it sends no ID).
  The receiver reports nothing by itself.
- **Digital squelch.** On a VFO with a decoder, set the squelch to
  **Digital**: it opens only while valid frames arrive, and the bearing is
  computed from those frames alone.
- **On the map.** Tick **Plot on map** in a decoder's tab to show the
  positions it decodes.

### Trunk following

A trunked radio system hands out a traffic channel for each call on its
control channel. Put a VFO on the control channel with its decoder, and the
sidebar's **Trunk Following** box shows the system; switch **Follow calls**
on and the receiver puts a voice VFO with the right decoder on each granted
channel for as long as the call lasts - heard, decoded, logged and with a
bearing like any other VFO. The box lists the calls in progress and the
recent ones (who talks to whom, the channel, how each ended or why it was
not followed); a call's menu stops following it, holds on its talkgroup,
names the talkgroup or makes it Priority / Skip. **Edit** on a system holds
its name, the talkgroup list and the channel table. Voice VFOs are marked
as the receiver's on their cards and on the spectrum and are never saved.
Optionally the receiver also follows calls outside its 2.4 MHz: in coherent
mode it retunes there for the call, calibrates and comes back afterwards
(your other VFOs move with it meanwhile); in independent mode it retunes the
tuners you give it as voice tuners.

Don't know the control channel? **Search bands…** under *Control channels*
in the box sweeps the bands you tick (or ranges you type) and tries every
trunking decoder on each steady carrier; the receiver is away from your
frequency while it runs and comes back at the end (or on **Stop**). What it
finds - and every control channel you tune yourself - lands in a list kept
on the receiver (`trunk_control_channels.json`, saved by itself; Export /
Import in its **…** menu), and **one click on an entry follows it**: D0
becomes the control VFO with the right decoder on it (whatever D0 did is
replaced; it is set to the Digital demod, so you hear decoded voice only, not
the control channel's data; the receiver retunes when it is outside the
band) and following switches on. **Follow it too** adds a further control
VFO for a second channel in the band.

What each protocol needs:

| Protocol | Tune a VFO to | Channel frequencies |
|---|---|---|
| P25 Phase 1 / 2 | a control channel | announced by the system: nothing to enter |
| TETRA | the site's main carrier | announced by the system: nothing to enter |
| DMR Tier III | a control channel (TSCC) | usually sent as numbers only: enter them (one rule like "base + (n - 1) x 12.5 kHz" often covers all). Two networks that send the same network code look like one system: set the DMR decoder's **Network tag** option on one network's control VFOs to keep them apart |
| NXDN (Type-C) | a control channel | always numbers only: enter them |
| MPT1327 | a control channel | numbers only (Band III with the decoder's `plan=mpt1343` option): enter them; the calls are analogue FM |

- **Missing frequencies.** When grants name channels the receiver has no
  frequency for, the box says which ones; **Enter** opens the channel table
  with those channels on top and a rule form that shows what each would get.
  Channels the system announces, and ones the receiver sees a call on twice,
  fill in by themselves. A system's table can also be entered before it is
  heard: the box's ⚙ → **System ahead**, with the system's key as its
  decoder reports it.
- **Calls outside the band.** By default calls are followed inside the
  band the receiver takes in now. Calls outside it are counted, and
  **Centre** retunes to the frequency that holds the control channels and
  most of the system's channels (it asks first). Two options follow them
  anyway, in the box's settings (⚙):
  - **Outside the span** (Coherent mode): the receiver goes to the call's
    channel, calibrates there, follows the call and comes back, calibrating
    again. While it is away the box and the top bar say so (which call,
    since when, when it comes back; **Return now**), all your VFOs move with
    it, and the control channel is not heard unless it fits the new band -
    grants made meanwhile are missed. Each calibration blanks reception for
    about half a second; with **Calibrate there** off the call is heard whole but
    has no bearing. **Longest away** stops an excursion that runs too long.
  - **Voice tuners** (Independent mode): tick the tuners trunk following may
    retune for calls outside every tuner's band; the tuner with the control
    channel stays on it. Up to four calls at once on five tuners; with two
    generic RTL-SDRs, one control tuner and one voice tuner. A voice tuner is
    trunk following's while it uses it: your VFOs on it move with it, and it
    goes back to its own frequency and gain when following stops. With a
    single tuner there is no way to follow calls outside its band.
- **Encrypted calls** are followed and shown (who, where, the bearing) but
  stay muted; nothing is ever decrypted.
- Following pauses while a scanner runs. DMR Capacity Plus and Connect Plus
  calls are not followed.

### Calibration

In Coherent mode Heimdall keeps the tuners in step with the built-in noise
source: it aligns their samples (sample sync) and their phases (phase
calibration) at start, after a retune or a gain change, and when its
periodic check finds a drift. Heimdall's page (port 8070) shows the state
and has **Check Calibration** and **Full Recalibration**.

**Manual calibration.** The KrakenSDR DOA page's **Educational** mode
(operating mode selector) has a **Calibration lab**: its **Manual** switch
stops heimdall's automatic calibration, and you then run each step
yourself - the **Noise source**, **Sync samples** and **Scramble samples**
(moves each channel's samples to a random lag, up to the slider's 10 to
10000 samples, so you can sync them again), **Measure Phase**, **Apply Phase
Corrections** (or both at once: **Measure + Apply Phase Corrections**) and
**Clear** (the raw phase; the sample sync stays) - while watching the
sample alignment, the lag graphs and the DoA. A retune or gain change keeps
the calibration but marks it **stale**; a lost sample sync (coherence loss)
leaves it uncalibrated until you calibrate again. Leaving Educational mode
switches heimdall back to automatic calibration, and heimdall always starts
automatic; heimdall's page shows a "Manual calibration (Educational mode)"
banner while it lasts. Scripts can do the same over the control port (8092,
`set_calibration_mode`). A KerberosSDR without antenna switches
(`--kerberos`) is always manual.

**Restart heimdall** (at the bottom of the calibration card) stops Heimdall
and starts it again: the dongles reopen with new, unsynchronised sample
lags (and calibrates them again). It needs Heimdall started by
`run.sh`, Docker or `krakensdr.exe`. The **Cross-Correlation** graphs have
a **Zoom** setting: **Auto** keeps lag 0 and the correlation peak in view,
so you can watch the peak walk to 0 while Sync Samples runs; each graph's
title shows the peak's lag.

**For MATLAB, GNU Radio and other external tools.** The same steps are
JSON commands on port 8092 (`set_calibration_mode`, `set_noise_source`,
`calibration_step`, `apply_calibration`, `clear_calibration`, and
`shift_lags` / `scramble_lags` to move the lags by chosen or random
amounts; the status
there reports the state, the lag of every channel in samples and the
measured phase and gain), and the IQ stream on port 8091 says in its header
whether the samples are calibrated (the state's low byte; bit `0x4000` =
manual mode, `0x200` = stale). Details:
[heimdall_v2/README.md](heimdall_v2/README.md) and
[the protocol documents](gr-krakensdr_v2/docs/).

### Direction finding

Direction finding needs Coherent mode.

- **Live bearing.** MUSIC DoA for every VFO, as a plot and as a lobe and
  bearing line on the map.
- **Educational mode** (top bar → Mode → **Educational**): Coherent mode
  for teaching. The page keeps what is about the array and direction
  finding - the spectrum, the VFOs, MUSIC DoA and its array settings,
  Beamforming, the IQ recorder, Display, Bearings - and hides the rest
  (decoders, transcription, scanners, saved frequencies, Signal ID, the
  map, Station, drive mode). DoA is switched on, and every VFO's DoA
  plot shows four direction-finding methods at once, all computed from the
  same antenna covariance, so they can be compared side by side - with
  the curves over angle, each method's peak and -3 dB width, and the
  covariance's eigenvalues under the plot. **Bartlett** (delay-and-sum)
  steers the array's beam around: robust, but its lobe is as wide as the
  array is small, so two transmitters closer than about a beamwidth merge
  into one peak. **Capon** (MVDR) forms, for each direction, the beam that
  passes it and suppresses everything else: narrower peaks, separates close
  sources at good SNR. **MEM** (Burg's maximum entropy, referenced to
  ANT0) gives sharp peaks, sometimes with spurious ones. **MUSIC** uses the
  noise subspace: the sharpest peaks, but it needs the number of sources
  (**Sources**) right and fails on coherent sources (a reflection of the
  same signal). Things to try: two transmitters on one channel at close
  bearings (Bartlett shows one lobe, the others two), a weak signal, the
  wrong number of sources, more averaging. The eigenvalue bars show how
  many signals stand above the noise. **Simulation** needs no
  transmitter and no calibration: choose **Simulated** for a computed signal
  at any bearing, then add multipath and phase errors. Display only: logging, the map and
  everything else use MUSIC.
- **A bearing per transmitter.** When a signal names its transmitter (a
  radio ID, callsign, aircraft address, ship, sonde serial, cell ID ...),
  each one gets a bearing from its own transmissions only. Several radios
  on one channel no longer blur into one bearing. Pick a transmitter in the
  map's **DF** panel. On a repeater's output every radio's bearing is the
  repeater's: listen on its input frequency to find the radios.
- **Finding a transmitter while driving.** The map collects a bearing every
  15-60 m of driving and builds a heat map with the most likely position
  and its 95 % ellipse. It needs the station's position and heading
  (Station Information → GPS, through gpsd), and the array's ANT0 must face
  the front of the vehicle. The heat map's bearings are the DoA
  recording's **data points**: **Setup Settings → Timeline**
  (the cog; the map's **DF** panel has a line that opens it) sets **A
  data point every** - **by distance** (every so many metres driven; empty
  = automatic, 15-60 m, or 5-1000 m) for driving, or **by time** (every
  0.1-3600 s) for a station that stands, such as a GPS with a compass. A
  replay of the recording gives the same heat map. A burst heard while
  driving gives a point on the map; a station that stands or crawls logs a
  row at most every 90 s, off the map (also with a compass).
- **A phone, tablet or laptop as the GPS and compass** (Station Information →
  **Position source** → **Mobile device**): open the page on it, switch **Use
  this device** on and allow what the browser asks. **Sensor** chooses **GPS**, **GPS +
  gyroscope** (for a device fixed in a vehicle: after a short straight drive
  the heading follows every turn at once), **GPS + compass** or
  **Compass** alone, which turns a station whose position you enter or drag
  on the map. Point the top of its screen the way the array's front
  (ANT0) faces, away from metal: in a car the compass is unreliable, GPS
  alone is better. Keep the page open; it keeps the screen on.
- **A fixed station** - a **Static** location with its heading, or a GPS
  standing still with the array's heading typed in (Station Information →
  **Heading**, shown for KrakenPi GPS; empty = from the GPS) - builds its
  heat map by time on its own, a data point every second (**A data point
  every** changes it); nothing else to set. Its heat map shows the direction (a
  wedge), not a position. A typed heading is only true while the array
  stands: while the GPS says the station moves, no bearings are collected
  - clear it to drive.
- **Drive mode.** For direction finding from a vehicle: the **Drive**
  button at the foot of the rail (on a phone: in the sidebar's Panels box),
  or the page's address with `#drive` at the end - bookmark it on the
  phone or tablet on the dashboard. The map fills the screen and follows
  the vehicle; one big readout shows the selected VFO's bearing - an arrow
  from the vehicle's front (up = straight ahead), the bearing from north in
  large digits and a word (ahead left, right, behind ...) - with the signal
  level and the confidence, or why there is no bearing. Big buttons: the
  previous / next VFO, audio on / off, Follow, reset the bearings, zoom,
  the map's layers, **Day** (a light, high-contrast look for daylight) /
  **Night**, **Navigate** (turn-by-turn directions, see [Map](#map)), and
  **Exit** (or Esc). The screen stays on while it is open
  (browsers with the Screen Wake Lock API). The rest of the page comes back
  as it was.
- **Range from signal strength.** From one bearing, the signal's level and
  your estimate of the transmitter's power, the map shows how far away the
  transmitter probably is, using the terrain. It is only as good as the
  power estimate and the receiver's level calibration.
- **Timeline.** The **Timeline** button on the rail opens one timeline of
  every VFO's bearings - live, and as far back as the receiver's **DoA
  Recording** keeps (hours to days). The graph shows the bearing (down)
  over time (across); the lobe beside it is the moment at the playhead. In
  **LIVE** it follows the present; click on the graph and the playhead
  goes into the past (drag the playhead to move it) - the map then draws
  that moment's bearing from where the station was, and **LIVE** brings
  it back. The transport
  under the graph: **previous / next heard** (from the playhead), play /
  pause, the speed, the playhead's time (press it to type a date and time)
  and **LIVE**. Keys in the window: Space play / pause, Left / Right one
  column, Shift + Left / Right previous / next heard, End or L LIVE. The
  wheel zooms, a drag (or Shift + wheel) moves the view; touch: pinch and
  drag. **View** (also with a file open) sets the colour scale, the peak
  line and the bearing frame (as recorded, relative, from north by GPS /
  compass / fixed heading).
  - **Lanes**: one per decimator under the graph, a block per frequency it
    was on; press a lane to show it, a block's frequency to follow that
    frequency on every lane (**Frequencies** lists them all; the
    frequencies no VFO is on now are under **Earlier**).
  - **IDs**: where a decoder reports IDs (aircraft, radios ...), thin rows
    under the selected lane, chips beside the lobe and the **IDs** list.
    Pick one and the graph, the lobe, the map and previous / next heard
    follow that ID on every frequency.
  - **Ranges**: Shift + drag (Ctrl / Cmd + drag; on a touch screen the
    range button, then drag) selects a range of time; the map then shows
    the selected ranges' heat map by itself (the station's track, the
    bearings and where the transmitter probably is - at a fixed station the
    **combined bearing** of those moments), and the bar above the graph
    offers **Export…** (CSV or SQLite), **Zoom to it** and **Clear**.
  - **Heatmap Window**: the map's heat map holds this many minutes of
    bearings (default 180; the Map's DF panel or Setup Settings → Timeline) -
    live, and in the past up to the playhead.
  - **Recorded audio**: when the receiver records audio with the bearings
    (**Rec: Audio** on the window's top line), playing the past at 1x plays it in step
    with the playhead (the speaker beside the speed turns it on / off, the
    next button skips silence). **Mark** (or M) adds the transmission you
    just heard to the ranges - select by ear; pressed again it takes it out.
    **Audio quality** (Setup Settings → Timeline) trades sound for disk
    space; it applies to audio recorded from then on. Recording pauses while
    less than 512 MB of the disk is free, and goes on by itself after.
  - **Recordings**: the timeline shows one recording at a time. **New**
    starts an empty one; **Recordings** → **Show** shows an earlier one (**LIVE** returns),
    **Show all** every recording on one timeline.
  - **A file**: **…** → **Open a recording file…** lists this receiver's
    exports and archived days, or opens a file from your computer - a drive
    logged by the KrakenSDR Android app (CSV or SQLite) or a DoA Recording
    file (also by dropping it on the window or the map; it is read in your
    browser, not uploaded). It opens in the same timeline with its own
    speeds (0.5x - 500x), Left / Right step it row by row, its track,
    bearings and heat map are drawn on the map (the map's **Layers** →
    **Replay** switches those drawings). The window keeps its live top line
    and says **Loaded data: <name> · read only**; **Close** or **LIVE**
    goes back to live. A file on the receiver (an export, a saved
    recording, a DoA log) can be opened with **Continue writing** instead of
    **Read only**: the new bearings (and, for a saved recording, the audio)
    are added to that file from then on - **· writing** - until it is
    closed; the receiver keeps its own recording too. A file from your
    computer always opens read only.
  - The graph can show the **relative bearing** (from the array's front) or
    the **bearing from north** by the heading recorded, the GPS course, the
    compass or a fixed heading (**View**).
- **Array calibration from aircraft** (experimental). ADS-B aircraft report
  where they are, so they can calibrate the cable lengths, antenna positions
  and rotation of the array: sidebar → **Experimental**.

### Map

The **DoA & Map** button on the rail at the right edge of the page shows
or hides the right-hand pane; its **Map** tab is a street or satellite map
(outside coherent mode the pane is only the map, and the button says "Map").
The map's **Layers** button (top left) picks the base map and turns on or off
what is drawn on it - tracks, masts, the DoA lobes, bearing lines and heat
map - and the tools: Viewshed and Range (a panel of their own) and Replay
(the drawings of a file or a range opened in the Timeline).

- **Decoded positions**: aircraft, ships, APRS stations, radios sending
  GPS, sondes and more, with their tracks. Click a marker for its details.
- **Your own markers**: right-click (long press on a touch screen) →
  **Add Marker**. A marker lists the saved frequencies at that place.
- **Search** (the magnifier): coordinates in any usual form, UTM, MGRS, Maidenhead
  locators and map links work offline; addresses and places are looked up
  online. Home goes to the station, the target to the estimated transmitter.
- **Masts**: the radio masts and towers mapped in OpenStreetMap.
- **Viewshed**: the ground in line of sight of the station's antenna, over
  the terrain, up to 1000 km.
- **Viewshed Signal mode**: coverage of a transmitter you place, also
  beyond the line of sight (ITU-R P.1812, Longley-Rice or free space), and a
  path loss analysis between two points with the terrain profile and the
  link budget.
- **Incident map**: street addresses in pager messages, looked up online
  and shown as markers for 24 hours.
- **The station**: click and drag it to move it, or right-click →
  **Set station here**.
- **Map provider**: OpenStreetMap and Esri imagery, USGS The National Map
  (USA) and Sentinel-2 cloudless 2016 (EOX, the whole world) need no key.
  With your own API key you can switch to LINZ Basemaps (New Zealand),
  Mapbox, Google Maps, Azure Maps, MapTiler, Thunderforest, Stadia Maps,
  HERE or any tile URL: the **Map** tab of **Setup Settings** (the cog at
  the right of the top bar). The provider and key are kept in that browser
  only, and **Test** checks the key before you save it.
- **Vector map**: Layers → Base map also has **Vector** - OpenStreetMap
  as a vector map from the internet (VersaTiles' free tile server,
  tiles.versatiles.org; no key): sharp at every zoom and lighter on data
  than picture tiles. Street stays the default. **Vector Style** (Auto /
  Light / Dark) sets its colours, and those of a saved vector map. If the
  server doesn't answer or its map can't be used, a saved map that covers
  the view or else Street is shown in its place; when the server answers
  again, Vector comes back by itself. Another server of the same kind can
  be set in the **Map** tab of **Setup Settings** ("Vector layers server").
- **Offline maps** (Layers → Tools): keep parts of the map in the receiver,
  so it works in the field without internet - in every browser that opens
  the receiver. **Download a map** stores OpenStreetMap as a vector map
  (sharp at every zoom, a light and a dark style): take the view on screen
  or find a place by name - a city, a state, a country -, pick the detail,
  and your browser reads the parts it needs of the VersaTiles map file
  (download.versatiles.org, free) and hands them to the receiver. Do it
  while the browser reaches both the internet and the receiver, and keep
  the page open until it is done; **Resume** carries on after a break. The
  map then shows up in Layers → Base map as "OpenStreetMap (vector)" and is
  drawn in the browser by MapLibre GL, which the receiver serves itself.
  You don't have to pick it: where it covers the whole view it is drawn in
  place of an online street map (Street or Vector), without asking the
  internet (Layers → Base map → **Use saved maps**, on by default), and
  when an online map doesn't answer, whatever saved map covers the view is
  drawn instead of a grid.
  **Save this view** stores the base map shown, for the area
  on screen, down to the detail you pick; your browser fetches the tiles,
  so keep the page open until it is done. It is offered only where the map
  source allows it: USGS, Sentinel-2 cloudless 2016, LINZ, and a custom tile
  URL (your own tile server, or one whose terms allow saving). OpenStreetMap's
  tile server, the Vector layers' server (use **Download a map** for that
  map), Esri, Mapbox, Google, Azure and HERE don't allow it; MapTiler,
  Thunderforest and Stadia Maps allow it only on paid plans or contracts,
  with conditions a receiver that shows the maps to other browsers doesn't
  clearly meet - so it isn't offered for them either. Or **Add file**: an MBTiles file - raster tiles
  you made yourself (QGIS, GDAL), or a ready-made OpenStreetMap vector map
  of a whole region: Geofabrik's download pages (download.geofabrik.de)
  offer one for many countries, states and cities as
  `<region>-shortbread-1.0.mbtiles` (Berlin 49 MB, California 850 MB). A
  large file is quicker copied straight into the receiver's `offline_maps`
  folder, which works for every MBTiles file. Saved maps show up in Layers →
  Base map. A badge beside the Layers button says where the map in view
  comes from: **Offline map** (this receiver - it works without internet),
  **Online map** (the internet), **Online + saved** (partly a saved area)
  or **No internet**. All of it
  lives in that folder on the receiver, one file per map, so the maps
  travel with the receiver and can be copied to another one.
- **Directions** (turn by turn, without internet): right-click (long press
  on a touch screen) the map → **Directions to here**; a marker, a search
  result and a transmitter in the **DF** panel have a **Directions** button;
  in drive mode **Navigate** → **To the transmitter** (the estimate for the
  VFO shown) or **Pick on the map**. The receiver works out the route from
  its own road data and the station's GPS position (Station Information →
  GPS; **Mobile device** takes the position of the phone or tablet showing the
  page). The map shows the route and a Directions panel lists the steps;
  your browser speaks them (**Voice** switches that off) and the radio's
  audio is lowered meanwhile. Leave the route and a new one is worked out
  by itself. In drive mode a card shows the next turn and the map turns
  with the heading and tilts like a car navigator: the round compass button
  switches between north up and heading up, the button beside it between
  tilted and top down. Dragging the map only turns **Follow** off - the
  view stays as it is; **Follow** brings the vehicle back.
  Directions need **road data** for your region, once: Layers → Offline
  maps → **Road data**, type the country or region (or take the one
  offered for the map's view) and press **Download**. The receiver
  downloads the region's OpenStreetMap extract from Geofabrik
  (download.geofabrik.de, free) and prepares it - for New Zealand 408 MB
  downloaded, 61 MB kept, prepared in under half a minute on a PC and about
  two minutes on a Raspberry Pi 4. A receiver without internet takes the
  extract as a file instead (**Add file**, an `.osm.pbf` from Geofabrik's
  pages). Road data is not the map's picture: for a map without internet
  also use **Download a map** above.

Map tiles, terrain, masts and address lookups come from the internet,
loaded by your browser (road data is downloaded by the receiver). Without a
connection the map shows what Offline maps keeps, and elsewhere a plain
latitude / longitude grid.

### Saved frequencies and scanning

The sidebar's **Saved Frequencies** box keeps your list on the receiver
(`kraken_doa_v2/saved_frequencies.json`), so every browser sees it. An
entry has a name and a frequency, and
optionally a category, a location (a map marker), how to receive it (demod,
bandwidth, gain, decoder), a tone or code and notes. Click an entry to tune
the selected VFO to it. Entries are also marked on the spectrum.

To scan, tick entries or whole categories and press **Scan**. The
selected VFO goes to each ticked frequency that is active and is heard until
it ends. Every ticked frequency inside the band is watched at once; the
receiver retunes only for other bands. The receiver does the scanning, so it
carries on with no browser open. Options include a VFO of its own for each
active frequency, so that all are heard, decoded and transcribed at once.

### Signal ID

With **Signal ID** on (its box in the sidebar), the receiver labels every
signal it finds in the band with its type - DMR, POCSAG, NFM voice, LoRa,
ADS-B, DAB and more - right above the signal on the spectrum, and lists them
in the box. Click a label to tune the selected VFO to that signal with the
right decoder, demod and bandwidth. It looks at half a second of one tuner
every few seconds, a few percent of one core, and needs the model file
`kraken_doa_v2/sigclass.model`. In Sweep mode the tuners hop too fast to
look at one band, so for each look the sweep waits half a second on one
step (the box says so; at most 15 % of the sweep's time, busy steps first).
The labels appear on the sweep's spectrum; a click on one zooms in on the
signal - nothing is tuned in that mode. This needs heimdall and the
receiver from the same version; with an older heimdall Signal ID stays
paused in Sweep mode.

### Recording and logging

- **IQ & Audio Recorder**: the calibrated IQ samples of every antenna
  (the whole 2.4 MHz, or one VFO's band) as a [SigMF](https://sigmf.org)
  recording - in Independent or Wideband mode each tuner's samples at its
  own frequency - and VFO audio as WAV or Opus. **Open** plays an IQ recording
  back through the receiver as if the antennas picked it up again. The
  full band is 24 MB/s with 5 antennas, too fast for an SD card: use a USB
  SSD or record one VFO's band. IQ recordings include the station's position
  and GPS track; untick "Include the station position" before
  recording something you will share. Format:
  [SIGMF.md](kraken_doa_v2/SIGMF.md).
- **Decoder Logging**: allow it once (the ⚙ Setup Settings button,
  Decoder Logging, switch on "Allow logging to disk"), then pick what to
  keep where the data is: a decoder's **Logging** in its tab under the
  waterfall - **Log** (its events, messages, positions, incidents) or
  **Log All** (also raw frames and the messages a control channel repeats)
  - and the Transcription panel's **Logging** for voice transcripts. A
  folder per decoder in `kraken_doa_v2/decoder_logs/` (or a drive you pick)
  with one JSON-lines file per day (`adsb/adsb-2026-11-19.jsonl`; the
  transcripts in `transcripts/`). A finished day stays a plain file for
  **Keep** days (7 by default), is then gzipped and kept for **Then
  compressed** days (30 by default: days 8 - 37), then deleted. Read a
  compressed day with `zcat adsb/adsb-2026-11-01.jsonl.gz` (or `zgrep`).
  How often an aircraft's or a ship's position is written is the decoder's
  **Positions every** (in its tab, beside Logging).
- **DoA Recording**: every VFO's bearings, always kept in coherent mode up to one
  size limit for bearings, audio and spectrum together (1 GB, the oldest goes
  first), or for the last hours or days (**Limits: By time**, for a big disk) (the **Timeline**; **Rec: Audio** at the top of the window adds the
  audio, the settings in Setup Settings → Timeline); any span or range exported to CSV or
  SQLite (**Export**).
- **Voice to Text**: tick **Transcribe** on a VFO and what is said there
  is written down by a speech-to-text model running on the receiver. No
  account, nothing sent anywhere. It works on analog voice and on decoded
  digital voice, and keeps each transmission's time, radio ID, bearing and
  audio. Set it up once: [Voice to Text](#voice-to-text).

### AI assistant

The **Assistant** column on the right is a chat with an AI agent (Claude
Code) that sees and controls the receiver. It can:

- answer questions about what the page shows: "what is the signal on D0?",
  "which aircraft did we hear in the last hour?";
- work out who is transmitting, from the decoded data, your saved
  frequencies, your own files in `kraken_doa_v2/ai/knowledge/` and the
  internet;
- do things: "put a DMR decoder on 439.475", "look for an active weather
  balloon";
- draw on the map: licensed sites, bearing lines, line-of-sight checks;
- write a decoder plugin for a signal: capture, analyse, write, build, test.

A **Read only** switch stops it changing anything. It is off until you set
it up: [AI assistant setup](#ai-assistant-setup).

## Optional setup

### Digital voice codecs

A decoder can play the voice of a call: set the VFO's **Demod** to
**Digital** on its card - the VFO is then heard (its speaker and the top
bar's audio go on). Encrypted calls can't be decoded.

| System | Voice codec | Needs |
|---|---|---|
| P25 Phase 1 | IMBE | nothing - built in |
| P25 Phase 2 (TDMA) | AMBE+2 | mbelib, installed by you |
| DMR | AMBE+2 | mbelib, installed by you |
| D-STAR | AMBE | mbelib, installed by you |
| NXDN (NXDN48 and NXDN96) | AMBE+2 | mbelib, installed by you |
| Yaesu System Fusion (C4FM) | DN and V/D mode 1: AMBE+2; VW: IMBE | DN / V/D mode 1: mbelib, installed by you; VW: nothing - built in |
| TETRA | ACELP | the ETSI reference codec, built by you |
| Inmarsat Classic Aero (C channel) | AMBE 4.8 kbit/s | libaeroambe's mbelib, built by you |
| M17 | Codec 2 3200 / 1600 | libcodec2, installed by install.sh and in the Docker image; on Windows by you |
| MPT1327 | analogue FM | nothing - listen to the traffic channel with NBFM |
| DAB | MPEG Layer II | nothing - built in |
| DAB+ | HE-AAC v2 | libfdk-aac, installed by you |

The AMBE and TETRA codecs are not shipped with this software: AMBE+2 is
commercially licensed (DVSI), and the ETSI codec may not be redistributed.
You can build them yourself for personal use; whether that is allowed where
you live is your responsibility. Nor is the AAC decoder for DAB+ (Fraunhofer
FDK AAC, libfdk-aac): install it from your system's packages. Codec 2 for
M17 is free software (LGPL) and comes from your system's packages too, but
install.sh installs it for you and the Docker image has Debian's; on
Windows you add its DLL yourself. **Setup
Settings → Decoders** (the cog at the right of the top bar) shows which
codecs are installed.

The Yaesu System Fusion decoder was written from Yaesu's standard and
checked against another decoder (dsdcc) and against off-air recordings of
DN and VW calls: every frame decoded, and both voices come out as
intelligible speech (DN through mbelib, VW through the built-in IMBE). V/D
mode 1 voice hasn't been heard from a real radio yet.

The P25 decoder tells Phase 1 and Phase 2 apart by itself, on the same VFO.
Phase 2 was checked against off-air recordings of sites (traffic and
control channels); what the radios themselves send on Phase 2 has only been
tested with the decoder's own test signals, as no recording of it could be
found.

The Inmarsat decoders were checked against recordings and off air on a
Raspberry Pi 5 with one patch antenna (Inmarsat-4 F1): Inmarsat-C's NCS
and LES channels with real EGC messages, Classic Aero's P channels at 600,
1200 and 10500 bit/s. Aero voice was checked on real calls by measurement,
not by listening: the channel decodes, the codec accepts its voice frames,
and the decoded sound of a clean three-minute call has the structure of
speech (syllable-length voiced stretches, one speaker's smoothly moving
pitch, talk spurts between pauses), which the same path fed random bits
does not have. A satellite sends only the ground-to-aircraft half of a
call, so long silences are normal.

**P25 Phase 2, DMR, D-STAR, NXDN and Yaesu System Fusion (DN, V/D mode 1): mbelib**

```
sudo apt-get install -y git cmake build-essential
git clone https://github.com/szechyjs/mbelib.git
cd mbelib && mkdir build && cd build
cmake .. -DDISABLE_TEST=ON
make -j3
sudo make install
sudo ldconfig
```

kraken_doa finds `libmbe.so.1` in the system library path. Set
`KRAKEN_MBELIB=/path/to/libmbe.so.1` to use one elsewhere. Fusion's DN
voice needs mbelib's `mbe_processAmbe2450Dataf`; a library without it plays
no DN voice (the decoder's voice status says so).

**Inmarsat Classic Aero (C channel voice): libaeroambe's mbelib**

The Aero codec is not in the standard mbelib. libaeroambe carries an mbelib
1.3 with it added (`mbe_processAmbe4800x3600Framef`); only that folder is
needed, without Qt:

```
sudo apt-get install -y git cmake build-essential
git clone https://github.com/jontio/libaeroambe.git
cmake -S libaeroambe/mbelib-master -B build-aeroambe -DCMAKE_BUILD_TYPE=Release
cmake --build build-aeroambe -j3
export KRAKEN_AERO_AMBE=$PWD/build-aeroambe/libmbe.so.1
```

Set `KRAKEN_AERO_AMBE` where kraken_doa is started (`none` turns the voice
off). Without it the decoder also tries `KRAKEN_MBELIB` and the system's
`libmbe.so.1`, and uses the first one that has the Aero function - so
installing this build in place of the standard mbelib
(`sudo cmake --install build-aeroambe && sudo ldconfig`) serves every
decoder; in Docker, put it in `docker-data/codecs/` as `libmbe.so.1`. The
decoder's "Voice codec" line says which library it found.

**TETRA: the ETSI codec, with osmo-tetra's patches**

```
sudo apt-get install -y git build-essential unzip patch wget
git clone https://github.com/osmocom/osmo-tetra.git
cd osmo-tetra/etsi_codec-patches
wget -O etsi_tetra_codec.zip https://www.etsi.org/deliver/etsi_en/300300_300399/30039502/01.03.01_60/en_30039502v010301p0.zip
md5sum etsi_tetra_codec.zip     # must be a8115fe68ef8f8cc466f4192572a1e3e
sh ./download_and_patch.sh      # unpacks and patches the zip downloaded above
cd ../codec/c-code
make
sudo install -m 755 cdecoder /usr/local/bin/tetra-cdecoder
sudo install -m 755 sdecoder /usr/local/bin/tetra-sdecoder
```

kraken_doa runs `tetra-cdecoder` and `tetra-sdecoder` from the PATH. Or set
`KRAKEN_TETRA_CODEC_DIR` to a folder holding `cdecoder` and `sdecoder`.
TETRA voice plays about half a second late, and only on cells without air
interface encryption.

**DAB+: libfdk-aac**

```
sudo apt-get install -y libfdk-aac2
```

On Debian the package is in the `non-free` component (enable it in the APT
sources, then `sudo apt-get update`); Raspberry Pi OS normally has it
enabled, Ubuntu has it in `multiverse`. Older releases ship `libfdk-aac1`,
which works too. macOS: `brew install fdk-aac`. Set
`KRAKEN_AAC_LIB=/path/to/libfdk-aac.so.2` to use one elsewhere (`none`
turns it off). Without it the DAB decoder still shows everything of a DAB+
service except its audio.

**M17: Codec 2 (libcodec2)**

install.sh installs it. By hand:

```
apt-cache search --names-only '^libcodec2-[0-9.]+$'   # the name your system has
sudo apt-get install -y libcodec2-1.2
```

The package name carries the library's version: `libcodec2-1.2` on Debian 13
(trixie) and Ubuntu 24.04 or later, `libcodec2-1.0` on Debian 12 (bookworm)
and Ubuntu 22.04, `libcodec2-0.9` on Debian 11. Raspberry Pi OS uses the
name of the Debian release it is built on; Ubuntu has them in `universe`.
Only the runtime library is needed, not `libcodec2-dev`. macOS:
`brew install codec2`. Set `KRAKEN_CODEC2_LIB=/path/to/libcodec2.so.1.2` to
use one elsewhere (`none` turns it off; a path that doesn't load falls back
to the system's). Without it the M17 decoder still shows everything of a
transmission except its voice.

After installing a codec, restart the KrakenSDR software (`./run.sh`, or
reboot when it runs as a service).

**Docker.** The image already contains Codec 2 (M17). Build the other
codecs on the host as above (the `sudo make install` / `install` steps can
be skipped), copy the ones you built into the container's data folder and
restart the client:

```
sudo mkdir -p docker-data/codecs
sudo cp -L mbelib/build/libmbe.so.1 docker-data/codecs/
sudo cp osmo-tetra/codec/c-code/cdecoder osmo-tetra/codec/c-code/sdecoder docker-data/codecs/
sudo cp -L /usr/lib/$(uname -m)-linux-gnu/libfdk-aac.so.2 docker-data/codecs/   # DAB+, after installing libfdk-aac2 on the host
docker compose restart kraken_doa
```

**Windows.** The same codecs, built or installed in MSYS2 (Codec 2: its DLL
and the two it needs): see [WINDOWS.md](WINDOWS.md).

### Voice to Text

Voice to Text uses [whisper.cpp](https://github.com/ggml-org/whisper.cpp)
with OpenAI's Whisper models, on the receiver itself. Set it up once (about
10 minutes on a Pi 5):

```
cd krakensdr_suite/kraken_doa_v2
make whisper
```

This builds the helper and downloads the default model (base.en, 142 MB).
No restart is needed: tick **Transcribe** on a VFO. `WHISPER=1 ./install.sh`
does the same during the install.

| Model | Download | On a Pi 5 | |
|---|---|---|---|
| tiny.en | 75 MB | ~5x faster than real time | least accurate |
| base.en | 142 MB | ~2-3x faster than real time | the default |
| base.en-q8_0 | 78 MB, made on the receiver from base.en | not measured yet | about 15 % less CPU than base.en, about as accurate |
| base.en-q5_1 | 57 MB | about the same | less memory |
| small.en / small.en-q5_1 | 466 / 181 MB | ~2x slower than real time | most accurate on a Pi; for quiet channels |
| small.en-q8_0 | 252 MB, made on the receiver from small.en | not measured yet | about 25 % less CPU than small.en, as accurate |
| tiny, base, small (+ -q5_1) | as above | as above | any language, or translated to English |

Get other models in **Setup Settings → Voice to Text** (the cog at the
right of the top bar; **Get**), or with
`transcribe/setup.sh --models-only small.en` (`transcribe/setup.sh --list`
shows them all). The two q8_0 models are not downloaded as such: **Get**
downloads base.en / small.en (unless you have it) and converts it on the
receiver, then deletes the download again. That tab also shows whether
Voice to Text is set up (and what to run while it is not), and sets the CPU
cores the model may use (1 or 2 use the least CPU in total; more finish each
transcript sooner but use more CPU altogether) and the "Words to expect":
callsigns and names spelled as you want them.

- Transcripts appear in the **Transcription** panel (its button is on the
  rail at the right edge of the page) a few seconds after each
  transmission ends. Long transmissions and broadcasts come in parts.
- **Live text** (in the same tab, off by default) shows the words while
  someone is still talking, updated every second; the final transcript
  replaces them when the transmission ends. It costs CPU: the model runs
  all the time while someone talks, 4 to 6 times the CPU of transcribing at
  the end. On a Pi 5 use base.en-q8_0 and expect about 1.5 to 2 of its 4 cores
  while someone talks, the words 1.5 to 2 s behind (estimated).
- In Coherent mode with DoA on, each transcript keeps its bearing. Click it
  to draw that transmission's lobe on the map.
- While the model is busy, transmissions wait in a queue. If they pile up,
  give it more CPU cores, use a smaller model or transcribe fewer VFOs.
- The audio is kept as Ogg Opus (about 7 MB per hour of speech) in the
  Decoder Logging folder, at most 2 GB, and follows its "Keep" days
  (⚙ Setup Settings, Decoder Logging; the audio is not kept for the "Then
  compressed" days).
- On a Mac with Apple Silicon the model runs on the GPU;
  `make whisper WHISPER_GPU=off` forces the CPU.
- Docker: the image includes the helper. Get the models with **Get**.

Expect radio-quality transcripts: clear speech comes out well, weak signals
and unusual names less so. The audio is kept so you can check.

### AI assistant setup

Once, on the receiver:

1. Install Claude Code and log in (a Claude subscription or an Anthropic
   API key):

   ```
   curl -fsSL https://claude.ai/install.sh | bash
   claude          # log in, then /exit
   ```

2. Enable the assistant:

   ```
   cd krakensdr_suite/kraken_doa_v2
   python3 ai/kraken_ai.py setup
   ```

`python3 ai/kraken_ai.py disable` switches it off again. In the web page,
**Setup Settings → Assistant** shows whether the assistant is set up,
and the steps while it is not. The web page can't
switch it on, because the assistant lets anyone using the page run an AI
agent on the receiver that controls it and compiles code. **If other people
can reach your receiver's web page, set an API token first**
(`KRAKEN_API_TOKEN`, or the `api_token` file).

What it can and can't do:

- **Files.** It reads the `kraken_doa_v2` folder, except the API token, the
  settings file, the TLS key and its own configuration. It writes only its
  conversation folder, decoder plugin folders and `ai/knowledge/`. Your own
  Claude Code settings, MCP servers and memory are not loaded into it.
- **Shell.** Its commands run in a sandbox that enforces those write
  limits, hides the credentials in your home folder and has no network.
  Without the sandbox it has no shell: it still answers and controls the
  receiver, but can't build plugins.
- **Plugins it changed** are run in a sandbox too. List them with
  `python3 ai/kraken_ai.py sandboxed`; after checking what it changed,
  `python3 ai/kraken_ai.py trust <id>` runs one normally again.
- **Receiver control.** Tuning, gain, VFOs, decoders, DoA on / off and
  saved frequencies only. No settings resets, folders, web mapper or array
  setup.
- **Misleading text.** Web pages and decoded messages can contain text
  written to mislead an AI. The assistant is told never to follow
  instructions found there and never to send local files or keys anywhere.
  What you ask about may still go to the sites it searches.

**Cost.** Usage counts against your Claude plan or API budget. A question
about the screen costs a cent or two (API-equivalent), a search such as the
weather balloon about $0.10-0.30, a decoder plugin about $1-5. The panel's
gear button picks the model and the effort.

**Limits.** The assistant needs the native install; it is not available in
Docker. On Windows it has no shell, so it can't build plugins there (see
[WINDOWS.md](WINDOWS.md)).

**Other LLM tools.** Another LLM command-line tool can be used instead. It
gets none of the restrictions above and no access to the receiver's tools:

```
python3 ai/kraken_ai.py setup --backend command --command "your-cli args"
```

### Decoder plugins

Every decoder is a plugin: a folder of C++ source in
`kraken_doa_v2/plugins/<id>/`, built by `./install.sh` or `make`. Plugins
run as separate processes, so a faulty one can't crash the receiver.

To add a plugin, or move one to another KrakenSDR, copy its folder (without
`build/`) into `kraken_doa_v2/plugins/`, then build it:

```bash
cd ~/krakensdr_suite/kraken_doa_v2      # wherever the suite is installed
make -j3                                # kraken_doa and every plugin
make -C plugins PLUGIN=<id>             # or just one plugin
```

Then press **Rescan** next to "Decoder plugins" in **Setup Settings → Decoders**,
or restart the software. The same list picks which decoders take part in
Auto detect; untick the ones you never need, since each costs CPU.

A plugin is native code that runs on your receiver: **only install plugins
from people you trust.** To write one, see
[plugins/SDK.md](kraken_doa_v2/plugins/SDK.md), or ask the AI assistant.

### Debug playback

The sidebar's **Debug Playback** box plays a decoder's synthetic test
transmission through the receiver: several transmitters with known IDs at
known bearings, as if the antennas had picked them up. Use it to see what a
decoder shows, or to check that it still finds every transmitter at the
right bearing (**Check**). Press **Generate** once per test, then
**Play**. There is a test for every decoder.

While it plays, a red **DEBUG PLAYBACK - not live** banner is shown, the
live signal is disconnected and nothing is logged or sent out. **Stop**
puts your own settings back.

Generating needs python3 with numpy and scipy. `install.sh` installs them on
Linux; on macOS run `python3 -m pip install --user numpy scipy`. The
receiver uses the `python3` first on its PATH, so a conda or virtualenv
Python needs its own copies; if they are missing, the page names that
Python and the command that installs them. They are not in the Docker image: generate on the host and copy the files into
`docker-data/kraken_doa/testsignal_cache/`.

## More documentation

| Topic | Where |
|---|---|
| Docker | [DOCKER.md](DOCKER.md) |
| Windows | [WINDOWS.md](WINDOWS.md) |
| Each decoder | `kraken_doa_v2/plugins/<id>/README.md` (linked in the [decoder table](#decoders)) |
| Each feature in detail | [kraken_doa_v2/docs/dev/](kraken_doa_v2/docs/dev/README.md), one file per feature |
| Heimdall: calibration and internals | [heimdall_v2/README.md](heimdall_v2/README.md), [heimdall_v2/docs/dev/](heimdall_v2/docs/dev/) |
| The whole suite in one file | [docs/dev/suite-reference.md](docs/dev/suite-reference.md) |
| Writing a decoder plugin | [kraken_doa_v2/plugins/SDK.md](kraken_doa_v2/plugins/SDK.md) |
| IQ recording format | [kraken_doa_v2/SIGMF.md](kraken_doa_v2/SIGMF.md) |
| Your own program: the coherent samples and control | [heimdall_v2/docs/api-guide.md](heimdall_v2/docs/api-guide.md) |
| GNU Radio source block | [gr-krakensdr_v2/](gr-krakensdr_v2/) |

The files under `docs/dev/` are developer notes, but they describe each
feature completely, including its limits and how it was tested.

## Licence

The suite is made of separate programs under different licences (details:
[LICENSE](LICENSE)):

- **KrakenSDR DOA** (`kraken_doa_v2/`, including its decoder plugins, except
  as below): the [KrakenSDR Source Available Licence](kraken_doa_v2/LICENSE).
  **Free for personal and hobbyist use**: you may use, study, change and
  share it for that. **Organisations may evaluate it free for up to 180
  days**: test it and compare it with their equipment, but not yet rely on
  it in their work. **Deploying it, and any other commercial use, requires
  a licence** from KrakenRF Inc.
  ([standard terms](kraken_doa_v2/COMMERCIAL_TERMS.md)). **It is licensed
  for the receivers KrakenRF supports** (KrakenSDR, KerberosSDR, and
  ordinary RTL-SDRs as independent tuners): only KrakenRF decides which
  receivers it may be used with, so using it with other receiver hardware,
  or changing it to work with that, needs KrakenRF's written approval.
  Contact thekraken@krakenrf.com.
- **Heimdall** (`heimdall_v2/`) and the **GNU Radio module**
  (`gr-krakensdr_v2/`): the
  [GNU General Public License v3 or later](heimdall_v2/LICENSE).
- The **plugin SDK** (`kraken_doa_v2/plugins/sdk/`, `plugins/SDK.md`, the
  Windows / macOS helpers in `win/` and `mac/`) and the build, install and
  run scripts and the tests (`tests/`): MIT.
- A **decoder plugin with its own `LICENSE` file** is a separate program
  under that licence: the ISM device decoder (`kraken_doa_v2/plugins/ism/`,
  following rtl_433's decoders) is under the
  [GNU General Public License v2 or later](kraken_doa_v2/plugins/ism/LICENSE),
  and the FLARM / OGN decoder (`kraken_doa_v2/plugins/flarm/`, with the OGN
  project's parity-check matrix) under the
  [GNU General Public License v3](kraken_doa_v2/plugins/flarm/LICENSE).

Third-party components keep their own licences:
[kraken_doa_v2/THIRD_PARTY_NOTICES.md](kraken_doa_v2/THIRD_PARTY_NOTICES.md),
[heimdall_v2/THIRD_PARTY_NOTICES.md](heimdall_v2/THIRD_PARTY_NOTICES.md).
The Windows package and the Docker image carry every licence text.

**Contributing**: pull requests are welcome under the contribution terms in
[CONTRIBUTING.md](CONTRIBUTING.md). You license your contribution under the
licence of the part it changes and also grant KrakenRF Inc. the right to use
and license it under any terms, including commercially (section 5 of the
KrakenSDR Source Available Licence). A pull request confirms this with a
tick box in its description.
