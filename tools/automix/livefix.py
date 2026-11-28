"""The live fix (plan §3.1): the Copilot's, or "Tweak live now", fixing a mix that is already live, safely.

  python livefix.py                    listen 30 s, fix what is clearly off, check, say what changed
  python livefix.py --dry-run          the same, but nothing is applied (the plan and the verdicts only)
  python livefix.py --only Keys        only that track

What it does, step by step (every step is a function here, so each is tested without OBS):

1. Listens: `CaptureTracks` 30 s with the tap BEFORE the racks, so it judges the source, not earlier fixes. The
   Copilot's level riding is held meanwhile (hold callback; SetCopilot {frozen}).
2. Plans changes to the effects already there: the EQ Eight bands and the compressor's threshold, ratio, attack,
   release and output. It never adds or removes an effect, never touches the Master limiter, faders, pans, sends,
   latency parameters, gate, Air or reverb; saturation only goes down (§4).
3. Levels only come down (rules G6, D4): a change that makes a part louder is compensated on the compressor's
   output, else its boosts are scaled back; the live limits (limits.LIVE) apply to the net change.
4. Judges "better" on the SAME audio: the 30 s are rendered through the rack as it is and as it would be
   (rackmodel.py) and compared on the measure each change is for (the box resonance, the ess spikes, the tone
   against the style's, the masking of the lead, the loudness swing, the saturation meter), with peaks under the
   ceiling. A change is kept only if it clearly wins (KIND_MARGIN_DB); if nothing does: "No clearly better mix
   found: left as it was".
5. Applies it as one ApplyPlan ramped over 4 s, then a 10 s no-harm check live (no new peaks over the -3 dBFS
   ceiling, saturation under its limit); either rolls the change back with Undo.
6. Says what changed, for the Copilot's activity list, with Undo.

Nudge mode (the Autopilot's tone layer, plan §3.4): the same plan, but every change is cut down to a small step: an
EQ band's gain at most +-0.5 dB, a compressor threshold at most +-1 dB (1.5 dB for the one step between songs),
the total drift from the snapshot taken when the mode started at most +-3 dB (EQ) / +-4 dB (threshold), and an
effect the operator touched is left alone for 10 minutes. Ratio, attack, release and output are not nudged.

Needs numpy and scipy. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import functools
import math
import os
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import detectors  # noqa: E402
import eqplan  # noqa: E402
import limits  # noqa: E402
import listen  # noqa: E402
import rackmodel as rm  # noqa: E402
import runs  # noqa: E402
import saturation  # noqa: E402
import simulate as sim  # noqa: E402
import singers  # noqa: E402
from mixprofile import hands_off  # noqa: E402
from obsws import Obs, ObsError  # noqa: E402

LISTEN_S = 30.0
LISTEN_SAY_S = 10.0         # the banner repeats "listening to the band" at most this often
RAMP_S = 4.0
CHECK_S = 10.0
CEILING_DB = -3.0                 # the stream's ceiling (rule M1): no new peaks over it
PEAK_SLACK_DB = 1.0               # a track's rack peak may rise this much (analysis noise) before it counts as harm
SAT_SLACK_DB = 1.0
VOCAL = ("lead-vocal", "bgv", "choir", "speech")
BOX_ROLES = ("lead-vocal", "bgv", "choir", "speech")

# A change is kept only if it clearly wins on its own measure: the margin (lower is better for every measure).
KIND_MARGIN_DB = {"box": 1.0, "ess": 0.8, "tone": 0.4, "mask": 0.5, "comp": 0.5, "sat": 0.0, "remembered": 1.0}
ESS_TRIGGER_DB = 9.0
TONE_TRIGGER_DB = 1.0             # rms outside the corridor
MASK_TRIGGER_DB = 1.0
COMP_TRIGGER_DB = 1.5             # loud moments this far over what the part is meant to swing
LOUDER_TOLERANCE_DB = 0.3

# The Autopilot's nudges (plan §3.4).
NUDGE = {"eq_step_db": 0.5, "thr_step_db": 1.0, "between_step_db": 1.5, "eq_drift_db": 3.0, "thr_drift_db": 4.0,
         "touched_hold_s": 600.0, "margin_scale": 0.3, "settle_s": RAMP_S + 3.0, "touch_db": 0.05}


@dataclass
class Ctx:
    """One track, as the live fix sees it."""
    id: str
    name: str
    role: str
    singer: str
    volume: float
    devices: list[dict]
    x: np.ndarray
    rate: int
    strip_index: int = 0


@dataclass
class Candidate:
    track: str
    kind: str
    label: str
    moves: list[tuple[str, float, float, float]] = field(default_factory=list)   # eq moves (shape, hz, gain, q)
    comp: dict | None = None                                                       # wanted compressor settings
    sat: dict | None = None                                                        # wanted saturation settings
    measure: Callable[[np.ndarray], float] | None = None                           # lower is better
    unit: str = "dB"
    trusted: bool = False                                                          # a safety action (turning saturation down)
    cap_cut: bool = False                                                          # counts toward the 9 dB per-frequency cap


@dataclass
class Verdict:
    track: str
    kind: str
    label: str
    win: bool
    before: float = 0.0
    after: float = 0.0
    why: str = ""
    changes: dict = field(default_factory=dict)       # {device index: {param: value}}
    claims: list = field(default_factory=list)


@dataclass
class FixPlan:
    changes: dict[str, dict[int, dict]] = field(default_factory=dict)   # track name -> {device index: params}
    verdicts: list[Verdict] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)                      # what it couldn't do, and suggestions
    summary: list[str] = field(default_factory=list)
    eq_full: list[str] = field(default_factory=list)                    # tracks with nothing to change only because all 8 EQ bands are in use
    judged: list[str] = field(default_factory=list)                     # the tracks that were planned (had a candidate judged), in desk order

    @property
    def any(self) -> bool:
        return any(v.win for v in self.verdicts)


@dataclass
class FixResult:
    state: str = "done"               # done | failed | needs-you
    text: str = ""
    applied: bool = False
    rolled_back: bool = False
    plan: FixPlan | None = None
    lines: list[str] = field(default_factory=list)


# ---------------------------------------------------------------- nudges (the Autopilot's tone layer)

def _locked(fn):
    """A Nudge method that holds the Nudge's lock: the planner's workers read it (`clamp`) while the Copilot's own
    thread may write it (`observe`, `applied`, `forget`)."""
    @functools.wraps(fn)
    def wrapper(self, *a, **k):
        with self._lock:
            return fn(self, *a, **k)
    return wrapper


class Nudge:
    """The limits of the Autopilot's tone steps (plan §3.4), kept across steps.

    - `observe(desk)` each pass: takes the start snapshot of every EQ band gain and compressor threshold (once per
      track), and notices an effect the operator moved (a value that changed when this tool did not change it): that
      effect is left alone for NUDGE["touched_hold_s"] (S3).
    - `clamp(...)` cuts a plan's changes for one track down to the step size and the drift bounds.
    - `applied` / `forget` tell it about its own writes, so they are never taken for the operator's hand.
    The clock is passed in, so it is tested without waiting."""

    def __init__(self, clock: Callable[[], float] = time.monotonic):
        self.clock = clock
        self._lock = threading.RLock()            # the planner's workers share this object (fix list 5, P8)
        self.snapshot: dict[tuple, float] = {}
        self.last: dict[tuple, float] = {}
        self.held_until: dict[tuple, float] = {}
        self.settle_until: dict[str, float] = {}
        self.between = False                      # the next step is the larger between-songs one
        self.origin: dict[str, list[dict]] = {}   # each track's rack as the plan being made found it (see clamp)

    # -- what is nudged
    @staticmethod
    def _kind(dtype: str, pid: str) -> str | None:
        if dtype == "eq8" and pid.endswith("_gain"):
            return "eq"
        if dtype == "compressor" and pid == "threshold":
            return "thr"
        return None

    def step_db(self, kind: str) -> float:
        if self.between:
            return NUDGE["between_step_db"]
        return NUDGE["eq_step_db"] if kind == "eq" else NUDGE["thr_step_db"]

    @_locked
    def observe(self, desk: dict, now: float | None = None) -> None:
        now = self.clock() if now is None else now
        for s in desk.get("tracks", []):
            tid = s.get("id") or s.get("name")
            for at, d in enumerate(s.get("devices") or []):
                d = d or {}
                for pid, v in (d.get("params") or {}).items():
                    kind = self._kind(d.get("type", ""), pid)
                    if kind is None or not isinstance(v, (int, float)):
                        continue
                    key = (tid, at, pid)
                    self.snapshot.setdefault(key, float(v))
                    if now < self.settle_until.get(tid, 0.0):
                        continue                         # our own ramp (or an Undo) is still landing: not read
                    if key in self.last and abs(self.last[key] - float(v)) > NUDGE["touch_db"]:
                        self.held_until[(tid, at)] = now + NUDGE["touched_hold_s"]    # the operator's hand
                    self.last[key] = float(v)

    @staticmethod
    def _gain_now(dtype: str, params: dict, pid: str) -> float:
        """A parameter's value as the sound has it: an EQ band that is off has no gain, whatever its stored value."""
        v = float(params.get(pid, 0.0) or 0.0)
        if dtype == "eq8" and pid.endswith("_gain") and not float(params.get(pid[:-5] + "_on", 1.0) or 0.0):
            return 0.0
        return v

    @_locked
    def held(self, tid: str, at: int, now: float | None = None) -> bool:
        now = self.clock() if now is None else now
        return now < self.held_until.get((tid, at), -math.inf)

    @_locked
    def applied(self, tid: str, changes: dict[int, dict], now: float | None = None) -> None:
        """Our own write (ramped): its values are expected, and the ramp is not the operator's hand."""
        now = self.clock() if now is None else now
        self.settle_until[tid] = now + NUDGE["settle_s"]
        for at, params in changes.items():
            for pid, v in params.items():
                key = (tid, at, pid)
                if key in self.last:
                    self.last[key] = float(v)

    @_locked
    def forget(self, tid: str, now: float | None = None) -> None:
        """A rollback (Undo) changed the values back: learn them again without taking them for a touch."""
        now = self.clock() if now is None else now
        self.settle_until[tid] = now + NUDGE["settle_s"]
        for key in [k for k in self.last if k[0] == tid]:
            self.last.pop(key)

    @_locked
    def clamp(self, tid: str, devices: list[dict], changes: dict[int, dict], now: float | None = None) -> tuple[dict[int, dict], list[str]]:
        """A plan's changes for one track cut to nudges. Returns (the nudged changes, what was left out and why)."""
        now = self.clock() if now is None else now
        notes: list[str] = []
        out: dict[int, dict] = {}
        for at, params in changes.items():
            dtype = devices[at].get("type", "")
            if self.held(tid, at, now):
                notes.append("left alone: you touched it")
                continue
            kept: dict = {}
            cur_p = devices[at].get("params") or {}
            for pid, v in params.items():
                kind = self._kind(dtype, pid)
                if kind is None:
                    if dtype == "eq8" and (pid.endswith(("_type", "_freq", "_q", "_on")) or pid in ("mode", "scale")):
                        kept[pid] = v                    # a band's shape; its gain (below) decides whether it stays
                    elif dtype == "saturation":
                        kept[pid] = v                    # a safety step down (the saturation guard's), not a tone step
                    continue                             # ratio, attack, release, output...: not nudged
                cur = self._gain_now(dtype, cur_p, pid)
                # The step is measured from where the track's rack stood when this plan began (not from what an
                # earlier candidate of the same plan left), so two candidates cannot stack on one band; and a band
                # that is OFF starts from nothing, whatever stale gain it still carries.
                org = self.origin.get(tid)
                org_p = (org[at].get("params") or {}) if org and at < len(org) else cur_p
                base = self._gain_now(dtype, org_p, pid)
                step = self.step_db(kind)
                new = max(base - step, min(base + step, float(v)))
                snap = self.snapshot.get((tid, at, pid), base)
                if kind == "eq" and not float(org_p.get(pid[:-5] + "_on", 1.0) or 0.0):
                    snap = 0.0                           # a band that was off counts as nothing, not its stale gain
                drift = NUDGE["eq_drift_db"] if kind == "eq" else NUDGE["thr_drift_db"]
                new = max(snap - drift, min(snap + drift, new))
                if abs(new - cur) < 0.05:
                    continue
                kept[pid] = round(new, 2)
            if dtype == "eq8":
                for n in range(1, 9):
                    if f"a{n}_gain" not in kept:
                        for suffix in ("_type", "_freq", "_q", "_on"):
                            if f"a{n}{suffix}" in params and cur_p.get(f"a{n}{suffix}") != params[f"a{n}{suffix}"] and \
                                    float(cur_p.get(f"a{n}_gain", 0.0) or 0.0) == 0.0:
                                kept.pop(f"a{n}{suffix}", None)       # a new band whose gain was cut to nothing: not started
            if any(self._kind(dtype, pid) or dtype == "saturation" for pid in kept):
                out[at] = kept
            elif kept:
                notes.append("nothing left to nudge")
        return out, notes


# ---------------------------------------------------------------- reading the desk

def rack_of(strip: dict) -> list[dict]:
    """The strip's rack from GetDesk. A device the desk reports as null (a plug-in that did not load) stays as a
    placeholder so the indexes keep their meaning, and is never touched (W9)."""
    return [{"type": (d or {}).get("type") or "", "on": (d or {}).get("on", True), "params": dict((d or {}).get("params") or {})}
            for d in (strip.get("devices") or [])]


def eq_cut_at(devices: list[dict], hz: float) -> float:
    """The cut (dB >= 0) the rack's EQs make at one frequency, all together."""
    total = 0.0
    for d in devices:
        if d.get("type") == "eq8" and d.get("on", True):
            total += rm.eq8_response_db(d["params"], [hz])[0]
    return max(0.0, -total)


def target_for(targets: dict, role: str, singer_voice: str | None = None) -> dict:
    return (targets.get(f"{role}:{singer_voice}") if singer_voice else None) or targets.get(role) or {}


def fader_gain(volume: float) -> float:
    return 10 ** (volume / 20)


# ---------------------------------------------------------------- measures (lower is better)

def tone_error(y: np.ndarray, rate: int, shape: list[float]) -> float:
    """rms dB of what leaves the corridor around the role's target, 100 Hz-10 kHz."""
    import engine
    own = rm.band_levels(y, rate)
    freqs = list(sim.CENTRES)
    tgt = np.array(shape, dtype=float)
    if tgt.size != own.size:
        return 0.0
    mid = [i for i, f in enumerate(freqs) if 100 <= f <= 10000]
    own_r = [own[i] - own[mid].mean() for i in mid]
    tgt_r = [tgt[i] - tgt[mid].mean() for i in mid]
    corr = engine.into_corridor(own_r, tgt_r, [freqs[i] for i in mid], None)
    return float(math.sqrt(sum(c * c for c in corr) / len(corr)))


def cover_db(y: np.ndarray, lead: np.ndarray, rate: int, window_db: float = 6.0) -> float:
    """How much a part covers the lead's presence (1-5 kHz): the mean over those bands of how far it sits over
    the lead minus the window (>= 0), the worst three bands. Lower is better."""
    a, b = rm.band_levels(y, rate), rm.band_levels(lead, rate)
    sel = [i for i, f in enumerate(sim.CENTRES) if 1000 <= f <= 5000]
    over = sorted((max(0.0, a[i] - (b[i] - window_db)) for i in sel), reverse=True)[:3]
    return float(sum(over) / len(over))


def worst_cover_band(y: np.ndarray, lead: np.ndarray, rate: int, window_db: float = 6.0) -> tuple[float, float]:
    a, b = rm.band_levels(y, rate), rm.band_levels(lead, rate)
    sel = [i for i, f in enumerate(sim.CENTRES) if 1000 <= f <= 5000]
    k = max(sel, key=lambda i: a[i] - (b[i] - window_db))
    return float(sim.CENTRES[k]), float(a[k] - (b[k] - window_db))


def ess_peak_hz(y: np.ndarray, rate: int) -> float:
    """The frequency of the sibilance (5-9 kHz) in the loudest ess frames."""
    a = rm.as2d(y).mean(axis=0)
    n, hop = 2048, 1024
    if a.size < n * 4:
        return 7000.0
    wins = np.lib.stride_tricks.sliding_window_view(a, n)[::hop]
    P = np.abs(np.fft.rfft(wins * np.hanning(n), axis=1)) ** 2
    f = np.fft.rfftfreq(n, 1.0 / rate)
    sel = (f >= 5000) & (f <= 9000)
    hi = P[:, sel].sum(axis=1)
    top = np.argsort(hi)[-max(3, len(hi) // 20):]
    mean = P[top][:, sel].mean(axis=0)
    return float(f[sel][int(mean.argmax())])


# ---------------------------------------------------------------- candidates: what could be wrong, per track

def sat_candidate(c: Ctx, reading: dict[int, float]) -> Candidate | None:
    """Saturation over its limit or its role's cap: turned down only (§4.5)."""
    for i, d in enumerate(c.devices):
        if d.get("type") != "saturation" or not d.get("on", True):
            continue
        p = d["params"]
        capped, notes = saturation.cap_params(c.role, {"drive": p.get("drive", 0.0), "mix": p.get("mix", 100.0)})
        want: dict = {}
        why = []
        if capped is None:
            if float(p.get("mix", 0.0)) > 0:
                want["mix"] = 0.0
                why.append(f"no saturation on {c.role}")
        else:
            for k in ("drive", "mix"):
                if capped[k] < float(p.get(k, 0.0)) - 1e-9:
                    want[k] = capped[k]
            why += notes
        meter = reading.get(i)
        lim = saturation.limit_db(c.role)
        if meter is not None and meter > lim and "drive" not in want:
            want["drive"] = max(0.0, float(p.get("drive", 0.0)) - saturation.first_cut_db(meter - lim))
            why.append(f"the meter reads {meter:.1f} dB, over its {lim:.0f} dB limit")
        if want:
            return Candidate(c.name, "sat", f"saturation down ({'; '.join(why)})", sat={"device": i, **want}, trusted=True)
    return None


def box_candidate(c: Ctx, scan: detectors.Scan, centres, target_shape, corrections: list[dict], room: str = "") -> tuple[Candidate | None, list[str]]:
    """T9 on a vocal: only a narrow fixed resonance, 6 dB or more over its neighbours, in at least 3 pitch groups,
    before the rack, at the 3 dB default and net of what the rack already cuts there (§8b.5). A remembered
    correction for the singer is applied only if the resonance is still there (§8b.4). Anything less certain is
    only suggested."""
    notes: list[str] = []
    if c.role not in BOX_ROLES:
        return None, notes
    found, why = detectors.fixed_resonances(scan, 500.0, 800.0)
    narrow = [f for f in found if f.kind == "narrow"]
    cut = lambda hz: eq_cut_at(c.devices, hz)  # noqa: E731
    stored = singers.for_strip(corrections, c.singer, room)
    for corr in stored:
        verdict, net, sentence = singers.decide(corr, narrow, cut)
        if verdict == "apply":
            f = next(r for r in narrow if abs(math.log2(r.hz / corr["hz"])) <= singers.STILL_THERE_OCT)
            return Candidate(c.name, "remembered", sentence, [("bell", f.hz, -net, corr.get("q", 4.0))],
                             measure=lambda y, hz=f.hz: scan.prominence_of(y, hz), cap_cut=True), notes
        notes.append(sentence)
    if why:
        notes.append(f"{c.name}: box check not sure ({why})")
        return None, notes
    strong = [f for f in narrow if f.prominence_db >= detectors.AUTO_PROMINENCE_DB]
    if not strong:
        if narrow:
            f = narrow[0]
            notes.append(f"{c.name}: suggest a box cut at {f.hz:.0f} Hz ({f.prominence_db:.1f} dB, under the {detectors.AUTO_PROMINENCE_DB:.0f} dB bar)")
        return None, notes
    f = strong[0]
    already = cut(f.hz)
    net = 3.0 - already
    if net < singers.MIN_NET_CUT_DB:
        notes.append(f"{c.name}: box at {f.hz:.0f} Hz, the rack already cuts {already:.1f} dB there")
        return None, notes
    return Candidate(c.name, "box", f"box cut at {f.hz:.0f} Hz, -{net:.1f} dB", [("bell", f.hz, -round(net, 1), 4.0)],
                     measure=lambda y, hz=f.hz: scan.prominence_of(y, hz), cap_cut=True), notes


def ess_candidate(c: Ctx, y_old: np.ndarray) -> Candidate | None:
    if c.role != "lead-vocal":
        return None
    spike = detectors.ess_spike_db(y_old, c.rate)
    if spike < ESS_TRIGGER_DB:
        return None
    hz = ess_peak_hz(y_old, c.rate)
    return Candidate(c.name, "ess", f"ess cut at {hz / 1000:.1f} kHz, -3 dB (spikes {spike:.1f} dB)",
                     [("bell", hz, -3.0, 3.0)], measure=lambda y: detectors.ess_spike_db(y, c.rate))


def tone_candidate(c: Ctx, y_old: np.ndarray, shape: list[float] | None, ref_pitch: float | None, pitch: float | None,
                   roles_present: set[str] | None = None) -> Candidate | None:
    if not shape:
        return None
    err = tone_error(y_old, c.rate, shape)
    if err < TONE_TRIGGER_DB:
        return None
    import engine
    spec = engine.Spectrum(list(sim.CENTRES), [float(v) for v in rm.band_levels(y_old, c.rate)])
    moves, left = engine.fit_to_target(spec, shape, limit_db=limits.LIVE["eq_gain_db"], why="toward the style's tone",
                                       corridor={}, floor_hz=100.0, max_notches=0, pitch_hz=pitch, ref_pitch_hz=ref_pitch,
                                       vocal=c.role in VOCAL)
    pick = [(m.shape, m.hz, m.gain, m.q) for m in moves if m.shape in ("bell", "low-shelf", "high-shelf") and abs(m.gain) >= 0.5]
    # The home bands (owner, 2026-11-27): the tone layer never cuts a king in its band nor boosts the others there.
    pick = [p for p in engine.king_limits(c.role, roles_present or set(), pick) if abs(p[2]) >= 0.5]
    if not pick:
        return None
    if c.role == "lead-vocal":  # the lead's 1-4 kHz never loses more than 2 dB in total
        lo, hi = limits.LIVE["lead_presence_hz"]
        pick = [(s, hz, max(g, -limits.LIVE["lead_presence_cut_db"]) if lo <= hz <= hi else g, q) for s, hz, g, q in pick]
    label = "tone: " + ", ".join(f"{g:+.1f} dB at {hz:.0f} Hz" for _, hz, g, _ in pick)
    return Candidate(c.name, "tone", label, pick, measure=lambda y: tone_error(y, c.rate, shape))


def mask_candidate(c: Ctx, y_old: np.ndarray, y_lead: np.ndarray | None) -> Candidate | None:
    if y_lead is None or c.role in VOCAL or c.role in ("kick", "bass-guitar", "cajon"):
        return None
    base = y_old * fader_gain(c.volume)
    over = cover_db(base, y_lead, c.rate)
    if over < MASK_TRIGGER_DB:
        return None
    hz, worst = worst_cover_band(base, y_lead, c.rate)
    g = -round(min(3.0, 1.0 + 0.5 * worst), 1)
    return Candidate(c.name, "mask", f"room for the lead: {g:+.1f} dB at {hz:.0f} Hz", [("bell", hz, g, 1.4)],
                     measure=lambda y: cover_db(y * fader_gain(c.volume), y_lead, c.rate))


def comp_candidate(c: Ctx, y_old: np.ndarray, notes: list[str] | None = None) -> Candidate | None:
    """A vocal whose loud moments swing more than its rules want: its compressor's threshold and ratio a little
    firmer, inside the live limits. The offline judge models only the Clean compressor: on another character (VCA bus,
    FET, Opto, Vari-mu) it would judge a different compressor than the one that plays, so it leaves it alone (I8)."""
    from mixprofile import VOCAL_MAX_OVER_DB
    if c.role not in VOCAL_MAX_OVER_DB:
        return None
    at = next((i for i, d in enumerate(c.devices) if d.get("type") == "compressor" and d.get("on", True)), None)
    if at is None:
        return None
    swing = rm.swing_db(y_old, c.rate)
    over = swing - VOCAL_MAX_OVER_DB[c.role]
    if over < COMP_TRIGGER_DB:
        return None
    p = c.devices[at]["params"]
    try:
        character = float(p.get("character", 0.0) or 0.0)
    except (TypeError, ValueError):
        character = 0.0
    if character != 0.0:
        if notes is not None:
            notes.append(f"{c.name}: compressor character not modelled: left alone")
        return None
    thr = float(p.get("threshold", -20.0))
    ratio = float(p.get("ratio", 3.0))
    want = {"device": at, "threshold": thr - min(limits.LIVE["comp_threshold_db"], round(over * 0.8, 1)),
            "ratio": min(limits.LIVE["comp_ratio"][1], round(ratio + 0.5, 2))}
    return Candidate(c.name, "comp", f"compressor firmer: threshold {want['threshold'] - thr:+.1f} dB, ratio {want['ratio']:g}:1 "
                     f"(swing {swing:.1f} dB, wanted {VOCAL_MAX_OVER_DB[c.role]:.1f})", comp=want,
                     measure=lambda y: rm.swing_db(y, c.rate), unit="dB")


# ---------------------------------------------------------------- applying a candidate to a rack, and judging it

def build_changes(c: Ctx, devices: list[dict], cand: Candidate, scale: float = 1.0, comp_out_down: float = 0.0,
                  live: bool = True, nudge: Nudge | None = None) -> tuple[dict[int, dict], list, list[str]]:
    """The device changes a candidate asks for on this rack, inside the live limits. `scale` shrinks the
    boosts (loudness compensation); `comp_out_down` takes the compressor's output down."""
    changes: dict[int, dict] = {}
    claims: list = []
    refused: list[str] = []
    if cand.moves:
        moves = [(s, hz, g * scale if g > 0 else g, q) for s, hz, g, q in cand.moves]
        ch, claims, refused = eqplan.apply_moves(devices, moves, live=live,
                                                 cut_cap_db=limits.REQUEST["cut_cap_db"] if cand.cap_cut else None)
        changes.update(ch)
    if cand.comp:
        at = cand.comp["device"]
        cur = devices[at]["params"]
        got, notes = limits.clamp_compressor(cur, {k: v for k, v in cand.comp.items() if k != "device"}) if live else (
            {k: v for k, v in cand.comp.items() if k != "device"}, [])
        changes.setdefault(at, {}).update(got)
    if cand.sat:
        at = cand.sat["device"]
        got, notes = limits.clamp_saturation(devices[at]["params"], {k: v for k, v in cand.sat.items() if k != "device"})
        changes.setdefault(at, {}).update(got)
    if comp_out_down > 0:
        at = next((i for i, d in enumerate(devices) if d.get("type") == "compressor" and d.get("on", True)), None)
        if at is not None:
            cur = float(changes.get(at, {}).get("output", devices[at]["params"].get("output", 0.0)))
            got, _ = limits.clamp_compressor(devices[at]["params"], {"output": cur - comp_out_down})
            changes.setdefault(at, {}).update(got)
    if nudge is not None and changes:
        changes, notes = nudge.clamp(c.id or c.name, devices, changes)
        refused += notes
    return changes, claims, refused


def rack_cache(c: Ctx) -> dict:
    """The track's render cache (rackmodel.render_rack): kept while the plan works on this track, so the racks judged
    on the same capture share their first devices' output."""
    return c.__dict__.setdefault("_rc", {})


def applied_label(devices: list[dict], changes: dict[int, dict]) -> str:
    """What a change really does to the rack, in the words the banner and the Undo label use: the step that is APPLIED
    (after the nudge limits), never the candidate that was asked for ("-0.5 dB at 1000 Hz", not "-3.0 dB at 1000 Hz").
    Empty when the changes hold nothing worth saying."""
    parts: list[str] = []
    for at in sorted(changes):
        if at >= len(devices):
            continue
        d, new = devices[at], changes[at]
        cur = d.get("params") or {}
        dtype = d.get("type")
        if dtype == "eq8":
            for n in range(1, 9):
                if f"a{n}_gain" not in new and f"a{n}_on" not in new:
                    continue
                was_on = bool(float(cur.get(f"a{n}_on", 0.0) or 0.0))
                old_g = float(cur.get(f"a{n}_gain", 0.0) or 0.0) if was_on else 0.0
                now_on = bool(float(new.get(f"a{n}_on", 1.0 if was_on else 0.0) or 0.0))
                new_g = float(new.get(f"a{n}_gain", cur.get(f"a{n}_gain", 0.0)) or 0.0) if now_on else 0.0
                hz = float(new.get(f"a{n}_freq", cur.get(f"a{n}_freq", 0.0)) or 0.0)
                if abs(new_g - old_g) >= 0.05 and hz > 0:
                    parts.append(f"{new_g - old_g:+.1f} dB at {hz:.0f} Hz")
        elif dtype == "compressor":
            if "threshold" in new and abs(float(new["threshold"]) - float(cur.get("threshold", 0.0))) >= 0.05:
                parts.append(f"compressor threshold {float(new['threshold']) - float(cur.get('threshold', 0.0)):+.1f} dB")
            if "ratio" in new and abs(float(new["ratio"]) - float(cur.get("ratio", 0.0))) >= 0.05:
                parts.append(f"compressor ratio {float(new['ratio']):g}:1")
        elif dtype == "saturation":
            for k in ("drive", "mix"):
                if k in new and abs(float(new[k]) - float(cur.get(k, 0.0))) >= 0.05:
                    parts.append(f"saturation {k} {float(new[k]) - float(cur.get(k, 0.0)):+.1f}")
    return ", ".join(parts)


def merge_changes(devices: list[dict], changes: dict[int, dict]) -> list[dict]:
    return rm.with_params(devices, changes)


def judge(c: Ctx, devices: list[dict], cand: Candidate, margin_db: dict | None = None,
          nudge: Nudge | None = None) -> tuple[Verdict, list[dict]]:
    """One candidate against the rack as it is, on the same audio. Returns (verdict, the new rack when it wins).
    In nudge mode the change is a small step, so it needs a proportionally smaller win (NUDGE["margin_scale"])."""
    margins = {**KIND_MARGIN_DB, **(margin_db or {})}
    if nudge is not None:
        margins = {k: v * NUDGE["margin_scale"] for k, v in margins.items()}
    y_old, info_old = rm.render_rack(c.x, c.rate, devices, rack_cache(c))
    v = Verdict(c.name, cand.kind, cand.label, False)
    scale, down = 1.0, 0.0
    loud_old = rm.loudness(y_old, c.rate)
    for attempt in range(5):
        changes, claims, refused = build_changes(c, devices, cand, scale, down, nudge=nudge)
        if not changes:
            v.why = "; ".join(refused) or "nothing to change inside the limits"
            return v, devices
        new = merge_changes(devices, changes)
        y_new, info_new = rm.render_rack(c.x, c.rate, new, rack_cache(c))
        louder = rm.loudness(y_new, c.rate) - loud_old
        if louder <= LOUDER_TOLERANCE_DB:
            break
        # Levels only come down (G6, D4): compensate on the compressor's output, else shrink the boosts.
        if any(d.get("type") == "compressor" and d.get("on", True) for d in devices) and down + louder <= limits.LIVE["comp_output_down_db"] + 1e-6:
            down += louder
        elif any(g > 0 for _, _, g, _ in cand.moves) and scale > 0.2:
            scale *= 0.5
        else:
            v.why = f"would make the part {louder:.1f} dB louder and that can't be compensated: left to the Copilot"
            return v, devices
    else:
        v.why = "couldn't be made level-neutral: left to the Copilot"
        return v, devices
    # Guards that hold for every kind.
    pk_old, pk_new = rm.peak_db(y_old), rm.peak_db(y_new)
    if pk_new > max(pk_old + 0.2, CEILING_DB):
        v.why = f"peaks would reach {pk_new:.1f} dBFS (over the {CEILING_DB:.0f} dBFS ceiling)"
        return v, devices
    lim = saturation.limit_db(c.role)
    for i, dist in info_new["distortion_db"].items():
        if dist > max(info_old["distortion_db"].get(i, -120.0), lim) + 0.1:
            v.why = f"saturation would read {dist:.1f} dB (limit {lim:.0f})"
            return v, devices
    if c.role == "lead-vocal":
        old_total = [b for d in devices if d["type"] == "eq8" for b in limits.eq_bands_of(d["params"])]
        new_total = [b for d in new if d["type"] == "eq8" for b in limits.eq_bands_of(d["params"])]
        cutn = limits.presence_cut_db(old_total, new_total)
        if cutn > limits.LIVE["lead_presence_cut_db"] + 0.05:
            v.why = f"would cut the lead's 1-4 kHz by {cutn:.1f} dB (the most is {limits.LIVE['lead_presence_cut_db']:g})"
            return v, devices
    v.changes, v.claims = changes, claims
    if cand.trusted:
        v.win, v.why = True, cand.label
        return v, new
    before, after = cand.measure(y_old), cand.measure(y_new)
    v.before, v.after = before, after
    need = margins.get(cand.kind, 0.5)
    if before - after >= need:
        v.win = True
        v.why = f"{before:.1f} -> {after:.1f} {cand.unit}"
        return v, new
    v.why = f"not clearly better ({before:.1f} -> {after:.1f}, needs {need:g} better)"
    return v, devices


# ---------------------------------------------------------------- the plan

# A track whose EQ is full, or whose only change would be on bands it already uses beyond the nudge limits, gets no plan
# note each time it is listened to (it says nothing new). An EQ that is FULL is not silent, though: the plan reports it
# (`FixPlan.eq_full`), the scheduler rests the track a shorter time and says "Needs you: <track>: EQ is full" once.
EQ_FULL_WHY = "all 8 EQ bands are in use"
QUIET_WHY = (EQ_FULL_WHY, "nothing left to nudge", "nothing to change inside the limits")

# Tracks planned at the same time (numpy and scipy release the GIL). Two: each track's render cache and the band memo
# hold tens of MB of float64 audio, and a third worker only added peak memory (fix list 5, P8).
PLAN_WORKERS = 2 if (os.cpu_count() or 2) >= 2 else 1


@dataclass
class _TrackPlan:
    """What planning one track found: merged into the FixPlan in desk order, so the result does not depend on timing."""
    verdicts: list = field(default_factory=list)
    notes: list = field(default_factory=list)
    changes: dict = field(default_factory=dict)         # {device index: params}
    summary: list = field(default_factory=list)
    eq_full: bool = False                               # something was worth doing but all 8 EQ bands are in use
    judged: bool = False                                # at least one candidate was judged


def _plan_track(c: Ctx, ctxs: list[Ctx], y_lead, targets: dict, corrections: list[dict], readings: dict, room: str,
                margin_db: dict | None, nudge: Nudge | None, vcache: dict) -> _TrackPlan:
    out = _TrackPlan()
    try:
        devices = [dict(d) for d in c.devices]
        miss = rm.unmodelled(devices)
        loud = rm.loudness(c.x, c.rate)
        if loud < -60:
            out.notes.append(f"{c.name}: silent while listening: left alone")
            return out
        y_old, _ = rm.render_rack(c.x, c.rate, devices, rack_cache(c))
        shape = target_for(targets, c.role).get("shape")
        ref_pitch = target_for(targets, c.role).get("ref_pitch_hz") or target_for(targets, c.role).get("pitch_hz")
        cands: list[Candidate] = []
        sc = sat_candidate(c, readings.get(c.id, {}))
        if sc:
            cands.append(sc)
        pitch = None
        if c.role in BOX_ROLES:
            others = [o.x for o in ctxs if o is not c]
            scan = detectors.Scan(c.x, c.rate, others, voice_cache=vcache)
            pitch = scan.median_pitch()
            bc, notes = box_candidate(c, scan, list(sim.CENTRES), shape, corrections, room)
            out.notes += notes
            if bc:
                cands.append(bc)
        for cand in (ess_candidate(c, y_old), tone_candidate(c, y_old, shape, ref_pitch, pitch, {o.role for o in ctxs}),
                     mask_candidate(c, y_old, y_lead), comp_candidate(c, y_old, out.notes)):
            if cand:
                cands.append(cand)
        # The home bands hold for every kind of live move (2026-11-28 rig: a "room for the lead" cut took the piano's
        # 1 kHz down 1 dB): a king is never cut in its band, the parts it shares the band with never boosted there.
        import engine
        present = {o.role for o in ctxs}
        emptied = []
        for cand in cands:
            if cand.moves:
                cand.moves = engine.king_limits(c.role, present, cand.moves)
                if not cand.moves and cand.comp is None and cand.sat is None:
                    emptied.append(cand)
        cands = [cand for cand in cands if cand not in emptied]
        if not cands:
            return out
        rack = devices
        for cand in cands:
            if cand.moves and not eqplan.eq_indices(rack):
                out.notes.append(f"{c.name}: no EQ to tweak ({cand.label})")
                continue
            if cand.comp is None and cand.kind == "comp":
                continue
            v, rack_after = judge(c, rack, cand, margin_db, nudge)
            out.verdicts.append(v)
            out.judged = True
            if EQ_FULL_WHY in v.why:
                out.eq_full = True
            if v.win:
                said = applied_label(rack, v.changes)       # the step that is applied, measured on the rack before it
                for at, ch in v.changes.items():
                    out.changes.setdefault(at, {}).update(ch)
                out.summary.append(f"{c.name}: {said or cand.label}")
                rack = rack_after
            elif not any(q in v.why for q in QUIET_WHY):
                out.notes.append(f"{c.name}: {cand.label}: {v.why}")
        if miss and out.changes:
            out.notes.append(f"{c.name}: the model leaves out {', '.join(sorted(set(miss)))}; judged without")
        if out.changes:
            out.eq_full = False                        # something was done on this track: it is not stuck
        return out
    finally:
        c.__dict__.pop("_rc", None)       # the rendered stages of this track are not needed again


def plan_fix(ctxs: list[Ctx], *, targets: dict | None = None, corrections: list[dict] | None = None,
             readings: dict[str, dict[int, float]] | None = None, room: str = "", only: list[str] | None = None,
             margin_db: dict | None = None, nudge: Nudge | None = None, workers: int | None = None) -> FixPlan:
    """Candidates per track, judged one by one on the same audio, each against the rack as the earlier winners
    left it. Nothing is added: a track without the effect a change needs is reported.

    The tracks are independent once the lead is rendered, so up to `workers` of them are planned at the same time
    (PLAN_WORKERS by default; 1 = one after the other). The result is merged in desk order and is the same either way."""
    targets = targets or {}
    corrections = corrections or []
    readings = readings or {}
    plan = FixPlan()
    leads = [c for c in ctxs if c.role == "lead-vocal"]
    y_lead = None
    if leads:
        lead = leads[0]
        y_lead = rm.render_rack(lead.x, lead.rate, lead.devices, rack_cache(lead))[0] * fader_gain(lead.volume)
        for other in leads[1:]:
            n = min(y_lead.shape[-1], other.x.shape[-1])
            y_lead = y_lead[..., :n] + rm.render_rack(other.x, other.rate, other.devices, rack_cache(other))[0][..., :n] * fader_gain(other.volume)
    if nudge is not None:
        with nudge._lock:
            nudge.origin = {(c.id or c.name): c.devices for c in ctxs}
    vcache: dict = {}          # the bleed scans share each track's voice-band frames (detectors.Scan)
    todo = [c for c in ctxs if c.role and not hands_off(c.role) and not (only and c.name not in only and c.id not in only)]
    try:
        n_workers = max(1, min(PLAN_WORKERS if workers is None else int(workers), len(todo)))
        args = (ctxs, y_lead, targets, corrections, readings, room, margin_db, nudge, vcache)
        if n_workers > 1:
            from concurrent.futures import ThreadPoolExecutor
            with ThreadPoolExecutor(max_workers=n_workers, thread_name_prefix="plan") as pool:
                results = list(pool.map(lambda c: _plan_track(c, *args), todo))
        else:
            results = [_plan_track(c, *args) for c in todo]
    finally:
        for c in ctxs:
            c.__dict__.pop("_rc", None)
        if nudge is not None:
            with nudge._lock:
                nudge.origin = {}
        rm.clear_caches()                              # the band memo holds rendered audio: not kept after the plan
    for c, r in zip(todo, results):
        plan.verdicts += r.verdicts
        plan.notes += r.notes
        plan.summary += r.summary
        if r.judged:
            plan.judged.append(c.name)
        if r.eq_full:
            plan.eq_full.append(c.name)
        if r.changes:
            plan.changes[c.name] = r.changes
    return plan


def plan_items(plan: FixPlan, ctxs: list[Ctx], ramp: float = RAMP_S) -> list[dict]:
    """The plan as PlanItems, ramped (one ApplyPlan; the desk applies it whole)."""
    by_name = {c.name: c for c in ctxs}
    items: list[dict] = []
    for name, devs in plan.changes.items():
        c = by_name[name]
        for at, params in devs.items():
            dtype = c.devices[at]["type"]
            for pid, val in params.items():
                cur = (c.devices[at]["params"] or {}).get(pid)
                if cur is not None and abs(float(cur) - float(val)) < 1e-9:
                    continue
                # Band switches (type, on) can't ramp: the EQ fades a band itself.
                r = 0.0 if pid.endswith("_type") or pid.endswith("_on") else ramp
                items.append(runs.item(c.id or c.name, "param", float(val), device=at, param=pid, ramp=r, type=dtype))
    return items


# ---------------------------------------------------------------- the problem scan (when to start: §3.0)

def scan_problems(desk: dict, analysis: dict, targets: dict | None = None) -> dict[str, list[tuple[str, float]]]:
    """From the desk and the Analyzer (no audio): each track's lasting problems as (kind, severity dB), for the
    scheduler (fixsched.py). A problem here only starts a listen; the fix itself re-measures on audio."""
    import engine
    targets = targets or {}
    out: dict[str, list[tuple[str, float]]] = {}
    centres = [b["hz"] if isinstance(b, dict) else float(b) for b in analysis.get("bands", [])]
    meas = {t.get("id"): t for t in analysis.get("tracks", [])}
    specs = {}
    for tid, t in meas.items():
        lv = [b["db"] if isinstance(b, dict) else float(b) for b in t.get("long", [])]
        if centres and len(lv) == len(centres) and max(lv, default=-120.0) > -100.0:
            specs[tid] = (engine.Spectrum(centres, lv), t)
    lead_ids = [s.get("id") for s in desk.get("tracks", []) if s.get("role") == "lead-vocal"]
    lead = None
    if lead_ids and lead_ids[0] in specs:
        sp, _ = specs[lead_ids[0]]
        vol = next((s.get("volume", 0.0) for s in desk["tracks"] if s.get("id") == lead_ids[0]), 0.0)
        lead = (sp, vol)
    for s in desk.get("tracks", []):
        tid, role = s.get("id"), s.get("role", "")
        if hands_off(role):
            continue                      # AUX and presentation audio are never touched (rule O10)
        probs: list[tuple[str, float]] = []
        if tid in specs and role:
            sp, t = specs[tid]
            shape = target_for(targets, role).get("shape")
            if shape and len(shape) == len(centres):
                mid = [i for i, f in enumerate(centres) if 100 <= f <= 10000]
                own = [sp.db[i] for i in mid]
                tg = [shape[i] for i in mid]
                om, tm = sum(own) / len(own), sum(tg) / len(tg)
                corr = engine.into_corridor([o - om for o in own], [x - tm for x in tg], [centres[i] for i in mid], None)
                worst = max(abs(x) for x in corr)
                if worst >= 3.0:
                    probs.append(("tone", worst))
            if role in BOX_ROLES:
                hz, prom, _ = sp.peak(500, 800)
                if prom >= 5.0:
                    probs.append(("box", prom))
            if role == "lead-vocal":
                hz, prom, _ = sp.peak(5000, 9000)
                if prom >= 6.0:
                    probs.append(("ess", prom))
            if lead and role not in VOCAL and role not in ("kick", "bass-guitar", "cajon") and tid not in lead_ids:
                sel = [i for i, f in enumerate(centres) if 1000 <= f <= 5000]
                over = sorted((max(0.0, sp.db[i] + s.get("volume", 0.0) - (lead[0].db[i] + lead[1] - 6.0)) for i in sel), reverse=True)[:3]
                if over and sum(over) / len(over) >= 2.0:
                    probs.append(("mask", sum(over) / len(over)))
        for i, d in enumerate(s.get("devices") or []):
            if isinstance(d, dict) and d.get("type") == "saturation" and d.get("on", True):
                meter = d.get("distortion_db")
                lim = saturation.limit_db(role)
                if isinstance(meter, (int, float)) and math.isfinite(meter) and meter > lim + 3.0:
                    probs.append(("sat", meter - lim))
        if probs:
            out[tid] = probs
    return out


# ---------------------------------------------------------------- the whole run

class LiveFix:
    def __init__(self, obs, *, client: str = "copilot", kind: str = "copilot-fix", targets: dict | None = None,
                 hold: Callable[[bool], None] | None = None, listen_s: float = LISTEN_S, check_s: float = CHECK_S,
                 ramp_s: float = RAMP_S, dry_run: bool = False, sleep: Callable[[float], None] = time.sleep,
                 clock: Callable[[], float] = time.monotonic, say: Callable | None = None, room: str = "",
                 corrections: list[dict] | None = None, heartbeat_s: float = runs.HEARTBEAT_S,
                 nudge: Nudge | None = None, who: str = "Copilot"):
        self.nudge = nudge
        self.who = who                      # whose chip it is: "Copilot" or "Autopilot"
        self.obs, self.client, self.kind = obs, client, kind
        self.targets = targets or {}
        self.hold = hold or (lambda on: None)
        self.listen_s, self.check_s, self.ramp_s = listen_s, check_s, ramp_s
        self.dry_run = dry_run
        self.sleep, self.clock = sleep, clock
        self.say = say or runs.progress
        self.room = room
        self.corrections = corrections
        self.heartbeat_s = heartbeat_s

    def _freeze(self, on: bool) -> None:
        self.hold(on)
        if self.dry_run:
            return  # a dry run only reads: no lease, and nothing is written to the desk
        try:  # best effort: the desk's own level riding holds still too (an older desk has no `frozen`)
            self.obs.mixer("SetCopilot", {"frozen": bool(on)})
        except Exception:
            pass

    def run(self, only: list[str] | None = None, why: str = "") -> FixResult:
        res = FixResult()
        k = self.kind
        if only:
            try:
                names = [s for t in (self.obs.mixer("GetDesk").get("desk") or {}).get("tracks", []) for s in (t.get("id"), t.get("name"))]
            except Exception:
                names = None   # can't tell: the run itself will say what is wrong
            missing = [n for n in only if names is not None and n not in names]
            if missing:
                res.state, res.text = "failed", "No track called " + ", ".join(repr(n) for n in missing) + " on the desk"
                self.say(k, res.text, None, "failed", False)
                return res
        try:
            make = runs.NoRun if self.dry_run else runs.Run   # a dry run takes no lease (K9)
            run = make(self.obs, self.client, self.kind, heartbeat_s=self.heartbeat_s, say=self.say, sleep=self.sleep, clock=self.clock)
            run.begin()
        except runs.RunError as e:
            res.state, res.text = "failed", f"The desk wouldn't start a run: {e}"
            self.say(k, res.text, None, "failed", False)
            return res
        # Riding is held only for the live check after the change lands (plan D7): listening and planning leave the
        # faders and the loop free (the planning runs on its own threads and takes seconds, not a minute).
        self._frozen = False
        rec = None
        try:
            run.progress(f"{self.who}: listening to the band ({self.listen_s:.0f} s)" + (f" ({why})" if why else ""), 0.0, "listening")
            said_at = [0.0]

            def listening(got: float, total: float) -> None:
                # Said once (above), then at most every LISTEN_SAY_S with the seconds left: not a line every half second.
                if got - said_at[0] >= LISTEN_SAY_S:
                    said_at[0] = got
                    run.progress(f"{self.who}: listening to the band ({max(0.0, total - got):.0f} s left)",
                                 0.5 * got / max(total, 1e-9), "listening")

            rec = listen.record(self.obs, self.listen_s, "pre", sleep=self.sleep, clock=self.clock, check=run.check,
                                tick=listening)
            if not rec.ok:
                res.state, res.text = "failed", f"Couldn't hear the band: nothing changed ({rec.why})"
                run.progress(res.text, None, "failed")
                return res
            desk = self.obs.mixer("GetDesk").get("desk") or {}
            ctxs = self._contexts(desk, rec)
            if not ctxs or all(rm.loudness(c.x, c.rate) < -60 for c in ctxs):
                res.state, res.text = "needs-you", "Couldn't hear the band: nothing changed"
                run.progress(res.text, None, "needs-you")
                return res
            run.progress(f"{self.who}: working out what is clearly off", 0.55, "working")
            readings = {s.get("id"): {i: d["distortion_db"] for i, d in enumerate(s.get("devices") or [])
                                      if isinstance(d, dict) and isinstance(d.get("distortion_db"), (int, float))
                                      and math.isfinite(d["distortion_db"])}
                        for s in desk.get("tracks", [])}
            corrections = self.corrections if self.corrections is not None else singers.load()
            if self.nudge is not None:
                self.nudge.observe(desk)
            plan = plan_fix(ctxs, targets=self.targets, corrections=corrections, readings=readings, room=self.room, only=only,
                            nudge=self.nudge)
            res.plan = plan
            res.lines = plan.summary + plan.notes
            if not plan.any:
                res.text = "No clearly better mix found" + (" on " + ", ".join(plan.judged) if plan.judged else "")
                if plan.eq_full:
                    res.text += " (EQ is full on " + ", ".join(plan.eq_full) + ")"
                res.text += ": left as it was"
                run.progress(res.text, 1.0, "done")
                return res
            items = plan_items(plan, ctxs, self.ramp_s)
            if self.dry_run:
                res.text = "Dry run: would change " + "; ".join(plan.summary)
                run.progress(res.text, 1.0, "done")
                return res
            baseline = self._peaks(plan, ctxs)
            run.progress(f"{self.who}: adjusting " + ", ".join(sorted(plan.changes)), 0.6, "working")
            self._frozen = True
            self._freeze(True)
            got = run.apply_plan(items, "Live fix: " + "; ".join(plan.summary)[:80], live=True, desk=desk)
            res.applied = got["sent"] > 0
            if self.nudge is not None:
                by_id = {c.name: c.id for c in ctxs}
                for name, devs in plan.changes.items():
                    self.nudge.applied(by_id.get(name) or name, devs)
            for s in got["skipped"]:
                res.lines.append(f"the desk skipped: {s}")
            run.wait(self.ramp_s)
            harm = self._no_harm_check(run, plan, ctxs, baseline)
            if harm:
                try:
                    run.undo()
                except Exception as e:  # pragma: no cover - a desk without Undo
                    harm += f" (and Undo failed: {e})"
                res.rolled_back, res.state = True, "needs-you"
                if self.nudge is not None:
                    for name in plan.changes:
                        self.nudge.forget({c.name: c.id for c in ctxs}.get(name) or name)
                res.text = f"Rolled back: {harm}"
                run.progress(res.text, 1.0, "needs-you")
                return res
            if run.revoked.is_set():
                res.text = "You took over: the fix stopped where it was (Undo is in the list)"
                res.state = "needs-you"
                run.progress(res.text, 1.0, "needs-you", undo=True)
                return res
            res.text = "; ".join(plan.summary)
            run.progress("Done: " + res.text, 1.0, "done", undo=True)
            return res
        except runs.RunError as e:
            res.state, res.text = "failed", f"Stopped: {e}"
            self.say(k, res.text, None, "failed", False)
            return res
        except ObsError as e:
            res.state, res.text = "failed", f"Stopped: {e}"
            self.say(k, res.text, None, "failed", False)
            return res
        finally:
            if self._frozen:
                self._freeze(False)
            if rec is not None:
                rec.cleanup()
            run.end()

    # ------------------------------------------------------------ pieces

    def _contexts(self, desk: dict, rec: listen.Recording) -> list[Ctx]:
        out = []
        by_name = {s.get("name"): (i, s) for i, s in enumerate(desk.get("tracks", []))}
        for name, cap in rec.files.items():
            if name not in by_name or cap.x is None:
                continue
            i, s = by_name[name]
            role = s.get("role") or cap.role
            out.append(Ctx(s.get("id") or name, name, role, singers.singer_of(s), float(s.get("volume", 0.0)),
                           rack_of(s), cap.x, cap.rate, i))
        return out

    def _peaks(self, plan: FixPlan, ctxs: list[Ctx]) -> dict[str, float]:
        """Each changed track's post-rack peak just before the change (the no-harm check's baseline)."""
        ids = {c.name: c.id for c in ctxs}
        got: dict[str, float] = {}
        try:
            an = self.obs.mixer("GetAnalysis")
        except Exception:
            return got
        for t in an.get("tracks", []):
            for name, tid in ids.items():
                if name in plan.changes and t.get("id") == tid:
                    got[name] = float(t.get("post_peak_db", -120.0))
        return got

    def _no_harm_check(self, run: runs.Run, plan: FixPlan, ctxs: list[Ctx], baseline: dict[str, float]) -> str:
        """10 s live: no new peaks over the ceiling, saturation under its limit. Returns what went wrong, or ''."""
        ids = {c.name: c.id for c in ctxs if c.name in plan.changes}
        return check_no_harm(self.obs, run, ids, baseline, self.check_s, self.sleep, self.clock)


def check_no_harm(obs, run: runs.Run, ids: dict[str, str], baseline: dict[str, float], seconds: float,
                  sleep: Callable[[float], None] = time.sleep, clock: Callable[[], float] = time.monotonic) -> str:
    """The no-harm check (plan §3.1 step 5), shared with "Sounds...": for `seconds`, no changed track (name ->
    id) peaks over the ceiling beyond its baseline, and no saturation reads over its limit. Returns what went
    wrong, or ''. A run the operator revoked ends the check quietly (the operator wins)."""
    end = clock() + seconds
    while clock() < end:
        if run.revoked.is_set():
            return ""
        sleep(0.5)
        try:
            an = obs.mixer("GetAnalysis")
            desk = obs.mixer("GetDesk").get("desk") or {}
        except Exception:
            continue
        for t in an.get("tracks", []):
            for name, tid in ids.items():
                if t.get("id") == tid:
                    pk = float(t.get("post_peak_db", -120.0))
                    was = baseline.get(name, -120.0)
                    if pk > CEILING_DB and pk > was + PEAK_SLACK_DB:
                        return f"{name} peaked at {pk:.1f} dBFS, over the {CEILING_DB:.0f} dBFS ceiling"
        for s in desk.get("tracks", []):
            if s.get("name") in ids:
                lim = saturation.limit_db(s.get("role", ""))
                for d in s.get("devices") or []:
                    m = (d or {}).get("distortion_db")
                    if (d or {}).get("type") == "saturation" and isinstance(m, (int, float)) and math.isfinite(m) and m > lim + SAT_SLACK_DB:
                        return f"{s['name']}'s saturation read {m:.1f} dB, over its {lim:.0f} dB limit"
    return ""


def main(argv: list[str]) -> int:
    p = runs.CliParser(description="The live fix: listen 30 s, fix what is clearly off, check.", kind="tweak")
    p.add_argument("--host", default="localhost")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    p.add_argument("--only", action="append", default=[], help="only this track (name or id)")
    p.add_argument("--seconds", type=runs.positive_float, default=LISTEN_S, help="seconds to listen (more than 0)")
    p.add_argument("--targets", help="learned targets (learn.py): the style's tone per role")
    import styles as _styles
    p.add_argument("--style", default="church-acoustic", choices=_styles.names())
    p.add_argument("--dry-run", action="store_true", help="plan and judge only: nothing is applied")
    p.add_argument("--client", default="tweak-live-now")
    args = p.parse_args(argv)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    import styles
    args.targets = styles.targets_file(args.style, args.targets)  # the style's own tone, unless one was named
    targets = runs.read_json_file(args.targets, "tweak").get("targets", {}) if args.targets else {}
    styles.apply(args.style)
    try:
        obs = Obs(args.host, args.port, args.password)
    except (OSError, ObsError) as e:
        runs.progress("tweak", f"Can't reach OBS at {args.host}:{args.port}: {e}", None, "failed")
        return 2
    try:
        res = LiveFix(obs, client=args.client, kind="tweak", targets=targets, listen_s=args.seconds,
                      dry_run=args.dry_run).run(args.only or None, "Tweak live now")
        for line in res.lines:
            print("  " + line)
        return 0 if res.state != "failed" else 1
    finally:
        obs.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
