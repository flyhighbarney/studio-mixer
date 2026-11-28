"""Tests for the staged mix plan and Build's box cuts (stagedmix.py, plan §5.2, §8b.5) and the register corridor in
the target fit (engine.fit_to_target, rule T10).

  python tools/automix/test_staged.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import engine  # noqa: E402
import fakedesk as fd  # noqa: E402
import limits  # noqa: E402
import runs  # noqa: E402
import stagedmix as sm  # noqa: E402

NOTES = [196, 220, 247, 262, 294, 330, 392]
ROLES = {"Kick": "kick", "Bass": "bass-guitar", "Snare": "snare", "Gtr": "acoustic-guitar", "Keys": "piano",
         "Lead": "lead-vocal", "BGV": "bgv", "Sax": "sax"}
IDS = {n: f"id-{n}" for n in ROLES}


class Staged(unittest.TestCase):
    def test_build_order_with_start_times_about_a_second_apart(self):
        sched = sm.schedule_of(ROLES)
        names = [n for _, n, _ in sched]
        self.assertEqual(names, ["kick and bass", "drums", "guitars", "keys", "the lead", "BGVs", "the rest"])
        self.assertEqual([t for t, _, _ in sched], [0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0])
        self.assertEqual(sched[0][2], ["Bass", "Kick"])

    def test_empty_groups_leave_no_gap(self):
        sched = sm.schedule_of({"Kick": "kick", "Lead": "lead-vocal", "BGV": "bgv"})
        self.assertEqual([(t, n) for t, n, _ in sched], [(0.0, "kick and bass"), (1.0, "the lead"), (2.0, "BGVs")])

    def test_one_plan_with_a_start_per_item_and_the_glides(self):
        faders = {n: -3.0 for n in ROLES}
        eq = {"Lead": (0, {"a2_gain": -2.0, "a2_type": 3.0, "a2_on": 1.0})}
        items, sched = sm.staged_items(faders, ROLES, IDS, eq_params=eq, pans={"Gtr": 0.4})
        self.assertEqual(len([i for i in items if i["what"] == "volume"]), len(ROLES))
        starts = {i["strip"]: i["start"] for i in items if i["what"] == "volume"}
        self.assertEqual(starts["id-Kick"], 0.0)
        self.assertEqual(starts["id-Gtr"], 2.0)
        self.assertEqual(starts["id-Lead"], 4.0)
        self.assertEqual(starts["id-BGV"], 5.0)
        for i in items:
            if i["what"] == "volume":
                self.assertEqual(i["ramp"], 1.5)
            if i["what"] == "pan":
                self.assertEqual(i["ramp"], 1.0)
        eqi = [i for i in items if i["what"] == "param"]
        self.assertTrue(all(i["start"] == 4.0 for i in eqi))                       # the cut arrives with the lead
        self.assertEqual([i["ramp"] for i in eqi if i["param"] == "a2_type"], [0.0])
        self.assertEqual([i["start"] for i in items], sorted(i["start"] for i in items))

    def test_it_goes_to_the_desk_as_one_apply_plan_the_desk_accepts_whole(self):
        d = fd.FakeDesk({n: {"role": r, "devices": [{"type": "eq8", "params": fd.eq_params([])}]} for n, r in ROLES.items()})
        ids = {t["name"]: t["id"] for t in d.tracks}
        items, sched = sm.staged_items({n: -3.0 for n in ROLES}, ROLES, ids)
        said = []
        clock = fd.FakeClock()
        with runs.Run(d, "autopilot", "build", say=lambda *a, **k: said.append(a), sleep=clock.sleep, clock=clock) as run:
            run.apply_plan(items, "Autopilot: mix from scratch")
            sm.narrate(run, sched, done_text="Done: bus -3.0 dBFS")
        plans = [c for c in d.calls if c[0] == "ApplyPlan"]
        self.assertEqual(len(plans), 1)
        self.assertEqual(len(plans[0][1]["items"]), len(ROLES))
        self.assertTrue(all(d.track(n)["volume"] == -3.0 for n in ROLES))
        texts = [a[1] for a in said]
        self.assertEqual(texts[0], "Building the mix: kick and bass first")
        self.assertIn("Building the mix: kick and bass ... drums ... guitars", texts)
        self.assertEqual(texts[-1], "Done: bus -3.0 dBFS")
        self.assertEqual(said[-1][3:5], ("done", True))                              # Undo offered
        self.assertEqual(clock() - 1000.0 >= 6.0 + 1.5 - 0.5, True)                # the schedule really played out in time


class BoxCuts(unittest.TestCase):
    def tracks(self, resonance=655.0):
        return {"Lead": {"x": np.vstack([fd.synth_voice(NOTES, resonance=resonance, seed=1)] * 2), "role": "lead-vocal"},
                "Keys": {"x": np.vstack([fd.synth_voice([130, 165, 196, 247, 330, 262, 196], level=0.03, seed=2)] * 2), "role": "piano"}}

    def test_a_narrow_resonance_over_6_db_gets_the_3_db_default_net_of_the_rack(self):
        racks = {"Lead": [{"type": "eq8", "params": fd.eq_params([(0, 100.0, 0.0, 0.71)])}]}
        cuts, notes = sm.box_cuts(self.tracks(), fd.RATE, racks, {"Lead": "Sam"}, [])
        self.assertEqual(len(cuts["Lead"]), 1)
        hz, g, q, why = cuts["Lead"][0]
        self.assertAlmostEqual(hz, 655, delta=25)
        self.assertEqual((g, q), (-3.0, 4.0))
        self.assertIn("T9", why)
        self.assertNotIn("Keys", cuts)                                              # not a vocal

    def test_the_rack_already_cutting_it_is_counted(self):
        racks = {"Lead": [{"type": "eq8", "params": fd.eq_params([(3, 655.0, -2.0, 4.0)])}]}
        cuts, _ = sm.box_cuts(self.tracks(), fd.RATE, racks, {}, [])
        self.assertAlmostEqual(cuts["Lead"][0][1], -1.0, delta=0.4)                 # 3 dB in all
        racks = {"Lead": [{"type": "eq8", "params": fd.eq_params([(3, 655.0, -3.2, 4.0)])}]}
        cuts, notes = sm.box_cuts(self.tracks(), fd.RATE, racks, {}, [])
        self.assertNotIn("Lead", cuts)
        self.assertTrue(any("already cuts" in n for n in notes))

    def test_it_counts_toward_the_9_db_cap_with_the_carve_cuts(self):
        racks = {"Lead": []}
        cuts, notes = sm.box_cuts(self.tracks(), fd.RATE, racks, {}, [], existing={"Lead": [(655, -8.0, 4.0, "carve")]})
        self.assertAlmostEqual(cuts["Lead"][0][1], -1.0, delta=0.4)                 # 8 + 1 = 9

    def test_no_resonance_no_cut(self):
        cuts, _ = sm.box_cuts(self.tracks(None), fd.RATE, {"Lead": []}, {}, [])
        self.assertEqual(cuts, {})

    def test_a_remembered_correction_needs_the_resonance_to_be_there(self):
        corr = {"scope": "singer", "singer": "Sam", "hz": 655.0, "cut_db": 3.0, "q": 4.0, "date": "2026-11-27"}
        cuts, notes = sm.box_cuts(self.tracks(), fd.RATE, {"Lead": []}, {"Lead": "Sam"}, [corr])
        self.assertIn("remembered", cuts["Lead"][0][3])
        cuts, notes = sm.box_cuts(self.tracks(None), fd.RATE, {"Lead": []}, {"Lead": "Sam"}, [corr])
        self.assertEqual(cuts, {})
        self.assertTrue(any("no resonance there now" in n for n in notes))


class RegisterCorridor(unittest.TestCase):
    CENTRES = [1000.0 * 2 ** (k / 6) for k in range(-32, 26)]

    def spectra(self, presence=False):
        own = [-30.0 if f >= 60 else -30.0 - 24 * math.log2(60 / f) for f in self.CENTRES]
        # A reference sung higher: its lean low end (15 dB down under 450 Hz), and presence up 4 dB at 1.5-4 kHz.
        ref = [o - (15.0 if f < 450 else 0.0) + (4.0 if presence and 1500 <= f <= 4000 else 0.0) for o, f in zip(own, self.CENTRES)]
        return own, ref

    def case(self, presence=False, **kw):
        own, ref = self.spectra(presence)
        return engine.fit_to_target(engine.Spectrum(self.CENTRES, own), ref, **kw)[0]

    def low(self, moves):
        return [m for m in moves if m.shape in ("bell", "low-shelf") and m.hz <= 300]

    def hpf(self, moves):
        return [m.hz for m in moves if m.shape == "low-cut-12"]

    def pres(self, moves):
        return [m for m in moves if m.shape == "bell" and 1000 <= m.hz <= 5000]

    def test_without_the_register_the_fit_copies_the_lean_low_end(self):
        moves = self.case(corridor={})
        self.assertTrue(any(m.gain < -3.0 for m in self.low(moves)), moves)       # the phone-call fit: 6-9 dB out of the chest

    def test_a_reference_over_3_semitones_away_keeps_the_singers_chest(self):
        moves = self.case(corridor={}, pitch_hz=190.0, ref_pitch_hz=300.0)
        for m in self.low(moves):
            self.assertGreaterEqual(m.gain, -3.0, m)                              # T10: no cut deeper than 3 dB under 300 Hz
        for h in self.hpf(moves):
            self.assertLessEqual(h, 120.0)                                        # only a rumble high-pass
        moves = self.case(corridor=None, pitch_hz=190.0, ref_pitch_hz=300.0)
        for m in self.low(moves):
            self.assertGreaterEqual(m.gain, -3.0, m)

    def test_the_presence_is_never_lifted_for_a_vocal_or_a_register_mismatch(self):
        loose = self.case(presence=True, prefer_cuts=False, limit_db=6.0)
        self.assertTrue(any(m.gain > 0 for m in self.pres(loose)), loose)           # without the rule it would lift it
        for kw in ({"vocal": True}, {"pitch_hz": 190.0, "ref_pitch_hz": 300.0}):
            for m in self.pres(self.case(presence=True, prefer_cuts=False, limit_db=6.0, **kw)):
                self.assertLessEqual(m.gain, 0.0, (kw, m))                          # T4: 1.2-5 kHz never boosted

    def test_within_3_semitones_the_register_corridor_is_off(self):
        self.assertIsNone(engine.register_corridor(190.0, 200.0))
        moves = self.case(corridor={}, pitch_hz=190.0, ref_pitch_hz=200.0)
        self.assertTrue(any(m.gain < -3.0 for m in self.low(moves)), moves)

    def test_the_corridor_is_computed_from_the_pitch_at_run_time(self):
        a = engine.register_corridor(190.0, 300.0)
        b = engine.register_corridor(110.0, 300.0)
        self.assertAlmostEqual(a["unmatched_below_hz"], 2.5 * 190.0)
        self.assertAlmostEqual(b["unmatched_below_hz"], 2.5 * 110.0)                # next week's singer isn't fitted with Sam's numbers
        self.assertEqual(a["low_cut_db"], 3.0)
        self.assertIsNone(engine.register_corridor(None, 300.0))

    def test_the_low_end_under_2_5_times_the_pitch_is_not_matched(self):
        # The reference's lean end sits under 450 Hz; the singer's 2.5 x 190 = 475 Hz covers it: it is left alone.
        moves = self.case(corridor={}, pitch_hz=190.0, ref_pitch_hz=300.0)
        loose = self.case(corridor={})
        self.assertLess(sum(abs(m.gain) for m in self.low(moves)), sum(abs(m.gain) for m in self.low(loose)))


if __name__ == "__main__":
    unittest.main()
