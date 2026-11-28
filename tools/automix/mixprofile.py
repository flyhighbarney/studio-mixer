"""The owner's rule foundation as plain data and plain Python (no numpy),
shared by the simulator (mixrules.py, simulate.py) and the live co-pilot
(copilot.py), so the numbers live in one place.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

VOCAL_ROLES = ("lead-vocal", "bgv", "choir", "vocal", "second-lead")
# A second lead (owner, 2026-11-27): when two or more tracks are labelled Lead vocal, the runner keeps the louder as THE
# lead and the others as second leads: centred like the lead and just under it, so the harmonies overlap. A runner
# role only (the desk's label stays Lead vocal).
SECOND_LEAD = "second-lead"

# Inputs that are not instruments (owner, 2026-11-27, rule O10): AUX and presentation audio (ProPresenter and the
# like) stay at their default 0 dB. No bot moves them, rides them, cuts or boosts them, and they are in no bus, no
# place and no rack table. The same strings as roles.cpp.
HANDS_OFF_ROLES = ("aux", "presentation")


def hands_off(role: str) -> bool:
    return role in HANDS_OFF_ROLES

# Loudness against the lead (LU). Instruments are 2 under the backing vocals.
HIERARCHY = {
    "lead-vocal": 0.0, "speech": 0.0,
    "bgv": -6.0, "choir": -6.0,
    "kick": -8.0, "cajon": -8.0, "snare": -8.0, "bass-guitar": -8.0,
    "piano": -9.5, "keys": -10.5, "organ": -10.5, "playback": -9.5, "sax": -10.0,
    "acoustic-guitar": -11.0, "electric-guitar": -11.5,
    "tom": -12.0, "overheads": -14.0, "hihat": -15.0,
}
MUSIC_ROLES = ("kick", "cajon", "snare", "bass-guitar", "piano", "keys", "organ", "playback", "sax",
               "acoustic-guitar", "electric-guitar", "tom", "overheads", "hihat")

# Each group against the lead (LU): the backing vocals together, the band
# together. Both 2 under (owner, 2026-11-25: the lead 3 dB lower than the
# first 5): the BGVs stand with the band, the lead still on top.
GROUP_LEVELS = {"bgv": -3.0, "music": -2.0}

# The live stream's master: loud, its limiter's ceiling at -3 dBFS.
STREAM = {"lufs": -14.0, "ceiling_db": -3.0}

# ---------------------------------------------------------------- buses (like DCAs)
# The owner, 2026-11-25: compare groups, not each track with the lead.
# Every track belongs to one bus; the bus levels are what the rules set.

BUSES = {
    "lead": ("lead-vocal", "speech", "second-lead"),
    "bgv": ("bgv", "choir"),
    "drums": ("kick", "snare", "cajon", "tom", "overheads", "hihat"),
    "bass": ("bass-guitar",),
    "guitars": ("acoustic-guitar", "electric-guitar"),   # not the bass
    "keyboard": ("piano", "organ"),
    "keys": ("keys",),                                   # synths and pads
    "other": ("sax", "playback"),
}
VOCAL_BUSES = ("lead", "bgv")
INSTRUMENT_BUSES = ("drums", "bass", "guitars", "keyboard", "keys", "other")
LEVELS = {
    # Levels the buses REACH (measured loudness), not fader positions.
    # Church, not a record (owner's own stems mix, 2026-11-25): the backing
    # vocals almost as loud as the lead, so the harmonies are present and the
    # people singing are heard; the lead stands out by its own frequencies,
    # not by level. Measured in the real plugin (each track soloed through the
    # owner's chain, four windows): the BGV bus 0.8 LU under the lead; then
    # lower after listening (owner: "too loud"); then the owner's rule over
    # the BGV guide's 6-10 dB: with only 2-3 backing vocals they must not
    # merge into the background, so the BGV bus ended 4 dB under the lead;
    # then 1.5 dB higher after listening (owner): 2.5 dB under the lead
    # (-1.5 here, the lead's +1 lift below makes it -2.5).
    "bgv_vs_lead": -1.5,
    # A second lead sits under the main lead, centred (owner, 2026-11-27: just under; 2026-11-28: 4 dB under).
    "second_lead_under_lead": 4.0,
    # The band nearly as loud as the voices ("the mix needed to be louder"):
    # the vocal bus 1.0 LU over the instrument bus in the owner's mix.
    "vocals_over_instruments": 1.0,
    # The lead a little higher than everything after the buses are set
    # (owner, 2026-11-25: "the lead vocal should be 1 dB higher overall").
    "lead_lift_db": 1.0,
    "drums_bass_over_others": 2.5,    # the drum bus and the bass over each other instrument bus (2-3)
    # The other instrument buses (guitars, keyboard, keys, other) against each other, LU: empty = level with each
    # other. A style may lift some (modern worship: the keyboard and keys 3.5 over the guitars); together they keep
    # their total, so the band against the voices doesn't move.
    "bus_over": {},
}
# Nothing under 100 Hz except the low end (owner, 2026-11-25): every track but
# the drums (all percussion, the cajon too) and the bass guitar gets a 48
# dB/octave low cut at 100 Hz, so its output has almost no sound from 20 to 100 Hz.
# Owner, 2026-11-27: "cut off the frequencies that are not needed, especially below 100, except for bass and kick"
# (a full kit: the overheads had no low cut at all, a tom cut at 89 Hz). Only the kick, the cajon (the kick of an
# acoustic set) and the bass keep their lows; every other drum part gets the floor too.
LOW_FLOOR = {"hz": 100.0, "shape": "low-cut-48", "exempt": ("kick", "cajon", "bass-guitar"),
             # Higher floors where the part's own sound starts higher: a hi-hat mic in a full kit is mostly kick and
             # snare under 350 Hz (rig 2026-11-27: +26 dB of bleed under 250 Hz with a learned 283 Hz 12 dB/oct cut).
             # Toms keep their body (owner 2026-11-28, "toms sound cheap": a floor tom's note is 80-120 Hz).
             "per_role": {"hihat": 350.0, "tom": 60.0}}

# Resonances (owner, 2026-11-27: "cut off the very high resonant frequencies of each track... vocals sound very bad on
# 1K, 1K plus and minus 100... cut all those annoying and unnecessary frequencies 3 to 6 dB", for headroom and space).
# Each role's known ringing zones (common mixing practice). In each zone the most prominent band (over its smoothed
# neighbours, engine.Spectrum.prominence) is cut when it sticks out at least `min_prom` dB: by its prominence plus
# 1 dB, never less than 3 dB nor more than 6 dB, narrow (Q 4). `always`: the owner's own zone, cut at least 3 dB
# whenever the part has sound there. A king's home band (FREQUENCY_KINGS) is never in its own zones.
RESONANCE = {"min_prom": 2.0, "min_db": 3.0, "max_db": 6.0, "q": 4.0, "max_cuts": 3, "vocal_max_cuts": 2,
             "search_hz": (100.0, 10000.0), "skip_roles": ()}
# The search (owner, 2026-11-28: "cut out their top three ringing resonant frequencies... the same for every
# instrument"): the whole usable range is searched for the most prominent narrow peaks, the zones below only name them.
# Never in what makes the part itself: these bands are protected (and a king's home band, FREQUENCY_KINGS).
RING_PROTECTED = {"kick": [(40.0, 90.0)], "cajon": [(50.0, 110.0)], "bass-guitar": [(40.0, 130.0)],
                  # The snare's body AND fat (owner, 2026-11-28: "the snare sounds thin": a -6 dB ring cut at 445 Hz took
                  # 10 dB out of its 250-500 Hz while the boosts lifted its top): its box is the rulebook's gentle cut.
                  "tom": [(60.0, 130.0)], "snare": [(150.0, 450.0)],
                  "lead-vocal": [(2500.0, 4000.0)], "second-lead": [(2500.0, 4000.0)]}
RING_SEARCH_LO = {"hihat": 350.0, "overheads": 150.0}
RING_MAX_DB = {"snare": 3.0}   # a part whose rings are part of its sound: its ring cuts no deeper than this
# Vocals (2026-11-28): a voice rings at different frequencies on different notes, so a fixed cut at one note's ring
# scoops every other note. The rings that move are the desk's Resonance effect's (it turns a peak down only while it
# rings); the fixed cuts keep only the owner's honk and at most one ring that never moves (the mic, the room).
VOCAL_RESONANCE = {"depth": 4.0, "sensitivity": 50.0, "smoothness": 0.5, "attack": 5.0, "release": 80.0,
                   "low": 250.0, "high": 8000.0, "mix": 100.0, "delta": 0.0}
VOCAL_RESONANCE_ROLES = ("lead-vocal", "second-lead", "bgv", "choir", "speech")
_HONK = (900.0, 1100.0, True, "nasal honk around 1 kHz (owner)")
_MUD = (200.0, 350.0, False, "mud")
_BOX = (400.0, 700.0, False, "box")
_VOICE_ZONES = [_MUD, _BOX, _HONK, (2500.0, 4000.0, False, "harsh edge")]
RESONANCE_ZONES = {
    # The leads keep their 2.5-4 kHz: it is where the lead stands out (L2, the benchmark's presence).
    "lead-vocal": [_MUD, _BOX, _HONK], "second-lead": [_MUD, _BOX, _HONK], "bgv": _VOICE_ZONES, "choir": _VOICE_ZONES,
    "speech": [_MUD, _BOX, _HONK],
    "acoustic-guitar": [_MUD, _BOX, (2000.0, 3500.0, False, "pick harshness")],
    "electric-guitar": [_MUD, _BOX, (2500.0, 4500.0, False, "fizz")],
    "piano": [_MUD, (400.0, 650.0, False, "box"), (2000.0, 4000.0, False, "hard attack")],   # 1 kHz is its home
    "keys": [_MUD, _BOX, (2000.0, 4000.0, False, "harsh edge")],
    "organ": [_MUD, _BOX, (2000.0, 4000.0, False, "harsh edge")],
    "bass-guitar": [(250.0, 400.0, False, "mud"), (700.0, 1100.0, False, "clank")],
    "kick": [(300.0, 600.0, False, "cardboard box")],
    "snare": [(400.0, 900.0, False, "boxy ring")],
    "tom": [(400.0, 900.0, False, "boxy ring")],
    "overheads": [(300.0, 600.0, False, "box"), (2000.0, 5000.0, False, "harsh clang")],
    "hihat": [(2000.0, 5000.0, False, "harsh clang")],
}

# Every part has its home band, where it is the king (owner, 2026-11-27: "if piano can be warm if we boost on 1K, then
# everything else, especially guitar and vocals, is cut for the 1K. So piano is the only king in 1K", for space and
# headroom). When the king's role is on the desk: the king is never cut in its band and gets a gentle lift there; the
# parts it shares the band with are never boosted there and get a gentle dip. One entry per king; the piano is the
# owner's; more kings are added as the owner names them.
FREQUENCY_KINGS = [
    {"role": "piano", "hz": 1000.0, "band": (700.0, 1400.0), "q": 1.0, "king_db": 1.5, "dip_db": -2.0,
     "others": ("acoustic-guitar", "electric-guitar", "lead-vocal", "second-lead", "bgv", "choir"),
     "why": "the piano is the king at 1 kHz (owner)"},
]

# The low end (owner, 2026-11-25): the kick (any low percussion: kick, cajon)
# and the bass guitar always give the mix a good amount of 50-100 Hz. The
# mix's 50-100 Hz level, against its 100 Hz-10 kHz level (both from the
# Analyzer's 1/6-octave bands, power-averaged), must reach target_db; if it
# doesn't, those tracks get a boost at boost_hz up to max_boost_db, then more
# level up to max_level_db. target_db: the owner's own mix made by ear
# (learned master shape, 50-100 Hz = about +3 dB over 100 Hz-10 kHz).
# At most 2 dB of level: a recording that lacks the low end (a bass with no
# 60-80 Hz) must not push the band over the voices; the band is then levelled
# against the vocals again (simulate.auto_mix).
LOW_END = {"band": (50.0, 100.0), "carriers": ("kick", "cajon", "bass-guitar"), "target_db": 3.0,
           "boost_hz": 70.0, "boost_q": 0.9, "max_boost_db": 6.0, "max_level_db": 2.0}

# Perceived level (owner, 2026-11-25): every level comparison uses each part's
# own range, not the whole spectrum ("at the same loudness the guitar sounds
# louder than the piano"). A track's level is its power in these bands
# (unweighted, quiet blocks left out); a bus's level is the power sum of its
# tracks, each in its own bands. Guitars and piano are the owner's numbers; the
# rest are the ranges EQ guides give for where each part is heard (vocal
# clarity/presence 1.5-5 kHz, kick bottom 80-100 Hz, snare body 120-250 Hz and
# crack 2-5 kHz, cymbals 3-12 kHz; Owsinski's "magic frequencies", the Guitar
# Center and Sonicbids EQ cheat sheets). The cajon is this port mic's thump
# (63-80 Hz, no slap above 2 kHz). Nothing under 100 Hz for non-drums (the floor).
# Buses that sit at a fixed step from another, in heard levels (own bands,
# hearing-weighted, calibrated on the owner's mix; simulate.perceived_level +
# band_calibration). None by default: guitar under piano was not a rule (owner,
# 2026-11-25: balance them by how the whole mix sounds; a learned mix's levels
# carry it). A rulebook can still set {"guitars": {"vs": "keyboard", "db": -4}}.
BUS_OFFSETS: dict = {}

PERCEIVED_BANDS = {
    "lead-vocal": [(1000.0, 5000.0)], "bgv": [(1000.0, 5000.0)], "choir": [(1000.0, 5000.0)],
    "speech": [(1000.0, 5000.0)], "vocal": [(1000.0, 5000.0)],
    "acoustic-guitar": [(4000.0, 20000.0)], "electric-guitar": [(4000.0, 20000.0)],   # owner
    "piano": [(300.0, 3000.0)], "organ": [(300.0, 3000.0)],                          # owner (piano)
    "keys": [(200.0, 2000.0)],                    # pads and synths: their body
    "bass-guitar": [(100.0, 400.0)],              # growl and bite (above the floor)
    "kick": [(50.0, 100.0)], "cajon": [(50.0, 120.0)],
    "snare": [(150.0, 250.0), (2000.0, 5000.0)], "tom": [(80.0, 300.0)],
    "overheads": [(3000.0, 12000.0)], "hihat": [(5000.0, 12000.0)],
    "sax": [(500.0, 3000.0)], "playback": [(100.0, 10000.0)],
}

# Vocal dynamics (owner, 2026-11-25): the backing vocals keep a consistent
# loudness, their loud moments at most 1.5 dB over their typical level while
# singing; the lead may rise up to 3 dB (4 is too much). mixrules.cap_loud.
VOCAL_MAX_OVER_DB = {"bgv": 1.5, "choir": 1.5, "lead-vocal": 3.0, "speech": 3.0}

# The backing vocals as one group, darker, wider and a little further back
# than the lead (the owner: follow Meshplugins' "How to Mix Background Vocals"
# guide, except its level). On every BGV: high-pass 150-200 Hz, a wide -2 dB
# at 3-4 kHz (where the lead's consonants live), a shelf -2 to -4 dB above
# 8-10 kHz; on the group: compression 3-4 dB at 3:1 (attack 20 ms, release
# 100-150 ms), a de-esser taking 2-3 dB, and a 2 dB duck at 1-4 kHz while
# the lead sings (attack 5-10 ms, release 150-250 ms).
BGV_GROUP = {
    "eq": [("low-cut-12", 175.0, 0.0, 0.71), ("bell", 3500.0, -2.0, 0.7), ("high-shelf", 9000.0, -3.0, 0.71)],
    "comp": {"gr_db": 3.5, "ratio": 3.0, "attack_ms": 20.0, "release_ms": 125.0},
    "deess": {"band": (5000.0, 9000.0), "max_db": 3.0},
    "duck": {"db": 2.0, "band": (1000.0, 4000.0), "attack_ms": 8.0, "release_ms": 200.0},
}

# A faint delay on the lead (owner, 2026-11-25: "barely audible is fine; it
# fills it out and gives the lead its own character"): the owner's Return B,
# a 250 ms delay with 40% feedback, band-limited 695 Hz-1.9 kHz and darker
# above 3.4 kHz, fed 30 dB down.
LEAD_DELAY = {"send_db": -30.0, "time_ms": 250.0, "feedback": 0.4, "low_cut": 695.0, "high_cut": 1878.0,
              "shelf_hz": 3444.0, "shelf_db": -15.0}

# Inside the drum bus: the kick, snare and cajon carry it; toms and cymbals under.
DRUM_PARTS = {"kick": 0.0, "snare": 0.0, "cajon": 0.0, "tom": -4.0, "overheads": -6.0, "hihat": -7.0}

# ---------------------------------------------------------------- the chain

# Each track's rack, in this order and never more (owner, 2026-11-26): a gain
# or gate, the subtractive EQ (cuts only), a compressor for the dynamics, the
# additive EQ (boosts only), saturation, air. A slot is used only where the
# part needs it. Instruments keep their own reverb after the chain; vocals
# have none on the track: they go to the shared reverb buses (VOCAL_REVERB).
# Slot 1 is "gain/gate": a drum mic may need both (a quiet input and bleed).
CHAIN_ORDER = ("gain", "gate", "eq_cut", "resonance", "compressor", "eq_boost", "saturation", "air")

# Gate on the drum mics that pick up the rest of the kit; the others get a Gain
# only when the input is far from a good level (peak about -12 dBFS) before
# the compressor and saturation. Threshold from the measured peak.
GATE_ROLES = {"kick": {"below_peak_db": 24.0, "floor_db": -30.0, "hold_ms": 60.0, "release_ms": 120.0},
              "snare": {"below_peak_db": 24.0, "floor_db": -25.0, "hold_ms": 50.0, "release_ms": 150.0},
              "tom": {"below_peak_db": 22.0, "floor_db": -40.0, "hold_ms": 80.0, "release_ms": 250.0}}
# Gain staging (2026-11-26): a real level change, now that the co-pilot hears the rack's output. A quiet
# input is brought toward target_lufs (the drums less: they are peaky), never past peak_ceiling_db (-3: a
# track's peaks may pass -6 in float; the headroom that matters is the mix bus, buildmix.py); less than
# min_db is left alone.
# The input's loudness comes from the Analyzer's long spectrum (every moment the track played), K-weighted;
# it reads about 3.7 dB under BS.1770 loudness on the busiest minute (measured on the Sunday stems,
# spread +-3 dB). Owner, 2026-11-27: gain staging comes first for EVERY track ("everything to a zero
# level, then mix from there"), so every input more than 1 dB off gets its Gain (docs/MIXING_RULES.md, rule G1).
GAIN_STAGE = {"target_lufs": -20.0, "drum_target_lufs": -22.0, "peak_ceiling_db": -3.0, "most_db": 24.0,
              "min_db": 1.0, "long_offset_db": 3.7, "loud_share": 0.25, "loud_least_s": 8.0,
              "loud_keep_h": 6.0, "rack_over_db": 1.0, "match_s": 10.0,
              # Parts that only play in bursts (toms) are gain staged by their HITS: the peak to burst_peak_db, never more
              # than burst_most_db up (2026-11-28 rig: by loudness a tom mic hears mostly bleed, -50 LUFS, and got +21.6 dB,
              # so its fills came in so hot the owner pulled the toms 11-14 dB down by hand).
              "burst_roles": ("tom",), "burst_peak_db": -12.0, "burst_most_db": 6.0}
# Live gain staging (owner, 2026-11-27: "think in live song mixing perspective"): an engineer sets the gain
# on the loudest part (the chorus at soundcheck) so the loud part sits at the zero level with headroom, and
# the quiet parts just come out quieter. So the loudness is the loudest quarter (loud_share) of the 400 ms
# readings while the part plays (livechain.loud_loudness), once it has played loud_least_s; the long
# spectrum (an average, intro included) is only the fallback. Each run keeps every track's loudest part
# heard (automix.loud_memory, for loud_keep_h hours: one service), and a later listen that only heard a
# quieter part (a verse, the intro) uses that, so a Gain never goes up for a quiet section (2026-11-27:
# an Autopilot rerun on the Easter loop's quiet part gave the vocals +6 to +8 dB).
# Then the racks are level-matched (automix.level_match, livechain.rack_excess_db): a rack that makes its part
# more than rack_over_db louder than its Gain asked has its compressor output (else its Gain) turned down by
# the difference, measured over match_s seconds, like an engineer A/B-ing the compressor at equal loudness.

# Compressors by role: dB under the measured peak for the threshold, ratio,
# attack and release (ms), and the character (Clean, VCA bus, FET, Opto,
# Vari-mu). Vocals use livechain.compressor_params (the owner's rules).
COMPRESSOR = {
    "bass-guitar": {"below": 5.0, "ratio": 3.0, "attack": 10.0, "release": 100.0, "character": "FET"},
    "kick": {"below": 6.0, "ratio": 4.0, "attack": 20.0, "release": 80.0, "character": "FET"},
    "cajon": {"below": 6.0, "ratio": 3.0, "attack": 20.0, "release": 90.0, "character": "FET"},
    "snare": {"below": 6.0, "ratio": 4.0, "attack": 15.0, "release": 90.0, "character": "FET"},
    "acoustic-guitar": {"below": 6.0, "ratio": 2.5, "attack": 15.0, "release": 150.0, "character": "VCA bus"},
    "electric-guitar": {"below": 6.0, "ratio": 2.5, "attack": 15.0, "release": 150.0, "character": "VCA bus"},
    "piano": {"below": 6.0, "ratio": 2.0, "attack": 20.0, "release": 200.0, "character": "VCA bus"},
    "keys": {"below": 6.0, "ratio": 2.0, "attack": 20.0, "release": 200.0, "character": "VCA bus"},
    "organ": {"below": 6.0, "ratio": 2.0, "attack": 30.0, "release": 250.0, "character": "VCA bus"},
}
VOCAL_CHARACTER = {"lead-vocal": "Opto", "speech": "Opto", "bgv": "VCA bus", "choir": "VCA bus"}
# The vocal compressor (livechain.compressor_params): ratio, attack (ms) for a
# part that may rise (the lead) and a steady one (BGVs), release (ms).
VOCAL_COMP = {"ratio": 3.0, "rise_attack": 2.0, "steady_attack": 20.0, "release": 125.0}
CHARACTERS = {"Clean": 0, "VCA bus": 1, "FET": 2, "Opto": 3, "Vari-mu": 4}

# Saturation where it helps: the bass heard on small speakers (translation),
# a little warmth on the lead, the kick and a DI'd keyboard.
SATURATION = {"bass-guitar": {"drive": 8.0, "character": "Tape", "mix": 100.0},
              "kick": {"drive": 4.0, "character": "Tape", "mix": 100.0},
              "lead-vocal": {"drive": 3.0, "character": "Tube", "mix": 40.0},
              "keys": {"drive": 3.0, "character": "Tape", "mix": 60.0},
              "piano": {"drive": 2.0, "character": "Tape", "mix": 50.0}}

# Air: the vocals' clarity (the owner: resonance cuts plus air on top), BGVs
# less so they stay behind the lead, the acoustic guitar "just the sparkle".
# It replaces the old +3 dB air shelf in the EQ.
AIR = {"lead-vocal": {"mid_air": 20.0, "high_air": 35.0, "drive": 15.0},
       "speech": {"mid_air": 15.0, "high_air": 20.0, "drive": 10.0},
       "bgv": {"mid_air": 0.0, "high_air": 20.0, "drive": 10.0},
       "choir": {"mid_air": 0.0, "high_air": 20.0, "drive": 10.0},
       "acoustic-guitar": {"mid_air": 0.0, "high_air": 30.0, "drive": 15.0}}

# The shared vocal reverbs (owner, 2026-11-26): the lead goes to a room, the
# backing vocals to a hall, each a Return track with one Reverb. Returns are
# high-passed at 350 Hz and low-passed (the BGV guide: return HPF 300-400 Hz).
# Sends follow the guide's amounts (lead 10-15 %, BGVs 20-30 %).
VOCAL_REVERB = {
    "lead": {"name": "Lead Room", "type": "Room", "decay": 1.0, "predelay": 25.0, "lo_cut": 350.0, "hi_cut": 8000.0,
             "send_db": -14.0, "roles": ("lead-vocal", "speech", "second-lead")},
    "bgv": {"name": "BGV Hall", "type": "Hall", "decay": 2.2, "predelay": 30.0, "lo_cut": 350.0, "hi_cut": 7000.0,
            "send_db": -9.0, "roles": ("bgv", "choir")},
}
REVERB_TYPES = {"Custom": 0, "Room": 1, "Hall": 2, "Plate": 3, "Chamber": 4, "Drum": 5}

# The drums' space (owner, 2026-11-27: "the drums need to sound a little more spacious", and no reverb may clash with
# another part). One shared short Drum room on a Return: under 1 s, so its tail ends before the next beat and never
# smears the vocal halls; high-passed at 300 Hz so it adds no boom to the kick and bass, low-passed at 7 kHz so the
# cymbals don't wash over the vocals' air. The kick and the hi-hat stay dry (low end and sizzle), the snare and toms
# get the most, the overheads a little (they are already the kit's room).
DRUM_ROOM = {"name": "Drum Room", "type": "Drum", "decay": 0.9, "predelay": 10.0, "lo_cut": 300.0, "hi_cut": 7000.0,
             "send_db": {"snare": -11.0, "tom": -12.0, "cajon": -14.0, "overheads": -17.0}}

# An instrument's own reverb (a learned insert reverb) may never clash with the other parts (owner, 2026-11-27: a long
# reverb on the acoustic clashes with the instruments in the same frequencies): short, mostly dry, its low end and
# top always cut, and none at all on the low-end parts.
INSTRUMENT_REVERB_LIMITS = {"decay_max": 1.2, "dry_wet_max": 25.0, "lo_cut_min": 300.0, "hi_cut_max": 8000.0,
                            "never": ("kick", "bass-guitar", "hihat", "cajon")}


def drum_send_db(role: str) -> float | None:
    """The send of a drum part to the shared Drum room, or None (kick, hi-hat and every other part stay dry)."""
    return DRUM_ROOM["send_db"].get(role)


def vocal_bus_of(role: str) -> str | None:
    """'lead' or 'bgv' for a vocal role (its shared reverb), else None."""
    return next((k for k, v in VOCAL_REVERB.items() if role in v["roles"]), None)


def bus_of(role: str) -> str | None:
    for bus, roles in BUSES.items():
        if role in roles:
            return bus
    return None


def esum(levels) -> float:
    import math
    e = sum(10 ** (v / 10) for v in levels)
    return 10 * math.log10(e) if e > 0 else -120.0


def track_levels(roles: dict[str, str], leads: list[str], levels: dict | None = None) -> dict[str, float]:
    """Each track's level against one lead voice (LU), from the bus rules:
    the BGV bus 2 under the lead; the vocal bus (lead + BGVs) 4 over the
    instrument bus; inside it the drum bus and the bass 2.5 over each other
    bus, the others level with each other (so a guitar panned right and keys
    panned left sound the same); inside a bus, its tracks level with each
    other (the drums by DRUM_PARTS)."""
    import math
    lv = {**LEVELS, **(levels or {})}
    role = {n: ("lead-vocal" if n in leads else r) for n, r in roles.items()}
    members: dict[str, list[str]] = {}
    for n, r in role.items():
        b = bus_of(r)
        if b:
            members.setdefault(b, []).append(n)
    out: dict[str, float] = {}
    for n in members.get("lead", []):
        # A second lead just under the main lead; the lead (and a speaker) the reference.
        out[n] = -lv.get("second_lead_under_lead", 4.0) if role[n] == SECOND_LEAD else 0.0
    if members.get("bgv"):
        each = lv["bgv_vs_lead"] - 10 * math.log10(len(members["bgv"]))
        for n in members["bgv"]:
            out[n] = each
    vocal_bus = esum([out[n] for b in VOCAL_BUSES for n in members.get(b, [])]) if any(
        members.get(b) for b in VOCAL_BUSES) else 0.0
    present = [b for b in INSTRUMENT_BUSES if members.get(b)]
    if present:
        total = vocal_bus - lv["vocals_over_instruments"]
        hi = [b for b in present if b in ("drums", "bass")]
        lo = [b for b in present if b not in ("drums", "bass")]
        top = total - 10 * math.log10(len(hi) + len(lo) * 10 ** (-lv["drums_bass_over_others"] / 10)) if hi else \
            total - 10 * math.log10(len(lo))
        # The other buses' own offsets, normalised so together they keep the same total.
        over = {b: float((lv.get("bus_over") or {}).get(b, 0.0)) for b in lo}
        if lo and any(over.values()):
            mean = 10 * math.log10(sum(10 ** (v / 10) for v in over.values()) / len(lo))
            over = {b: v - mean for b, v in over.items()}
        for b in present:
            bus_level = top if (b in hi or not hi) else top - lv["drums_bass_over_others"]
            bus_level += over.get(b, 0.0)
            names = members[b]
            parts = {n: (DRUM_PARTS.get(role[n], 0.0) if b == "drums" else 0.0) for n in names}
            norm = 10 * math.log10(sum(10 ** (v / 10) for v in parts.values()))
            for n in names:
                out[n] = bus_level + parts[n] - norm
    # The lead a little over everything (lead_lift_db, owner): the lead is the
    # reference and never moves, so everyone else sits that much lower.
    lift = lv.get("lead_lift_db", 0.0)
    if lift:
        for n in out:
            if n not in members.get("lead", []):
                out[n] -= lift
    return out


def bus_levels(track_lu: dict[str, float], roles: dict[str, str], leads: list[str]) -> dict[str, float]:
    """Each bus's level (and the vocal and instrument buses) from track levels."""
    role = {n: ("lead-vocal" if n in leads else r) for n, r in roles.items()}
    out: dict[str, float] = {}
    for b in BUSES:
        lv = [track_lu[n] for n, r in role.items() if bus_of(r) == b and n in track_lu]
        if lv:
            out[b] = esum(lv)
    for name, group in (("vocals", VOCAL_BUSES), ("instruments", INSTRUMENT_BUSES)):
        lv = [out[b] for b in group if b in out]
        if lv:
            out[name] = esum(lv)
    return out

# ---------------------------------------------------------------- panning

def decide_pans(roles: dict[str, str], leads: list[str], stereo: set[str] | None = None) -> dict[str, float]:
    """Leads, kick, bass, snare, cajon in the centre. A stereo track (keys
    on two inputs) stays centred: its left stays left, its right stays right.
    Mono guitars and keys share the sides: one guitar right and the keys left;
    two guitars left and right with the keys a little to one side. With few
    instruments (3 or fewer) nothing goes past 50%, so the band stays
    together; the backing vocals spread wider for the stereo picture."""
    stereo = stereo or set()
    pans: dict[str, float] = {}
    music = [n for n, r in roles.items() if r in MUSIC_ROLES]
    w = 0.5 if len(music) <= 3 else 0.6  # sparse band: half way at most
    # The acoustic always on the left of the electric (2026-11-27: a full band with both, each its own side).
    gorder = {"acoustic-guitar": 0, "electric-guitar": 1}
    guitars = sorted((n for n, r in roles.items() if r in gorder and n not in stereo), key=lambda n: (gorder[roles[n]], n))
    keys = [n for n, r in roles.items() if r in ("piano", "keys", "organ") and n not in stereo]
    if len(guitars) == 1 and keys:
        pans[guitars[0]] = w
        for i, k in enumerate(keys):
            pans[k] = -w if i == 0 else -w * 0.6
    else:
        sides = [-w, w, -w * 0.6, w * 0.6]
        for i, g in enumerate(guitars):
            pans[g] = sides[i % len(sides)]
        for i, k in enumerate(keys):
            pans[k] = ([-0.3, 0.3] if len(guitars) >= 2 else [-w, w])[i % 2]
    # Every voice its own place, so none clashes (owner's mix, 2026-11-25: the
    # backing vocals hard left and right, then 60%).
    bgvs = [n for n, r in roles.items() if r in ("bgv", "choir") and n not in leads]
    for i, n in enumerate(bgvs):
        # Balanced pairs, never past 50% (owner, 2026-11-27: the backing vocals stay near the lead, not at the
        # extremes, so the harmonies blend); each its own place.
        pans[n] = BGV_PANS[i % len(BGV_PANS)]
    pans.update(kit_pans(roles, stereo))
    for n, r in roles.items():
        if n in stereo or n in leads or r in ("lead-vocal", SECOND_LEAD, "speech", "kick", "cajon", "bass-guitar", "snare"):
            pans[n] = 0.0
        pans.setdefault(n, 0.0)
    return pans


# The kit as the drummer sits (2026-11-27: the hi-hat, toms and overheads each their own place, so the kit is wide and
# every part is heard): kick, snare and the bass in the centre; the toms across from high (left) to floor (right), in
# their name order (TOM 1, TOM 2, ... high to low). The owner (same day): the hi-hat and the overhead at the extremes,
# the hi-hat hard left and one overhead hard right; two overheads hard left and right.
TOM_PANS = {1: [0.3], 2: [-0.2, 0.45], 3: [-0.3, 0.1, 0.5], 4: [-0.4, -0.1, 0.25, 0.55]}
HIHAT_PAN = -1.0
OVERHEAD_PAN = 1.0
BGV_PANS = [-0.5, 0.5, -0.35, 0.35, -0.45, 0.45]


def kit_pans(roles: dict[str, str], stereo: set[str] | None = None) -> dict[str, float]:
    """The drum parts' pans (see TOM_PANS). A stereo track stays centred (its own left and right)."""
    stereo = stereo or set()
    pans: dict[str, float] = {}
    for n, r in roles.items():
        if r == "hihat" and n not in stereo:
            pans[n] = HIHAT_PAN
    toms = sorted((n for n, r in roles.items() if r == "tom" and n not in stereo), key=_natural)
    spread = TOM_PANS.get(len(toms)) or [round(-0.4 + 0.95 * i / max(1, len(toms) - 1), 2) for i in range(len(toms))]
    pans.update(zip(toms, spread))
    ohs = sorted((n for n, r in roles.items() if r == "overheads" and n not in stereo), key=_natural)
    if len(ohs) == 1:
        pans[ohs[0]] = OVERHEAD_PAN
    else:
        for i, n in enumerate(ohs):
            pans[n] = -OVERHEAD_PAN if i % 2 == 0 else OVERHEAD_PAN
    return pans


def _natural(name: str) -> tuple:
    """'TOM 2' before 'TOM 10': names in their number order."""
    import re
    return tuple(int(p) if p.isdigit() else p.lower() for p in re.split(r"(\d+)", name))


def limit_instrument_reverb(role: str, rv: dict | None) -> dict | None:
    """An instrument's own reverb kept inside INSTRUMENT_REVERB_LIMITS; None: no reverb on this part."""
    lim = INSTRUMENT_REVERB_LIMITS
    if not rv or role in lim["never"]:
        return None
    out = dict(rv)
    out["decay"] = min(float(rv.get("decay", 1.2)), lim["decay_max"])
    out["dry_wet"] = min(float(rv.get("dry_wet", 20.0)), lim["dry_wet_max"])
    out["lo_cut"] = max(float(rv.get("lo_cut") or 0.0), lim["lo_cut_min"])
    out["hi_cut"] = min(float(rv.get("hi_cut") or lim["hi_cut_max"]), lim["hi_cut_max"])
    return out
