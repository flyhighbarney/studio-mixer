"""The glitch check (plan §2.3): did that change make a blip in the stream?

  python glitch_check.py --wav out.wav          check a recording of an out (a steady tone through the desk)
  python glitch_check.py --run                  drive the desk through the scripted changes and check each

The detector looks for two things in the audio the desk sent out:

- steps: a sample the signal's own recent shape does not predict (a click, an instant level jump of 2 dB or
  more, a dropout in a tone of any pitch, a DC offset): the block before is fitted with a small linear
  predictor and the next block's samples are measured against it. A NaN or infinite sample is a glitch too.
  Each channel, the sum and the difference are checked, so opposite-phase clicks are found. A tremolo or any
  deliberate pulsing reads as a step: use a steady source;
- dips: the 5 ms energy falling clearly under BOTH the level before and the level after (a gap, a dropout). A
  level that changes and stays changed is not a dip.

It is built for a steady source (a test tone, or stems that hold a note) played through the desk, the way the DSP
tests run a sine through each change. Program material with its own clicks and silences needs a quiet-source
rig. Passing means none.

The scripted driver records the outs (CaptureTracks with `outs: true`, added to the desk 2026-11-27) while each
change is made in turn: an effect with latency switched off and on, an effect added, removed and moved, a batch
of parameters, a fader glide, a pan glide, the Copilot on and off, and Undo. The live part runs only on the
rig; its wiring is tested with synthetic recordings and injected glitches.

Needs numpy and scipy. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

STEP_RATIO = 8.0           # a sample this many times off the prediction's own error is a step...
STEP_FLOOR_DB = -70.0      # ...and at least this loud (full scale = 0 dB)
AR_ORDER = 4               # taps of the predictor (a tone needs 2; more takes a noisy tone)
BLOCK_MS = 5.0             # the block the predictor is fitted on, and the next one it predicts
SIGMA_FLOOR = 1e-5         # the prediction error is never taken to be smaller than this (-100 dB)
SILENCE = 1e-7             # a block quieter than this is digital silence: not a reference
DIP_DB = 6.0               # the 5 ms energy this far under both neighbours is a dip
DIP_WINDOW_MS = 5.0
NEIGHBOUR_MS = (20.0, 120.0)   # the level references for a dip: this far before and after
SETTLE_S = 0.1             # ignored at the start and end of a recording (the capture's own edges)


@dataclass
class Event:
    kind: str                  # "step" | "dip" | "nonfinite"
    t: float                   # seconds from the start
    size_db: float             # a step: how many dB over the local change; a dip: how deep


@dataclass
class Report:
    events: list[Event] = field(default_factory=list)
    seconds: float = 0.0

    @property
    def ok(self) -> bool:
        return not self.events

    def summary(self) -> str:
        if self.ok:
            return "clean"
        return "; ".join(f"{e.kind} at {e.t:.3f} s ({e.size_db:.0f} dB)" for e in self.events[:6]) + \
            (f"; and {len(self.events) - 6} more" if len(self.events) > 6 else "")


def mono(x) -> np.ndarray:
    a = np.asarray(x, dtype=np.float64)
    return a.mean(axis=0) if a.ndim == 2 else a


def signals(x) -> list[tuple[str, np.ndarray]]:
    """What is checked: every channel on its own, and for a stereo recording the sum (mid) and the difference (side),
    so a click that is opposite in the two channels (gone from the mono sum) is still in the side."""
    a = np.asarray(x, dtype=np.float64)
    if a.ndim == 1:
        return [("mono", a)]
    out = [(f"ch{i + 1}", a[i]) for i in range(a.shape[0])]
    if a.shape[0] >= 2:
        out += [("mid", (a[0] + a[1]) / 2), ("side", (a[0] - a[1]) / 2)]
    return out


def _steps(a: np.ndarray, rate: int, ratio: float, floor_db: float) -> list[Event]:
    """Steps found by prediction: the signal is fitted (AR_ORDER taps, least squares) on the block before, and the
    next block is predicted with it. A steady tone of any pitch (a few kHz included), with or without a level
    change that glides, is predicted to the noise floor; a click, a jump in level (2 dB is enough), a dropout or a
    DC offset is not. A step is a sample off by more than `ratio` times the fit's own error and over the floor.
    Digital silence before a block is not a reference (a recording that starts from nothing is not a step)."""
    block = max(32, int(BLOCK_MS / 1000 * rate))
    p = AR_ORDER
    n = a.size
    floor = 10 ** (floor_db / 20)
    events: list[Event] = []
    last = -10 ** 9
    for j in range(1, n // block):
        lo, hi = (j - 1) * block, j * block
        ref = a[lo:hi]
        if float(np.sqrt(np.mean(ref * ref))) < SILENCE:
            continue
        idx = np.arange(lo + p, hi)
        X = np.stack([a[idx - k] for k in range(1, p + 1)], axis=1)
        coef = np.linalg.lstsq(X, a[idx], rcond=None)[0]
        sigma = float(np.sqrt(np.mean((a[idx] - X @ coef) ** 2)))
        idx2 = np.arange(hi, min(hi + block, n))
        X2 = np.stack([a[idx2 - k] for k in range(1, p + 1)], axis=1)
        err = np.abs(a[idx2] - X2 @ coef)
        thr = max(ratio * max(sigma, SIGMA_FLOOR), floor)
        for k in np.flatnonzero(err > thr):
            i = int(idx2[k])
            if i - last > block:
                events.append(Event("step", i / rate, float(20 * math.log10(err[k] / max(sigma, SIGMA_FLOOR)))))
            last = i
    return events


def _dips(a: np.ndarray, rate: int, dip_db: float, seconds: float) -> list[Event]:
    hop = max(1, int(rate / 1000))
    win = max(1, int(DIP_WINDOW_MS / 1000 * rate))
    e = np.convolve(a * a, np.ones(win) / win, mode="valid")[::hop]
    rms = np.sqrt(np.maximum(e, 1e-20))
    k0, k1 = (int(v) for v in NEIGHBOUR_MS)
    n = rms.size
    thr = 10 ** (-dip_db / 20)
    out: list[Event] = []
    last = -10 ** 9
    for i in range(k1, n - k1):
        ref = min(np.median(rms[i - k1:i - k0]), np.median(rms[i + k0:i + k1]))
        if ref > 1e-4 and rms[i] < thr * ref:
            t = (i * hop + win / 2) / rate
            if SETTLE_S <= t <= seconds - SETTLE_S:
                if i - last > 20:
                    out.append(Event("dip", float(t), float(20 * math.log10(ref / max(rms[i], 1e-9)))))
                last = i
    return out


def detect(x, rate: int, step_ratio: float = STEP_RATIO, step_floor_db: float = STEP_FLOOR_DB, dip_db: float = DIP_DB) -> Report:
    """Steps, dips and non-numbers in a recording (mono or (channels, n)). A NaN or an infinite sample is a glitch
    (and is zeroed for the rest of the check). A tremolo or a deliberately pulsing source is not a steady tone: it
    can read as a false alarm."""
    raw = np.asarray(x, dtype=np.float64)
    n = raw.shape[-1] if raw.ndim else 0
    rep = Report(seconds=n / rate if rate else 0.0)
    bad = ~np.isfinite(raw)
    if bad.any():
        cols = np.flatnonzero(bad.any(axis=0) if raw.ndim == 2 else bad)
        rep.events.append(Event("nonfinite", float(cols[0] / rate), float("inf")))
        raw = np.where(bad, 0.0, raw)
    if n < int(rate * 0.5):
        return rep
    edge = int(SETTLE_S * rate)
    found: list[Event] = []
    for name, a in signals(raw):
        for ev in _steps(a, rate, step_ratio, step_floor_db):
            if edge <= ev.t * rate < n - edge:
                found.append(ev)
        if name != "side":
            found += _dips(a, rate, dip_db, rep.seconds)
    # the same glitch seen in several channels (and the sum) is one event: keep the biggest per 10 ms and kind
    found.sort(key=lambda ev: (ev.kind, ev.t))
    for ev in found:
        for k, got in enumerate(rep.events):
            if got.kind == ev.kind and abs(got.t - ev.t) < 0.01:
                if ev.size_db > got.size_db:
                    rep.events[k] = ev
                break
        else:
            rep.events.append(ev)
    rep.events.sort(key=lambda ev: ev.t)
    return rep


class WavError(Exception):
    """A recording that can't be read (missing, empty, not a WAV, a format this check doesn't read)."""


def check_wav(path: str | Path) -> Report:
    import simulate as sim
    try:
        x, rate = sim.read_wav(Path(path))
    except (OSError, ValueError, EOFError, KeyError, IndexError, struct.error) as e:
        raise WavError(f"can't read {path}: {e}") from e
    if x.size == 0 or not rate:
        raise WavError(f"can't read {path}: no audio in it")
    return detect(x, rate)


# ---------------------------------------------------------------- the scripted changes

@dataclass
class Step:
    name: str
    action: Callable[[object, dict], None]      # (obs, context) -> makes the change
    undo: Callable[[object, dict], None] | None = None   # puts it back for the next step


def _strip(ctx: dict) -> dict:
    return {"kind": "track", "index": ctx["track"]}


def default_steps(desk: dict) -> tuple[list[Step], dict]:
    """The scripted changes for this desk: on the first track that has an effect with latency (else any effect),
    the Copilot, a fader and a pan. Returns (steps, context)."""
    import runs
    tracks = desk.get("tracks", [])
    pick = None
    for i, t in enumerate(tracks):
        devs = t.get("devices", [])
        for k, d in enumerate(devs):
            if d.get("type") in ("compressor", "limiter", "eq8", "saturation", "air", "dyneq"):
                pick = (i, k, d.get("type"))
                break
        if pick:
            break
    if pick is None:
        return [], {}
    i, k, kind = pick
    ctx = {"track": i, "device": k, "kind": kind, "id": tracks[i].get("id") or tracks[i].get("name"),
           "volume": float(tracks[i].get("volume", 0.0)), "pan": float(tracks[i].get("pan", 0.0))}
    strip = {"kind": "track", "index": i}

    def with_run(kind_: str, items: list[dict], label: str):
        def go(obs, c):
            run = runs.Run(obs, "glitch-check", kind_).begin()
            try:
                run.apply_plan(items(c) if callable(items) else items, label)
                run.wait(2.0)
            finally:
                run.end()
        return go

    steps = [
        Step("effect off", lambda o, c: o.mixer("SetParam", {"strip": strip, "device": k, "on": False})),
        Step("effect on", lambda o, c: o.mixer("SetParam", {"strip": strip, "device": k, "on": True})),
        Step("add an effect", lambda o, c: o.mixer("AddDevice", {"strip": strip, "type": "utility", "position": 0, "on": True})),
        Step("move an effect", lambda o, c: o.mixer("MoveDevice", {"strip": strip, "from": 0, "to": 1})),
        Step("remove an effect", lambda o, c: o.mixer("RemoveDevice", {"strip": strip, "device": 1})),
        Step("a batch of parameters", with_run("tweak", lambda c: [
            runs.item(c["id"], "param", -1.0, device=c["device"], param="output", ramp=0.0)], "glitch check: batch")),
        Step("fader glide", with_run("build", lambda c: [runs.item(c["id"], "volume", c["volume"] - 6.0, ramp=1.5)], "glitch check: fader")),
        Step("pan glide", with_run("build", lambda c: [runs.item(c["id"], "pan", 0.5, ramp=1.0)], "glitch check: pan")),
        Step("the Copilot on", lambda o, c: o.mixer("SetCopilot", {"on": True})),
        Step("the Copilot off", lambda o, c: o.mixer("SetCopilot", {"on": False})),
        Step("Undo", lambda o, c: o.mixer("Undo", {})),
    ]
    return steps, ctx


def run_script(obs, steps: list[Step], ctx: dict, *, seconds: float = 6.0, act_at: float = 2.0,
               sleep: Callable[[float], None] = time.sleep, say: Callable[[str], None] = print) -> dict[str, dict[str, Report]]:
    """Records the outs while each change is made in turn and checks each out. Returns {step: {out: Report}}."""
    import listen
    results: dict[str, dict[str, Report]] = {}
    for step in steps:
        done = {"v": False}

        def tick(got: float, total: float, step=step, done=done):
            if not done["v"] and got >= act_at:
                done["v"] = True
                step.action(obs, ctx)

        rec = listen.record(obs, seconds, "post", outs=True, load=True, tick=tick, sleep=sleep)
        if not done["v"]:
            step.action(obs, ctx)   # a recording that was over before the action: still do it, report no audio
        per: dict[str, Report] = {}
        if rec.ok:
            for name, cap in rec.files.items():
                if cap.out:
                    per[name] = detect(cap.x, cap.rate)
        results[step.name] = per
        bad = {n: r for n, r in per.items() if not r.ok}
        say(f"  {step.name:<24} " + ("clean" if per and not bad else ("NO OUTS RECORDED" if not per else
                                    "; ".join(f"{n}: {r.summary()}" for n, r in bad.items()))))
        rec.cleanup()
        if step.undo:
            step.undo(obs, ctx)
    return results


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(description="Did that change make a blip in the stream?")
    p.add_argument("--wav", help="check a recording of an out")
    p.add_argument("--run", action="store_true", help="drive the desk through the scripted changes (needs OBS, a steady tone through the desk)")
    p.add_argument("--host", default="localhost")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    p.add_argument("--seconds", type=float, default=6.0)
    args = p.parse_args(argv)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    if args.wav and args.run:
        p.error("--wav and --run can't be used together")
    if args.wav:
        try:
            rep = check_wav(args.wav)
        except WavError as e:
            print(f"Can't check: {e}", file=sys.stderr)
            return 2
        print(f"{args.wav}: {rep.summary()}")
        return 0 if rep.ok else 1
    if not args.run:
        p.error("--wav FILE or --run")
    from obsws import Obs, ObsError
    try:
        obs = Obs(args.host, args.port, args.password)
    except (OSError, ObsError) as e:
        print(f"Can't reach OBS at {args.host}:{args.port}: {e}", file=sys.stderr)
        return 2
    try:
        desk = obs.mixer("GetDesk").get("desk") or {}
        steps, ctx = default_steps(desk)
        if not steps:
            print("No track with an effect to drive: add one first.", file=sys.stderr)
            return 2
        print("Play a steady tone through the desk. The changes will be made to track "
              f"{ctx['track'] + 1}; Undo each afterwards if you like.")
        res = run_script(obs, steps, ctx, seconds=args.seconds)
        bad = [n for n, per in res.items() if not per or any(not r.ok for r in per.values())]
        print("PASS: no glitch" if not bad else "FAIL: " + ", ".join(bad))
        return 0 if not bad else 1
    except ObsError as e:
        print(f"Stopped: {e}", file=sys.stderr)
        return 1
    finally:
        obs.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
