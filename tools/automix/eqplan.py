"""Putting EQ moves onto the bands an EQ Eight already has (plans §3.1, §8b.2: "a band to use").

A move first goes to the existing band within 1/3 octave of its frequency (its gain changes; its frequency and Q
stay), else a free band (a bell at the wanted frequency and Q), else it is refused with "all 8 EQ bands are in
use" and nothing changes. A live move stays inside the live limits (limits.clamp_eq_band); a requested move
inside the request limits (3 or 5 dB a move, 9 dB of cut at one frequency across the whole EQ).

Standard library only. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

import limits

CLAIM_OCT = 1 / 3
FULL_CLAIM_OCT = 2 / 3      # a full EQ: the nearest band of the move's kind this close takes the move
FAMILY ={"bell": (3, 4), "low-shelf": (2,), "high-shelf": (5,), "low-cut": (0, 1), "high-cut": (6, 7)}
TYPE_ID = {"bell": 3, "notch": 4, "low-shelf": 2, "high-shelf": 5, "low-cut-48": 0, "low-cut-12": 1,
           "high-cut-12": 6, "high-cut-48": 7}


@dataclass
class Claim:
    ok: bool
    changes: dict = field(default_factory=dict)     # {param id: value} on this EQ
    band: int = 0
    how: str = ""                                    # existing | free
    gain: float = 0.0                                # the band's resulting gain
    applied_db: float = 0.0                          # what this move added (after the limits)
    why: str = ""


def _family_of(shape: str) -> str:
    if shape.startswith("low-cut"):
        return "low-cut"
    if shape.startswith("high-cut"):
        return "high-cut"
    return "bell" if shape in ("bell", "notch") else shape


def eq_indices(devices: list[dict]) -> list[int]:
    return [i for i, d in enumerate(devices) if d.get("type") == "eq8"]


def pick_eq(devices: list[dict], gain_db: float) -> int | None:
    """The EQ a move goes to: a cut goes to the first EQ (before the compressor), a boost to the last one."""
    idx = eq_indices(devices)
    if not idx:
        return None
    return idx[0] if gain_db <= 0 else idx[-1]


def claim(params: dict, shape: str, hz: float, gain_db: float, q: float, *, live: bool = True,
          all_bands: list[dict] | None = None, cut_cap_db: float | None = None) -> Claim:
    """One move on one EQ's params. `all_bands` is the whole rack's EQ bands, for the per-frequency cut cap."""
    bands = limits.eq_bands_of(params)
    if not bands:
        bands = [{"n": n, "type": 3, "freq": 1000.0, "gain": 0.0, "q": 1.0, "on": False} for n in range(1, 9)]
    fam = _family_of(shape)
    best = None
    for b in bands:
        if b["on"] and b["type"] in FAMILY.get(fam, ()) and b["freq"] > 0:
            d = abs(math.log2(hz / b["freq"]))
            if d <= CLAIM_OCT and (best is None or d < best[0]):
                best = (d, b)
    want = gain_db
    if cut_cap_db is not None and gain_db < 0:
        room = limits.room_for_cut(all_bands if all_bands is not None else bands, hz, -gain_db)
        want = -room
        if room <= 0.05:
            return Claim(False, why=f"already cut {limits.cut_depth_at(all_bands or bands, hz):.1f} dB at {hz:.0f} Hz "
                                    f"(the most is {cut_cap_db:g} dB)")
    if best:
        b = best[1]
        new = {"gain": b["gain"] + want}
        cur = {"type": b["type"], "freq": b["freq"], "gain": b["gain"], "q": b["q"], "on": True}
        got, notes = limits.clamp_eq_band(cur, new, live) if live else (new, [])
        g = float(got["gain"])
        g = max(-limits.EQ_GAIN_ABS, min(limits.EQ_GAIN_ABS, g))
        n = b["n"]
        return Claim(True, {f"a{n}_gain": round(g, 2)}, n, "existing", round(g, 2), round(g - b["gain"], 2),
                     "; ".join(notes))
    free = next((b for b in bands if not b["on"]), None)
    if free is None:
        # A full EQ (2026-11-28: the floor, the home bands and the resonance cuts can fill all 8 at the start, and the
        # tone layer then said "EQ is full" for the rest of the service): a broad move goes onto the nearest band of
        # its kind within FULL_CLAIM_OCT, as an engineer reaches for the knob that is already near. Low cuts stay.
        near = None
        for b in bands:
            if b["on"] and b["type"] in FAMILY.get(fam, ()) and b["freq"] > 0 and fam in ("bell", "low-shelf", "high-shelf"):
                d = abs(math.log2(hz / b["freq"]))
                if d <= FULL_CLAIM_OCT and (near is None or d < near[0]):
                    near = (d, b)
        if near is None:
            return Claim(False, why="all 8 EQ bands are in use")
        b = near[1]
        new = {"gain": b["gain"] + want}
        cur = {"type": b["type"], "freq": b["freq"], "gain": b["gain"], "q": b["q"], "on": True}
        got, notes = limits.clamp_eq_band(cur, new, live) if live else (new, [])
        g = max(-limits.EQ_GAIN_ABS, min(limits.EQ_GAIN_ABS, float(got["gain"])))
        n = b["n"]
        return Claim(True, {f"a{n}_gain": round(g, 2)}, n, "existing", round(g, 2), round(g - b["gain"], 2),
                     "; ".join([x for x in (notes or []) if x] + [f"on the {b['freq']:.0f} Hz band (EQ full)"]))
    n = free["n"]
    cur = {"on": False}
    new = {"gain": want}
    got, notes = limits.clamp_eq_band(cur, new, live) if live else (new, [])
    g = max(-limits.EQ_GAIN_ABS, min(limits.EQ_GAIN_ABS, float(got["gain"])))
    return Claim(True, {f"a{n}_type": float(TYPE_ID.get(shape, 3)), f"a{n}_freq": round(hz, 1), f"a{n}_gain": round(g, 2),
                        f"a{n}_q": round(q, 3), f"a{n}_on": 1.0}, n, "free", round(g, 2), round(g, 2), "; ".join(notes))


def apply_moves(devices: list[dict], moves: list[tuple[str, float, float, float]], *, live: bool = True,
                cut_cap_db: float | None = None) -> tuple[dict[int, dict], list[Claim], list[str]]:
    """Several moves (shape, hz, gain, q) onto a rack's EQs, one after another (a band claimed by one move is
    seen by the next). Returns ({device index: changed params}, the claims, the reasons some were refused)."""
    changes: dict[int, dict] = {}
    claims: list[Claim] = []
    refused: list[str] = []
    work = [dict(d, params=dict(d.get("params") or {})) for d in devices]
    for shape, hz, gain, q in moves:
        at = pick_eq(work, gain)
        if gain > 0 and at is not None:
            # A boost where the cut EQ already cuts that spot takes back some of the cut (2026-11-28 rig: -4.5 dB at
            # 2 kHz on the cut EQ and +1.0 dB at 2 kHz on the boost EQ at once) instead of fighting it on the other EQ.
            for i in eq_indices(work):
                if any(b["on"] and b["type"] in FAMILY["bell"] and b["gain"] < -0.05 and b["freq"] > 0
                       and abs(math.log2(hz / b["freq"])) <= CLAIM_OCT for b in limits.eq_bands_of(work[i]["params"])):
                    at = i
                    break
        if at is None:
            refused.append("no EQ to tweak")
            continue
        all_bands = [b for i in eq_indices(work) for b in limits.eq_bands_of(work[i]["params"])]
        c = claim(work[at]["params"], shape, hz, gain, q, live=live, all_bands=all_bands, cut_cap_db=cut_cap_db)
        if not c.ok:
            refused.append(c.why)
            continue
        work[at]["params"].update(c.changes)
        changes.setdefault(at, {}).update(c.changes)
        claims.append(c)
    return changes, claims, refused
