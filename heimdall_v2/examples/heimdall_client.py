#!/usr/bin/env python3
"""A small heimdall v2 client: control on port 8092, coherent IQ on port 8091.

Guide: heimdall_v2/docs/api-guide.md

    python3 heimdall_client.py                      # status + 20 packets from localhost
    python3 heimdall_client.py 192.168.1.50 --freq 433.92 --gain 30 --packets 50

Needs Python 3 and numpy.
"""
import argparse
import json
import socket
import struct

import numpy as np

CONTROL_PORT = 8092
DATA_PORT = 8091
MAGIC = 0x4D434851          # "MCHQ", the start of every data packet
CONVERGED = 4               # calibration state: channels are phase-aligned
FLAG_STALE = 0x200          # calibration no longer matches the frequency (KerberosSDR)


# ---------------------------------------------------------------- control (8092)

def send_command(host, command):
    """Send one JSON command to heimdall and return its reply as a dict.

    heimdall also sends a status message twice a second on the same
    connection; those have no "status" key, so they are skipped here.
    The JSON is sent without spaces: heimdall matches text values such as
    "mode":"coherent" exactly, so "mode": "coherent" would be refused.
    """
    with socket.create_connection((host, CONTROL_PORT), timeout=5) as s:
        s.sendall((json.dumps(command, separators=(",", ":")) + "\n").encode())
        pending = b""
        while True:
            chunk = s.recv(65536)
            if not chunk:
                raise ConnectionError("heimdall closed the control connection")
            pending += chunk
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                message = json.loads(line)
                if "status" in message:
                    return message


# ------------------------------------------------------------------- data (8091)

def _read_exact(sock, size):
    buf = bytearray(size)
    view = memoryview(buf)
    got = 0
    while got < size:
        n = sock.recv_into(view[got:])
        if n == 0:
            raise ConnectionError("heimdall closed the data connection")
        got += n
    return buf


def packets(host):
    """Yield (info, iq) for every packet heimdall sends.

    iq is a complex64 numpy array shaped [channels, samples]; values are
    roughly -1..+1. info is a dict that says whether the samples are usable.
    """
    with socket.create_connection((host, DATA_PORT), timeout=10) as s:
        while True:
            header = _read_exact(s, 32)
            (magic, channels, samples, phase_state, noise_source,
             _freq_counter, _group, retuning) = struct.unpack(">8I", header)
            if magic != MAGIC:
                raise ValueError("stream out of step: reconnect")

            per_channel = struct.unpack("<%df" % (2 * channels), _read_exact(s, 8 * channels))
            raw = _read_exact(s, channels * samples * 2)

            # uint8 I,Q pairs (127.5 = zero) -> complex numbers, one row per channel
            iq = ((np.frombuffer(raw, np.uint8).astype(np.float32) - 127.5) / 127.5)
            iq = iq.view(np.complex64).reshape(channels, samples)

            state = phase_state & 0xFF
            flags = phase_state & 0xFF00
            info = {
                "channels": channels,
                "samples": samples,
                "state": state,
                "noise_source": bool(noise_source),
                "retuning": bool(retuning),
                "missing_sets": phase_state >> 16,   # whole packets lost just before this one
                "mode": ("sweep" if flags & 0x2000 else "independent" if flags & 0x800
                         else "wideband scan" if flags & 0x400 else "coherent"),
                "freq_hz": per_channel[0::2],
                "gain_db": per_channel[1::2],
            }
            info["usable"] = (state == CONVERGED and not noise_source and not retuning
                              and not flags & FLAG_STALE and info["mode"] == "coherent")
            yield info, iq


# -------------------------------------------------------------------- demo

def main():
    p = argparse.ArgumentParser(description="Read coherent IQ from heimdall v2")
    p.add_argument("host", nargs="?", default="127.0.0.1")
    p.add_argument("--freq", type=float, help="retune to this frequency, MHz")
    p.add_argument("--gain", type=float, help="set the gain, dB (0-50, -1 = auto)")
    p.add_argument("--packets", type=int, default=20, help="usable packets to show")
    a = p.parse_args()

    if a.freq is not None:
        print(send_command(a.host, {"command": "set_frequency", "frequency": int(a.freq * 1e6)}))
    if a.gain is not None:
        print(send_command(a.host, {"command": "set_gain", "gain": a.gain}))

    status = send_command(a.host, {"command": "get_status"})
    s = status["settings"]
    print("heimdall: %d channels at %.3f MHz, gain %.1f dB, %.1f MS/s" % (
        status["num_channels"], s["center_freq"] / 1e6, s["gain"], s["sample_rate"] / 1e6))

    shown = waiting = 0
    for info, iq in packets(a.host):
        if not info["usable"]:
            waiting += 1
            if waiting % 150 == 1:   # about once a second
                print("waiting: mode %s, state %d, noise source %s" % (
                    info["mode"], info["state"], "on" if info["noise_source"] else "off"))
            continue
        # Power of each channel and its phase relative to channel 0
        power_db = 10 * np.log10(np.mean(np.abs(iq) ** 2, axis=1) + 1e-12)
        phase_deg = np.degrees(np.angle(np.sum(iq * np.conj(iq[0]), axis=1)))
        print("%.3f MHz  power dBFS %s  phase vs ch0 %s%s" % (
            info["freq_hz"][0] / 1e6,
            " ".join("%6.1f" % x for x in power_db),
            " ".join("%7.1f" % x for x in phase_deg),
            "  (%d packets lost before this one)" % info["missing_sets"] if info["missing_sets"] else ""))
        shown += 1
        if shown >= a.packets:
            break


if __name__ == "__main__":
    main()
