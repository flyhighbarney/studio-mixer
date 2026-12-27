"""Tests for the live chain (livechain.py): the rack order, the slots each
role gets, the vocal reverbs on shared buses, and the rack syncing.

  python -m unittest tools/automix/test_chain.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import livechain as lc  # noqa: E402
from engine import Move  # noqa: E402
from mixprofile import CHAIN_ORDER, VOCAL_REVERB, vocal_bus_of  # noqa: E402

TARGETS = {"acoustic-guitar": {"insert_reverb": [{"dry_wet": 30.0, "decay": 1.4, "predelay": 15.0}]},
           "lead-vocal": {"insert_reverb": [{"dry_wet": 25.0, "decay": 1.2}]},
           "bgv": {"insert_reverb": [{"dry_wet": 40.0, "decay": 1.8}]}}
MOVES = [Move("low-cut-48", 90.0), Move("bell", 320.0, -3.0, 2.0), Move("bell", 2500.0, 2.0, 1.0),
         Move("high-shelf", 10000.0, 3.0, 0.71), Move("notch", 1200.0, 0.0, 4.0)]
ROLES = ["lead-vocal", "speech", "bgv", "choir", "kick", "snare", "tom", "cajon", "bass-guitar", "acoustic-guitar",
         "electric-guitar", "piano", "keys", "organ", "hihat", "overheads", "sax", "playback"]


def slots(role, peak=-10.0, moves=MOVES):
    return [s for s, *_ in lc.full_chain(role, None, TARGETS, peak, moves)]


class Order(unittest.TestCase):
    def test_every_role_keeps_the_order_and_the_limit(self):
        order = list(CHAIN_ORDER) + ["reverb"]
        for role in ROLES:
            got = slots(role)
            self.assertEqual(got, sorted(got, key=order.index), role)
            self.assertEqual(len(got), len(set(got)), role)
            self.assertLessEqual(len([s for s in got if s != "reverb"]), len(CHAIN_ORDER), role)

    def test_lead_vocal_full_chain(self):
        # The Resonance effect for a voice's moving rings (2026-11-28), after the cut EQ and before the compressor.
        self.assertEqual(slots("lead-vocal"), ["eq_cut", "resonance", "compressor", "eq_boost", "saturation", "air"])

    def test_bgv_no_saturation_but_air(self):
        got = slots("bgv")
        self.assertIn("air", got)
        self.assertNotIn("saturation", got)

    def test_drums_get_a_gate_first(self):
        for role in ("kick", "snare", "tom"):
            chain = lc.full_chain(role, None, TARGETS, -6.0, MOVES)
            # A Gain may come before it (a tom is gain staged by its hits, 2026-11-28); the gate is the first process.
            k = 1 if chain[0][0] == "gain" else 0
            trim = chain[0][2]["gain"] if k else 0.0
            self.assertEqual(chain[k][1], "gate", role)
            self.assertLess(chain[k][2]["threshold"], -6.0 + trim)

    def test_gain_stages_every_track(self):
        # Owner, 2026-11-27: every track to the zero level first (docs/MIXING_RULES.md G1).
        self.assertNotIn("gain", slots("keys", peak=-8.0))  # no loudness known: no Gain
        near = lc.full_chain("keys", None, TARGETS, -8.0, MOVES, lufs_db=-20.5)
        self.assertNotIn("gain", [c[0] for c in near])  # within 1 dB of the zero level
        off = lc.full_chain("keys", None, TARGETS, -8.0, MOVES, lufs_db=-24.0)
        self.assertAlmostEqual(off[0][2]["gain"], 4.0)  # 4 dB under: staged
        quiet = lc.full_chain("keys", None, TARGETS, -10.0, MOVES, lufs_db=-34.0)
        self.assertEqual(quiet[0][:2], ("gain", "utility"))
        self.assertAlmostEqual(quiet[0][2]["gain"], 7.0)  # toward -20 LUFS, held by the -3 dBFS peak ceiling
        comp = next(c for c in quiet if c[0] == "compressor")
        self.assertAlmostEqual(comp[2]["threshold"], -10.0 + 7.0 - 6.0)  # it sees the trimmed level
        self.assertEqual(comp[2]["output"], 0.0)  # a real level change, not given back

    def test_quiet_kick_gets_gain_then_gate(self):
        chain = lc.full_chain("kick", None, TARGETS, -18.0, MOVES, lufs_db=-35.0)
        self.assertEqual([c[1] for c in chain[:2]], ["utility", "gate"])
        self.assertAlmostEqual(chain[0][2]["gain"], 13.0)  # toward -22 LUFS for drums (-35 + 13)
        self.assertLess(chain[1][2]["threshold"], -18.0 + 9.0)  # the gate's threshold follows the trim


class LiveGainStaging(unittest.TestCase):
    """Owner, 2026-11-27: gain is set like a live engineer, on the loud part, not the song's average."""

    def test_quiet_intro_does_not_raise_the_gain(self):
        intro = [-38.0] * 80  # 20 s of a soft intro at 4 readings a second
        body = [-22.0, -20.0, -24.0, -21.0] * 30  # 30 s of the chorus
        rests = [-120.0] * 20  # the singer breathing: not playing, not counted
        loud = lc.loud_loudness(intro + rests + body)
        self.assertAlmostEqual(loud, -20.7, delta=0.6)  # the loud part, not pulled down by the intro
        g = lc.gain_slot("lead-vocal", -6.0, loud)
        self.assertLess(abs(g[1]["gain"]) if g else 0.0, 1.5)  # the loud part is already near the zero level

    def test_an_open_mic_that_hears_the_band_gets_little_gain(self):
        """The band rehearses with the pastor's (or an unused backing) mic open: +24 dB from the bleed would blast later."""
        import os
        import tempfile
        from unittest import mock
        import automix
        from engine import Plan

        def gain_for(level, lead=-24.0, role="speech", lead_reads=120, second=False):
            desk = {"tracks": [{"id": "v1", "name": "LEAD", "role": "lead-vocal"}, {"id": "p", "name": "X", "role": role, "second_lead": second}]}
            plans = [Plan("track", 0, "LEAD", "lead-vocal"), Plan("track", 1, "X", role)]
            an = {"tracks": [{"id": i, "long_seconds": 30.0, "peak_db": -24.0} for i in ("v1", "p")],
                  "momentary_history": {"v1": [lead] * lead_reads + [-60.0] * (120 - lead_reads), "p": [level] * 120}}
            got = automix.plan_chains(desk, an, plans, {})
            return next((p["gain"] for s, _, p, _ in got[1][1] if s == "gain"), 0.0)

        for role, second in (("speech", False), ("bgv", False), ("lead-vocal", True)):
            with self.subTest(role), tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, {"LOCALAPPDATA": tmp}):
                self.assertLessEqual(gain_for(-45.0, role=role, second=second), 8.0)
                self.assertLessEqual(gain_for(-45.0, role=role, second=second, lead_reads=12), 8.0)   # the lead sang 3 s only
                self.assertAlmostEqual(gain_for(-30.0, role=role, second=second), 10.0, delta=0.1)    # used: its own level
                self.assertAlmostEqual(gain_for(-45.0, role=role, second=second), 10.0, delta=0.1)    # ... and kept later

    def test_a_quieter_rerun_keeps_the_loud_part_gain(self):
        # 2026-11-27: a rerun that heard only the Easter loop's quiet part gave the vocals +6 to +8 dB.
        import os
        import tempfile
        import automix
        from engine import Plan
        desk = {"tracks": [{"id": "v1", "name": "LEAD"}]}
        plan = Plan("track", 0, "LEAD", "lead-vocal")

        def gain_for(readings):
            got = automix.plan_chains(desk, {"tracks": [{"id": "v1", "long_seconds": 30.0, "peak_db": -6.0}],
                                             "momentary_history": {"v1": readings}}, [plan], {})
            return next((p["gain"] for s, _, p, _ in got[0][1] if s == "gain"), 0.0)

        with tempfile.TemporaryDirectory() as tmp:
            old = os.environ.get("LOCALAPPDATA")
            os.environ["LOCALAPPDATA"] = tmp
            try:
                chorus = gain_for([-18.0] * 120)  # the first listen heard the chorus: -2 dB
                verse = gain_for([-28.0] * 120)  # the rerun only heard the quiet part
            finally:
                if old is None:
                    del os.environ["LOCALAPPDATA"]
                else:
                    os.environ["LOCALAPPDATA"] = old
        self.assertAlmostEqual(chorus, -2.0, delta=0.2)
        self.assertAlmostEqual(verse, chorus, delta=0.2)  # not +8: the gain stays set on the loud part

    def test_racks_are_level_matched(self):
        # 2026-11-27: the vocal racks added 3-4.5 dB over their Gain (auto make-up, given-back EQ, Air).
        pre = [-24.0, -22.0, -26.0, -120.0] * 10  # the rest (-120) is not counted
        louder = [x + 2.0 + 4.0 if x > -100 else -120.0 for x in pre]  # a +2 Gain, and the rack adds 4 more
        self.assertAlmostEqual(lc.rack_excess_db(pre, louder, 2.0), 4.0, delta=0.05)
        matched = [x + 2.5 if x > -100 else -120.0 for x in pre]
        self.assertEqual(lc.rack_excess_db(pre, matched, 2.0), 0.0)  # within 1 dB: left alone
        quieter = [x - 3.0 if x > -100 else -120.0 for x in pre]
        self.assertEqual(lc.rack_excess_db(pre, quieter, 0.0), 0.0)  # only down: a quiet rack is the fader's

    def test_too_little_heard_falls_back(self):
        self.assertIsNone(lc.loud_loudness([-20.0] * 10))  # 2.5 s is not enough to set a gain


class Stale(unittest.TestCase):
    """2026-11-26: an earlier run's Gain compensation (-24 dB on the compressor output) stayed when a later
    run had no Gain, and the BGVs went silent. Every compressor setting is written every run."""

    def test_output_reset_without_a_gain(self):
        for role in ("bgv", "lead-vocal", "speech", "electric-guitar", "kick", "bass-guitar"):
            comp = next(c for c in lc.full_chain(role, None, TARGETS, -12.0, MOVES) if c[0] == "compressor")
            self.assertEqual(comp[2]["output"], 0.0, role)
            self.assertEqual(comp[2]["lookahead"], 0.0, role)

    def test_no_makeup_on_instruments(self):
        for role in ("kick", "snare", "bass-guitar", "piano"):
            comp = next(c for c in lc.full_chain(role, None, TARGETS, -12.0, MOVES) if c[0] == "compressor")
            self.assertEqual(comp[2]["makeup"], 0.0, role)


class Equalisers(unittest.TestCase):
    def test_cuts_before_and_boosts_after_the_compressor(self):
        chain = {s: p for s, _, p, _ in lc.full_chain("piano", None, TARGETS, -10.0, MOVES)}
        cut_gains = [chain["eq_cut"][f"a{n}_gain"] for n in range(1, 9) if chain["eq_cut"][f"a{n}_on"]]
        boost_gains = [chain["eq_boost"][f"a{n}_gain"] for n in range(1, 9) if chain["eq_boost"][f"a{n}_on"]]
        self.assertTrue(all(g <= 0 for g in cut_gains))
        self.assertTrue(boost_gains and all(g > 0 for g in boost_gains))

    def test_air_replaces_the_high_shelf_boost(self):
        chain = {s: p for s, _, p, _ in lc.full_chain("lead-vocal", None, TARGETS, -10.0, MOVES)}
        boost_types = [chain["eq_boost"][f"a{n}_type"] for n in range(1, 9) if chain["eq_boost"][f"a{n}_on"]]
        self.assertNotIn(float(lc.SHAPE_IDS["high-shelf"]), boost_types)
        # A part without Air keeps it.
        chain = {s: p for s, _, p, _ in lc.full_chain("piano", None, TARGETS, -10.0, MOVES)}
        boost_types = [chain["eq_boost"][f"a{n}_type"] for n in range(1, 9) if chain["eq_boost"][f"a{n}_on"]]
        self.assertIn(float(lc.SHAPE_IDS["high-shelf"]), boost_types)

    def test_bgv_group_cuts_join_the_subtractive_eq(self):
        chain = {s: p for s, _, p, _ in lc.full_chain("bgv", None, TARGETS, -10.0, [])}
        freqs = [chain["eq_cut"][f"a{n}_freq"] for n in range(1, 9) if chain["eq_cut"][f"a{n}_on"]]
        self.assertIn(175.0, freqs)
        self.assertIn(3500.0, freqs)


class Reverbs(unittest.TestCase):
    def test_vocals_have_no_reverb_on_the_track(self):
        for role in ("lead-vocal", "speech", "bgv", "choir"):
            self.assertNotIn("reverb", slots(role), role)

    def test_instruments_keep_their_own(self):
        self.assertEqual(slots("acoustic-guitar")[-1], "reverb")

    def test_lead_room_bgv_hall(self):
        self.assertEqual(vocal_bus_of("lead-vocal"), "lead")
        self.assertEqual(vocal_bus_of("bgv"), "bgv")
        self.assertIsNone(vocal_bus_of("piano"))
        self.assertEqual(lc.vocal_return_params("lead")["type"], 1.0)  # Room
        self.assertEqual(lc.vocal_return_params("bgv")["type"], 2.0)  # Hall
        self.assertEqual(lc.vocal_return_params("bgv")["dry_wet"], 100.0)
        self.assertLess(VOCAL_REVERB["lead"]["decay"], VOCAL_REVERB["bgv"]["decay"])


def replay(current, steps):
    rack = list(current)
    for s in steps:
        if s[0] == "add":
            rack.insert(s[2], s[1])
        elif s[0] == "move":
            rack.insert(s[2], rack.pop(s[1]))
        else:
            rack.pop(s[1])
    return rack


class Sync(unittest.TestCase):
    def test_old_vocal_rack_becomes_the_new_order(self):
        old = ["eq8", "eq8", "deesser", "compressor", "reverb"]  # an old lead rack
        wanted = ["eq8", "compressor", "eq8", "saturation", "air"]
        self.assertEqual(replay(old, lc.rack_steps(old, wanted)), wanted)

    def test_running_again_changes_nothing(self):
        wanted = ["gate", "eq8", "compressor", "eq8", "saturation"]
        self.assertEqual(lc.rack_steps(wanted, wanted), [])

    def test_hosted_plugins_stay(self):
        old = ["eq8", "vst3", "reverb"]
        got = replay(old, lc.rack_steps(old, ["eq8", "compressor"]))
        self.assertEqual(got[:2], ["eq8", "compressor"])
        self.assertIn("vst3", got)
        self.assertNotIn("reverb", got)

    def test_reuses_devices_of_the_same_type(self):
        old = ["compressor", "eq8"]
        steps = lc.rack_steps(old, ["eq8", "compressor"])
        self.assertEqual([s[0] for s in steps], ["move"])


class Fix(unittest.TestCase):
    """Auto Mix "Fix": retune what is there, never add, remove or move."""

    def chain(self, role="lead-vocal"):
        return lc.full_chain(role, None, TARGETS, -10.0, MOVES)

    def test_retunes_matching_devices_in_place(self):
        rack = ["eq8", "deesser", "compressor", "reverb"]  # an operator's old lead rack
        mapping, merged = lc.fix_mapping(rack, self.chain())
        kinds = {self.chain()[i][1]: at for i, at in mapping}
        self.assertEqual(kinds["compressor"], 2)  # the compressor where it is
        self.assertEqual(kinds["saturation"], None)  # missing: only suggested
        self.assertEqual(kinds["air"], None)
        self.assertTrue(merged)  # one EQ on the rack: cuts and boosts go into it
        for _, at in mapping:  # nothing points past the rack
            self.assertTrue(at is None or 0 <= at < len(rack))

    def test_two_eqs_map_in_order(self):
        rack = ["eq8", "compressor", "eq8"]
        mapping, merged = lc.fix_mapping(rack, self.chain("piano"))
        self.assertFalse(merged)
        slots = {self.chain("piano")[i][0]: at for i, at in mapping}
        self.assertEqual(slots["eq_cut"], 0)
        self.assertEqual(slots["eq_boost"], 2)

    def test_merged_eq_holds_cuts_then_boosts(self):
        p = lc.merged_eq_params(self.chain("piano"))
        gains = [p[f"a{n}_gain"] for n in range(1, 9) if p[f"a{n}_on"]]
        self.assertTrue(gains and len(gains) <= 8)
        first_boost = next(k for k, g in enumerate(gains) if g > 0)
        self.assertTrue(all(g <= 0 for g in gains[:first_boost]))


if __name__ == "__main__":
    unittest.main()
