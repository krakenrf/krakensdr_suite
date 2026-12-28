# Using heimdall from your own programs

heimdall is the program that runs the KrakenSDR's tuners. It keeps them in
step with each other (coherent) and sends out their samples. Any program
that can open a network connection can read those samples and control the
receiver. You don't need to change heimdall or link to any of its code.

heimdall offers two network ports for this:

| Port | What it is | Direction |
|---|---|---|
| **8091** | the samples from every antenna, already phase-aligned | heimdall -> you |
| **8092** | commands (frequency, gain, ...) and status | both ways, JSON text |

A complete working example is in
[`../examples/heimdall_client.py`](../examples/heimdall_client.py)
(Python 3 + numpy). Run it with heimdall running:

```bash
python3 heimdall_client.py                       # this computer
python3 heimdall_client.py 192.168.1.50 --freq 433.92 --gain 30
```

It prints each channel's power and its phase compared with channel 0.

If you use GNU Radio, the **KrakenSDR v2 Source** block in
`gr-krakensdr_v2/` already does everything in this guide for you.

---

## 1. Try it first

With heimdall running, this asks it for its status:

```bash
echo '{"command":"get_status"}' | nc localhost 8092
```

You get one line of JSON back with the frequency, gain, number of channels,
calibration details and more.

---

## 2. Controlling heimdall (port 8092)

Connect over TCP, send a JSON command, and read the reply line. Every reply
has `"status":"success"` or `"status":"error"` (with a `"message"`).

```bash
echo '{"command":"set_frequency","frequency":433920000}' | nc localhost 8092
echo '{"command":"set_gain","gain":30}' | nc localhost 8092
```

The commands you will use most:

| Command | Example | What it does |
|---|---|---|
| `get_status` | `{"command":"get_status"}` | Reports the current settings and state |
| `set_frequency` | `{"command":"set_frequency","frequency":433920000}` | Tunes every channel; the frequency is in **Hz** |
| `set_gain` | `{"command":"set_gain","gain":30}` | Sets every channel's gain in dB (0-50); `-1` = automatic |
| `set_antenna_bias_tees` | `{"command":"set_antenna_bias_tees","mask":31}` | Powers active antennas; bit N = channel N |
| `set_operating_mode` | `{"command":"set_operating_mode","mode":"coherent"}` | `coherent`, `independent`, `wideband` or `sweep` |

The full list is in `heimdall_v2/README.md` (*Interfaces & API*).

**Teaching synchronisation (manual calibration).** With
`{"command":"set_calibration_mode","mode":"manual"}` and the noise source on
(`{"command":"set_noise_source","enable":true}`), `get_status` reports each
channel's lag against channel 0 in `channel_lag` (samples, about 5 new
readings a second; `null` while the noise source is off). Then:

| Command | What it does |
|---|---|
| `{"command":"calibration_step","step":"lag"}` | Removes the lags (the sample sync, 5-30 s) |
| `{"command":"shift_lags","samples":[0,40,-25.5,12,0]}` | Moves channel i's lag by `samples[i]` (channel 0 stays 0; at most 2000). Takes \|s\| / 120 s at the default 50 ppm |
| `{"command":"scramble_lags"}` | The same with random amounts (25-100 samples, either sign) |
| `{"command":"cancel_lag_shift"}` | Stops a shift part way |

The reply to a shift carries the `samples` applied and how many `seconds` it
takes; `lag_shift` in the status says whether it still runs (`active`,
`s_left`) and how far each channel moved (`achieved`). A retune or gain
change during a shift stops it. `cal_check` in the status reports the last
Check Calibration (`check_calibration`) and whether one is still running.

> **Older heimdall builds need JSON without spaces.** Builds from before
> 20 December 2026 refuse `"mode": "coherent"` (only `"mode":"coherent"`
> works); newer builds take either. `json.dumps(command, separators=(",", ":"))`
> works with every version, so the examples here use it.

While you stay connected, heimdall also sends a status line **twice a
second**. You can tell a status line from a reply because status lines have
no `"status"` key. If you only want replies, skip those lines (the example
does this).

In Python:

```python
import json, socket

def send_command(host, command):
    with socket.create_connection((host, 8092), timeout=5) as s:
        s.sendall((json.dumps(command, separators=(",", ":")) + "\n").encode())
        pending = b""
        while True:
            chunk = s.recv(65536)
            if not chunk:
                raise ConnectionError("heimdall closed the connection")
            pending += chunk
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                message = json.loads(line)
                if "status" in message:          # a reply, not a status line
                    return message

print(send_command("127.0.0.1", {"command": "set_frequency", "frequency": 433920000}))
```

> **Security:** port 8092 has no password. Anyone who can reach it can
> retune your receiver. Keep it on a trusted network or behind a firewall.

---

## 3. Reading the samples (port 8091)

Connect over TCP and start reading. You don't send anything. heimdall
sends a steady stream of **packets**, one about every 7 ms. Each packet
holds a short block of samples from every channel, all taken at the same
moment.

### What a packet looks like

```
+------------------+----------------------+------------------------------------------+
| header, 32 bytes | channel info,        | samples: all of channel 0, then all of   |
| 8 numbers        | 8 bytes per channel  | channel 1, ... (I, Q, I, Q, ... as bytes) |
+------------------+----------------------+------------------------------------------+
```

**The header** is eight 32-bit unsigned numbers, **big-endian** (network
byte order):

| # | Name | Meaning |
|---|---|---|
| 0 | magic | always `0x4D434851` (the letters "MCHQ"): marks the start of a packet |
| 1 | channels | how many channels are in this packet (5 on a KrakenSDR) |
| 2 | samples | samples per channel in this packet (16384) |
| 3 | phase_state | calibration state and mode flags (see below) |
| 4 | noise_source | 1 = the calibration noise source may be in these samples |
| 5 | frequency_change_counter | goes up when the frequency changes |
| 6 | current_group_index | used by the scanner and sweep modes |
| 7 | retuning_in_progress | 1 = the tuners were moving during this packet |

**The channel info**: for each channel, two 32-bit floats,
**little-endian**: the channel's frequency in Hz and its gain in dB.

Yes, the header and the channel info use different byte orders.

**The samples**: each sample is two bytes, I then Q, each 0-255 with 127.5
meaning zero. Turn them into complex numbers like this:

```python
import numpy as np
iq = (np.frombuffer(raw, np.uint8).astype(np.float32) - 127.5) / 127.5
iq = iq.view(np.complex64).reshape(channels, samples)    # one row per channel
```

### Reading one packet in Python

```python
import struct

def read_exact(sock, size):                     # TCP can split a packet up
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError("heimdall closed the connection")
        data += chunk
    return data

header = read_exact(sock, 32)
magic, channels, samples, phase_state, noise_source, _, _, retuning = struct.unpack(">8I", header)
info = struct.unpack("<%df" % (2 * channels), read_exact(sock, 8 * channels))
freqs, gains = info[0::2], info[1::2]
raw = read_exact(sock, channels * samples * 2)
```

---

## 4. Which samples can I use?

The samples are only phase-aligned once heimdall has finished calibrating.
After every frequency or gain change, heimdall waits about 3 seconds, then
recalibrates for a few seconds using its built-in noise source. During that
time the packets hold calibration noise, not your antennas' signal.
(A KerberosSDR has no automatic noise source: it calibrates only when you
press Full Recalibration on heimdall's web page, port 8070.)

A packet is good antenna data when **all** of these are true:

- `phase_state & 0xFF == 4` (4 means *converged*: calibration is done)
- `noise_source == 0`
- `retuning_in_progress == 0`

Always look at just the **low byte** of `phase_state` (`& 0xFF`). The
higher bits carry extra flags:

| Bits | Meaning |
|---|---|
| `0x200` | calibration is out of date (KerberosSDR: run a recalibration from the web page) |
| `0x800` | independent mode: each channel is a separate receiver, **not** coherent |
| `0x400` / `0x2000` | wideband scan / sweep mode: not coherent either |
| top 16 bits (`phase_state >> 16`) | how many whole packets were lost just before this one |

The other low-byte values you will see go by: 5 = waiting after a change,
0-3 and 6 = calibrating.

---

## 5. Tips

- **Read fast.** A 5-channel KrakenSDR sends about 24 MB/s. If your program
  falls behind, heimdall skips packets for you (it does not slow down) and
  reports the number skipped in the top bits of `phase_state`. All channels
  always lose the same packets, so the channels stay aligned with each
  other; only time jumps forward. If your processing is slow, read in one
  thread and process in another.
- **Several programs can connect at once**, to either port. The KrakenSDR
  DoA software is itself just another client.
- **Check the channel count in each packet**; don't assume 5. A KerberosSDR
  has 4, and the count can change while heimdall runs.
- **After a retune**, expect several seconds without usable packets while
  heimdall recalibrates.
- **Other computers**: replace `localhost` with the KrakenSDR computer's
  address. Both ports listen on the network.
- **Just want to listen to one channel?** Port **1234** is a standard
  `rtl_tcp` server (SDR++, GQRX, SDR#), showing one channel. It has no
  phase information.

## More detail

- `gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md`: every field of the
  data stream, sweep and wideband modes, edge cases
- `gr-krakensdr_v2/docs/heimdall_v2_control_protocol.md`: every command and
  every status field
