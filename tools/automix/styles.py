"""Mix styles for Auto Mix: rock, church rock, church acoustic, gospel
acoustic, pop, indie (owner, 2026-11-26).

Church acoustic is the owner's own rules exactly as taught (mixprofile.py,
the learned targets): it changes nothing. Every other style is a set of
changes on top of it: the level balance, the vocal and instrument
compressors, saturation, air, the shared vocal reverbs and the lead's delay,
the low end, the stream loudness, and a few EQ moves per role in the style's
direction (added to each track's planned bands: cuts go to the subtractive
EQ, boosts to the additive EQ).

  import styles; styles.apply("church-rock")   # before planning
  styles.reset()                                # back to church acoustic

apply() changes mixprofile's dicts in place, so every module that imported
them (livechain, copilot, mixrules, simulate) sees the style. The numbers and
where each comes from: STYLE_NOTES and docs/STYLES.md.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import copy

import mixprofile as mp

# The dicts a style may change, and their church-acoustic values.
_PARTS = ("LEVELS", "GROUP_LEVELS", "HIERARCHY", "STREAM", "LOW_END", "VOCAL_MAX_OVER_DB", "VOCAL_COMP",
          "VOCAL_CHARACTER", "COMPRESSOR", "SATURATION", "AIR", "VOCAL_REVERB", "LEAD_DELAY", "BGV_GROUP")
_BASE = {name: copy.deepcopy(getattr(mp, name)) for name in _PARTS}
DEFAULT = "church-acoustic"
current = DEFAULT

# style -> {part: changes}. A part's changes merge into its dict (one level deep
# for dicts of dicts, e.g. COMPRESSOR["bass-guitar"]["ratio"]); a value of None
# removes a key (no saturation on that role in this style). "eq": role ->
# extra (shape, hz, gain dB, q) bands.
#
# Every style keeps the owner's two fixed rules: the lead's shared reverb is a
# room and the BGVs' a hall (only decay and send change), and the stream
# master stays at -14 LUFS (YouTube turns louder streams down; a louder
# master would only lose dynamics). Levels are the BGV bus against the lead
# (before the lead's lift), the vocal bus over the band, the lead's lift, and
# the drums+bass over the other instrument buses (mixprofile.LEVELS); the
# co-pilot uses GROUP_LEVELS (each group against the lead, LU).
# Sources (docs/STYLES.md): S1 ProSoundWeb worship vocals, S2
# ProSoundWeb "That Modern Church Sound", S3 a pop vocal-chain guide, S4 Major
# Mixing on gospel, S6 SoundGirls acoustic mixes, S8 Church Production /
# Shure church sound, S11 rock low-end guides, S12 acoustic guitar guides.
# Numbers without a source there are starting points to tune by ear.
STYLES: dict[str, dict] = {
    "church-acoustic": {},

    "church-rock": {
        # Vocals on top, never buried; guitars restrained; kick and bass the floor (S2, S8).
        "LEVELS": {"bgv_vs_lead": -3.5, "vocals_over_instruments": 0.0, "lead_lift_db": 1.5,
                   "drums_bass_over_others": 3.0},
        "GROUP_LEVELS": {"bgv": -4.5, "music": -1.0},
        "VOCAL_COMP": {"ratio": 3.5},                                   # S1: 2:1-4:1, 3-6 dB
        "COMPRESSOR": {"electric-guitar": {"ratio": 2.0}, "acoustic-guitar": {"ratio": 3.0}},
        "SATURATION": {"bass-guitar": {"drive": 10.0}, "kick": {"drive": 5.0}, "lead-vocal": {"mix": 30.0}},
        "AIR": {"lead-vocal": {"high_air": 40.0}},
        "VOCAL_REVERB": {"lead": {"decay": 1.4, "send_db": -12.0}, "bgv": {"decay": 2.5}},  # BGVs warm hall (S1)
        "LEAD_DELAY": {"send_db": -24.0, "feedback": 0.35},
        "LOW_END": {"target_db": 4.0},
        "eq": {
            "lead-vocal": [("bell", 500.0, -2.0, 1.4), ("bell", 1000.0, -1.5, 4.0)],      # S2
            "kick": [("bell", 60.0, 3.0, 1.2), ("bell", 600.0, -2.0, 1.5), ("bell", 1000.0, 2.0, 2.0)],  # S2, S8
            "snare": [("bell", 250.0, 2.0, 1.2), ("bell", 500.0, -2.0, 1.5)],             # S2
            "bass-guitar": [("bell", 2000.0, 2.0, 1.5)],                                    # S2 definition
            "electric-guitar": [("bell", 450.0, -2.0, 1.4), ("high-cut-12", 9000.0, 0.0, 0.71)],  # S2, S8
            "acoustic-guitar": [("bell", 275.0, 1.0, 1.0)],                                 # S2 body
        },
    },

    "rock": {
        # Band louder, punchier, mid-forward; the lead on top by its lift (INF on S10/S11).
        "LEVELS": {"bgv_vs_lead": -4.5, "vocals_over_instruments": -0.5, "lead_lift_db": 1.5,
                   "drums_bass_over_others": 3.5},
        "GROUP_LEVELS": {"bgv": -5.5, "music": -1.0},
        "VOCAL_COMP": {"ratio": 4.0},
        "COMPRESSOR": {"bass-guitar": {"ratio": 5.0}, "electric-guitar": {"ratio": 3.0}},
        "SATURATION": {"bass-guitar": {"drive": 12.0}, "kick": {"drive": 6.0},
                       "snare": {"drive": 4.0, "character": "Tape", "mix": 100.0},
                       "lead-vocal": {"drive": 4.0}},
        "AIR": {"lead-vocal": {"mid_air": 25.0, "high_air": 25.0}},     # vocal energy under ~10 kHz (S11)
        "VOCAL_REVERB": {"lead": {"decay": 0.9, "send_db": -16.0}, "bgv": {"decay": 1.8, "send_db": -11.0}},
        "LEAD_DELAY": {"send_db": -26.0},
        "LOW_END": {"target_db": 4.0},
        "eq": {
            "kick": [("bell", 60.0, 3.0, 1.2), ("bell", 400.0, -3.0, 1.5), ("bell", 3500.0, 3.0, 1.5)],
            "snare": [("bell", 200.0, 2.0, 1.2), ("bell", 500.0, -3.0, 1.5), ("bell", 3500.0, 2.0, 1.2)],  # S11
            "bass-guitar": [("bell", 80.0, 2.0, 1.0), ("bell", 220.0, 2.0, 1.2), ("high-shelf", 3000.0, -3.0, 0.71)],
            "electric-guitar": [("bell", 450.0, -2.0, 1.4), ("bell", 2500.0, 2.0, 1.2)],
            "lead-vocal": [("bell", 3000.0, 1.5, 1.0)],
        },
    },

    "gospel-acoustic": {
        # Choir/BGVs forward as one instrument, organ and keys driving, bass held tighter (S4).
        "LEVELS": {"bgv_vs_lead": -0.5, "drums_bass_over_others": 2.0},
        "GROUP_LEVELS": {"bgv": -2.0},
        "VOCAL_COMP": {"ratio": 4.0},                                   # heavier lead (S4)
        "COMPRESSOR": {"bass-guitar": {"ratio": 5.0}, "organ": None},   # organ swells ridden, not compressed (S4)
        "SATURATION": {"kick": {"drive": 5.0}, "snare": {"drive": 3.0, "character": "Tape", "mix": 100.0},
                       "organ": {"drive": 2.0, "character": "Tape", "mix": 50.0}, "piano": {"drive": 3.0}},
        "AIR": {"bgv": {"high_air": 25.0}, "choir": {"high_air": 25.0}},
        "VOCAL_REVERB": {"lead": {"decay": 1.3}, "bgv": {"decay": 2.6, "send_db": -8.0, "hi_cut": 6000.0}},  # S4
        "LOW_END": {"target_db": 3.0},
        "eq": {
            "organ": [("low-cut-12", 120.0, 0.0, 0.71), ("bell", 300.0, -2.0, 1.0), ("bell", 2000.0, 1.5, 1.0)],
            "piano": [("low-cut-12", 80.0, 0.0, 0.71)],
            "bgv": [("bell", 250.0, -1.5, 1.0)],                         # S3: BGV bus 250 Hz if cloudy
            "choir": [("bell", 250.0, -1.5, 1.0)],
        },
    },

    "pop": {
        # The lead most forward, BGV doubles well under it, bright and tight (S3).
        "LEVELS": {"bgv_vs_lead": -6.5, "vocals_over_instruments": 2.0, "lead_lift_db": 2.0,
                   "drums_bass_over_others": 3.0},
        "GROUP_LEVELS": {"bgv": -7.0, "music": -3.0},
        "VOCAL_MAX_OVER_DB": {"lead-vocal": 2.0},
        "VOCAL_COMP": {"ratio": 4.0, "rise_attack": 10.0, "steady_attack": 15.0, "release": 120.0},  # S3
        "SATURATION": {"lead-vocal": {"drive": 3.0, "mix": 10.0}, "kick": {"drive": 5.0}},  # S3: 5-10 % wet
        "AIR": {"lead-vocal": {"mid_air": 25.0, "high_air": 45.0}, "bgv": {"high_air": 25.0}},
        "VOCAL_REVERB": {"lead": {"decay": 1.0, "predelay": 40.0, "send_db": -15.0},       # S3: 0.7-1.2 s, 20-60 ms
                         "bgv": {"decay": 1.8, "hi_cut": 6000.0, "send_db": -11.0}},       # darker on harmonies (S3)
        "LEAD_DELAY": {"send_db": -24.0, "time_ms": 110.0, "feedback": 0.1},               # S3: slap 80-120 ms
        "LOW_END": {"target_db": 4.0},
        "eq": {
            "lead-vocal": [("bell", 300.0, -2.0, 1.2), ("bell", 1000.0, -1.0, 4.0), ("bell", 3500.0, 1.0, 1.0)],  # S3
            "acoustic-guitar": [("high-shelf", 12000.0, 2.0, 0.71)],    # S12
            "keys": [("high-shelf", 12000.0, 1.5, 0.71)],               # S12
            "kick": [("bell", 60.0, 2.0, 1.2)],
            "bass-guitar": [("low-shelf", 67.0, 2.0, 0.71)],            # S11
        },
    },

    "modern-worship": {
        # The Bethel / Hillsong / Elevation sound. Balance measured on a professional mix's stems
        # (2026-11-27, "Just A Dream", a targets file learned from a pro mix): BGV bus 4.8 under the
        # lead, the band 0.8 over the voices, drums -4.2 and bass -5.1 against the lead. The rest from the
        # worship guides (S1, S2) and the pop vocal chain (S3): lead on top with a longer room and an
        # audible dotted-eighth delay, wide lush BGVs in a big hall, strong low end, airy vocals, glued.
        # The piano and pads lead the band, the guitars sit under them: in the pro mix the piano is 3.5 LU over
        # the acoustic guitar (-8.2 against -11.7); owner, 2026-11-27: "guitar is the loudest instrument in K72
        # headphone and I can barely hear the piano".
        "LEVELS": {"bgv_vs_lead": -3.8, "vocals_over_instruments": -0.8, "lead_lift_db": 1.0,
                   "drums_bass_over_others": 1.5, "bus_over": {"keyboard": 3.5, "keys": 3.5}},
        "GROUP_LEVELS": {"bgv": -4.8, "music": 0.8},
        "VOCAL_MAX_OVER_DB": {"lead-vocal": 2.5},
        "VOCAL_COMP": {"ratio": 3.5, "rise_attack": 5.0, "steady_attack": 15.0, "release": 100.0},
        "COMPRESSOR": {"electric-guitar": {"ratio": 3.0}, "acoustic-guitar": {"ratio": 3.0}},
        "SATURATION": {"bass-guitar": {"drive": 8.0}, "kick": {"drive": 4.0}, "lead-vocal": {"mix": 20.0}},
        "AIR": {"lead-vocal": {"mid_air": 20.0, "high_air": 45.0}, "bgv": {"high_air": 30.0},
                "choir": {"high_air": 30.0}},
        "VOCAL_REVERB": {"lead": {"decay": 1.6, "predelay": 40.0, "send_db": -13.0},
                         "bgv": {"decay": 2.8, "send_db": -8.0, "hi_cut": 7000.0}},
        "LEAD_DELAY": {"send_db": -22.0, "time_ms": 470.0, "feedback": 0.35},   # a dotted eighth near 96 BPM
        "LOW_END": {"target_db": 4.5},
        "eq": {
            "lead-vocal": [("bell", 300.0, -2.0, 1.2), ("bell", 3500.0, 1.0, 1.0)],
            "electric-guitar": [("bell", 400.0, -2.0, 1.4), ("high-cut-12", 10000.0, 0.0, 0.71)],
            "keys": [("low-cut-12", 150.0, 0.0, 0.71), ("bell", 400.0, -2.0, 1.0)],     # pads: room for the voices
            "bass-guitar": [("bell", 800.0, 1.5, 1.2)],                                  # heard on small speakers
            "kick": [("bell", 60.0, 2.0, 1.2), ("bell", 400.0, -2.0, 1.5), ("bell", 4000.0, 2.0, 1.5)],
        },
    },

    "indie": {
        # Intimate, the vocal in the band, roomy, gently compressed, dynamic (S6, S12).
        "LEVELS": {"bgv_vs_lead": -3.0, "vocals_over_instruments": 0.0, "lead_lift_db": 0.5,
                   "drums_bass_over_others": 1.5},
        "GROUP_LEVELS": {"bgv": -4.0, "music": -1.0},
        "VOCAL_MAX_OVER_DB": {"lead-vocal": 4.0, "bgv": 2.5},
        "VOCAL_COMP": {"ratio": 2.0, "rise_attack": 10.0, "steady_attack": 25.0, "release": 150.0},
        "COMPRESSOR": {"acoustic-guitar": {"ratio": 2.5, "attack": 25.0, "release": 100.0},  # S12: slow attack, fast release
                       "bass-guitar": {"ratio": 3.0}, "kick": {"ratio": 3.0}, "snare": {"ratio": 3.0},
                       "piano": {"ratio": 1.5}},
        "SATURATION": {"lead-vocal": {"drive": 2.0, "mix": 20.0}, "bass-guitar": {"drive": 6.0},
                       "piano": {"drive": 3.0}},
        "AIR": {"lead-vocal": {"mid_air": 10.0, "high_air": 20.0}, "acoustic-guitar": {"high_air": 20.0}},
        "VOCAL_REVERB": {"lead": {"decay": 1.8, "predelay": 30.0, "send_db": -13.0}, "bgv": {"decay": 2.8}},  # S6: roomy
        "LEAD_DELAY": {"send_db": -26.0, "time_ms": 333.0, "feedback": 0.3},              # S6: soft triplet-ish
        "LOW_END": {"target_db": 2.5},
        "eq": {
            "acoustic-guitar": [("bell", 250.0, -1.5, 1.0)],            # S6: leave the mid-lows to the voice
        },
    },
}
STYLE_NOTES: dict[str, str] = {
    "church-acoustic": "The owner's own mix and rules (2026-11-24/25): BGVs close to the lead, the lead out front by "
                       "its frequencies, warm, natural, the band nearly as loud as the voices.",
    "church-rock": "Contemporary worship band: vocals on top and never buried, BGVs a few dB under, restrained "
                   "electrics, kick and bass as the floor, a longer room on the lead and a more audible delay.",
    "rock": "Louder, punchier band, mid-forward and drier: BGVs further under, more saturation on bass and drums, "
            "a short room on the lead.",
    "gospel-acoustic": "Choir and BGVs forward (about 1.5 dB under the lead), organ and keys driving, heavier lead "
                       "and bass compression, a bigger, darker hall on the voices, the organ not compressed.",
    "pop": "The lead most forward and tight, BGV doubles well under it, bright and airy, a short reverb and a "
           "slap delay on the lead.",
    "modern-worship": "The Bethel / Hillsong / Elevation sound: lead on top with a longer room and a dotted-eighth "
                      "delay, lush wide BGVs about 5 under it in a big hall, a big band bed (0.8 over the voices), "
                      "strong low end, airy, glued; balance measured on a professional mix.",
    "indie": "Intimate and dynamic: the vocal sits in the band, gentle compression, a roomier reverb, a soft longer "
             "delay, little EQ.",
}


# A style's own tone targets (a shape per role, no levels), next to this file. Used when the user hasn't picked a
# mix to learn from ("Learn from a mix..." wins). Modern worship: vocals benchmarked on Elevation, the piano on an
# Elevation piano playthrough, the rest from a professional mix (owner, 2026-11-27; make_style_targets.py).
TARGETS: dict[str, str] = {"modern-worship": "targets-modern-worship.json"}


def targets_file(style: str, given: str | None = None) -> str | None:
    """The targets file a run uses: the one the user named, else the style's own (if it is there), else none."""
    if given:
        return given
    name = TARGETS.get(style)
    if name:
        from pathlib import Path
        p = Path(__file__).with_name(name)
        if p.is_file():
            return str(p)
    return None


def names() -> list[str]:
    return list(STYLES)


def _merge(target: dict, changes: dict) -> None:
    for k, v in changes.items():
        if v is None:
            target.pop(k, None)
        elif isinstance(v, dict) and isinstance(target.get(k), dict):
            for k2, v2 in v.items():
                if v2 is None:
                    target[k].pop(k2, None)
                else:
                    target[k][k2] = v2
        else:
            target[k] = copy.deepcopy(v)


def reset() -> None:
    """Back to church acoustic (the dicts keep their identity)."""
    global current
    for name in _PARTS:
        d = getattr(mp, name)
        d.clear()
        d.update(copy.deepcopy(_BASE[name]))
    current = DEFAULT


def apply(style: str) -> None:
    """Sets mixprofile's rules to the style (from church acoustic)."""
    global current
    if style not in STYLES:
        raise ValueError(f"no style {style!r}: {', '.join(STYLES)}")
    reset()
    for part, changes in STYLES[style].items():
        if part == "eq":
            continue
        _merge(getattr(mp, part), changes)
    # The saturation caps by role override every style (plan §4: bass 8 dB, kick 5, lead 3 dB / 40 %...).
    import saturation
    saturation.cap_table(mp.SATURATION)
    current = style


def eq_moves(role: str, style: str | None = None):
    """The style's extra EQ bands for a role, as engine Moves."""
    from engine import Move
    bands = STYLES[style or current].get("eq", {}).get(role, [])
    return [Move(shape, hz, gain, q, why=f"{style or current} style", priority=40) for shape, hz, gain, q in bands]


def add_eq(plans: list, style: str | None = None) -> None:
    """Adds the style's EQ bands to each planned track (keeping EQ Eight's
    eight bands: engine.fit_bands decides which stay)."""
    from engine import enforce_kings, fit_bands
    for p in plans:
        if p.kind != "track" or p.skipped or not p.role:
            continue
        extra = eq_moves(p.role, style)
        if extra:
            p.moves = fit_bands(p.moves + extra, p.notes)
    enforce_kings(plans)  # the home bands win over a style's bands too (owner, 2026-11-27)
