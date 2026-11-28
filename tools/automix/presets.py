"""The shipped starting sound of each role (design: docs/AUTO_MIX_DESIGN.md §0, §3.2) and the start-up faders (rule G7).

`role_preset(role, style)` is the rack a track gets the moment it is labelled (or when the Autopilot starts on a desk
with no racks): the same device list `automix.apply_chains` applies, made from the recipes Build uses
(livechain.full_chain: the role's cuts, compressor, saturation within its caps, air) with FIXED SAFE VALUES, because
nothing is measured yet:

- a Gain at 0 dB (gain staging sets it later, rule G1);
- the role's low-cut floor (nothing under 100 Hz but the drums and the bass), the rulebook's fixed bands, the style's
  extra EQ moves, no boost over +3 dB;
- the compressor's threshold at -18 dB (no audio was heard to put it under a peak);
- saturation only inside its caps by role (saturation.cap_params), air gentle;
- no gate (a gate set blind could cut the music).

Nothing is too loud and nothing is harsh, so the Auto Mix can listen as long as it needs while the track already
sounds right. AUX and presentation audio (hands off, rule O10) have no preset: their rack stays empty.

`start_faders(...)` is the volume side of rule G7: kick, snare, cajon, tom, overheads, hi-hat and bass at -6 dB, every
other labelled track at `-6 + (its place - the loudest drums/bass place)` (clamped to [-30, 0] dB), AUX and presentation
at 0 dB. This is the VOLUME (the faders), not gain staging.

Needs no numpy. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import json
from pathlib import Path

import mixprofile as mp
from mixprofile import HANDS_OFF_ROLES

HERE = Path(__file__).resolve().parent

COMP_THRESHOLD_DB = -18.0      # no audio is measured yet: a fixed, gentle threshold
MAX_BOOST_DB = 3.0             # no boost over this in a starting rack
AIR_CAPS = {"mid_air": 10.0, "high_air": 20.0}    # air stays gentle: a starting sound, not a finished one
START_DRUM_BASS_DB = -6.0      # G7: the faders of these roles start here
START_DRUM_BASS_ROLES = ("kick", "snare", "cajon", "tom", "overheads", "hihat", "bass-guitar")
FADER_RANGE_DB = (-30.0, 0.0)


def rulebook() -> dict:
    return json.loads((HERE / "rules.json").read_text(encoding="utf-8-sig"))


def hands_off(role: str) -> bool:
    return role in HANDS_OFF_ROLES


def role_moves(role: str, style: str | None = None, rules: dict | None = None) -> list:
    """The EQ bands of a starting rack: the high-pass and the rulebook's fixed moves (those that need no measurement),
    the style's extra bands, the low floor, no boost over MAX_BOOST_DB. Pure."""
    import engine
    import styles
    rules = rules or rulebook()
    rule = rules["roles"].get(role)
    if rule is None or rule.get("hands_off"):
        return []
    settings = rules.get("settings", {})
    plan = engine.Plan("track", 0, role, role)
    hpf = engine.plan_hpf(rule, None, {role})
    if hpf:
        plan.moves.append(hpf)
    for m in rule.get("moves", []):
        if "if_present" in m or "unless_present" in m:
            continue                                   # these look at the other tracks: a starting rack does not
        mv = engine.plan_move(m, None, settings)
        if mv:
            plan.moves.append(mv)
    if rule.get("lpf"):
        plan.moves.append(engine.plan_move({**rule["lpf"], "kind": "lpf"}, None, settings))
    plan.moves += styles.eq_moves(role, style)
    for m in plan.moves:
        if m.gain > MAX_BOOST_DB:
            m.gain = MAX_BOOST_DB
    plan.moves = engine.fit_bands(plan.moves, plan.notes)
    floor = engine.floor_for(role, rules)
    if floor:
        engine.enforce_floor(plan, floor)
    return plan.moves


def role_preset(role: str, style: str | None = None, rules: dict | None = None) -> list[tuple[str, str, dict, str]]:
    """[(slot, device type, params, why)] for the role's starting rack, in apply_chains' format. [] for a role with no
    preset (hands off, no rules, or no role). Every call returns fresh dicts."""
    import livechain
    rules = rules or rulebook()
    if not role or hands_off(role) or role not in rules["roles"] or rules["roles"][role].get("hands_off"):
        return []
    moves = role_moves(role, style, rules)
    full = livechain.full_chain(role, None, {}, -120.0, moves, 0.0, None, None, None)
    out: list[tuple[str, str, dict, str]] = [("gain", "utility", {"gain": 0.0}, "gain: 0 dB until the level is measured")]
    for slot, kind, params, why in full:
        params = dict(params)
        if slot == "gate":
            continue                                    # a gate set without audio could cut the music
        if slot == "compressor":
            params["threshold"] = COMP_THRESHOLD_DB
            why = f"{why} (threshold {COMP_THRESHOLD_DB:g} dB until the level is measured)"
        elif slot == "air":
            params["mid_air"] = min(float(params.get("mid_air", 0.0)), AIR_CAPS["mid_air"])
            params["high_air"] = min(float(params.get("high_air", 0.0)), AIR_CAPS["high_air"])
        elif slot == "gain":
            continue                                    # the fixed 0 dB Gain above is the only one
        out.append((slot, kind, params, why))
    return out


def preset_plan(index: int, name: str, role: str, style: str | None = None):
    """(engine.Plan, chain) for apply_chains, or None when the role has no starting rack."""
    import engine
    chain = role_preset(role, style)
    if not chain:
        return None
    return engine.Plan("track", index, name, role), chain


def start_faders(roles: dict[str, str], leads: list[str] | None = None) -> dict[str, float]:
    """The G7 start-up fader of every labelled track: {track name: dB}. `roles` is {name: role}; a track with no role
    is left out; AUX and presentation get 0 dB."""
    leads = leads if leads is not None else [n for n, r in roles.items() if r in ("lead-vocal", "speech")]
    live = {n: r for n, r in roles.items() if r and not hands_off(r)}
    place = mp.track_levels(live, leads) if live else {}
    anchors = [place[n] for n, r in live.items() if r in START_DRUM_BASS_ROLES and n in place]
    if not anchors:
        rest = [v for n, v in place.items() if n not in leads]
        anchors = [max(rest)] if rest else [0.0]
    top = max(anchors)
    lo, hi = FADER_RANGE_DB
    out: dict[str, float] = {}
    for n, r in roles.items():
        if not r:
            continue
        if hands_off(r):
            out[n] = 0.0
        elif r in START_DRUM_BASS_ROLES:
            out[n] = START_DRUM_BASS_DB
        elif n in place:
            out[n] = round(max(lo, min(hi, START_DRUM_BASS_DB + (place[n] - top))), 2)
    return out
