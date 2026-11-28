"""Saturation that never goes wrong (plan §4).

1. The desk's distortion meter is the main guard: limits per role (vocals -24 dB, instruments -18, bass -14).
2. Drive caps by role come second, and they override the styles and the need rule:

       lead vocal 3 dB / 40 %   keys, piano 4 / 60   bass 8 / 100   kick 5 / 100

   Never on BGVs, choir, speech or room mics.
3. After a run sets a saturator, `settle` lowers its drive 1 dB at a time (ramped) until the desk's meter is
   under the limit. 4. The watchdog (the desk's, on its UI thread) is in C++. 5. A live fix only turns it down.

Standard library only. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from typing import Callable

# role -> (most drive dB, most mix %). Drums other than the kick follow the kick's caps; organ follows keys.
CAPS: dict[str, tuple[float, float]] = {
    "lead-vocal": (3.0, 40.0),
    "keys": (4.0, 60.0), "piano": (4.0, 60.0), "organ": (4.0, 60.0),
    "bass-guitar": (8.0, 100.0),
    "kick": (5.0, 100.0), "snare": (5.0, 100.0), "cajon": (5.0, 100.0), "tom": (5.0, 100.0),
}
# Roles a saturator is never added to (and one found there is turned off in a plan we build).
NEVER = ("bgv", "choir", "speech", "room", "vocal", "fx-return")
# The distortion meter's limit per role, dB of added harmonics against the output (§4.1).
LIMIT_DB = {"lead-vocal": -24.0, "bgv": -24.0, "choir": -24.0, "speech": -24.0, "vocal": -24.0,
            "bass-guitar": -14.0}
LIMIT_INSTRUMENT_DB = -18.0
STEP_DB = 1.0
MIN_DRIVE = 0.0


def allowed(role: str) -> bool:
    return role in CAPS and role not in NEVER


def limit_db(role: str) -> float:
    return LIMIT_DB.get(role, LIMIT_INSTRUMENT_DB)


def cap_params(role: str, params: dict) -> tuple[dict | None, list[str]]:
    """A saturator's settings inside the role's caps. None when the role may not have one."""
    if not allowed(role):
        return None, [f"no saturation on {role or 'this part'}"]
    drive_max, mix_max = CAPS[role]
    out = dict(params)
    notes = []
    for key, top, unit in (("drive", drive_max, "dB"), ("mix", mix_max, "%")):
        if key not in out:
            continue
        v = out[key]
        if not isinstance(v, (int, float)) or isinstance(v, bool) or not math.isfinite(v) or v < 0:
            notes.append(f"{key} {v!r} is not a usable number -> 0 (no saturation)")
            out[key] = 0.0
        elif v > top:
            notes.append(f"{key} {v:g} -> {top:g} {unit} (cap for {role})")
            out[key] = top
    return out, notes


def cap_table(table: dict) -> None:
    """The style's SATURATION table (role -> {drive, character, mix}) held to the caps, in place:
    a role that may not have saturation loses its entry."""
    for role in list(table):
        got, _ = cap_params(role, table[role])
        if got is None:
            del table[role]
        else:
            table[role] = got


def lower_for(drive: float, over_db: float) -> float:
    """The drive after ONE step down (1 dB) for a meter reading over the limit; unchanged when it isn't over."""
    if not math.isfinite(over_db) or over_db <= 0:
        return drive
    return max(MIN_DRIVE, drive - STEP_DB)


def first_cut_db(over_db: float) -> float:
    """How far a live fix turns the drive down in its one plan (settle() then goes 1 dB at a time): half the
    overshoot, 1 to 6 dB."""
    if not math.isfinite(over_db) or over_db <= 0:
        return 0.0
    return max(1.0, min(6.0, math.ceil(over_db / 2)))


def meter_of(desk: dict, strip: str, device: int) -> float | None:
    """The desk's distortion meter for a saturator, from a GetDesk (device field "distortion_db"), or None when
    this desk build doesn't report it (then the caps are the only guard and the run says so)."""
    for key in ("tracks", "returns", "outs"):
        for s in desk.get(key, []):
            if strip in (s.get("id"), s.get("name")):
                devs = s.get("devices", [])
                if 0 <= device < len(devs):
                    v = devs[device].get("distortion_db")
                    if isinstance(v, (int, float)) and math.isfinite(v):
                        return float(v)
    return None


def settle(run, get_desk: Callable[[], dict], strip: str, device: int, role: str, drive: float,
           sleep: Callable[[float], None], wait_s: float = 1.5, max_steps: int = 12, ramp_s: float = 0.5,
           live: bool = True) -> tuple[float, list[str]]:
    """After a saturator is set: lowers its drive 1 dB at a time until the meter is under the role's limit.
    Never raises it. Returns (the final drive, what it said). The run must be live (a lease)."""
    import runs
    notes: list[str] = []
    limit = limit_db(role)
    for _ in range(max_steps):
        sleep(wait_s)
        desk = get_desk()
        reading = meter_of(desk, strip, device)
        if reading is None:
            notes.append("the desk reports no distortion meter: the role's caps are the only guard")
            break
        if reading <= limit:
            break
        new = lower_for(drive, reading - limit)
        if new >= drive:
            notes.append("drive is already at 0 dB and still over the limit")
            break
        run.apply_plan([runs.item(strip, "param", new, device=device, param="drive", ramp=ramp_s, type="saturation")],
                       "Saturation: lower drive", live=live,
                       desk=desk)
        notes.append(f"meter {reading:.1f} dB over the {limit:.0f} dB limit: drive {drive:g} -> {new:g} dB")
        drive = new
    return drive, notes
