"""The live chain: what Auto Mix puts on each track of the Sound Desk, and the
shared vocal reverbs.

Every track's rack follows one order and never holds more (owner,
2026-11-26; mixprofile.CHAIN_ORDER):

  1. gain or gate    a Gate on kick, snare and toms (bleed from the kit);
                     otherwise a Gain only when the input is far from a good
                     level (peak about -12 dBFS)
  2. subtractive EQ  the track's EQ cuts: high-pass, resonance cuts, the BGV
                     group EQ's cuts (mixprofile.BGV_GROUP)
  3. compressor      the dynamics: vocals by the owner's rules (loud moments
                     held near +1.5 dB for BGVs, up to +3 dB for the lead),
                     instruments by role (mixprofile.COMPRESSOR)
  4. additive EQ     the boosts only, after the compressor
  5. saturation      bass (heard on small speakers), a little on the lead,
                     kick and a DI'd keyboard (mixprofile.SATURATION)
  6. air             the vocals' clarity and the guitar's sparkle
                     (mixprofile.AIR; it replaces the EQ's air shelf)

A slot appears only where the part needs it. Instruments keep their own
learned reverb, after the chain. Vocals have no reverb on the track: the
lead sends to a room ("Lead Room") and the backing vocals to a hall ("BGV
Hall"), each a Return track with one Reverb (mixprofile.VOCAL_REVERB). The
lead's faint delay stays on its delay return (mixprofile.LEAD_DELAY).

Thresholds come from what the Analyzer measured (the track's peak level).

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math

from mixprofile import (AIR, BGV_GROUP, CHARACTERS, COMPRESSOR, GAIN_STAGE, GATE_ROLES, LEAD_DELAY, REVERB_TYPES,
                        SATURATION, VOCAL_CHARACTER, VOCAL_MAX_OVER_DB, VOCAL_REVERB, vocal_bus_of)

SHAPE_IDS = {"low-cut-48": 0, "low-cut-12": 1, "low-shelf": 2, "bell": 3, "notch": 4, "high-shelf": 5,
             "high-cut-12": 6, "high-cut-48": 7}
BOOST_SHAPES = ("low-shelf", "bell", "high-shelf")
EQ_BANDS = 8

# Compressor settings Auto Mix always writes, so nothing from an earlier run or by hand stays behind
# (2026-11-26: an earlier Gain's -24 dB compensation stayed on the output and silenced the BGVs).
COMP_RESET = {"output": 0.0, "lookahead": 0.0, "envelope": 1.0, "sc_hpf": 0.0, "exp_ratio": 2.0}

# Device types Auto Mix manages on a track: anything else (a hosted plug-in, an
# OBS filter, a limiter the operator added) is left where it is.
MANAGED = {"utility", "gate", "eq8", "compressor", "saturation", "air", "deesser", "dyneq", "reverb", "resonance"}


def learned_for(role: str, voice: str | None, targets: dict) -> dict:
    return (targets.get(f"{role}:{voice}") if voice else None) or targets.get(role) or \
        (targets.get("kick") if role == "cajon" else None) or {}


def reverb_params(rv: dict) -> dict:
    p = {"dry_wet": rv.get("dry_wet", 20.0), "decay": rv.get("decay", 1.2), "predelay": rv.get("predelay", 20.0)}
    p["lo_cut"] = 1.0 if rv.get("lo_cut") else 0.0
    if rv.get("lo_cut"):
        p["lo_cut_freq"] = rv["lo_cut"]
    p["hi_cut"] = 1.0 if rv.get("hi_cut") else 0.0
    if rv.get("hi_cut"):
        p["hi_cut_freq"] = rv["hi_cut"]
    return p


def compressor_params(peak_db: float, max_over_db: float) -> dict:
    """A compressor that catches the loud moments: its threshold a few dB
    under the measured peak (closer for the steadier the part must be), 3:1,
    the owner's vocal attack and auto release, automatic make-up."""
    from mixprofile import VOCAL_COMP as vc
    below = 6.0 if max_over_db <= 2.0 else 4.0
    thr = max(-60.0, min(0.0, (peak_db if peak_db > -100 else -20.0) - below))
    return {"model": 0.0, "threshold": round(thr, 1), "ratio": vc["ratio"],
            "attack": vc["rise_attack"] if max_over_db > 2 else vc["steady_attack"],
            "release": vc["release"], "auto_release": 1.0 if max_over_db > 2 else 0.0, "knee": 6.0, "makeup": 1.0,
            "dry_wet": 100.0, **COMP_RESET}


def eq_params(bands: list[tuple], output_db: float = 0.0) -> dict:
    """EQ Eight settings for up to eight (shape, hz, gain, q) bands."""
    p = {"mode": 0.0, "scale": 100.0, "output": float(output_db)}
    for n in range(1, EQ_BANDS + 1):
        if n <= len(bands):
            shape, hz, gain, q = bands[n - 1]
            p.update({f"a{n}_type": float(SHAPE_IDS[shape]), f"a{n}_freq": float(hz), f"a{n}_gain": float(gain),
                      f"a{n}_q": float(q), f"a{n}_on": 1.0})
        else:
            p[f"a{n}_on"] = 0.0
    return p


def split_moves(moves: list, role: str) -> tuple[list[tuple], list[tuple]]:
    """The plan's bands as (cuts, boosts). Cuts: passes, notches, any band
    turning down. Boosts: bells and shelves turning up, except a high-shelf
    boost on a part that gets Air (Air does that job, dynamically)."""
    cuts, boosts = [], []
    for m in moves:
        band = (m.shape, m.hz, m.gain, m.q)
        if m.shape in BOOST_SHAPES and m.gain > 0.05:
            if m.shape == "high-shelf" and role in AIR:
                continue
            boosts.append(band)
        else:
            cuts.append(band)
    return cuts, boosts


def cut_makeup_db(cuts: list[tuple], spectrum: tuple[list[float], list[float]] | None) -> float:
    """The level the subtractive EQ takes away, from the track's measured
    spectrum (power over 100 Hz-10 kHz, so a low cut on rumble isn't given
    back), to put back with the EQ's output: the cuts shape the tone, the
    level stays (2026-11-26: the piano's cuts took 10 dB and it vanished).
    0 without a spectrum; at most 12 dB."""
    if not spectrum or not cuts:
        return 0.0
    from engine import Move, move_response_db
    hz, db = spectrum
    keep = [k for k, f in enumerate(hz) if 100.0 <= f <= 10000.0]
    if not keep:
        return 0.0
    after = [db[k] for k in keep]
    sub = [hz[k] for k in keep]
    for shape, f, g, q in cuts:
        resp = move_response_db(Move(shape, f, g, q), sub)
        after = [a + r for a, r in zip(after, resp)]
    import math
    lv = lambda xs: 10 * math.log10(sum(10 ** (x / 10) for x in xs) + 1e-30)
    return round(max(0.0, min(12.0, lv([db[k] for k in keep]) - lv(after))), 1)


def long_loudness(spectrum: tuple[list[float], list[float]] | None) -> float | None:
    """An input's loudness from the Analyzer's long spectrum: the bands K-weighted
    (BS.1770's shelf and high-pass) and power-summed, plus GAIN_STAGE's offset.
    Steady over the song, unlike the last 3 s (a singer between phrases)."""
    if not spectrum:
        return None
    import math
    from engine import band_response_db, cut_response_db
    hz, db = spectrum
    shelf = band_response_db("high-shelf", 1681.97, 0.7071, 4.0, hz)
    hp = cut_response_db(38.1, hz)
    total = sum(10 ** ((x + s + h) / 10) for x, s, h in zip(db, shelf, hp) if x > -119)
    return 10 * math.log10(total) + GAIN_STAGE["long_offset_db"] if total > 0 else None


def loud_loudness(momentary: list[float] | None, least_s: float | None = None) -> float | None:
    """An input's loudness the way a live engineer gain stages: on the loud part
    of the song (the chorus at soundcheck), not its average. The power mean of
    the loudest quarter of the 400 ms readings taken while the part played
    (over -50 LUFS). A quiet intro, a verse or a rest between phrases does not
    pull it down, so a Gain is never made bigger by them (2026-11-27: the
    Easter intro gave the vocals 3-9 dB too much gain). None until the part
    has played least_s (GAIN_STAGE["loud_least_s"]) seconds."""
    import math
    if not momentary:
        return None
    on = sorted(m for m in momentary if m is not None and m > -50.0)
    if len(on) < (GAIN_STAGE["loud_least_s"] if least_s is None else least_s) * 4:  # 4 readings a second
        return None
    top = on[int(len(on) * (1.0 - GAIN_STAGE["loud_share"])):]
    return 10 * math.log10(sum(10 ** (m / 10) for m in top) / len(top))


def rack_excess_db(pre: list[float], post: list[float], gain_db: float = 0.0) -> float:
    """How much louder a rack makes a part than its Gain asked for (dB, 0 if not more than
    GAIN_STAGE["rack_over_db"]): the input and the rack's output read over the same moments (400 ms
    loudness, the part playing). A live engineer level-matches: the compressor in or out sounds as
    loud (2026-11-27: the vocal racks added 3-4.5 dB from the compressor's auto make-up, the EQ's
    given-back level, saturation and Air)."""
    import math
    pairs = [(a, b) for a, b in zip(pre, post) if a > -50.0 and b > -70.0]
    if len(pairs) < 12:  # 3 s of playing
        return 0.0
    pm = lambda xs: 10 * math.log10(sum(10 ** (x / 10) for x in xs) / len(xs))
    over = pm([b for _, b in pairs]) - pm([a for a, _ in pairs]) - gain_db
    return round(over, 1) if over > GAIN_STAGE["rack_over_db"] else 0.0


def gain_slot(role: str, peak_db: float, lufs_db: float | None = None) -> tuple[str, dict, str] | None:
    """A Gain when the input's loudness is far from a healthy level: toward
    GAIN_STAGE target (drums lower: they are peaky), never pushing the peak
    over the ceiling. A real level change: the co-pilot balances the rack's
    output, so the fader has room again (2026-11-26: quiet stems pinned the
    faders at +6)."""
    s = GAIN_STAGE
    if role in s.get("burst_roles", ()) and peak_db > -100:
        # By the hits, not the average (a tom is silent most of the time: its average is the kit's bleed).
        want = min(s["burst_peak_db"] - peak_db, s["burst_most_db"])
        want = max(-s["most_db"], want)
        if abs(want) < s["min_db"]:
            return None
        return ("utility", {"gain": round(want, 1)}, f"gain: hits at {peak_db:.0f} dBFS toward {s['burst_peak_db']:.0f} ({want:+.1f} dB)")
    if lufs_db is None or lufs_db <= -100 or peak_db <= -100:
        return None
    target = s["drum_target_lufs"] if role in GATE_ROLES or role in ("cajon", "overheads", "hihat") else s["target_lufs"]
    want = target - lufs_db
    want = min(want, s["peak_ceiling_db"] - peak_db)  # headroom
    want = max(-s["most_db"], min(s["most_db"], want))
    if abs(want) < s["min_db"]:
        return None
    return ("utility", {"gain": round(want, 1)},
            f"gain: input {lufs_db:.0f} LUFS toward {target:.0f} ({want:+.1f} dB)")


def gate_slot(role: str, peak_db: float) -> tuple[str, dict, str] | None:
    g = GATE_ROLES.get(role)
    if not g:
        return None
    thr = max(-70.0, min(-10.0, (peak_db if peak_db > -100 else -20.0) - g["below_peak_db"]))
    return ("gate", {"threshold": round(thr, 1), "return": 3.0, "attack": 0.5, "hold": g["hold_ms"],
                     "release": g["release_ms"], "floor": g["floor_db"], "lookahead": 2.0, "sclowcut": 20.0,
                     "schighcut": 20000.0},
            f"gate: closes between hits (threshold {thr:.0f} dB, {-g['floor_db']:.0f} dB down)")


def instrument_compressor(role: str, peak_db: float) -> dict | None:
    c = COMPRESSOR.get(role)
    if not c:
        return None
    thr = max(-60.0, min(0.0, (peak_db if peak_db > -100 else -20.0) - c["below"]))
    # No make-up on instruments: the fader sets their level (the co-pilot hears the rack's output), and
    # make-up gain on drums drove them into the saturation after (harsh, too loud).
    return {"model": 0.0, "threshold": round(thr, 1), "ratio": c["ratio"], "attack": c["attack"],
            "release": c["release"], "auto_release": 0.0, "knee": 6.0, "makeup": 0.0, "dry_wet": 100.0,
            **COMP_RESET, "character": float(CHARACTERS[c["character"]]), "color": 0.0}


def band_db(spectrum: tuple[list[float], list[float]], lo: float, hi: float) -> float:
    """Power (dB) of the long spectrum's bands from lo to hi Hz."""
    import math
    hz, db = spectrum
    p = sum(10 ** (d / 10) for f, d in zip(hz, db) if lo <= f < hi and d > -119)
    return 10 * math.log10(p) if p > 0 else -120.0


def track_stats(spectrum: tuple[list[float], list[float]] | None, momentary: list[float] | None = None) -> dict:
    """What decides whether a part needs an effect (2026-11-27, "effects based on the need"):
    spread  how far its loudness swings while it plays (p90 - p10 of the 400 ms loudness), dB
    tilt    its brightness: 8-16 kHz against 1-4 kHz, dB
    harm    whether a low part carries on small speakers: 200 Hz-1 kHz against 40-120 Hz, dB"""
    st: dict = {}
    if spectrum:
        st["tilt"] = round(band_db(spectrum, 8000, 16000) - band_db(spectrum, 1000, 4000), 2)
        st["harm"] = round(band_db(spectrum, 200, 1000) - band_db(spectrum, 40, 120), 2)
    if momentary:
        on = sorted(m for m in momentary if m > -50)
        if len(on) >= 10:
            st["spread"] = round(on[int(len(on) * 0.9)] - on[int(len(on) * 0.1)], 2)
    return st


# How far from the reference a part must be before an effect is added (dB), and how strong it gets.
NEED = {"spread_over_db": 2.0, "air_deficit_db": 1.5, "air_per_db": 11.0, "harm_deficit_db": 3.0, "drive_per_db": 1.5}


def need(kind: str, stats: dict | None, ref: dict | None) -> tuple[bool | None, float]:
    """(needed?, how much over the line in dB) for 'compressor', 'air', 'saturation'; needed is None
    when there is nothing to compare (no measurement or no reference): then the role decides."""
    if not stats or not ref:
        return None, 0.0
    if kind == "compressor" and "spread" in stats and "spread" in ref:
        over = stats["spread"] - ref["spread"]
        return over > NEED["spread_over_db"], over
    if kind == "air" and "tilt" in stats and "tilt" in ref:
        deficit = ref["tilt"] - stats["tilt"]
        return deficit > NEED["air_deficit_db"], deficit
    if kind == "saturation" and "harm" in stats and "harm" in ref:
        deficit = ref["harm"] - stats["harm"]
        return deficit > NEED["harm_deficit_db"], deficit
    return None, 0.0


def full_chain(role: str, voice: str | None, targets: dict, peak_db: float, moves: list,
               output_db: float = 0.0,
               spectrum: tuple[list[float], list[float]] | None = None,
               lufs_db: float | None = None,
               stats: dict | None = None) -> list[tuple[str, str, dict, str]]:
    """[(slot, device type, params, why)] for the whole rack, in order
    (mixprofile.CHAIN_ORDER, then an instrument's own reverb). With the part's
    measurements (stats) and a reference for its role in the learned targets
    (key "stats"), the compressor, saturation and air are added only where
    the part needs them, and as strong as it needs; without, the role decides."""
    out: list[tuple[str, str, dict, str]] = []
    ref = (learned_for(role, voice, targets) or {}).get("stats")
    # A gain change before the chain moves what the compressor sees.
    g = gain_slot(role, peak_db, lufs_db)
    trim = g[1]["gain"] if g else 0.0
    level = peak_db + trim
    if g:
        out.append(("gain", g[0], g[1], g[2]))
    gt = gate_slot(role, level)
    if gt:
        out.append(("gate", gt[0], gt[1], gt[2]))

    cuts, boosts = split_moves(moves, role)
    if role in ("bgv", "choir"):
        cuts += [b for b in BGV_GROUP["eq"] if b[2] <= 0.0]
    cuts = cuts[:EQ_BANDS]
    make = cut_makeup_db(cuts, spectrum)
    if cuts or abs(output_db) > 0.05:
        out_db = max(-12.0, min(12.0, output_db + make))
        out.append(("eq_cut", "eq8", eq_params(cuts, out_db),
                    f"subtractive EQ ({len(cuts)} cuts" + (f", level given back {make:+.1f} dB)" if make else ")")))

    # A voice's moving rings (2026-11-28): the desk's Resonance effect turns a peak down only while it rings, before the
    # compressor (so the compressor does not pump on a ring).
    from mixprofile import VOCAL_RESONANCE, VOCAL_RESONANCE_ROLES
    if role in VOCAL_RESONANCE_ROLES:
        out.append(("resonance", "resonance", dict(VOCAL_RESONANCE),
                    f"rings that move with the notes: down up to {VOCAL_RESONANCE['depth']:g} dB, only while they ring"))

    comp_need, over = need("compressor", stats, ref)
    if comp_need is not False:
        if role in VOCAL_MAX_OVER_DB:
            cp = compressor_params(level, VOCAL_MAX_OVER_DB[role])
            cp.update({"character": float(CHARACTERS[VOCAL_CHARACTER.get(role, "Clean")]), "color": 0.0})
            why = "steady loudness (loud moments near +1.5 dB)" if VOCAL_MAX_OVER_DB[role] <= 2 else "may rise up to +3 dB"
        else:
            cp = instrument_compressor(role, level)
            why = f"evens out the {role} ({cp['ratio']:g}:1)" if cp else ""
        if cp and comp_need:
            # As strong as the part needs: 2:1 just over the line, the style's ratio 6 dB over it.
            cp["ratio"] = round(max(1.5, min(cp["ratio"], 2.0 + (cp["ratio"] - 2.0) * min(1.0, over / 6.0))), 2)
            why = f"swings {over:.1f} dB more than the reference: {cp['ratio']:g}:1"
        if cp:
            out.append(("compressor", "compressor", cp, f"compressor: {why}"))

    if boosts:
        out.append(("eq_boost", "eq8", eq_params(boosts[:EQ_BANDS]), f"additive EQ ({len(boosts)} boosts)"))

    s = SATURATION.get(role)
    sat_need, deficit = need("saturation", stats, ref)
    if sat_need is False:
        s = None  # it already carries: no saturation
    elif sat_need and role in ("bass-guitar", "kick", "keys", "piano", "organ"):
        s = {**(s or {"character": "Tape", "mix": 100.0}), "drive": round(min(14.0, 3.0 + deficit * NEED["drive_per_db"]), 1)}
    if s:
        # The caps by role override the style and the need rule (plan §4): never BGVs, choir, speech or rooms.
        import saturation
        s, _ = saturation.cap_params(role, s)
    if s:
        out.append(("saturation", "saturation", {"drive": s["drive"], "character": 0.0 if s["character"] == "Tape" else 1.0,
                                                 "mix": s["mix"], "auto_gain": 1.0, "tone": 20000.0, "output": 0.0},
                    f"saturation: {s['character'].lower()} {s['drive']:.0f} dB"))

    a = AIR.get(role)
    air_need, dull = need("air", stats, ref)
    if air_need is False:
        a = None  # already as bright as the reference: no air
    elif air_need:
        high = round(min(60.0, max(10.0, dull * NEED["air_per_db"])), 1)
        a = {"mid_air": (a or {}).get("mid_air", 0.0), "high_air": high, "drive": (a or {}).get("drive", 10.0),
             "why": f"air: {dull:.1f} dB duller than the reference on top"}
    if a:
        out.append(("air", "air", {"mid_air": a["mid_air"], "high_air": a["high_air"], "drive": a["drive"],
                                   "mix": 100.0, "output": 0.0}, a.get("why", "air: clarity on top")))

    if vocal_bus_of(role) is None:
        from mixprofile import limit_instrument_reverb
        # Kept short, mostly dry and cut at both ends, so it never clashes with the other parts (owner, 2026-11-27).
        rv = limit_instrument_reverb(role, (learned_for(role, voice, targets).get("insert_reverb") or [None])[0])
        if rv:
            out.append(("reverb", "reverb", reverb_params(rv),
                        f"its own reverb, kept short ({rv['decay']:.1f} s, cut under {rv['lo_cut']:.0f} Hz) so it clashes with nothing"))
    return out


def balance_gain(chain: list[tuple[str, str, dict, str]], trim: float) -> list[tuple[str, str, dict, str]]:
    """A Gain only sets the level into the compressor or saturation; the track
    must come out as loud as before (the faders and the level rules assume
    the rack keeps the level). So the same amount comes off at the
    compressor's output (±36 dB), else the saturation's (±12 dB, the trim
    held to that); with neither after it, there's no reason for the Gain."""
    if abs(trim) < 0.05:
        return chain
    slots = {s: k for k, (s, *_) in enumerate(chain)}
    if "compressor" in slots:
        chain[slots["compressor"]][2]["output"] = round(-trim, 1)
    elif "saturation" in slots:
        held = max(-12.0, min(12.0, trim))
        chain[slots["gain"]][2]["gain"] = round(held, 1)
        chain[slots["saturation"]][2]["output"] = round(-held, 1)
    else:
        chain = [c for c in chain if c[0] != "gain"]
    return chain


def vocal_return_params(bus: str) -> dict:
    """The Reverb on a shared vocal return: fully wet, its type, ends cut."""
    v = VOCAL_REVERB[bus]
    return {"type": float(REVERB_TYPES[v["type"]]), "decay": v["decay"], "predelay": v["predelay"], "dry_wet": 100.0,
            "lo_cut": 1.0, "lo_cut_freq": v["lo_cut"], "hi_cut": 1.0, "hi_cut_freq": v["hi_cut"]}


def drum_room_params() -> dict:
    """The Reverb on the shared Drum room return (mixprofile.DRUM_ROOM): fully wet, short, ends cut."""
    from mixprofile import DRUM_ROOM as d
    return {"type": float(REVERB_TYPES[d["type"]]), "decay": d["decay"], "predelay": d["predelay"], "dry_wet": 100.0,
            "lo_cut": 1.0, "lo_cut_freq": d["lo_cut"], "hi_cut": 1.0, "hi_cut_freq": d["hi_cut"]}


def delay_return_params() -> dict:
    """The owner's faint lead delay on a delay return (mixprofile.LEAD_DELAY)."""
    d = LEAD_DELAY
    centre = math.sqrt(d["low_cut"] * d["high_cut"])
    width = math.log2(d["high_cut"] / d["low_cut"])
    return {"sync_l": 0.0, "sync_r": 0.0, "link": 1.0, "time_l": d["time_ms"], "time_r": d["time_ms"],
            "feedback": d["feedback"] * 100.0, "filter_on": 1.0, "filter_freq": round(centre, 0),
            "filter_width": round(width, 2), "ping_pong": 0.0, "dry_wet": 100.0}


def fix_mapping(rack: list[str], chain: list[tuple[str, str, dict, str]]) -> tuple[list[tuple[int, int | None]], bool]:
    """Auto Mix "Fix": which device already on the rack each chain slot
    retunes, never adding, removing or moving anything. The n-th slot of a
    type takes the n-th device of that type on the rack (None: not there, only
    suggested). When the chain wants a cut and a boost EQ but the rack has a
    single EQ, that EQ gets both (merged=True). Pure, for tests."""
    seen: dict[str, int] = {}
    out: list[tuple[int, int | None]] = []
    eqs = [k for k, t in enumerate(rack) if t == "eq8"]
    kinds = [kind for _, kind, _, _ in chain]
    merged = kinds.count("eq8") == 2 and len(eqs) == 1
    for i, (slot, kind, _, _) in enumerate(chain):
        if merged and slot == "eq_boost":
            out.append((i, eqs[0]))
            continue
        n = seen.get(kind, 0)
        have = [k for k, t in enumerate(rack) if t == kind]
        out.append((i, have[n] if n < len(have) else None))
        seen[kind] = n + 1
    return out, merged


def merged_eq_params(chain: list[tuple[str, str, dict, str]]) -> dict:
    """One EQ holding the cut EQ's bands then the boost EQ's (up to eight), for
    Fix on a rack with a single EQ."""
    by = {s: p for s, _, p, _ in chain}
    bands = []
    for slot in ("eq_cut", "eq_boost"):
        p = by.get(slot)
        if not p:
            continue
        for n in range(1, EQ_BANDS + 1):
            if p.get(f"a{n}_on"):
                shape = next(k for k, v in SHAPE_IDS.items() if v == int(p[f"a{n}_type"]))
                bands.append((shape, p[f"a{n}_freq"], p[f"a{n}_gain"], p[f"a{n}_q"]))
    return eq_params(bands[:EQ_BANDS], by.get("eq_cut", {}).get("output", 0.0))


def rack_steps(current: list[str], wanted: list[str], also_managed: frozenset = frozenset()) -> list[tuple]:
    """How to turn a rack (device types, in order) into the wanted one with
    the fewest changes, reusing devices of the same type in order:
    ("move", from, to), ("add", type, at), then ("remove", at) for managed
    devices left over (unmanaged ones stay, after the chain). `also_managed`: more types this rack's owner manages
    (the Master's limiter: a second stream limiter is never wanted). Pure, for tests."""
    rack = list(current)
    steps: list[tuple] = []
    for i, kind in enumerate(wanted):
        found = next((k for k in range(i, len(rack)) if rack[k] == kind), None)
        if found is None:
            rack.insert(i, kind)
            steps.append(("add", kind, i))
        elif found != i:
            rack.insert(i, rack.pop(found))
            steps.append(("move", found, i))
    k = len(rack) - 1
    while k >= len(wanted):
        if rack[k] in MANAGED or rack[k] in also_managed:
            steps.append(("remove", k))
            rack.pop(k)
        k -= 1
    return steps
