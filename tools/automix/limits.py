"""The limits every automatic change keeps (design: docs/AUTO_MIX_DESIGN.md, S5, §3.2, §8b.2).

The desk (C++) enforces them again, so a plan it refuses is a bug. Python trims its own plan to them first.

- Live limits (§3.2): what one live fix (the Copilot's, or "Tweak live now") may change.
- Request limits (§8b.2): what a "Sounds..." request may change (the operator's request is the consent).
- The whitelist (S5): which parameters a live plan may name at all. Latency parameters are never in it (S9).

Standard library only. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import re

EQ_PARAM = re.compile(r"^a([1-8])_(type|freq|gain|q|on)$")
EQ_GAIN_ABS = 15.0

# Parameters a live plan may name, by device type. Nothing that changes latency (lookahead, character, model...).
LIVE_PARAMS: dict[str, "re.Pattern | frozenset"] = {
    "eq8": EQ_PARAM,
    "compressor": frozenset({"threshold", "ratio", "attack", "release", "output"}),
    "saturation": frozenset({"drive", "mix"}),  # only ever turned down (§4.5)
}
# What a "Sounds..." request may name (§8b.2): EQ bands, a de-esser that is already there, and the sends.
REQUEST_PARAMS: dict[str, "re.Pattern | frozenset"] = {
    "eq8": EQ_PARAM,
    "deesser": frozenset({"threshold"}),
}
# Parameters that change a device's latency: refused while live whatever the device.
LATENCY_PARAMS = frozenset({"lookahead", "character", "model", "mode", "oversampling", "quality"})

# §3.2 live limits: the most one Tweak changes, relative to the current setting.
LIVE = {
    "eq_gain_db": 3.0,
    "eq_freq_octave": 1 / 3,
    "eq_q_factor": 2.0,
    "lead_presence_cut_db": 2.0,       # the lead's 1-4 kHz: never cut more than this in total
    "lead_presence_hz": (1000.0, 4000.0),
    "comp_threshold_db": 4.0,
    "comp_ratio": (1.5, 4.0),
    "comp_attack_ms": (1.0, 80.0),
    "comp_release_ms": (40.0, 600.0),
    "comp_output_down_db": 3.0,        # the output only moves down, at most this much
    "sat_drive_down_db": 6.0,
}
# §8b.2 limits for requested moves ("Sounds...").
REQUEST = {
    "amount_db": {"bit": 3.0, "clearly": 5.0},
    "cut_cap_db": 9.0,                 # one frequency, all effects together, Build's cuts counted
    "send_db": {"bit": 2.0, "clearly": 4.0},
    "place_db": {"bit": 1.5, "clearly": 3.0},
}
# Absolute ranges of the parameters (the effects' own), for clamping.
ABS = {"threshold": (-70.0, 6.0), "ratio": (1.0, 100.0), "attack": (0.01, 1000.0), "release": (1.0, 3000.0),
       "output": (-36.0, 36.0), "drive": (0.0, 30.0), "mix": (0.0, 100.0)}
# The EQ Eight's own ranges (src/dsp/eq8.cpp): the desk refuses a value outside them whatever the mode.
EQ_ABS = {"type": (0.0, 7.0), "freq": (10.0, 22000.0), "gain": (-15.0, 15.0), "q": (0.1, 18.0), "on": (0.0, 1.0)}
MAX_ITEMS = 600
FADER_DB = (-100.0, 6.0)
SEND_DB = (-100.0, 6.0)

# Plan modes (src/console/plan-limits.hpp, enum Mode): what each lets a plan do.
#   build       every control and parameter (mix from scratch in rehearsal).
#   build-live  the same while OBS streams or records: no latency parameter.
#   tweak       EQ bands, compressor, saturation turned down; no faders, pans, sends or device on/off.
#   sounds      EQ bands, a de-esser's threshold, and sends (4 dB a move).
MODES = ("build", "build-live", "tweak", "sounds")
REQUEST_EQ_GAIN_DB = 5.0     # plan-limits.hpp kEqGainClearly: one "Sounds..." move, "clearly"
DEESSER_THRESHOLD_DB = 5.0   # kDeesserThresholdDb
SEND_MOVE_DB = 4.0           # kSendClearlyDb
# The grids the desk checks the lead's 1-4 kHz cut and the 9 dB cap on: every on band's centre frequency that falls
# in the range of the EQ before and after, plus a regular 1/48 octave grid (plan-limits.hpp checkFrequencies).
GRID_STEP_OCT = 1 / 48
CAP_GRID_HZ = (20.0, 20000.0)


def finite(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def clamp(v: float, lo: float, hi: float) -> float:
    """v held to [lo, hi]. A NaN is not a number to hold: it returns lo (callers drop a non-finite value first)."""
    if v != v:
        return lo
    return max(lo, min(hi, v))


def round_in(v: float, lo: float, hi: float, nd: int) -> float:
    """v rounded to nd decimals but never outside [lo, hi]: a value at a limit rounds toward the inside, so the
    rounding can't take it past what the desk allows (the desk's tolerance is 1e-6)."""
    scale = 10 ** nd
    r = round(v * scale) / scale
    if r > hi:
        r = math.floor(hi * scale + 1e-9) / scale
    if r < lo:
        r = math.ceil(lo * scale - 1e-9) / scale
    return max(lo, min(hi, r)) if lo <= hi else r


def param_allowed(device_type: str, pid: str, live: bool) -> bool:
    """The whitelist (S5). Not live: any real parameter except nothing is checked here (the desk knows its own);
    live: only LIVE_PARAMS, and never a latency parameter."""
    if not live:
        return True
    if pid in LATENCY_PARAMS:
        return False
    rule = LIVE_PARAMS.get(device_type)
    if rule is None:
        return False
    return bool(rule.match(pid)) if isinstance(rule, re.Pattern) else pid in rule


def request_param_allowed(device_type: str, pid: str) -> bool:
    """The whitelist for requested moves (never a latency parameter)."""
    if pid in LATENCY_PARAMS:
        return False
    rule = REQUEST_PARAMS.get(device_type)
    if rule is None:
        return False
    return bool(rule.match(pid)) if isinstance(rule, re.Pattern) else pid in rule


def mode_param_allowed(device_type: str, pid: str, mode: str) -> bool:
    """plan-limits.hpp paramAllowed() for a mode."""
    if not pid:
        return False
    if mode == "build":
        return True
    if pid in LATENCY_PARAMS:
        return False
    if mode == "build-live":
        return True
    if mode == "sounds":
        return request_param_allowed(device_type, pid)
    return param_allowed(device_type, pid, True)


def what_allowed(what: str, mode: str) -> bool:
    """plan-limits.hpp whatAllowed(): which kinds of item a mode may carry."""
    if what == "param":
        return True
    if mode in ("build", "build-live"):
        return what in ("volume", "pan", "send", "on")
    return mode == "sounds" and what == "send"


def has_gain(band_type) -> bool:
    return int(band_type) in (2, 3, 5)


# ---------------------------------------------------------------- live limits on one device

def clamp_eq_band(cur: dict | None, new: dict, live: bool = True, gain_limit: float | None = None,
                  q_free: bool = False) -> tuple[dict, list[str]]:
    """One EQ band's wanted settings {type, freq, gain, q, on} inside the live limits, from its current ones.
    A band that is off (a free band) starts at 0 dB, may be given any frequency and Q, and gets the type once.
    `gain_limit` replaces the 3 dB a move may be (5 for a "Sounds..." request), `q_free` lets Q go anywhere in the
    EQ's range (a request). Every number is rounded toward where the band is, so rounding never passes a limit.
    A value that is not a number is left out (the band keeps what it has)."""
    notes: list[str] = []
    out = {k: v for k, v in new.items() if finite(v)}
    for k in new:
        if k not in out:
            notes.append(f"{k} is not a number: left as it is")
    if not live:
        return out, notes
    limit = LIVE["eq_gain_db"] if gain_limit is None else gain_limit
    was_on = bool(cur and cur.get("on"))
    base_gain = float(cur.get("gain")) if was_on and finite(cur.get("gain")) else 0.0
    if "gain" in out:
        lo = max(base_gain - limit, EQ_ABS["gain"][0])
        hi = min(base_gain + limit, EQ_ABS["gain"][1])
        g = round_in(clamp(float(out["gain"]), lo, hi), lo, hi, 2)
        if abs(g - float(out["gain"])) > 1e-9:
            notes.append(f"gain held to {limit:g} dB from where it was")
        out["gain"] = g
    if "type" in out:
        out["type"] = int(clamp(round(float(out["type"])), *EQ_ABS["type"]))
    if was_on and "type" in out and cur.get("type") is not None and int(out["type"]) != int(cur["type"]):
        out["type"] = cur["type"]
        notes.append("band type kept (no type change while live)")
    for key, nd in (("freq", 1), ("q", 3)):
        if key not in out:
            continue
        alo, ahi = EQ_ABS[key]
        lo, hi = alo, ahi
        if was_on and finite(cur.get(key)) and cur.get(key) and not (key == "q" and q_free):
            if key == "freq":
                span = 2 ** LIVE["eq_freq_octave"]
                what = "frequency held to 1/3 octave from where it was"
            else:
                span = LIVE["eq_q_factor"]
                what = "Q held to a factor of 2 from where it was"
            lo, hi = max(float(cur[key]) / span, alo), min(float(cur[key]) * span, ahi)
        else:
            what = f"{key} held to the EQ's range"
        v = round_in(clamp(float(out[key]), lo, hi), lo, hi, nd)
        if abs(v - float(out[key])) > 1e-6:
            notes.append(what)
        out[key] = v
    return out, notes


def clamp_compressor(cur: dict, new: dict) -> tuple[dict, list[str]]:
    """The compressor's wanted settings inside the live limits. Only values that change are held; a setting
    outside the live range is left alone unless the plan moves it. Rounded toward the inside of every limit."""
    notes: list[str] = []
    out: dict = {}
    for pid, v in new.items():
        if not finite(v):
            notes.append(f"{pid} is not a number: left as it is")
            continue
        c = cur.get(pid)
        v = float(v)
        lo, hi = ABS.get(pid, (-math.inf, math.inf))
        if pid == "threshold" and finite(c):
            lim = LIVE["comp_threshold_db"]
            lo, hi = max(lo, c - lim), min(hi, c + lim)
        elif pid == "ratio":
            lo, hi = max(lo, LIVE["comp_ratio"][0]), min(hi, LIVE["comp_ratio"][1])
        elif pid == "attack":
            lo, hi = max(lo, LIVE["comp_attack_ms"][0]), min(hi, LIVE["comp_attack_ms"][1])
        elif pid == "release":
            lo, hi = max(lo, LIVE["comp_release_ms"][0]), min(hi, LIVE["comp_release_ms"][1])
        elif pid == "output" and finite(c):
            lo, hi = max(lo, c - LIVE["comp_output_down_db"]), min(hi, c)  # only down
        r = round_in(clamp(v, lo, hi), lo, hi, 3)
        if finite(c) and abs(r - v) > 1e-9:
            notes.append(f"{pid} held to its live limit")
        out[pid] = r
    return out, notes


def clamp_saturation(cur: dict, new: dict) -> tuple[dict, list[str]]:
    """Saturation only goes down while live: drive and mix never above where they are."""
    out: dict = {}
    notes: list[str] = []
    for pid in ("drive", "mix"):
        if pid not in new:
            continue
        if not finite(new[pid]):
            notes.append(f"{pid} is not a number: left as it is")
            continue
        c = cur.get(pid)
        v = float(new[pid])
        lo, hi = ABS[pid]
        if finite(c):
            hi = min(hi, float(c))
            if pid == "drive":
                lo = max(lo, float(c) - LIVE["sat_drive_down_db"])
        lo = min(lo, hi)
        r = round_in(clamp(v, lo, hi), lo, hi, 2)
        if abs(r - v) > 1e-9:
            notes.append(f"{pid} held (saturation only goes down)")
        out[pid] = r
    return out, notes


# ---------------------------------------------------------------- EQ responses (for the net limits)

def eq_bands_of(params: dict) -> list[dict]:
    """The bands of an EQ Eight params dict: [{n, type, freq, gain, q, on}]."""
    out = []
    for n in range(1, 9):
        if f"a{n}_type" in params or f"a{n}_on" in params:
            out.append({"n": n, "type": int(params.get(f"a{n}_type", 3)), "freq": float(params.get(f"a{n}_freq", 1000.0)),
                        "gain": float(params.get(f"a{n}_gain", 0.0)), "q": float(params.get(f"a{n}_q", 1.0)),
                        "on": bool(params.get(f"a{n}_on", 0))})
    return out


SHAPE_NAMES = {0: "low-cut-48", 1: "low-cut-12", 2: "low-shelf", 3: "bell", 4: "notch", 5: "high-shelf",
               6: "high-cut-12", 7: "high-cut-48"}


def cookbook(shape: str, hz: float, q: float, gain: float, rate: float) -> tuple[float, float, float, float, float]:
    """src/dsp/biquad.hpp cookbook() for every shape the EQ has (bell, notch, shelves, cuts), as the normalised
    coefficients (b0, b1, b2, a1, a2)."""
    hz = min(max(hz, 1.0), 0.499 * rate)
    q = max(q, 0.025)
    A = 10 ** (gain / 40)
    w0 = 2 * math.pi * hz / rate
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2 * q)
    if shape == "bell":
        b, a = [1 + alpha * A, -2 * cw, 1 - alpha * A], [1 + alpha / A, -2 * cw, 1 - alpha / A]
    elif shape == "notch":
        b, a = [1.0, -2 * cw, 1.0], [1 + alpha, -2 * cw, 1 - alpha]
    elif shape == "low-shelf":
        s = 2 * math.sqrt(A) * alpha
        b = [A * ((A + 1) - (A - 1) * cw + s), 2 * A * ((A - 1) - (A + 1) * cw), A * ((A + 1) - (A - 1) * cw - s)]
        a = [(A + 1) + (A - 1) * cw + s, -2 * ((A - 1) + (A + 1) * cw), (A + 1) + (A - 1) * cw - s]
    elif shape == "high-shelf":
        s = 2 * math.sqrt(A) * alpha
        b = [A * ((A + 1) + (A - 1) * cw + s), -2 * A * ((A - 1) + (A + 1) * cw), A * ((A + 1) + (A - 1) * cw - s)]
        a = [(A + 1) - (A - 1) * cw + s, 2 * ((A - 1) - (A + 1) * cw), (A + 1) - (A - 1) * cw - s]
    elif shape.startswith("high-cut"):
        b, a = [(1 - cw) / 2, 1 - cw, (1 - cw) / 2], [1 + alpha, -2 * cw, 1 - alpha]
    else:  # low-cut-*
        b, a = [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2], [1 + alpha, -2 * cw, 1 - alpha]
    return b[0] / a[0], b[1] / a[0], b[2] / a[0], a[1] / a[0], a[2] / a[0]


def band_sections(b: dict, rate: float = 48000.0, gain_scale: float = 1.0) -> list[tuple]:
    """The second-order sections one band is made of (bandSection(): a 48 dB/octave cut is four Butterworth
    sections, the sharpest taking the band's Q; only bells and shelves have gain), as (b0, b1, b2, a1, a2)."""
    shape = SHAPE_NAMES.get(int(b["type"]), "bell")
    gain = b["gain"] * gain_scale if has_gain(b["type"]) else 0.0
    if shape.endswith("-48"):
        out = []
        for i in range(4):
            butter = 1 / (2 * math.cos((2 * i + 1) * math.pi / 16))
            qq = butter * b["q"] / 0.70710678 if i == 3 else butter
            out.append(cookbook(shape, b["freq"], qq, 0.0, rate))
        return out
    return [cookbook(shape, b["freq"], b["q"], gain, rate)]


def _sections_db(secs: list[tuple], freqs: list[float], rate: float) -> list[float]:
    out = []
    for f in freqs:
        z1 = complex(math.cos(-2 * math.pi * f / rate), math.sin(-2 * math.pi * f / rate))
        z2 = z1 * z1
        h = 1.0 + 0j
        for b0, b1, b2, a1, a2 in secs:
            h *= (b0 + b1 * z1 + b2 * z2) / (1.0 + a1 * z1 + a2 * z2)
        out.append(20 * math.log10(max(abs(h), 1e-9)))
    return out


def band_response(b: dict, freqs: list[float], rate: float = 48000.0) -> list[float]:
    """|H| in dB of one band at each frequency: the same maths as plan-limits.hpp eqResponseDb (a real notch, a
    48 dB cut as four sections, gain only on bells and shelves). The band's gain is used as given (the caller
    applies the EQ's Scale)."""
    if not b["on"]:
        return [0.0] * len(freqs)
    return _sections_db(band_sections(b, rate), freqs, rate)


def net_response(bands: list[dict], freqs: list[float]) -> list[float]:
    total = [0.0] * len(freqs)
    for b in bands:
        r = band_response(b, freqs)
        total = [t + x for t, x in zip(total, r)]
    return total


def _octave_grid(lo: float, hi: float) -> list[float]:
    """plan-limits.hpp checkFrequencies(): lo * 2^(k/48) up to hi, and hi itself when the last step falls short."""
    out, k = [], 0
    while True:
        hz = lo * 2 ** (k / 48)
        if hz > hi * (1 + 1e-9):
            break
        out.append(hz)
        k += 1
    if not out or out[-1] < hi * (1 - 1e-9):
        out.append(hi)
    return out


def _centres(band_lists, lo: float, hi: float) -> list[float]:
    return [b["freq"] for bands in band_lists for b in bands if b["on"] and lo <= b["freq"] <= hi]


def presence_grid(*band_lists: list[dict]) -> list[float]:
    """The frequencies the lead's 1-4 kHz cut is judged at (the desk's checkFrequencies): a 1/48 octave grid plus
    the centre of every on band, in the old and the new EQ, inside the range."""
    lo, hi = LIVE["lead_presence_hz"]
    return sorted(set(_octave_grid(lo, hi) + _centres(band_lists, lo, hi)))


def cap_grid(*band_lists: list[dict]) -> list[float]:
    """The frequencies the 9 dB cap is judged at: the same rule over 20 Hz - 20 kHz."""
    lo, hi = CAP_GRID_HZ
    return sorted(set(_octave_grid(lo, hi) + _centres(band_lists, lo, hi)))


def cut_depth_at(bands: list[dict], hz: float) -> float:
    """The cut (dB, >= 0) the whole EQ makes at one frequency, all bands together."""
    return max(0.0, -net_response(bands, [hz])[0])


def room_for_cut(bands: list[dict], hz: float, want_db: float) -> float:
    """How much of a wanted cut at hz fits under the per-frequency cap (§8b.2: 9 dB across the rack)."""
    return max(0.0, min(want_db, REQUEST["cut_cap_db"] - cut_depth_at(bands, hz)))


def presence_cut_db(old: list[dict], new: list[dict]) -> float:
    """The most the new EQ cuts the lead's 1-4 kHz beyond the old one (dB, >= 0), on the desk's grid."""
    grid = presence_grid(old, new)
    a, b = net_response(old, grid), net_response(new, grid)
    return max(0.0, max(x - y for x, y in zip(a, b)))


def cap_violation(old: list[dict], new: list[dict], margin: float = 0.0) -> tuple[float, float] | None:
    """The 9 dB cap the way the desk checks it (a frequency counts only when the plan made its cut deeper than
    before): (the depth, Hz) of the worst one, or None when the cap holds."""
    grid = cap_grid(old, new)
    was, now = net_response(old, grid), net_response(new, grid)
    worst = None
    for hz, w, n in zip(grid, was, now):
        d_now, d_was = max(0.0, -n), max(0.0, -w)
        if d_now > REQUEST["cut_cap_db"] - margin + 1e-3 and d_now > d_was + 0.1 - margin and (worst is None or d_now > worst[0]):
            worst = (d_now, hz)
    return worst


# ---------------------------------------------------------------- the plan as it goes to the desk

def strip_of(desk: dict | None, strip: str) -> dict | None:
    if not desk:
        return None
    for key in ("tracks", "returns", "outs"):
        for s in desk.get(key, []):
            if strip in (s.get("id"), s.get("name")):
                return s
    return None


def device_of(desk: dict | None, strip: str, index: int) -> dict | None:
    s = strip_of(desk, strip)
    if s is None:
        return None
    devs = s.get("devices", [])
    return devs[index] if 0 <= index < len(devs) else None


def _as_int(v, default: int = -1) -> int:
    try:
        return int(v)
    except (TypeError, ValueError, OverflowError):
        return default


def _band_dict(params: dict, n: int) -> dict:
    return {"type": params.get(f"a{n}_type"), "freq": params.get(f"a{n}_freq"), "gain": params.get(f"a{n}_gain"),
            "q": params.get(f"a{n}_q"), "on": params.get(f"a{n}_on")}


def _scaled_bands(params: dict) -> list[dict]:
    """The EQ's bands as the desk judges them: gains times the EQ's Scale parameter."""
    scale = float(params.get("scale", 100.0)) / 100.0 if finite(params.get("scale", 100.0)) else 1.0
    bands = eq_bands_of(params)
    for b in bands:
        b["gain"] *= scale
    return bands


def _eq_abs(field: str, v: float) -> float:
    lo, hi = EQ_ABS[field]
    if field in ("type", "on"):
        return float(int(clamp(round(v), lo, hi)))
    return round_in(clamp(v, lo, hi), lo, hi, 1 if field == "freq" else (3 if field == "q" else 2))


def _fit_eq_result(group_key, cur: dict, kept_idx: list[int], kept: list[dict], mode: str, lead: bool,
                   why: list[str], label: str) -> None:
    """The whole-EQ checks of the desk (plan-limits.hpp checkEqResult) on what the plan leaves: the lead's 1-4 kHz
    cut in a tweak or a request, the 9 dB cap in a request. A plan over them has its gain moves scaled back (as
    far as it takes, rounded toward where the bands were); when even that is not enough, its EQ items go."""
    def after_params(f: float) -> dict:
        p = dict(cur)
        for i in kept_idx:
            it = kept[i]
            pid = it["param"]
            v = it["value"]
            if pid.endswith("_gain"):
                orig = cur.get(pid)
                base = float(orig) if finite(orig) and cur.get(pid.replace("_gain", "_on")) else 0.0
                v = round_in(base + f * (it["value"] - base), min(base, it["value"]), max(base, it["value"]), 2)
            p[pid] = v
        return p

    def fits(f: float) -> bool:
        before, after = _scaled_bands(cur), _scaled_bands(after_params(f))
        if lead and presence_cut_db(before, after) > LIVE["lead_presence_cut_db"] - 0.01:
            return False
        return not (mode == "sounds" and cap_violation(before, after, 0.01))

    if not (lead or mode == "sounds") or fits(1.0):
        return
    if fits(0.0):
        lo, hi = 0.0, 1.0
        for _ in range(14):
            mid = (lo + hi) / 2
            lo, hi = (mid, hi) if fits(mid) else (lo, mid)
        for i in kept_idx:
            it = kept[i]
            if it["param"].endswith("_gain"):
                orig = cur.get(it["param"])
                base = float(orig) if finite(orig) and cur.get(it["param"].replace("_gain", "_on")) else 0.0
                it["value"] = round_in(base + lo * (it["value"] - base), min(base, it["value"]), max(base, it["value"]), 2)
        why.append(f"{label}: the EQ moves scaled back to stay inside the lead's 1-4 kHz and 9 dB cut limits")
        return  # the rounding only moves values toward where they were, so the result still fits
    for i in kept_idx:
        kept[i] = None
    why.append(f"{label}: the EQ plan would cut too deep (the lead's 1-4 kHz or the 9 dB cap): dropped")


def trim_items(items: list[dict], live: bool, desk: dict | None = None, mode: str | None = None) -> tuple[list[dict], list[str]]:
    """The plan's items inside the limits (S5): unknown or non-finite values dropped, items on the mode's whitelist
    only, relative limits applied against the desk's current values when the desk is given, every number rounded
    toward where it was so rounding never passes a limit. `mode` is one of MODES (plan-limits.hpp Mode); when left
    out it is "tweak" for a live plan and "build" otherwise. A parameter of a device the desk doesn't have is
    skipped with a reason. With no desk, relative limits (and the whole-EQ checks) can't be applied.
    Returns (kept, why each dropped or held item was)."""
    mode = mode or ("tweak" if live else "build")
    if mode not in MODES:
        raise ValueError(f"unknown plan mode {mode!r}")
    kept: list[dict] = []
    why: list[str] = []
    groups: dict[tuple, list[int]] = {}      # (strip, device) -> indices in `kept` of its EQ band items
    on_items: dict[tuple, dict[int, list[int]]] = {}
    for it in items:
        what = it.get("what")
        if not finite(it.get("value")) or what not in ("volume", "pan", "send", "param", "on"):
            why.append(f"{it.get('strip')}: dropped (bad item {what!r})")
            continue
        if not what_allowed(what, mode):
            why.append(f"{it.get('strip')}: {what} is not part of a {mode} plan: dropped")
            continue
        it = dict(it)
        ramp, start = it.get("ramp", 0.0) or 0.0, it.get("start", 0.0) or 0.0
        it["ramp"] = clamp(float(ramp), 0.0, 60.0) if finite(ramp) else 0.0
        it["start"] = clamp(float(start), 0.0, 120.0) if finite(start) else 0.0
        strip = it.get("strip", "")
        if what == "param":
            idx = _as_int(it.get("device", -1))
            dev = device_of(desk, strip, idx)
            if desk is not None and dev is None:
                why.append(f"{strip}: device {idx + 1} not found on the desk: skipped")
                continue
            dtype = dev.get("type") if dev else it.get("type")
            pid = it.get("param", "")
            if dtype is None and mode in ("tweak", "sounds"):
                why.append(f"{strip}: {pid} has no device type: dropped")
                continue
            if not mode_param_allowed(dtype, pid, mode):
                why.append(f"{strip}: {pid} is not allowed in a {mode} plan: dropped")
                continue
            cur = (dev or {}).get("params") or {}
            m = EQ_PARAM.match(pid)
            v = float(it["value"])
            if m:
                n, field = m.group(1), m.group(2)
                if dev and mode in ("tweak", "sounds"):
                    got, notes = clamp_eq_band(_band_dict(cur, n), {field: v}, True,
                                               REQUEST_EQ_GAIN_DB if mode == "sounds" else None, mode == "sounds")
                    if notes:
                        why.append(f"{strip}: {pid} " + "; ".join(notes))
                    if field not in got:
                        continue
                    v = float(got[field])
                v = _eq_abs(field, v)
                it["value"] = v
                if field in ("type", "on"):
                    it["value"] = float(v)
                if dev and mode in ("tweak", "sounds"):
                    kept.append(it)
                    groups.setdefault((strip, idx), []).append(len(kept) - 1)
                    if field == "on":
                        on_items.setdefault((strip, idx), {}).setdefault(int(n), []).append(len(kept) - 1)
                    continue
            elif dtype == "compressor":
                if mode == "tweak" and dev:
                    got, notes = clamp_compressor(cur, {pid: v})
                elif pid in ABS:
                    lo, hi = ABS[pid]
                    got, notes = {pid: round_in(clamp(v, lo, hi), lo, hi, 3)}, []
                else:
                    got, notes = {pid: v}, []
                if notes:
                    why.append(f"{strip}: {pid} " + "; ".join(notes))
                it["value"] = got.get(pid, v)
            elif dtype == "saturation" and pid in ("drive", "mix"):
                if mode == "tweak" and dev:
                    got, notes = clamp_saturation(cur, {pid: v})
                else:
                    lo, hi = ABS[pid]
                    got, notes = {pid: round_in(clamp(v, lo, hi), lo, hi, 2)}, []
                if notes:
                    why.append(f"{strip}: {pid} " + "; ".join(notes))
                it["value"] = got.get(pid, v)
            elif dtype == "deesser" and pid == "threshold" and mode == "sounds" and finite(cur.get(pid)):
                c = float(cur[pid])
                lo, hi = c - DEESSER_THRESHOLD_DB, c + DEESSER_THRESHOLD_DB
                r = round_in(clamp(v, lo, hi), lo, hi, 2)
                if abs(r - v) > 1e-9:
                    why.append(f"{strip}: threshold held to {DEESSER_THRESHOLD_DB:g} dB from where it was")
                it["value"] = r
        elif what == "on":
            it["value"] = 1.0 if float(it["value"]) >= 0.5 else 0.0
        elif what == "volume":
            it["value"] = round_in(clamp(float(it["value"]), *FADER_DB), *FADER_DB, 3)
        elif what == "pan":
            it["value"] = round_in(clamp(float(it["value"]), -1.0, 1.0), -1.0, 1.0, 3)
        elif what == "send":
            v = float(it["value"])
            lo, hi = SEND_DB
            if mode == "sounds":
                s = strip_of(desk, strip)
                cur_send = next((x.get("db") for x in (s or {}).get("sends", []) if _as_int(x.get("index")) == _as_int(it.get("send"))), None)
                if finite(cur_send):
                    lo, hi = max(lo, cur_send - SEND_MOVE_DB), min(hi, cur_send + SEND_MOVE_DB)
                    if v < lo - 1e-9 or v > hi + 1e-9:
                        why.append(f"{strip}: send held to {SEND_MOVE_DB:g} dB from where it was")
            it["value"] = round_in(clamp(v, lo, hi), lo, hi, 3)
        kept.append(it)
        if len(kept) >= MAX_ITEMS:
            why.append("plan cut at the item limit")
            break
    # The EQ's switch rules, on the whole plan (the desk compares each band before and after).
    for key, idxs in groups.items():
        strip, di = key
        dev = device_of(desk, strip, di) or {}
        cur = dev.get("params") or {}
        limit = REQUEST_EQ_GAIN_DB if mode == "sounds" else LIVE["eq_gain_db"]
        for n, kis in on_items.get(key, {}).items():
            it = kept[kis[-1]]
            a = _band_dict(cur, str(n))
            a_on = bool(a["on"])
            b = dict(a)
            for j in idxs:
                if kept[j] is not None and kept[j]["param"].startswith(f"a{n}_"):
                    b[kept[j]["param"].split("_", 1)[1]] = kept[j]["value"]
            b_on = it["value"] >= 0.5
            a_type = _as_int(a["type"], 3) if a["type"] is not None else 3
            b_type = _as_int(b["type"], 3) if b["type"] is not None else 3
            a_gain = float(a["gain"]) if finite(a["gain"]) else 0.0
            b_gain = float(b["gain"]) if finite(b["gain"]) else 0.0
            msg = ""
            if not a_on and b_on:
                if mode != "sounds" and not has_gain(b_type):
                    msg = "only a bell or a shelf can be switched on live"
                elif has_gain(b_type) and abs(b_gain) > limit + 1e-9:
                    msg = f"a band starts at most {limit:g} dB"
            elif a_on and not b_on:
                if not has_gain(a_type):
                    msg = "a filter can't be switched off live"
                elif abs(a_gain) > limit + 1e-9:
                    msg = f"a band with more than {limit:g} dB can't be switched off live"
            if msg:
                why.append(f"{strip}: a{n}_on dropped ({msg})")
                for ki in kis:
                    kept[ki] = None
    for key, idxs in groups.items():
        strip, di = key
        s = strip_of(desk, strip) or {}
        cur = (device_of(desk, strip, di) or {}).get("params") or {}
        live_idx = [j for j in idxs if kept[j] is not None]
        _fit_eq_result(key, cur, live_idx, kept, mode, s.get("role") == "lead-vocal", why, str(s.get("name") or strip))
    kept = [k for k in kept if k is not None]
    return kept, why
