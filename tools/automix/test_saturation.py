"""Tests for saturation that never goes wrong (saturation.py, plan §4).

  python tools/automix/test_saturation.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fakedesk as fd  # noqa: E402
import livechain as lc  # noqa: E402
import mixprofile as mp  # noqa: E402
import runs  # noqa: E402
import saturation as sat  # noqa: E402
import styles  # noqa: E402
from engine import Move  # noqa: E402

CAPS = {"lead-vocal": (3.0, 40.0), "keys": (4.0, 60.0), "piano": (4.0, 60.0), "bass-guitar": (8.0, 100.0), "kick": (5.0, 100.0)}


class Caps(unittest.TestCase):
    def tearDown(self):
        styles.reset()

    def test_the_planned_caps(self):
        for role, (drive, mix) in CAPS.items():
            got, notes = sat.cap_params(role, {"drive": 30.0, "mix": 100.0})
            self.assertEqual((got["drive"], got["mix"]), (min(30.0, drive), min(100.0, mix)), role)
            self.assertEqual(len(notes), 2 if mix < 100 else 1, role)
        for role, (drive, mix) in CAPS.items():
            got, notes = sat.cap_params(role, {"drive": 1.0, "mix": 10.0})
            self.assertEqual(got, {"drive": 1.0, "mix": 10.0})
            self.assertEqual(notes, [])

    def test_never_on_bgv_choir_speech_or_room(self):
        for role in ("bgv", "choir", "speech", "room", "vocal", "fx-return", "acoustic-guitar", ""):
            got, notes = sat.cap_params(role, {"drive": 1.0, "mix": 10.0})
            self.assertIsNone(got, role)
            self.assertTrue(notes)

    def test_every_style_is_held_to_the_caps(self):
        for name in styles.names():
            styles.apply(name)
            for role, s in mp.SATURATION.items():
                self.assertIn(role, sat.CAPS, (name, role))
                self.assertLessEqual(s["drive"], sat.CAPS[role][0], (name, role))
                self.assertLessEqual(s["mix"], sat.CAPS[role][1], (name, role))
        styles.apply("church-rock")      # this one sets the bass to 12 dB and the kick to 6 (styles.py)
        self.assertEqual(mp.SATURATION["bass-guitar"]["drive"], 8.0)
        self.assertEqual(mp.SATURATION["kick"]["drive"], 5.0)

    def test_the_need_rule_cannot_go_past_the_cap(self):
        # The need rule could reach 14 dB on the bass (livechain.NEED["drive_per_db"]); the cap holds it.
        targets = {"bass-guitar": {"stats": {"harm": 40.0}}}
        stats = {"harm": 0.0}
        chain = lc.full_chain("bass-guitar", None, targets, -10.0, [Move("low-cut-48", 40.0)], 0.0, None, None, stats)
        drives = [p["drive"] for slot, kind, p, _ in chain if kind == "saturation"]
        self.assertEqual(drives, [8.0])

    def test_no_saturation_on_a_bgv_whatever_the_style_asks(self):
        styles.apply("rock")
        mp.SATURATION["bgv"] = {"drive": 6.0, "character": "Tape", "mix": 100.0}   # as if a style asked
        chain = lc.full_chain("bgv", None, {}, -10.0, [])
        self.assertNotIn("saturation", [s for s, *_ in chain])

    def test_limits_by_role(self):
        self.assertEqual(sat.limit_db("lead-vocal"), -24.0)
        self.assertEqual(sat.limit_db("keys"), -18.0)
        self.assertEqual(sat.limit_db("bass-guitar"), -14.0)


class Settle(unittest.TestCase):
    """After a saturator is set: drive down 1 dB at a time until the desk's meter is under the limit."""

    def make(self, drive, role="lead-vocal"):
        desk = fd.FakeDesk({"Voc": {"role": role, "devices": [{"type": "saturation", "params": {"drive": drive, "mix": 40.0}}]}})

        def get_desk():
            # the meter follows the drive: 2 dB of distortion per dB of drive, -30 dB at drive 0
            drv = desk.track("Voc")["devices"][0]["params"]["drive"]
            desk.meter[("Voc", 0)] = -30.0 + 2.0 * drv
            return desk.mixer("GetDesk")["desk"]
        return desk, get_desk

    def test_lowers_in_steps_until_under_the_limit(self):
        desk, get_desk = self.make(9.0)           # meter -12 dB, limit -24: needs drive <= 3
        clock = fd.FakeClock()
        with runs.Run(desk, "t", "build", say=lambda *a, **k: None) as run:
            drive, notes = sat.settle(run, get_desk, "t0", 0, "lead-vocal", 9.0, clock.sleep, live=False)
        self.assertLessEqual(-30 + 2 * drive, -24.0)
        self.assertGreater(-30 + 2 * (drive + 1.0), -24.0)                       # and no lower than it had to
        self.assertEqual(desk.track("Voc")["devices"][0]["params"]["drive"], drive)
        steps = [c for c in desk.calls if c[0] == "ApplyPlan"]
        self.assertGreaterEqual(len(steps), 2)                                   # more than one step
        for c in steps:
            self.assertEqual(c[1]["items"][0]["param"], "drive")
            self.assertGreater(c[1]["items"][0]["ramp"], 0)                       # ramped
        values = [c[1]["items"][0]["value"] for c in steps]
        self.assertEqual(values, sorted(values, reverse=True))                    # never up

    def test_leaves_a_saturator_alone_when_it_is_under_its_limit(self):
        desk, get_desk = self.make(2.0)
        clock = fd.FakeClock()
        with runs.Run(desk, "t", "build", say=lambda *a, **k: None) as run:
            drive, notes = sat.settle(run, get_desk, "t0", 0, "lead-vocal", 2.0, clock.sleep, live=False)
        self.assertEqual(drive, 2.0)
        self.assertFalse([c for c in desk.calls if c[0] == "ApplyPlan"])

    def test_a_desk_without_a_meter_says_the_caps_are_the_only_guard(self):
        desk = fd.FakeDesk({"Voc": {"role": "lead-vocal", "devices": [{"type": "saturation", "params": {"drive": 3.0}}]}})
        clock = fd.FakeClock()
        with runs.Run(desk, "t", "build", say=lambda *a, **k: None) as run:
            drive, notes = sat.settle(run, lambda: desk.mixer("GetDesk")["desk"], "t0", 0, "lead-vocal", 3.0, clock.sleep)
        self.assertEqual(drive, 3.0)
        self.assertTrue(any("only guard" in n for n in notes))

    def test_stops_at_zero_drive(self):
        desk = fd.FakeDesk({"Voc": {"role": "bass-guitar", "devices": [{"type": "saturation", "params": {"drive": 4.0}}]}})

        def get_desk():
            desk.meter[("Voc", 0)] = -5.0            # always far over: nothing lowers it
            return desk.mixer("GetDesk")["desk"]
        clock = fd.FakeClock()
        with runs.Run(desk, "t", "build", say=lambda *a, **k: None) as run:
            drive, notes = sat.settle(run, get_desk, "t0", 0, "bass-guitar", 4.0, clock.sleep, live=False)
        self.assertEqual(drive, 0.0)
        self.assertTrue(any("0 dB" in n for n in notes))


if __name__ == "__main__":
    unittest.main()
