"""Detectors for "tell Auto Mix what you hear" (plan §8b.3): what counts as a fixed resonance.

A frequency scan alone only prints a table; this picks peaks and says when it isn't sure.

- One scan resolution, 1/24 octave (SCAN_OCT), for finding and for the thresholds (the 6 dB auto threshold of
  §8b.5 is calibrated on it).
- Pitch groups, not a 4-semitone span: frames are split by the sung note, and a peak counts only if it shows in
  at least 3 pitch groups (a song in one key keeps landing on its tonic and fifth, whose harmonics look fixed).
- Narrow, not a formant: a fixed resonance must be at most 1/4 octave wide. Anything broader is a build-up,
  judged against the role's target (never against the voice's own curve: that moves with the mic distance).
- Bleed: a frame counts only when this mic is clearly louder in the voice band than every other recorded mic and
  the frame is voiced. With less than 8 s of such frames, the answer is "not sure".
- The room, carefully: a peak is the room's only when it shows on at least 2 voices, in frames where each sings
  alone, on different mic positions.

Everything returns a Finding with `kind` and `why`; "not-sure" and "none" mean change nothing.

Needs numpy. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

import numpy as np

SCAN_OCT = 1 / 24
FRAME = 16384            # 0.34 s at 48 kHz; 2.9 Hz bins: finer than 1/24 octave from 150 Hz up
HOP = 4096
GRID_LO, GRID_HI = 150.0, 8000.0
VOICE_BAND = (200.0, 3500.0)
PITCH_RANGE = (70.0, 800.0)
MIN_CLEAN_S = 8.0        # less clean singing than this: "not sure"
MIN_GROUPS = 3
MIN_GROUP_SHARE = 0.6    # and in most of the groups: a harmonic lands on one bin in a few notes by chance
MIN_GROUP_FRAMES = 6
NARROW_OCT = 0.25
AUTO_PROMINENCE_DB = 6.0
BLEED_MARGIN_DB = 3.0
ALONE_MARGIN_DB = 6.0
SING_BELOW_TOP_DB = 20.0


@dataclass
class Finding:
    kind: str                  # narrow | broad | none | not-sure
    why: str = ""
    hz: float = 0.0
    prominence_db: float = 0.0
    width_oct: float = 0.0
    groups: int = 0
    clean_s: float = 0.0
    cut_db: float = 0.0        # what T9 would cut (3 dB), 0 when nothing
    q: float = 0.0
    extra: dict = field(default_factory=dict)

    @property
    def found(self) -> bool:
        return self.kind in ("narrow", "broad")


def grid_hz() -> np.ndarray:
    n = int(round(math.log2(GRID_HI / GRID_LO) / SCAN_OCT))
    return GRID_LO * 2.0 ** (np.arange(n + 1) * SCAN_OCT)


# ---------------------------------------------------------------- the scan

class Scan:
    """One voice's frames: spectra on the 1/24-octave grid, pitch, the clean singing frames and their groups."""

    def __init__(self, x: np.ndarray, rate: int, others: list[np.ndarray] | None = None, *, need_pitch: bool = True,
                 voice_cache: dict | None = None):
        """`voice_cache` ({id(array): its voice-band level per frame}) is shared by the scans of one plan: the bleed
        references are the other tracks, so each track's frames are transformed once and not once per scan."""
        key_x = (id(x), np.shape(x))
        x_in = x
        x = np.nan_to_num(np.asarray(x, dtype=np.float64), nan=0.0, posinf=0.0, neginf=0.0)
        if x.ndim == 2:
            x = x.mean(axis=0)
        self.rate = rate
        self.grid = grid_hz()
        self.n_samples = x.size
        self.frames = 0
        self.G = np.zeros((0, self.grid.size))
        self.pitch = np.zeros(0)
        self.voice_db = np.zeros(0)
        self.clean = np.zeros(0, dtype=bool)
        self.sing = np.zeros(0, dtype=bool)
        self.has_others = bool(others)
        self.notes: list[str] = []   # what was left out and why (a bleed reference too short to use)
        self.mean_power = np.zeros(0)
        self.freqs = np.zeros(0)
        if x.size < FRAME + HOP:
            return
        wins = np.lib.stride_tricks.sliding_window_view(x, FRAME)[::HOP]
        self.frames = wins.shape[0]
        win = np.hanning(FRAME)
        Z = np.fft.rfft(wins * win, axis=1)
        P = Z.real ** 2 + Z.imag ** 2
        self.freqs = np.fft.rfftfreq(FRAME, 1.0 / rate)
        self.G = 10 * np.log10(self._to_grid(P) + 1e-20)
        self.voice_db = self._voice_db(P)
        if voice_cache is not None:
            voice_cache[key_x] = (x_in, self.voice_db)
        self.pitch = self._pitch(wins, rate)
        top = float(np.percentile(self.voice_db, 95))
        self.sing = self.voice_db > top - SING_BELOW_TOP_DB
        if need_pitch:
            self.sing &= np.isfinite(self.pitch)
        clean = self.sing.copy()
        self.other_db = []
        for o_in in (others or []):
            osize = int(np.shape(o_in)[-1]) if np.ndim(o_in) else 0
            n = min(osize, x.size)
            if n < FRAME:
                self.notes.append(f"a bleed reference of {osize} samples is shorter than one frame ({FRAME}): ignored")
                continue
            m = min((n - FRAME) // HOP + 1, self.frames)
            hit = voice_cache.get((id(o_in), np.shape(o_in))) if voice_cache is not None else None
            if hit is not None and hit[0] is o_in and hit[1].size >= m:
                vd = hit[1][:m]
            else:
                o = np.asarray(o_in, dtype=np.float64)
                if o.ndim == 2:
                    o = o.mean(axis=0)
                o = np.nan_to_num(o, nan=0.0, posinf=0.0, neginf=0.0)
                ow = np.lib.stride_tricks.sliding_window_view(o[:n], FRAME)[::HOP]
                Po = np.abs(np.fft.rfft(ow[:m] * win, axis=1)) ** 2
                vd = self._voice_db(Po)
                if voice_cache is not None and m == (osize - FRAME) // HOP + 1 and n == osize:
                    voice_cache[(id(o_in), np.shape(o_in))] = (o_in, vd)
            pad = np.full(self.frames, -200.0)
            pad[:m] = vd
            self.other_db.append(pad)
            clean &= self.voice_db - pad >= BLEED_MARGIN_DB
        self.has_others = bool(self.other_db)
        self.clean = clean
        self.mean_power = P[self.clean].mean(axis=0) if self.clean.any() else np.zeros(P.shape[1])

    # -- helpers
    def _to_grid(self, P: np.ndarray) -> np.ndarray:
        half = 2 ** (SCAN_OCT / 2)
        out = np.empty((P.shape[0], self.grid.size))
        for j, g in enumerate(self.grid):
            a = int(np.searchsorted(self.freqs, g / half))
            b = int(np.searchsorted(self.freqs, g * half))
            if b <= a:
                k = min(int(np.searchsorted(self.freqs, g)), P.shape[1] - 1)
                out[:, j] = P[:, k]
            else:
                out[:, j] = P[:, a:b].mean(axis=1)
        return out

    def _voice_db(self, P: np.ndarray) -> np.ndarray:
        lo, hi = VOICE_BAND
        sel = (self.freqs >= lo) & (self.freqs <= hi)
        return 10 * np.log10(P[:, sel].sum(axis=1) + 1e-20)

    @staticmethod
    def _pitch(wins: np.ndarray, rate: int) -> np.ndarray:
        """Autocorrelation pitch on each frame's centre (NaN: not voiced)."""
        n = 4096
        c0 = (wins.shape[1] - n) // 2
        seg = wins[:, c0:c0 + n] * np.hanning(n)
        seg = seg - seg.mean(axis=1, keepdims=True)
        F = np.fft.rfft(seg, 2 * n, axis=1)
        r = np.fft.irfft(np.abs(F) ** 2, axis=1)[:, :n]
        r0 = r[:, :1] + 1e-12
        r = r / r0
        lo, hi = int(rate / PITCH_RANGE[1]), int(rate / PITCH_RANGE[0])
        seg_r = r[:, lo:hi]
        lag = seg_r.argmax(axis=1) + lo
        peak = seg_r.max(axis=1)
        out = np.full(wins.shape[0], np.nan)
        voiced = peak > 0.55
        # An octave error check: the autocorrelation of a harmonic tone peaks at 2x, 3x the lag too, and the
        # first strong peak is the pitch. Take the shortest lag within 90 % of the best.
        for i in np.flatnonzero(voiced):
            row = seg_r[i]
            strong = np.flatnonzero((row >= 0.9 * peak[i]) & (row >= np.r_[row[1:], 0]) & (row >= np.r_[0, row[:-1]]))
            L = (strong[0] if strong.size else lag[i] - lo) + lo
            out[i] = rate / L
        return out

    # -- queries
    def prominence_of(self, y: np.ndarray, hz: float) -> float:
        """How far a rendered version of the same audio (the rack's output) stands over its neighbours at hz,
        on the clean frames of this scan (so before and after are judged on the same frames)."""
        y = np.asarray(y, dtype=np.float64)
        if y.ndim == 2:
            y = y.mean(axis=0)
        if not self.clean.any() or y.size < FRAME:
            return 0.0
        wins = np.lib.stride_tricks.sliding_window_view(y, FRAME)[::HOP]
        idx = np.flatnonzero(self.clean)
        idx = idx[idx < wins.shape[0]]
        if idx.size == 0:
            return 0.0
        P = np.abs(np.fft.rfft(wins[idx] * np.hanning(FRAME), axis=1)) ** 2
        curve = np.median(10 * np.log10(self._to_grid(P) + 1e-20), axis=0)
        j = int(np.argmin(np.abs(np.log2(self.grid / hz))))
        return _prominence(curve, j)

    @property
    def clean_s(self) -> float:
        return float(self.clean.sum()) * HOP / self.rate

    def median_pitch(self) -> float | None:
        p = self.pitch[self.sing]
        return float(np.median(p)) if p.size else None

    def groups(self) -> dict[int, np.ndarray]:
        """Clean frames by the sung note (semitone); only groups of at least MIN_GROUP_FRAMES."""
        out: dict[int, list[int]] = {}
        for i in np.flatnonzero(self.clean):
            if not np.isfinite(self.pitch[i]):
                continue
            out.setdefault(int(round(12 * math.log2(self.pitch[i] / 440.0))), []).append(i)
        return {k: np.array(v) for k, v in out.items() if len(v) >= MIN_GROUP_FRAMES}


def median_pitch(x: np.ndarray, rate: int) -> float | None:
    """The singer's median pitch (Hz) over the singing frames, or None."""
    return Scan(x, rate).median_pitch()


# ---------------------------------------------------------------- peaks

def _prominence(curve: np.ndarray, j: int) -> float:
    """A bin against its neighbours 1/8 to 1/4 octave away on both sides (dB)."""
    left = curve[max(0, j - 6):max(0, j - 2)]
    right = curve[j + 3:j + 7]
    nb = np.concatenate([left, right])
    return float(curve[j] - nb.mean()) if nb.size else 0.0


def _prom_curve(curve: np.ndarray) -> np.ndarray:
    return np.array([_prominence(curve, j) for j in range(curve.size)])


def fixed_resonances(scan: Scan, lo: float, hi: float, min_prom: float = 4.0, min_groups: int = MIN_GROUPS) -> tuple[list[Finding], str]:
    """Narrow fixed resonances in lo..hi: peaks seen in at least `min_groups` pitch groups. Returns (findings,
    reason when it can't say)."""
    if scan.frames == 0:
        return [], "too little audio"
    if scan.clean_s < MIN_CLEAN_S:
        return [], f"only {scan.clean_s:.0f} s of clean singing ({MIN_CLEAN_S:.0f} s needed)"
    groups = scan.groups()
    if len(groups) < min_groups:
        return [], f"the song stays on {len(groups)} note(s): {min_groups} different notes are needed to tell a resonance from the voice"
    sel = np.flatnonzero((scan.grid >= lo) & (scan.grid <= hi))
    proms = []
    for idx in groups.values():
        curve = np.median(scan.G[idx], axis=0)
        proms.append(_prom_curve(curve))
    proms = np.array(proms)                       # groups x bins
    peaks = np.zeros(proms.shape, dtype=bool)
    for g in range(proms.shape[0]):
        p = proms[g]
        for j in sel:
            if p[j] >= min_prom and p[j] >= p[max(0, j - 2):j + 3].max() - 1e-9:
                peaks[g, j] = True
    # A group's peak counts for a bin when it lies within one bin of it.
    near = np.zeros(proms.shape, dtype=bool)
    for j in range(proms.shape[1]):
        near[:, j] = peaks[:, max(0, j - 1):j + 2].any(axis=1)
    count = near.sum(axis=0)
    found: list[Finding] = []
    j = 0
    need = max(min_groups, math.ceil(MIN_GROUP_SHARE * proms.shape[0]))
    cand = [int(k) for k in sel if count[k] >= need]
    while cand:
        k0 = cand[0]
        cluster = [k for k in cand if k - k0 <= 2]
        cand = [k for k in cand if k - k0 > 2]
        j = max(cluster, key=lambda k: (count[k], float(np.median(proms[near[:, k], k]))))
        use = proms[near[:, j], j]
        prom = float(np.median(use))
        width = _width_oct(np.median(proms, axis=0), j, prom)
        kind = "narrow" if width <= NARROW_OCT + 1e-9 else "broad"
        found.append(Finding(kind, "", float(scan.grid[j]), round(prom, 1), round(width, 3), int(count[j]), scan.clean_s))
    found.sort(key=lambda f: -f.prominence_db)
    return found, ""


def _width_oct(curve: np.ndarray, j: int, prom: float) -> float:
    half = prom / 2
    a = j
    while a > 0 and curve[a - 1] >= half:
        a -= 1
    b = j
    while b < curve.size - 1 and curve[b + 1] >= half:
        b += 1
    return (b - a + 1) * SCAN_OCT


# ---------------------------------------------------------------- bands against the role's target

def band_levels(scan: Scan, centres: list[float]) -> np.ndarray:
    """The clean frames' mean spectrum in 1/6-octave bands (dB) at the Analyzer's centres."""
    half = 2 ** (1 / 12)
    out = []
    for c in centres:
        sel = (scan.freqs >= c / half) & (scan.freqs < c * half)
        out.append(10 * np.log10(scan.mean_power[sel].sum() + 1e-20) if sel.any() else -120.0)
    return np.array(out)


def band_excess_db(scan: Scan, centres: list[float], target_shape: list[float], lo: float, hi: float) -> tuple[float, float, str]:
    """(excess dB over the role's target in lo..hi, the centre of the biggest excess there, why not). The own and
    target curves are put on the same level over 200 Hz-6 kHz first. 0 and a reason when it can't say."""
    if not scan.clean.any():
        return 0.0, 0.0, "no clean singing to measure"
    own = band_levels(scan, centres)
    tgt = np.array(target_shape, dtype=float)
    if tgt.size != own.size:
        return 0.0, 0.0, "the target doesn't match the analyser's bands"
    mid = np.array([200.0 <= c <= 6000.0 for c in centres])
    diff = (own - own[mid].mean()) - (tgt - tgt[mid].mean())
    sel = np.array([lo <= c <= hi for c in centres])
    if not sel.any():
        return 0.0, 0.0, "empty range"
    d = diff[sel]
    k = int(d.argmax())
    return float(d.mean()), float(np.array(centres)[sel][k]), ""


# ---------------------------------------------------------------- the words' measures

def box(scan: Scan, centres: list[float] | None = None, target_shape: list[float] | None = None,
        net_cut_at: "callable | None" = None) -> Finding:
    """T9: "in a box": a narrow fixed resonance in 500-800 Hz, else a broad build-up there against the role's
    target. `net_cut_at(hz)` is what the rack already cuts there (dB >= 0): the answer is net of it."""
    found, why = fixed_resonances(scan, 500.0, 800.0)
    if why:
        return Finding("not-sure", why, clean_s=scan.clean_s)
    narrow = [f for f in found if f.kind == "narrow"]
    if narrow:
        f = narrow[0]
        already = net_cut_at(f.hz) if net_cut_at else 0.0
        f.extra["already_cut_db"] = round(already, 1)
        f.cut_db, f.q = 3.0, 4.0
        f.why = f"a narrow resonance at {f.hz:.0f} Hz, {f.prominence_db:.1f} dB over its neighbours in {f.groups} pitch groups"
        return f
    if centres is not None and target_shape is not None:
        ex, hz, why2 = band_excess_db(scan, centres, target_shape, 500.0, 800.0)
        if why2:
            return Finding("not-sure", why2, clean_s=scan.clean_s)
        if ex >= 3.0:
            return Finding("broad", f"a broad build-up at {hz:.0f} Hz, {ex:.1f} dB over the role's target", hz,
                           round(ex, 1), 1.0, 0, scan.clean_s, 3.0, 1.4)
        return Finding("none", "no resonance in 500-800 Hz stands out; try Muddy?", clean_s=scan.clean_s)
    return Finding("none", "no narrow resonance in 500-800 Hz stands out", clean_s=scan.clean_s)


def narrow_in(scan: Scan, lo: float, hi: float, word: str) -> Finding:
    """A narrow fixed resonance in lo..hi (Harsh: 2.5-5 kHz)."""
    found, why = fixed_resonances(scan, lo, hi)
    if why:
        return Finding("not-sure", why, clean_s=scan.clean_s)
    narrow = [f for f in found if f.kind == "narrow"]
    if not narrow:
        return Finding("none", f"no narrow resonance in {lo / 1000:g}-{hi / 1000:g} kHz stands out", clean_s=scan.clean_s)
    f = narrow[0]
    f.why = f"a narrow resonance at {f.hz:.0f} Hz, {f.prominence_db:.1f} dB over its neighbours"
    f.cut_db, f.q = 3.0, 4.0
    return f


def ess_spike_db(x: np.ndarray, rate: int) -> float:
    """How far the sibilant bursts (5-9 kHz) stand over the voice's own level there, dB: the 95th percentile of
    short frames' 5-9 kHz level against its median over the frames that sing."""
    x = np.asarray(x, dtype=np.float64)
    if x.ndim == 2:
        x = x.mean(axis=0)
    n, hop = 2048, 1024
    if x.size < n * 4:
        return 0.0
    wins = np.lib.stride_tricks.sliding_window_view(x, n)[::hop]
    P = np.abs(np.fft.rfft(wins * np.hanning(n), axis=1)) ** 2
    f = np.fft.rfftfreq(n, 1.0 / rate)
    hi = 10 * np.log10(P[:, (f >= 5000) & (f <= 9000)].sum(axis=1) + 1e-20)
    lo = 10 * np.log10(P[:, (f >= 200) & (f <= 3500)].sum(axis=1) + 1e-20)
    sing = lo > np.percentile(lo, 95) - 25
    if sing.sum() < 8:
        return 0.0
    rel = hi[sing] - lo[sing]
    return float(np.percentile(rel, 95) - np.median(rel))


def room_peak(scans: dict[str, Scan], mics: dict[str, str]) -> Finding:
    """The room's resonance (§8b.3): a fixed peak that shows on at least 2 voices, each measured in frames where
    it sings alone, on different mic positions. `mics` names each voice's mic position (a model alone isn't
    enough: the same mic model could be the mic). Anything less certain is "not-sure"."""
    per = {}
    for name, sc in scans.items():
        if not sc.has_others:
            continue
        found, why = fixed_resonances(sc, 200.0, 2000.0)
        if why:
            continue
        per[name] = [f for f in found if f.kind == "narrow"]
    if len(per) < 2:
        return Finding("not-sure", "fewer than 2 voices could be measured alone")
    names = list(per)
    best = None
    for i, a in enumerate(names):
        for b in names[i + 1:]:
            if not mics.get(a) or mics.get(a) == mics.get(b):
                continue
            for fa in per[a]:
                for fb in per[b]:
                    if abs(math.log2(fa.hz / fb.hz)) <= SCAN_OCT * 1.5:
                        score = min(fa.prominence_db, fb.prominence_db)
                        if best is None or score > best[0]:
                            best = (score, fa, fb, a, b)
    if not best:
        return Finding("none", "no peak shows on two voices on different mic positions")
    score, fa, fb, a, b = best
    return Finding("narrow", f"{fa.hz:.0f} Hz shows on {a} and {b} (different mics, each singing alone): the room",
                   (fa.hz + fb.hz) / 2, round(score, 1), fa.width_oct, min(fa.groups, fb.groups), min(fa.clean_s, fb.clean_s),
                   3.0, 4.0, {"voices": [a, b]})
