"""The owner's rule foundation for Auto Mix (2026-11-24):

- Leads: whoever sings loudest leads; two singers within 1.5 dB of each
  other lead together. Leads are centred.
- Levels (loudness against the lead): background vocals 6 dB under (4-6
  allowed); instruments 2 dB under the background vocals, with drums and
  bass loudest, keys 1-2 dB under them, then guitars. The lead stays 4-6 dB
  over the whole band (the music bus).
- Kick and bass: the kick punches first (its compressor attacks slowly),
  the bass ducks when the kick hits and comes back (sidechain).
- Panning: leads, kick, bass and snare centred; guitars and keys share the
  sides, decided by how many there are.

Corridors (the two lines per part) are in engine.py. Copyright (C) 2026
Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math

import numpy as np
from scipy.signal import sosfilt

import simulate as sim

from mixprofile import GROUP_LEVELS, HIERARCHY, MUSIC_ROLES, STREAM, VOCAL_ROLES, decide_pans  # noqa: F401


# ---------------------------------------------------------------- singing, and who leads

def block_loudness(x: np.ndarray, rate: int, block_s: float = 0.1, window: int = 4) -> np.ndarray:
    """K-weighted loudness (LUFS) every block_s, over window blocks (400 ms: momentary)."""
    kw = sosfilt(sim.k_weighting(rate), x, axis=1)
    b = int(rate * block_s)
    nb = x.shape[1] // b
    e = (kw[:, : nb * b] ** 2).reshape(2, nb, b).mean(axis=2).sum(axis=0)
    m = np.convolve(e, np.ones(window) / window, mode="same")
    return -0.691 + 10 * np.log10(np.maximum(m, 1e-12))


def singing(x: np.ndarray, rate: int) -> dict:
    """When a vocal mic has its singer (not only bleed): momentary loudness
    10 dB over the mic's own floor (its quiet 20%) and above -50 LUFS."""
    lk = block_loudness(x, rate)
    floor = float(np.percentile(lk, 20))
    mask = (lk > floor + 10) & (lk > -50)
    sung = lk[mask]
    loud = -0.691 + 10 * math.log10(np.mean(10 ** ((sung + 0.691) / 10))) if sung.size else sim.FLOOR
    return {"floor": floor, "share": float(mask.mean()), "lufs": float(loud), "mask": mask, "lk": lk}


def detect_leads(stats: dict[str, dict], tie_db: float = 1.5, min_share: float = 0.15) -> list[str]:
    """The loudest singer(s) lead: anyone within tie_db of the loudest, who
    sings at least min_share of the time."""
    cand = {n: s for n, s in stats.items() if s["share"] >= min_share}
    if not cand:
        cand = stats
    top = max(s["lufs"] for s in cand.values())
    return [n for n, s in cand.items() if s["lufs"] >= top - tie_db]


def vocal_loudness(x: np.ndarray, rate: int) -> float:
    """A vocal's level while singing (what the hierarchy compares)."""
    return singing(x, rate)["lufs"]


# ---------------------------------------------------------------- riding

def ride(x: np.ndarray, rate: int, desired: float, static_db: float, span_db: float = 6.0) -> tuple[np.ndarray, float]:
    """Keeps a vocal at its place while it sings: the gain follows its 1.5 s
    loudness toward `desired`, within ±span_db of the static fader, and
    holds when the singer stops (bleed is never pushed up)."""
    st = singing(x, rate)
    lk, mask = st["lk"], st["mask"]
    win = 15  # 1.5 s of 100 ms blocks
    e = 10 ** ((lk + 0.691) / 10) * mask
    cnt = np.convolve(mask.astype(float), np.ones(win), mode="same")
    seg = -0.691 + 10 * np.log10(np.maximum(np.convolve(e, np.ones(win), mode="same") / np.maximum(cnt, 1), 1e-12))
    g = static_db
    out = np.empty(lk.size)
    a = math.exp(-0.1 / 1.0)  # 1 s smoothing
    for i in range(lk.size):
        if cnt[i] >= win / 2:
            want = min(max(desired - seg[i], static_db - span_db), static_db + span_db)
            g = a * g + (1 - a) * want
        out[i] = g
    gain = sim.per_sample(out, x.shape[1], int(rate * 0.1))
    return x * gain, float(np.median(out))


def cap_loud(x: np.ndarray, rate: int, max_over_db: float, passes: int = 3) -> tuple[np.ndarray, float]:
    """Holds a vocal's loud moments to at most max_over_db over its own
    typical level while singing (the median of its momentary loudness):
    only what rises above that is brought down (fast down, slow back), quiet
    singing is left as it is. Returns the audio and how far its loud moments
    (p90) then rise over the median."""
    y = x
    over = 0.0
    for _ in range(passes):
        st = singing(y, rate)
        lk, mask = st["lk"], st["mask"]
        if not mask.any():
            return y, 0.0
        ceiling = float(np.median(lk[mask])) + max_over_db
        want = np.where(mask, np.minimum(0.0, ceiling - lk), 0.0)
        g = np.empty(want.size)
        cur = 0.0
        for i, w in enumerate(want):
            cur = w if w < cur else 0.75 * cur + 0.25 * w  # down at once, back in about 400 ms
            g[i] = cur
        # Look ahead one block, so the gain is already down when a loud word starts.
        g = np.minimum(g, np.concatenate([g[1:], g[-1:]]))
        y = y * sim.per_sample(g, y.shape[1], int(rate * 0.1))
        lk2 = singing(y, rate)["lk"][mask]
        over = float(np.percentile(lk2, 90) - np.median(lk2))
        if over <= max_over_db + 0.2:
            break
    return y, over


# ---------------------------------------------------------------- one voice alone: a speaker

def solo_voice(masks: dict[str, np.ndarray], hold_blocks: int = 20) -> dict[str, np.ndarray]:
    """Per vocal mic, the moments it is the ONLY voice active (someone
    speaking or singing alone on it): at least 2 s in a row, so a breath
    between two singers doesn't count."""
    names = list(masks)
    n = min(m.size for m in masks.values())
    active = np.array([masks[k][:n] for k in names])
    alone = (active.sum(axis=0) == 1)
    out = {}
    for i, k in enumerate(names):
        m = active[i] & alone
        # only runs of hold_blocks or longer
        keep = np.zeros(n, dtype=bool)
        start = None
        for j in range(n + 1):
            on = j < n and m[j]
            if on and start is None:
                start = j
            elif not on and start is not None:
                if j - start >= hold_blocks:
                    keep[start:j] = True
                start = None
        out[k] = keep
    return out


def promote(y: np.ndarray, rate: int, mask: np.ndarray, level: float, most_db: float = 12.0) -> tuple[np.ndarray, float]:
    """While `mask` is set (this mic is the only voice), brings it up to
    `level` (the lead's), smoothly (0.5 s), never more than most_db and never
    down; elsewhere untouched. Returns the signal and the seconds promoted."""
    lk = block_loudness(y, rate)
    n = min(lk.size, mask.size)
    want = np.zeros(lk.size)
    want[:n] = np.where(mask[:n], np.clip(level - lk[:n], 0.0, most_db), 0.0)
    a = math.exp(-0.1 / 0.5)
    g = np.empty_like(want)
    cur = 0.0
    for i, w in enumerate(want):
        cur = a * cur + (1 - a) * w
        g[i] = cur
    return y * sim.per_sample(g, y.shape[1], int(rate * 0.1)), float(mask[:n].sum() * 0.1)


# ---------------------------------------------------------------- your limits (co-pilot)

def user_cap(level_lu: float, name: str, group: str, limits: dict) -> float:
    """The owner's hand wins: a track or group set lower by hand becomes Auto's
    ceiling (max_lu against the lead) until it is pushed back up."""
    caps = [limits.get(name, {}).get("max_lu"), limits.get(group, {}).get("max_lu")]
    caps = [c for c in caps if c is not None]
    return min([level_lu] + caps)


# ---------------------------------------------------------------- kick and bass

def duck(bass: np.ndarray, key: np.ndarray, rate: int, depth_db: float = 4.0,
         attack_ms: float = 2.0, release_ms: float = 120.0) -> np.ndarray:
    """The bass dips the moment the kick hits and comes back over release_ms:
    the kick's punch comes first, the bass fades in after it."""
    block = rate // 1000
    nb = min(bass.shape[1], key.shape[1]) // block
    k = np.abs(key[:, : nb * block]).reshape(2, nb, block).max(axis=2).max(axis=0)
    kd = 20 * np.log10(np.maximum(k, 1e-9))
    # A hit: near the kick's own loud moments (silence and bleed never duck).
    loud = kd[kd > kd.max() - 30]
    hit = float(np.percentile(loud, 90)) if loud.size else float(kd.max())
    amount = np.clip((kd - (hit - 12)) / 12, 0, 1) * depth_db  # full depth on the hits
    g = sim.smooth_gain(-amount, attack_ms, release_ms)
    out = bass.copy()
    out[:, : nb * block] *= sim.per_sample(g, nb * block, block)
    return out
