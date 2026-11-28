"""A rack on audio, in numpy: the desk's EQ Eight, compressor and saturation, close enough to judge old against new.

The live fix (livefix.py) renders the same 30 s through the rack as it is and the rack as it would be, and
compares them. The EQ uses the plug-in's own filter maths (simulate.cookbook, 48 dB/octave low cuts as four
Butterworth sections). The compressor follows the plug-in's static curve (soft knee, auto make-up, output) with
one-pole attack and release on a 1 ms grid; its characters (FET, Opto...) are not modelled, so it is judged on
what the settings do to the level, not on the colour. The saturation is the plug-in's tanh curve (2x
oversampling left out) with the input-loudness auto gain.

A device this module doesn't model passes the audio through unchanged, and `unmodelled(devices)` says which.

Needs numpy and scipy. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import threading

import numpy as np
from scipy.signal import sosfilt

import limits
import simulate as sim

MODELLED = ("eq8", "compressor", "saturation", "utility")


def _num(params: dict, key: str, default: float) -> float:
    """A parameter as a number; a missing or non-finite one reads as the default."""
    v = params.get(key, default)
    return float(v) if limits.finite(v) else default


def as2d(x) -> np.ndarray:
    a = np.asarray(x, dtype=np.float64)
    return a[None, :] if a.ndim == 1 else a


def is_dual_mono(a: np.ndarray) -> bool:
    """Two channels that are the same samples (a mono input on a stereo recording): every device below works on each
    channel alone, so one channel is rendered and the other is its copy."""
    return a.ndim == 2 and a.shape[0] == 2 and (a[0] is a[1] or np.array_equal(a[0], a[1]))


def peak_db(x: np.ndarray) -> float:
    return 20 * math.log10(max(float(np.abs(x).max()) if x.size else 0.0, 1e-9))


def loudness(x: np.ndarray, rate: int) -> float:
    """Integrated loudness (LUFS) of a mono or stereo array; -120 for nothing."""
    a = as2d(x)
    if a.shape[0] == 1:
        a = np.vstack([a[0], a[0]])
    return float(sim.gated_loudness(a[:2], rate))


def unmodelled(devices: list[dict]) -> list[str]:
    return [d.get("type", "?") for d in devices if d.get("on", True) and d.get("type") not in MODELLED]


# ---------------------------------------------------------------- EQ Eight

def eq8_sections(params: dict, rate: float) -> np.ndarray:
    """The EQ's second-order sections (rows b0 b1 b2 1 a1 a2), built by limits.band_sections: the desk's own maths for
    every shape, a real notch and the four-section 48 dB cuts included."""
    scale = _num(params, "scale", 100.0) / 100.0
    sos = []
    for b in limits.eq_bands_of(params):
        if not b["on"]:
            continue
        for b0, b1, b2, a1, a2 in limits.band_sections(b, rate, scale):
            sos.append([b0, b1, b2, 1.0, a1, a2])
    return np.array(sos) if sos else np.zeros((0, 6))


def eq8_render(x: np.ndarray, rate: float, params: dict) -> np.ndarray:
    sos = eq8_sections(params, rate)
    y = sosfilt(sos, x, axis=1) if len(sos) else x.copy()
    return y * 10 ** (_num(params, "output", 0.0) / 20)


def eq8_response_db(params: dict, freqs: list[float], rate: float = 48000.0) -> list[float]:
    scale = _num(params, "scale", 100.0) / 100.0
    bands = limits.eq_bands_of(params)
    for b in bands:
        b["gain"] *= scale
    return limits.net_response(bands, freqs)


# ---------------------------------------------------------------- compressor

def static_gain_db(level_db: np.ndarray, thr: float, ratio: float, knee: float) -> np.ndarray:
    """Gain (dB, <= 0) of the plug-in's soft-knee curve at each input level (compressor.cpp)."""
    slope = 0.0 if ratio >= 100 else 1.0 / max(ratio, 1.0)
    x = level_db
    out = np.zeros_like(x)
    over = x - thr
    if knee > 0:
        inknee = np.abs(over) <= knee / 2
        y_knee = x + (slope - 1) * (x - thr + knee / 2) ** 2 / (2 * knee)
        out = np.where(inknee, y_knee - x, out)
        above = over > knee / 2
    else:
        above = over > 0
    out = np.where(above, (thr + over * slope) - x, out)
    return out


def compressor_render(x: np.ndarray, rate: float, params: dict) -> np.ndarray:
    thr = _num(params, "threshold", -20.0)
    ratio = max(_num(params, "ratio", 4.0), 1.0)   # a ratio of 1 or less does not compress (and never divides by 0)
    knee = max(_num(params, "knee", 6.0), 0.0)
    attack = max(_num(params, "attack", 2.0), 0.01)
    release = max(_num(params, "release", 100.0), 1.0)
    out_db = _num(params, "output", 0.0)
    slope = 0.0 if ratio >= 100 else 1.0 / ratio
    if _num(params, "makeup", 0.0) > 0.5:
        out_db += max(0.0, -(thr + knee / 2) * (1 - slope) / 2)
    block = max(1, int(rate // 1000))
    n = x.shape[1]
    nb = n // block
    if nb < 2:
        return x * 10 ** (out_db / 20)
    p = (x[:, :nb * block] ** 2).reshape(x.shape[0], nb, block).mean(axis=2).max(axis=0)
    level = 10 * np.log10(np.maximum(p, 1e-12)) + 3.0  # RMS of a sine reads 3 dB under its peak level
    level = np.maximum(level, -120.0)
    gr = static_gain_db(level, thr, ratio, knee)
    g = sim.smooth_gain(gr, attack, release)
    gain = sim.per_sample(g, n, block) * 10 ** (out_db / 20)
    wet = x * gain
    mix = _num(params, "dry_wet", 100.0) / 100.0
    return x + (wet - x) * mix if mix < 1.0 else wet


# ---------------------------------------------------------------- saturation

def saturation_render(x: np.ndarray, rate: float, params: dict) -> tuple[np.ndarray, float]:
    """(the audio, the distortion meter in dB: the added harmonics against the output)."""
    drive = float(params.get("drive", 0.0))
    mix = float(params.get("mix", 100.0)) / 100.0
    g = max(0.2 * 10 ** (drive / 20), 1e-3)
    wet = np.tanh(g * x) / g
    if float(params.get("auto_gain", 1.0)) > 0.5:
        ein, eout = float(np.mean(x ** 2)), float(np.mean(wet ** 2))
        if ein > 1e-10 and eout > 1e-12:
            wet = wet * min(4.0, max(0.25, math.sqrt(ein / eout)))
    y = (x + (wet - x) * mix) * 10 ** (float(params.get("output", 0.0)) / 20)
    return y, distortion_db(x, y)


def distortion_db(x: np.ndarray, y: np.ndarray) -> float:
    """What of y isn't a scaled copy of x, in dB against y: the added harmonics (a linear filter's phase shift
    would count too, but this device has none in its path at this model's level)."""
    xs, ys = x.ravel(), y.ravel()
    exx = float(np.dot(xs, xs))
    eyy = float(np.dot(ys, ys))
    if exx < 1e-12 or eyy < 1e-12:
        return -120.0
    a = float(np.dot(xs, ys)) / exx
    res = ys - a * xs
    return 10 * math.log10(max(float(np.dot(res, res)) / eyy, 1e-12))


# ---------------------------------------------------------------- the rack

def _device_key(d: dict) -> tuple:
    p = d.get("params") or {}
    return (d.get("type"), bool(d.get("on", True)), tuple(sorted((k, v) for k, v in p.items())))


CACHE_BYTES = 240 * 1024 * 1024     # the most one rack cache keeps (the stages of the racks judged on one track)


def _apply_device(y: np.ndarray, rate: float, d: dict, i: int, info: dict) -> np.ndarray:
    if not d.get("on", True):
        return y
    t, p = d.get("type"), d.get("params") or {}
    if t == "eq8":
        return eq8_render(y, rate, p)
    if t == "compressor":
        return compressor_render(y, rate, p)
    if t == "saturation":
        out, info["distortion_db"][i] = saturation_render(y, rate, p)
        return out
    if t == "utility":
        return y * 10 ** (float(p.get("gain", 0.0)) / 20)
    return y


def render_rack(x, rate: float, devices: list[dict], cache: dict | None = None) -> tuple[np.ndarray, dict]:
    """The audio through a rack (GetDesk's devices: type, on, params). Returns (audio, info), where info holds
    "distortion_db": {device index: dB} for each saturator.

    A dual-mono input is rendered as one channel. `cache` (a dict kept for one input, e.g. one track's capture) keeps
    the output after each device by the devices before it, so a rack that differs from one rendered before only at
    device k starts from the output after device k - 1 (the planner judges many racks that share their first
    devices). The result may be a shared array: never change it in place."""
    keys = [_device_key(d) for d in devices] if cache is not None else None
    start, y, info = 0, None, {"distortion_db": {}}
    if cache is not None:
        done = cache.get(("rack-out", tuple(keys)))
        if done is not None:
            return done[0], {"distortion_db": dict(done[1])}
        for k in range(len(devices), 0, -1):
            hit = cache.get(("rack", tuple(keys[:k])))
            if hit is not None:
                start, y, dist = k, hit[0], hit[1]
                info = {"distortion_db": dict(dist)}
                break
    if y is None:
        raw = np.asarray(x)
        raw = raw[None, :] if raw.ndim == 1 else raw
        dual = is_dual_mono(raw)
        if cache is not None:
            cache["dual"] = dual
        y = raw[:1].astype(np.float64) if dual else raw.astype(np.float64)    # (a copy: the stages are changed no further)
    dual = bool(cache["dual"]) if cache is not None and "dual" in cache else is_dual_mono(as2d(x))
    for i in range(start, len(devices)):
        y = _apply_device(y, rate, devices[i], i, info)
        if cache is not None:
            _keep(cache, ("rack", tuple(keys[:i + 1])), (y, dict(info["distortion_db"])))
    if dual and y.shape[0] == 1:
        y = np.repeat(y, 2, axis=0)
        if cache is not None:
            _keep(cache, ("rack-out", tuple(keys)), (y, dict(info["distortion_db"])))
    return y, info


def clear_caches() -> None:
    """Lets go of the band memo (it holds rendered audio) once a plan is done."""
    with _MEMO_LOCK:
        _BAND_MEMO.clear()


def _keep(cache: dict, key, value) -> None:
    """Adds an entry; the oldest stages go when the cache holds more than CACHE_BYTES."""
    cache.pop(key, None)
    cache[key] = value
    mine = lambda k: isinstance(k, tuple) and k and k[0] in ("rack", "rack-out")  # noqa: E731
    total = sum(v[0].nbytes for k, v in cache.items() if mine(k))
    if total > CACHE_BYTES:
        for k in [k for k in cache if mine(k)]:
            if total <= CACHE_BYTES or k == key:
                break
            total -= cache[k][0].nbytes
            del cache[k]


def with_params(devices: list[dict], changes: dict[int, dict]) -> list[dict]:
    """A copy of the rack with some devices' parameters changed ({device index: {param: value}})."""
    out = []
    for i, d in enumerate(devices):
        nd = {**d, "params": dict(d.get("params") or {})}
        nd["params"].update(changes.get(i, {}))
        out.append(nd)
    return out


# ---------------------------------------------------------------- measures on rendered audio

_BAND_MEMO: "dict[int, tuple]" = {}      # id(array) -> (the array, rate, below_top_db, result): at most MEMO_MAX
MEMO_MAX = 16
_MEMO_LOCK = threading.Lock()
_BAND_MASKS: dict = {}


def band_levels(x, rate: int, below_top_db: float = 35.0) -> np.ndarray:
    """The long 1/6-octave spectrum (dB) at the Analyzer's centres, over the frames within `below_top_db` of
    the loudest (a quick stand-in for simulate.analyse, which loops block by block).

    The planner asks for the same rendered array again and again (the rack as it is, the lead): the result is kept
    for the last MEMO_MAX arrays (the array is held, so its id can't be reused while it is kept)."""
    with _MEMO_LOCK:
        hit = _BAND_MEMO.get(id(x))
    if hit is not None and hit[0] is x and hit[1] == rate and hit[2] == below_top_db:
        return hit[3].copy()
    out = _band_levels(x, rate, below_top_db)
    if isinstance(x, np.ndarray) and x.size > 8192:
        with _MEMO_LOCK:
            _BAND_MEMO.pop(id(x), None)
            _BAND_MEMO[id(x)] = (x, rate, below_top_db, out)
            while len(_BAND_MEMO) > MEMO_MAX:
                _BAND_MEMO.pop(next(iter(_BAND_MEMO)))
    return out.copy()


def _band_levels(x, rate: int, below_top_db: float) -> np.ndarray:
    a = as2d(x).mean(axis=0)
    n, hop = 8192, 4096
    if a.size < n:
        return np.full(len(sim.CENTRES), -120.0)
    wins = np.lib.stride_tricks.sliding_window_view(a, n)[::hop]
    P = np.abs(np.fft.rfft(wins * np.hanning(n), axis=1)) ** 2
    lvl = 10 * np.log10(P.sum(axis=1) + 1e-20)
    keep = lvl > lvl.max() - below_top_db
    mean = P[keep].mean(axis=0)
    masks = _BAND_MASKS.get((n, rate))
    if masks is None:
        f = np.fft.rfftfreq(n, 1.0 / rate)
        half = 2 ** (1 / 12)
        masks = [(f >= c / half) & (f < c * half) for c in sim.CENTRES]
        _BAND_MASKS[(n, rate)] = masks
    return np.array([10 * math.log10(mean[sel].sum() + 1e-20) if sel.any() else -120.0 for sel in masks])


def short_term(x, rate: int) -> list[float]:
    """400 ms loudness every 250 ms (what the Analyzer's momentary reads), via buildmix."""
    import buildmix
    a = as2d(x)
    if a.shape[0] == 1:
        a = np.vstack([a[0], a[0]])
    return buildmix.momentary(a[:2], rate)


def swing_db(x, rate: int) -> float:
    """How far the loud moments sit over the part's usual level (95th over the median of its playing
    loudness, dB): the steadiness a compressor is set for."""
    m = [v for v in short_term(x, rate) if v > -60]
    if len(m) < 8:
        return 0.0
    m.sort()
    return m[int(len(m) * 0.95) - 1] - m[len(m) // 2]
