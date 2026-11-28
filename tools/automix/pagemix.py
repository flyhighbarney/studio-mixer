"""Renders a mix saved by the mixer page (my-mix.json) offline, with the
page's own signal chain, so the Analyzer can compare it with Auto Mix and a
reference:

  per track: 8 EQ bands (cookbook; Web Audio shelves are Q 0.7071) -> trim
  -> compressor -> fader -> mute -> equal-power pan (mono in, -3 dB centre)
  and a post-fader send to the reverb; the reverb (a 1.8 s hall) -> its EQ
  -> its fader; the master EQ -> master fader -> limiter at -1 dB.

  python pagemix.py <mixer-page folder> [settings.json] [--out mix.wav]

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
import wave
from pathlib import Path

import numpy as np
from scipy.signal import oaconvolve, sosfilt

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import simulate as sim  # noqa: E402


def read_mono(path: Path) -> tuple[np.ndarray, int]:
    with wave.open(str(path), "rb") as w:
        x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(np.float64) / 32768
        return x.reshape(-1, w.getnchannels()).mean(axis=1), w.getframerate()


def sections(bands: list[dict], rate: int) -> np.ndarray:
    sos = []
    for b in bands:
        if not b["on"]:
            continue
        q = 0.7071 if b["shape"] in ("low-shelf", "high-shelf") else b["q"]
        sos.append(sim.cookbook(b["shape"].replace("-48", "-12"), b["hz"], q, b["gain"], rate))
    return np.array(sos) if sos else np.zeros((0, 6))


def eq(x: np.ndarray, bands: list[dict], rate: int) -> np.ndarray:
    sos = sections(bands, rate)
    return sosfilt(sos, x, axis=-1) if len(sos) else x


def compress_fixed(x: np.ndarray, rate: int, c: dict) -> np.ndarray:
    """A compressor at a fixed threshold (the page's DynamicsCompressor:
    threshold dB, ratio, attack, release, a 6 dB knee), on the peak level."""
    block = rate // 1000
    nb = x.shape[-1] // block
    mono = x if x.ndim == 1 else x.mean(axis=0)
    lvl = 20 * np.log10(np.maximum(np.abs(mono[: nb * block]).reshape(nb, block).max(axis=1), 1e-9))
    over = lvl - c["threshold"]
    knee = 6.0
    gr = np.where(over <= -knee / 2, 0.0,
                  np.where(over >= knee / 2, over, (over + knee / 2) ** 2 / (2 * knee)))
    gr = -gr * (1 - 1 / max(c["ratio"], 1.0))
    g = sim.smooth_gain(gr, max(c["attack"], 0.1), max(c["release"], 1.0))
    # Web Audio's DynamicsCompressorNode adds make-up gain by itself: 0.6 times
    # the gain reduction it applies at 0 dBFS (what the page played).
    makeup = -0.6 * c["threshold"] * (1 - 1 / max(c["ratio"], 1.0))
    return x * sim.per_sample(g + makeup, x.shape[-1], block)


def render(folder: Path, settings: dict) -> tuple[np.ndarray, int]:
    session = json.loads((folder / "session.json").read_text(encoding="utf-8"))
    files = {t["name"]: folder / t["file"] for t in session["tracks"]}
    strips = settings["strips"]
    tracks = [s for s in strips if s["kind"] == "track"]
    any_solo = any(s["solo"] for s in tracks)
    rate = None
    bus = send = None
    for s in tracks:
        x, rate = read_mono(files[s["name"]])
        if bus is None:
            bus = np.zeros((2, x.size))
            send = np.zeros(x.size)
        live = not s["mute"] and (not any_solo or s["solo"])
        if not live:
            continue
        y = eq(x, s["bands"], rate) * 10 ** (s["trim_db"] / 20)
        if s["compressor"] and s["compressor"]["on"]:
            y = compress_fixed(y, rate, s["compressor"])
        y = y * (0.0 if s["fader_db"] <= -60 else 10 ** (s["fader_db"] / 20))
        a = (s["pan"] + 1) * math.pi / 4
        bus += np.vstack([y * math.cos(a), y * math.sin(a)])
        if s["reverb_send_db"] is not None and s["reverb_send_db"] > -60:
            send += y * 10 ** (s["reverb_send_db"] / 20)
    rv = next(s for s in strips if s["kind"] == "return")
    ir = sim.reverb_ir(rate, 1.8, 25)
    ir = ir / np.sqrt((ir ** 2).sum(axis=1, keepdims=True))  # the page's IR: each channel at unit energy
    wet = np.vstack([oaconvolve(send, ir[c])[: send.size] for c in range(2)])
    wet = eq(wet, rv["bands"], rate) * 10 ** (rv["fader_db"] / 20)
    ms = next(s for s in strips if s["kind"] == "master")
    master = eq(bus + wet, ms["bands"], rate) * 10 ** (ms["fader_db"] / 20)
    return sim.limit(master, rate, -1.0), rate


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser()
    p.add_argument("folder")
    p.add_argument("settings", nargs="?", default=None)
    p.add_argument("--out", default=None)
    args = p.parse_args(argv)
    folder = Path(args.folder)
    settings = json.loads(Path(args.settings or folder / "my-mix.json").read_text(encoding="utf-8"))
    out, rate = render(folder, settings)
    target = sim.gated_loudness(out, rate)
    print(f"rendered: {target:.1f} LUFS, peak {20 * math.log10(np.abs(out).max()):.1f} dBFS")
    if args.out:
        sim.write_wav(Path(args.out), out, rate)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
