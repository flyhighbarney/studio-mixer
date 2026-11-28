"""Tests for the Autopilot's tone layer in nudge mode (livefix.Nudge, fixsched nudge) and the mix bot's 6 dB floor.

  python tools/automix/test_nudge.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fakedesk as fd  # noqa: E402
import fixsched as fs  # noqa: E402
import livefix  # noqa: E402
import mixbot as mb  # noqa: E402
import test_mixbot as tm  # noqa: E402


def rack(gain=0.0, thr=-20.0):
    return [{"type": "eq8", "on": True, "params": fd.eq_params([(3, 3000.0, gain, 1.0)])},
            {"type": "compressor", "on": True, "params": fd.compressor(thr, 3.0)}]


def desk_of(devs, tid="t0"):
    return {"tracks": [{"id": tid, "name": "Keys", "devices": devs}]}


class Clamp(unittest.TestCase):
    def setUp(self):
        self.t = 100.0
        self.n = livefix.Nudge(lambda: self.t)

    def start(self, devs):
        self.n.observe(desk_of(devs), self.t)

    def test_eq_gain_steps_half_a_db_and_a_threshold_one(self):
        devs = rack()
        self.start(devs)
        out, _ = self.n.clamp("t0", devs, {0: {"a1_gain": 2.5}, 1: {"threshold": -26.0, "ratio": 4.0, "output": -2.0}}, self.t)
        self.assertEqual(out[0], {"a1_gain": 0.5})
        self.assertEqual(out[1], {"threshold": -21.0})            # ratio and output are not nudged

    def test_between_songs_one_larger_step(self):
        devs = rack()
        self.start(devs)
        self.n.between = True
        out, _ = self.n.clamp("t0", devs, {0: {"a1_gain": 2.5}, 1: {"threshold": -26.0}}, self.t)
        self.assertEqual(out[0]["a1_gain"], 1.5)
        self.assertEqual(out[1]["threshold"], -21.5)

    def test_drift_from_the_start_is_bounded(self):
        devs = rack()
        self.start(devs)
        devs = rack(gain=2.8, thr=-23.8)                          # already near the bounds (+3 EQ / -4 threshold)
        out, _ = self.n.clamp("t0", devs, {0: {"a1_gain": 4.0}, 1: {"threshold": -30.0}}, self.t)
        self.assertEqual(out[0]["a1_gain"], 3.0)
        self.assertEqual(out[1]["threshold"], -24.0)
        devs = rack(gain=3.0, thr=-24.0)
        out, _ = self.n.clamp("t0", devs, {0: {"a1_gain": 3.5}, 1: {"threshold": -25.0}}, self.t)
        self.assertEqual(out, {})                                 # at the bound: nothing more

    def test_an_effect_the_operator_touched_is_left_for_10_minutes(self):
        devs = rack()
        self.start(devs)
        self.t += 30
        self.start(rack(gain=1.0))                                # a value moved that we did not move
        out, notes = self.n.clamp("t0", rack(gain=1.0), {0: {"a1_gain": 1.5}}, self.t)
        self.assertEqual(out, {})
        self.assertTrue(any("touched" in x for x in notes))
        self.t += 599
        self.assertEqual(self.n.clamp("t0", rack(gain=1.0), {0: {"a1_gain": 1.5}}, self.t)[0], {})
        self.t += 2
        self.assertEqual(self.n.clamp("t0", rack(gain=1.0), {0: {"a1_gain": 1.5}}, self.t)[0], {0: {"a1_gain": 1.5}})
        out, _ = self.n.clamp("t0", rack(gain=1.0), {1: {"threshold": -21.0}}, self.t - 2)   # the other effect was never held
        self.assertEqual(out, {1: {"threshold": -21.0}})

    def test_our_own_ramp_is_not_taken_for_a_touch(self):
        devs = rack()
        self.start(devs)
        self.n.applied("t0", {0: {"a1_gain": 0.5}}, self.t)
        self.t += 2
        self.start(rack(gain=0.2))                                # mid-ramp
        self.t += 20
        self.start(rack(gain=0.5))
        self.assertFalse(self.n.held("t0", 0, self.t))

    def test_a_rollback_is_learned_without_a_touch(self):
        devs = rack(gain=0.5)
        self.start(devs)
        self.n.forget("t0", self.t)
        self.t += 1
        self.start(rack(gain=0.0))
        self.assertFalse(self.n.held("t0", 0, self.t))

    def test_a_band_that_is_off_starts_from_nothing_not_from_its_stale_gain(self):
        # The rig (2026-11-27): GUITAR SECONDARY's band 5 is off but still stores -2.1 dB, and the nudge started the
        # "new" band at -2.6 (stale -2.1 minus a step) instead of -0.5.
        params = fd.eq_params([(3, 3000.0, 0.0, 1.0)])
        params.update({"a5_freq": 2000.0, "a5_gain": -2.1, "a5_on": 0.0, "a5_q": 1.4, "a5_type": 3.0})
        devs = [{"type": "eq8", "on": True, "params": params}]
        self.start(devs)
        out, _ = self.n.clamp("t0", devs, {0: {"a5_type": 3.0, "a5_freq": 1000.0, "a5_gain": -3.0, "a5_q": 1.4, "a5_on": 1.0}}, self.t)
        self.assertEqual(out[0]["a5_gain"], -0.5)
        self.assertEqual(out[0]["a5_on"], 1.0)

    def test_two_candidates_of_one_plan_cannot_stack_on_one_band(self):
        # KEYS MAIN on the rig: tone -0.5 dB at 1 kHz, then "room for the lead" -0.5 more on the same band = -1.0.
        devs = rack(gain=0.0)
        self.start(devs)
        self.n.origin = {"t0": devs}                              # the plan began with this rack
        after_first = rack(gain=-0.5)                             # the first candidate's win
        out, _ = self.n.clamp("t0", after_first, {0: {"a1_gain": -1.5}}, self.t)
        self.assertEqual(out, {})                                 # already a full step from where it began
        out, _ = self.n.clamp("t0", after_first, {0: {"a1_gain": -0.2}}, self.t)
        self.assertEqual(out[0]["a1_gain"], -0.2)                 # a smaller ask is still honoured
        self.n.origin = {}

    def test_a_new_band_whose_gain_was_cut_to_nothing_is_not_started(self):
        devs = [{"type": "eq8", "on": True, "params": fd.eq_params([])}]
        self.start(devs)
        out, _ = self.n.clamp("t0", devs, {0: {"a1_type": 3.0, "a1_freq": 3000.0, "a1_gain": 0.02, "a1_q": 1.0, "a1_on": 1.0}}, self.t)
        self.assertEqual(out, {})


class Scheduler(unittest.TestCase):
    def feed(self, sch, t0, seconds, o):
        t = t0
        for _ in range(int(seconds)):
            t += 1.0
            sch.update(t, o)
        return t

    def obs(self):
        return {"k": fs.TrackObs("Keys", True, [("tone", 6.0)])}

    def test_one_step_a_minute_in_a_song(self):
        sch = fs.FixScheduler(nudge=True)
        t = self.feed(sch, 0, 31, self.obs())
        trig = sch.due(t)
        self.assertEqual(len(trig), 1)
        sch.started(t, trig)
        sch.finished(t, {"k": "applied"}, {"k": ["tone"]})
        t = self.feed(sch, t, 31, self.obs())
        self.assertEqual(sch.due(t), [])                          # the minute is not over
        t = self.feed(sch, t, 31, self.obs())
        self.assertEqual(len(sch.due(t)), 1)

    def test_between_songs_one_more_step_whatever_the_minute(self):
        sch = fs.FixScheduler(nudge=True)
        t = self.feed(sch, 0, 31, self.obs())
        sch.started(t, sch.due(t))
        sch.finished(t, {"k": "applied"}, {"k": ["tone"]})
        t = self.feed(sch, t, 31, self.obs())
        sch.set_between(True)
        trig = sch.due(t)
        self.assertEqual(len(trig), 1)
        self.assertTrue(trig[0].between)
        sch.started(t, trig)
        sch.finished(t, {"k": "applied"}, {"k": ["tone"]})
        t = self.feed(sch, t, 31, self.obs())
        self.assertEqual(sch.due(t), [])                          # only one between songs
        sch.set_between(False)
        sch.set_between(True)
        sch.set_between(False)

    def test_two_steps_that_did_not_hold_say_keeps_drifting(self):
        sch = fs.FixScheduler(nudge=True)
        t = 0.0
        for _ in range(2):
            t = self.feed(sch, t, 31, self.obs())
            sch.started(t, sch.due(t))
            sch.finished(t, {"k": "rolled-back"})
            t += 61
        self.assertEqual(sch.take_messages(), ["Needs you: Keys keeps drifting (a fix was rolled back)"])
        t = self.feed(sch, t, 40, self.obs())
        self.assertEqual(sch.due(t), [])


class Floor(unittest.TestCase):
    def test_no_order_leaves_a_part_more_than_6_db_under_its_benchmark(self):
        b = tm.Bot()
        base = b.place("Keys")
        b.by["Keys"].offset = -12.0                                # a Sounds "Too loud" far down
        o = b.pass_()
        self.assertAlmostEqual(b.place("Keys"), base - 6.0, places=6)
        self.assertEqual(o.needs, ["Keys is much quieter than it should be"])
        self.assertEqual(b.pass_().needs, [])                      # said once


if __name__ == "__main__":
    unittest.main()
