"""Tests for Auto EQ's rules, on made-up spectra (no OBS needed).

  python -m unittest tools/automix/test_engine.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import json
import math
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from engine import EQ_BANDS, Spectrum, make_plans  # noqa: E402

RULES_FILE = json.loads((HERE / "rules.json").read_text(encoding="utf-8"))
# The sheet rules on their own; the owner's 100 Hz floor is tested in FloorTests.
RULES = {**RULES_FILE, "low_floor": {"hz": 0}}
CENTRES = [1000.0 * 2 ** (k / 6) for k in range(-32, 26)]  # the Analyzer's bands


def shape(start_hz: float, bumps: dict[float, float] | None = None, top_hz: float = 6000,
          level: float = -30.0) -> list[float]:
    """A source: 24 dB/octave below start_hz, flat to top_hz, then -4 dB/octave,
    plus bumps {hz: dB} 1/6 octave wide."""
    out = []
    for f in CENTRES:
        v = level
        if f < start_hz:
            v -= 24 * math.log2(start_hz / f)
        if f > top_hz:
            v -= 4 * math.log2(f / top_hz)
        for hz, db in (bumps or {}).items():
            v += db * math.exp(-0.5 * (math.log2(f / hz) / (1 / 6)) ** 2)
        out.append(max(v, -120.0))
    return out


def desk_and_analysis(tracks: list[tuple[str, str, list[float] | None]], returns: list[tuple[str, str]] = (),
                      seconds: float = 30.0):
    desk = {"tracks": [], "returns": []}
    analysis = {"bands": [{"hz": c} for c in CENTRES], "tracks": []}
    for i, (name, role, spec) in enumerate(tracks):
        tid = f"t{i}"
        desk["tracks"].append({"id": tid, "name": name, "role": role, "devices": []})
        analysis["tracks"].append({"id": tid, "name": name, "role": role, "active": True,
                                   "long_seconds": seconds if spec else 0,
                                   "long": [{"db": v} for v in (spec or [-120.0] * len(CENTRES))]})
    for i, (name, role) in enumerate(returns):
        desk["returns"].append({"id": f"r{i}", "name": name, "role": role, "devices": []})
    return desk, analysis


def plan_for(plans, name):
    return next(p for p in plans if p.name == name)


def near(hz: float, target: float, octaves: float = 1 / 6) -> bool:
    return abs(math.log2(hz / target)) <= octaves + 1e-9


class EngineTests(unittest.TestCase):
    def test_spectrum_flat_has_no_prominence(self):
        s = Spectrum(CENTRES, [-30.0] * len(CENTRES))
        self.assertTrue(all(abs(s.prominence(i)) < 1e-9 for i in range(len(CENTRES))))

    def test_male_vocal_resonance_is_cut_gently(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {500: 5}))])
        p = plan_for(make_plans(desk, an, RULES), "Lead")
        self.assertIn("voice: male", p.notes)
        hpf = p.moves[0]
        self.assertTrue(hpf.shape.startswith("low-cut"))
        self.assertTrue(120 <= hpf.hz <= 150, hpf.hz)
        cuts = [m for m in p.moves if m.shape == "bell" and m.gain < 0]
        # A +4 dB box ring at 500 Hz is cut (T14, owner 2026-11-27: 3-6 dB), but a voice's warm body never more
        # than 4 dB (the older "be gentle" principle).
        self.assertTrue(any(near(m.hz, 500) and -4.0 <= m.gain <= -1 for m in cuts), cuts)
        self.assertTrue(any(m.shape == "high-shelf" and m.hz == 8000 and m.gain > 0 for m in p.moves))

    def test_clean_vocal_gets_no_cuts(self):
        """No cut but the owner's own (2026-11-27, T14): the nasal honk at 900 Hz-1.1 kHz, always 3 dB on a voice."""
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110))])
        p = plan_for(make_plans(desk, an, RULES), "Lead")
        cuts = [m for m in p.moves if m.shape == "bell" and m.gain < 0]
        self.assertFalse([m for m in cuts if not (900 <= m.hz <= 1100)], p.moves)
        self.assertEqual([m.gain for m in cuts], [-3.0])

    def test_female_vocal_high_pass(self):
        desk, an = desk_and_analysis([("Sarah", "lead-vocal", shape(230))])
        p = plan_for(make_plans(desk, an, RULES), "Sarah")
        self.assertIn("voice: female", p.notes)
        self.assertTrue(175 <= p.moves[0].hz <= 200, p.moves[0].hz)

    def test_voice_set_by_hand_wins(self):
        desk, an = desk_and_analysis([("Sarah", "lead-vocal", shape(110))])
        p = plan_for(make_plans(desk, an, RULES, voices={"Sarah": "female"}), "Sarah")
        self.assertIn("voice: female", p.notes)

    def test_bgv_pocket_at_the_lead_sweet_spot(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {4000: 4})),
                                      ("BGV 1", "bgv", shape(200))])
        plans = make_plans(desk, an, RULES)
        lead, bgv = plan_for(plans, "Lead"), plan_for(plans, "BGV 1")
        self.assertTrue(any("sweet spot" in n for n in lead.notes), lead.notes)
        pocket = [m for m in bgv.moves if "pocket" in m.why]
        self.assertEqual(len(pocket), 1, bgv.moves)
        self.assertTrue(near(pocket[0].hz, 4000), pocket[0].hz)
        self.assertTrue(-4 <= pocket[0].gain <= -2, pocket[0].gain)

    def test_instruments_leave_the_vocal_warmth(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {630: 3})),
                                      ("Keys", "keys", shape(90)), ("EG", "electric-guitar", shape(150))])
        plans = make_plans(desk, an, RULES)
        for name in ("Keys", "EG"):
            warm = [m for m in plan_for(plans, name).moves if "warmth" in m.why]
            self.assertEqual(len(warm), 1, name)
            self.assertTrue(400 <= warm[0].hz <= 1000 and warm[0].gain <= -1.5)

    def test_kick_punch_and_bass_room_where_the_kick_is(self):
        # A kick tuned high (its thump at 125 Hz, like the Sunday recording). Owner 2026-11-28 ("the kick sounds like
        # a tom"): that 125 Hz bump is the tom-like tone and is cut; the punch goes on the kick's weight under 80 Hz.
        # The bass still makes room where the kick's thump is.
        desk, an = desk_and_analysis([("Kick", "kick", shape(45, {125: 8}, top_hz=3000)),
                                      ("Bass", "bass-guitar", shape(40, top_hz=2000))])
        plans = make_plans(desk, an, RULES)
        kick, bass = plan_for(plans, "Kick"), plan_for(plans, "Bass")
        punch = [m for m in kick.moves if "punch" in m.why]
        self.assertTrue(punch and punch[0].hz <= 80 and punch[0].gain > 0, kick.moves)
        tone = [m for m in kick.moves if "tom-like" in m.why]
        self.assertTrue(tone and near(tone[0].hz, 125) and tone[0].gain < 0, kick.moves)
        room = [m for m in bass.moves if "room for the kick" in m.why]
        self.assertTrue(room and near(room[0].hz, 125) and room[0].gain < 0, bass.moves)
        self.assertEqual(bass.moves[0].hz, 50)  # high-pass raised under the kick

    def test_master_tonal_balance_pulls_toward_the_target(self):
        from engine import Spectrum, plan_master, band_response_db
        master = RULES["mix"]["master"]
        # A dull mix: 6 dB too much at 250 Hz, the top falling 6 dB/octave from 2 kHz.
        lv = [(-30 + 6 * math.exp(-0.5 * (math.log2(f / 250) / 0.5) ** 2)
               - (6 * math.log2(f / 2000) if f > 2000 else 0)) for f in CENTRES]
        moves, err = plan_master(Spectrum(CENTRES, lv), master)
        gain_at = lambda hz: sum(band_response_db(m.shape, m.hz, m.q, m.gain, [hz])[0] for m in moves)
        self.assertLess(gain_at(250), -2)   # the low-mid build-up comes down
        self.assertGreater(gain_at(8000), 2)  # brightness comes up
        limits = {b[1]: (b[3], b[4]) for b in master["bands"]}
        self.assertTrue(all(limits[m.hz][0] <= m.gain <= limits[m.hz][1] for m in moves), moves)

    def test_bass_alone_keeps_a_low_high_pass(self):
        desk, an = desk_and_analysis([("Bass", "bass-guitar", shape(40, top_hz=2000))])
        self.assertEqual(plan_for(make_plans(desk, an, RULES), "Bass").moves[0].hz, 35)

    def test_piano_with_bass_skips_the_warmth_boost(self):
        desk, an = desk_and_analysis([("Piano", "piano", shape(40)), ("Bass", "bass-guitar", shape(40))])
        p = plan_for(make_plans(desk, an, RULES), "Piano")
        self.assertEqual(p.moves[0].hz, 70)
        self.assertFalse(any("warmth (piano" in m.why for m in p.moves))

    def test_acoustic_to_the_front(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {4000: 4})),
                                      ("AG", "acoustic-guitar", shape(90))])
        p = plan_for(make_plans(desk, an, RULES), "AG")
        self.assertEqual(p.moves[0].hz, 82)
        shelf = [m for m in p.moves if m.shape == "high-shelf"]
        self.assertEqual(len(shelf), 1)
        self.assertGreaterEqual(shelf[0].hz, 5000)
        self.assertEqual(p.output_db, -1.5)

    def test_reverb_return_needs_no_sound(self):
        desk, an = desk_and_analysis([], returns=[("Reverb", "fx-return")])
        p = plan_for(make_plans(desk, an, RULES), "Reverb")
        self.assertEqual(p.skipped, "")
        shapes = [(m.shape, m.hz) for m in p.moves]
        self.assertIn(("low-cut-12", 250), shapes)
        self.assertIn(("high-cut-12", 9000), shapes)
        self.assertTrue(any(m.hz == 400 and m.gain == -3 for m in p.moves))

    def test_not_enough_sound_is_skipped(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110))], seconds=3)
        p = plan_for(make_plans(desk, an, RULES), "Lead")
        self.assertIn("not enough sound", p.skipped)
        self.assertEqual(p.moves, [])

    def test_no_role_is_left_alone(self):
        desk, an = desk_and_analysis([("Mic 3", "", shape(110))])
        self.assertIn("no role", plan_for(make_plans(desk, an, RULES), "Mic 3").skipped)

    def test_never_more_than_eight_bands(self):
        bumps = {230: 6, 520: 6, 1000: 6, 2000: 6, 4000: 6}
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, bumps)), ("BGV", "bgv", shape(200))])
        for p in make_plans(desk, an, RULES):
            self.assertLessEqual(len(p.moves), EQ_BANDS)
            self.assertTrue(all(-15 <= m.gain <= 15 for m in p.moves))

    def test_a_cut_beats_a_boost_on_the_same_spot(self):
        # A clear 4 kHz spike (piercing) next to the crispness boost: the cut stays.
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {4200: 8}))])
        p = plan_for(make_plans(desk, an, RULES), "Lead")
        near_4k = [m for m in p.moves if m.shape == "bell" and 3500 <= m.hz <= 5600]
        self.assertEqual(len(near_4k), 1, near_4k)
        self.assertLess(near_4k[0].gain, 0)

    def test_sweet_spot_skips_what_the_lead_cuts(self):
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(110, {230: 5, 4000: 2.5})),
                                      ("BGV", "bgv", shape(200))])
        pocket = [m for m in plan_for(make_plans(desk, an, RULES), "BGV").moves if "pocket" in m.why]
        self.assertTrue(near(pocket[0].hz, 4000), pocket[0].hz)

    def test_sweet_spot_never_under_the_lead_high_pass(self):
        # A bump at 125 Hz on a female lead (high-pass 175-200 Hz) is no sweet spot.
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(300, {125: 12, 4000: 2})),
                                      ("BGV", "bgv", shape(200))])
        plans = make_plans(desk, an, RULES, voices={"Lead": "female"})
        pocket = [m for m in plan_for(plans, "BGV").moves if "pocket" in m.why]
        self.assertTrue(pocket and pocket[0].hz >= 250, pocket)

    def test_no_clear_peak_uses_the_rule_frequency(self):
        desk, an = desk_and_analysis([("Kick", "kick", shape(45, top_hz=3000))])
        p = plan_for(make_plans(desk, an, RULES), "Kick")
        self.assertTrue(any(m.hz == 4500 and m.gain > 0 for m in p.moves), p.moves)

    def test_snare_high_pass_clears_the_kick_and_bass(self):
        desk, an = desk_and_analysis([("Kick", "kick", shape(45, {125: 8}, top_hz=3000)),
                                      ("Bass", "bass-guitar", shape(40, {70: 4}, top_hz=2000)),
                                      ("Snare", "snare", shape(100, {200: 6}))])
        cut = plan_for(make_plans(desk, an, RULES), "Snare").moves[0]
        self.assertTrue(cut.shape.startswith("low-cut"))
        self.assertTrue(150 <= cut.hz <= 180, cut)  # above the kick's 125 Hz, under the snare's 200 Hz body

    def test_space_cuts_the_guitar_where_the_lead_lives(self):
        from engine import make_space, clash_scores
        # The lead's home at 3 kHz; an electric guitar as loud there.
        desk, an = desk_and_analysis([("Lead", "lead-vocal", shape(200, {3000: 10}, level=-40)),
                                      ("EG", "electric-guitar", shape(150, {3000: 10}, level=-40))])
        # Since 2026-11-27 (T14) the guitar's 3 kHz bump is also a resonance (its fizz zone): the space step is
        # checked on its own, with that zone off.
        import mixprofile as mp
        saved = mp.RESONANCE["skip_roles"]
        mp.RESONANCE["skip_roles"] = ("electric-guitar",)
        self.addCleanup(mp.RESONANCE.__setitem__, "skip_roles", saved)
        plans = make_plans(desk, an, RULES)
        specs = {k: Spectrum(CENTRES, [b["db"] for b in an["tracks"][k]["long"]]) for k in range(2)}
        lead_before = [(m.hz, m.gain) for m in plans[0].moves]
        before = clash_scores(plans, specs, {}, {})
        report = make_space(plans, specs, {}, RULES)
        after = clash_scores(plans, specs, {}, {})
        self.assertTrue(any("EG" in r and "room for Lead" in r for r in report), report)
        self.assertEqual([(m.hz, m.gain) for m in plans[0].moves], lead_before)  # the lead is never cut
        self.assertLess(after[0], before[0])
        self.assertTrue(all(m.gain >= -3.01 for m in plans[1].moves if "space for" in m.why))

    def test_space_never_cuts_the_cajon_punch(self):
        from engine import make_space
        # Speech with its home at 160 Hz; a cajon loud there (its knock).
        desk, an = desk_and_analysis([("PR", "speech", shape(120, {160: 12}, level=-40)),
                                      ("Cajon", "cajon", shape(50, {70: 8, 160: 6}, top_hz=1000, level=-38))])
        plans = make_plans(desk, an, RULES)
        specs = {k: Spectrum(CENTRES, [b["db"] for b in an["tracks"][k]["long"]]) for k in range(2)}
        make_space(plans, specs, {}, RULES)
        self.assertFalse([m for m in plans[1].moves if "space for" in m.why and m.hz <= 200], plans[1].moves)

    def test_corridor_leaves_a_track_inside_its_lines_alone(self):
        from engine import fit_to_target
        lv = shape(120, {500: 2})
        moves, err = fit_to_target(Spectrum(CENTRES, lv), lv, corridor={})
        self.assertEqual((moves, err), ([], 0.0))
        # 8 dB over the upper line at 3 kHz: corrected back toward it, not to the centre.
        loud = shape(120, {3000: 8})
        moves, _ = fit_to_target(Spectrum(CENTRES, loud), lv, corridor={})
        self.assertTrue(any(m.gain < 0 and 2000 <= m.hz <= 4000 for m in moves), moves)

    def test_two_singers_within_a_dB_both_lead(self):
        import mixrules as mr
        stats = {"A": {"lufs": -20.0, "share": 0.5}, "B": {"lufs": -21.0, "share": 0.4}, "C": {"lufs": -25.0, "share": 0.5}}
        self.assertEqual(sorted(mr.detect_leads(stats)), ["A", "B"])

    def test_pans_follow_the_instrument_count(self):
        import mixrules as mr
        one = mr.decide_pans({"G": "acoustic-guitar", "K": "piano", "V": "lead-vocal", "B": "bass-guitar"}, ["V"])
        self.assertTrue(one["G"] * one["K"] < 0)  # opposite sides
        self.assertEqual((one["G"], one["K"]), (0.5, -0.5))  # 3 instruments: half way, guitar right, keys left
        st = mr.decide_pans({"G": "acoustic-guitar", "K": "piano"}, [], stereo={"K"})
        self.assertEqual(st["K"], 0.0)  # stereo keys stay centred (left left, right right)
        self.assertEqual((one["V"], one["B"]), (0.0, 0.0))
        two = mr.decide_pans({"G1": "acoustic-guitar", "G2": "electric-guitar", "K": "piano"}, [])
        self.assertTrue(two["G1"] * two["G2"] < 0 and abs(two["K"]) < 0.5)

    def test_bass_ducks_when_the_kick_hits(self):
        import numpy as np, mixrules as mr
        rate = 48000
        bass = np.ones((2, rate)) * 0.3
        key = np.zeros((2, rate))
        key[:, 24000:24480] = 0.9  # one kick hit at 0.5 s
        out = mr.duck(bass, key, rate)
        self.assertLess(out[0, 24300], 0.3 * 10 ** (-3 / 20))  # down on the hit
        self.assertGreater(out[0, 24000 + rate // 2 - 1], 0.29)  # back afterwards

    def test_a_voice_alone_is_brought_up_to_the_lead(self):
        import numpy as np, mixrules as mr
        n = 100
        lead = np.zeros(n, bool); lead[:40] = True
        bgv = np.zeros(n, bool); bgv[60:95] = True   # alone for 3.5 s (a speaker on a BGV mic)
        other = np.zeros(n, bool); other[:40] = True
        alone = mr.solo_voice({"Lead": lead, "BGV": bgv, "Other": other})
        self.assertTrue(alone["BGV"][60:95].all() and not alone["BGV"][:60].any())
        self.assertFalse(alone["Lead"].any())  # never alone: someone sang with it
        rate = 48000
        t = np.arange(rate * 10) / rate
        y = np.vstack([0.01 * np.sin(2 * np.pi * 300 * t)] * 2)
        up, secs = mr.promote(y, rate, bgv, level=-20.0)
        self.assertGreater(secs, 3)
        self.assertGreater(np.abs(up[0, int(rate * 9.0):int(rate * 9.4)]).max(), 3 * 0.01)  # louder while alone
        self.assertAlmostEqual(np.abs(up[0, int(rate * 1):int(rate * 2)]).max(), 0.01, places=3)  # untouched before

    def test_your_limit_caps_auto(self):
        import mixrules as mr
        self.assertEqual(mr.user_cap(-2.0, "BGV 1", "bgv", {"bgv": {"max_lu": -5.0}}), -5.0)
        self.assertEqual(mr.user_cap(-8.0, "BGV 1", "bgv", {"bgv": {"max_lu": -5.0}}), -8.0)  # already under: untouched
        self.assertEqual(mr.user_cap(0.0, "Keys", "music", {}), 0.0)

    def test_bus_rules(self):
        import mixprofile as m
        roles = {"Lead": "lead-vocal", "B1": "bgv", "B2": "bgv", "Kick": "kick", "Snare": "snare",
                 "Bass": "bass-guitar", "AG": "acoustic-guitar", "EG": "electric-guitar", "Piano": "piano", "Pad": "keys"}
        t = m.track_levels(roles, ["Lead"], {"lead_lift_db": 0.0})  # the bus rules alone; the lift below
        b = m.bus_levels(t, roles, ["Lead"])
        self.assertAlmostEqual(b["bgv"] - b["lead"], m.LEVELS["bgv_vs_lead"], places=2)
        lifted = m.track_levels(roles, ["Lead"])
        lift = m.LEVELS.get("lead_lift_db", 0.0)
        self.assertEqual(lifted["Lead"], 0.0)  # the lead never moves
        for n in roles:
            if n != "Lead":
                self.assertAlmostEqual(lifted[n], t[n] - lift, places=6)  # everyone else that much lower
        self.assertAlmostEqual(b["vocals"] - b["instruments"], m.LEVELS["vocals_over_instruments"], places=2)
        for other in ("guitars", "keyboard", "keys"):
            self.assertAlmostEqual(b["drums"] - b[other], m.LEVELS["drums_bass_over_others"], places=2)
        self.assertAlmostEqual(b["bass"], b["drums"], places=2)
        self.assertAlmostEqual(t["AG"], t["EG"], places=2)  # level with each other inside a bus
        self.assertNotIn("Bass", [n for n, r in roles.items() if m.bus_of(r) == "guitars"])

    def test_pan_only_when_asked(self):
        desk, an = desk_and_analysis([("Kick", "kick", shape(45))])
        self.assertIsNone(plan_for(make_plans(desk, an, RULES), "Kick").pan)
        self.assertEqual(plan_for(make_plans(desk, an, RULES, pan=True), "Kick").pan, 0)


class FloorTests(unittest.TestCase):
    """The owner's rule: nothing under 100 Hz except the drums."""

    def setUp(self):
        self.desk, self.an = desk_and_analysis([
            ("Lead", "lead-vocal", shape(150, {3000: 3})), ("AG", "acoustic-guitar", shape(90)),
            ("Piano", "piano", shape(40)), ("Kick", "kick", shape(45)), ("Cajon", "cajon", shape(50))])
        self.plans = make_plans(self.desk, self.an, RULES_FILE)

    def test_every_non_drum_track_cut_at_100_hz_48_db(self):
        for name in ("Lead", "AG", "Piano"):
            p = plan_for(self.plans, name)
            self.assertTrue(any(m.shape == "low-cut-48" and m.hz >= 100 for m in p.moves), name)
            self.assertFalse(any(m.shape.startswith("low-cut") and m.hz < 100 for m in p.moves), name)
            self.assertLessEqual(len(p.moves), EQ_BANDS, name)

    def test_drums_keep_their_low_end(self):
        for name in ("Kick", "Cajon"):
            self.assertFalse(any(m.shape.startswith("low-cut") and m.hz >= 100 for m in plan_for(self.plans, name).moves), name)

    def test_the_cut_leaves_almost_nothing_under_100_hz(self):
        from engine import lowcut48_response_db
        r = dict(zip([25, 50, 70, 100, 200], lowcut48_response_db(100, [25, 50, 70, 100, 200])))
        self.assertLess(r[50], -20)
        self.assertLess(r[25], -40)
        self.assertGreater(r[200], -0.5)

    def test_learned_fit_works_on_top_of_the_floor(self):
        from engine import fit_to_target
        lv = shape(60)
        moves, _ = fit_to_target(Spectrum(CENTRES, lv), shape(150), floor_hz=100)
        self.assertFalse(any(m.shape.startswith("low-cut") and m.hz <= 100 for m in moves))


class RegisterHoldsForNotches(unittest.TestCase):
    """T10 for the resonance notches: a ring in a lower singer's own low end is not notched past 3 dB."""

    def fit(self, pitch):
        from engine import fit_to_target
        own = [-30.0 + (9.0 if abs(math.log2(f / 160.0)) < 0.09 else 0.0) for f in CENTRES]
        ref = [-30.0] * len(CENTRES)
        return fit_to_target(Spectrum(CENTRES, own), ref, floor_hz=100, pitch_hz=pitch, ref_pitch_hz=300.0 if pitch else None,
                             vocal=True)[0]

    def test_without_a_pitch_the_ring_is_notched(self):
        self.assertTrue(any(m.gain < -3.0 and 140 <= m.hz <= 180 for m in self.fit(None)), self.fit(None))

    def test_a_lower_singer_keeps_his_chest(self):
        moves = self.fit(187.0)
        self.assertFalse(any(m.gain < -3.0 and m.hz <= 300 and not m.shape.startswith("low-cut") for m in moves), moves)


class RegisterThroughMakePlans(unittest.TestCase):
    """F30: T10's register corridor reaches the plans that make_plans builds, from a measured median pitch."""

    def plans(self, **kw):
        own = [-30.0 if f >= 60 else -30.0 - 24 * math.log2(60 / f) for f in CENTRES]
        ref = [o - (15.0 if f < 450 else 0.0) for o, f in zip(own, CENTRES)]
        desk, analysis = desk_and_analysis([("Lead", "lead-vocal", own)])
        rules = {**RULES, "corridor": {}}
        targets = {"lead-vocal": {"shape": ref, "from": ["ref"], "ref_pitch_hz": 300.0}}
        return make_plans(desk, analysis, rules, targets=targets, **kw)[0]

    def chest_cut(self, plan):
        return min([m.gain for m in plan.moves if m.shape in ("bell", "low-shelf") and m.hz <= 300] or [0.0])

    def test_without_a_pitch_the_lean_low_end_is_copied(self):
        self.assertLess(self.chest_cut(self.plans()), -3.0)

    def test_a_measured_pitch_keeps_the_singers_chest(self):
        plan = self.plans(pitches={"Lead": 190.0})
        self.assertGreaterEqual(self.chest_cut(plan), -3.0, plan.moves)

    def test_the_pitch_can_be_given_by_the_strips_id_or_on_the_analysis_track(self):
        self.assertGreaterEqual(self.chest_cut(self.plans(pitches={"t0": 190.0})), -3.0)
        own = [-30.0 if f >= 60 else -30.0 - 24 * math.log2(60 / f) for f in CENTRES]
        desk, analysis = desk_and_analysis([("Lead", "lead-vocal", own)])
        analysis["tracks"][0]["pitch_hz"] = 190.0
        ref = [o - (15.0 if f < 450 else 0.0) for o, f in zip(own, CENTRES)]
        plan = make_plans(desk, analysis, {**RULES, "corridor": {}},
                          targets={"lead-vocal": {"shape": ref, "from": ["r"], "ref_pitch_hz": 300.0}})[0]
        self.assertGreaterEqual(self.chest_cut(plan), -3.0, plan.moves)

    def test_a_pitch_near_the_reference_changes_nothing(self):
        self.assertLess(self.chest_cut(self.plans(pitches={"Lead": 295.0})), -3.0)

    def test_a_bad_pitch_is_ignored(self):
        for bad in (float("nan"), -5.0, 0.0, "x"):
            self.assertLess(self.chest_cut(self.plans(pitches={"Lead": bad})), -3.0, bad)

    def test_measure_pitches_reads_the_median_pitch_of_a_voice(self):
        import numpy as np
        import fakedesk as fd
        x = fd.synth_voice([196, 196, 196, 196], secs_each=4.0)
        got = __import__("engine").measure_pitches({"Lead": (x, fd.RATE), "Silent": (np.zeros(fd.RATE), fd.RATE)})
        self.assertAlmostEqual(got["Lead"], 196.0, delta=6.0)
        self.assertNotIn("Silent", got)


if __name__ == "__main__":
    unittest.main()
