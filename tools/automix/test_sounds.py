"""Tests for Sounds... (sounds.py, plan §8b.2), the singer memory (singers.py, §8b.4) and band claiming (eqplan.py).

  python tools/automix/test_sounds.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import eqplan  # noqa: E402
import fakedesk as fd  # noqa: E402
import limits  # noqa: E402
import singers  # noqa: E402
import sounds  # noqa: E402

NOTES = [196, 220, 247, 262, 294, 330, 392]


def voice_desk(resonance=655.0, rack=None, singer="Sam", role="lead-vocal", **kw):
    eq = fd.eq_params([(0, 100.0, 0.0, 0.71)])
    devs = rack or [{"type": "eq8", "params": eq}, {"type": "compressor", "params": fd.compressor(-24.0, 3.0)}]
    return fd.FakeDesk({"Sam": {"role": role, "singer": singer, "devices": devs,
                                   "audio": fd.synth_voice(NOTES, resonance=resonance, seed=1)}}, **kw)


def run(desk, word, amount="bit", **kw):
    clock = fd.FakeClock()
    says = []
    out = sounds.run_sounds(desk, "Sam", word, amount, seconds=28.0, sleep=clock.sleep, clock=clock, heartbeat_s=60.0, check_s=2.0,
                            say=lambda *a, **k: says.append((a, k)), **kw)
    out["says"] = says
    return out


class State(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["STUDIO_MIXER_STATE"] = self.tmp.name

    def tearDown(self):
        os.environ.pop("STUDIO_MIXER_STATE", None)
        self.tmp.cleanup()


class Words(State):
    def test_the_words_are_fixed(self):
        self.assertEqual(sounds.normalise_word("Too wet"), "wet")
        self.assertEqual(sounds.normalise_word("thin"), "phone")
        with self.assertRaises(ValueError):
            sounds.normalise_word("sparkly")
        with self.assertRaises(ValueError):
            sounds.normalise_amount("a lot")

    def test_boxy_a_bit_cuts_3_db_narrow_net_of_the_rack_and_offers_to_remember(self):
        d = voice_desk()
        res = run(d, "boxy", "bit")
        self.assertEqual(res["state"], "done", res["text"])
        bands = [b for b in limits.eq_bands_of(d.track("Sam")["devices"][0]["params"]) if b["on"] and b["type"] == 3]
        self.assertEqual(len(bands), 1)
        self.assertAlmostEqual(bands[0]["gain"], -3.0, delta=0.15)
        self.assertAlmostEqual(bands[0]["freq"], 655.0, delta=25)
        self.assertAlmostEqual(bands[0]["q"], 4.0, delta=0.3)
        last = res["says"][-1]
        self.assertTrue(last[0][4])                              # undo offered
        self.assertEqual(last[1].get("remember"), "Sam")      # "Remember for Sam"
        self.assertFalse({c[0] for c in d.calls} & {"AddDevice", "RemoveDevice", "MoveDevice"})   # never adds an effect
        cap = [c for c in d.calls if c[0] == "CaptureTracks" and c[1].get("seconds")][0][1]
        self.assertEqual(cap["tap"], "pre")                      # judged on the source, before the rack
        self.assertEqual(singers.load(), [])                     # nothing is remembered by silence

    def test_clearly_is_5_db(self):
        d = voice_desk()
        res = run(d, "boxy", "clearly")
        band = [b for b in limits.eq_bands_of(d.track("Sam")["devices"][0]["params"]) if b["on"] and b["type"] == 3][0]
        self.assertAlmostEqual(band["gain"], -5.0, delta=0.15)

    def test_when_the_rack_already_cuts_there_it_is_net(self):
        rack = [{"type": "eq8", "params": fd.eq_params([(3, 655.0, -2.0, 4.0)])}]
        d = voice_desk(rack=rack)
        run(d, "boxy", "bit")
        eq = d.track("Sam")["devices"][0]["params"]
        self.assertAlmostEqual(limits.cut_depth_at(limits.eq_bands_of(eq), 655.0), 3.0, delta=0.4)   # 3 in all, not 5

    def test_not_sure_changes_nothing_and_says_why(self):
        d = voice_desk(resonance=None)
        res = run(d, "boxy")
        self.assertEqual(res["state"], "needs-you")
        self.assertIn("500-800", res["text"])
        self.assertFalse([c for c in d.calls if c[0] == "ApplyPlan"])
        d = fd.FakeDesk({"Sam": {"role": "lead-vocal", "devices": [{"type": "eq8", "params": fd.eq_params([])}], "audio": None}})
        res = run(d, "boxy")
        self.assertEqual(res["state"], "needs-you")
        self.assertIn("Couldn't hear", res["text"])

    def test_a_word_judged_against_a_target_needs_one(self):
        d = voice_desk(resonance=None)
        res = run(d, "muddy")
        self.assertEqual(res["state"], "needs-you")
        self.assertIn("no learned target", res["text"])

    def test_no_eq_no_change_it_never_adds_one(self):
        d = voice_desk(rack=[{"type": "compressor", "params": fd.compressor()}])
        res = run(d, "boxy")
        self.assertEqual(res["state"], "needs-you")
        self.assertIn("no EQ", res["text"])

    def test_phone_eases_the_chest_and_takes_presence_boosts_out(self):
        rack = [{"type": "eq8", "params": fd.eq_params([(2, 200.0, -8.0, 0.71), (3, 3000.0, 3.0, 1.0), (3, 250.0, -2.0, 1.0)])}]
        ch, says = sounds.plan_phone(rack, 3.0)
        self.assertEqual(ch[0]["a1_gain"], -5.0)                 # chest: -8 -> -5 (at most 3 dB a move)
        self.assertEqual(ch[0]["a2_gain"], 0.0)                  # presence boost gone
        self.assertNotIn("a3_gain", ch[0])                       # -2 dB under 300 Hz is already within -3
        ch, _ = sounds.plan_phone(rack, 5.0)
        self.assertEqual(ch[0]["a1_gain"], -3.0)                 # eased to at most -3, no further
        self.assertEqual(sounds.plan_phone([{"type": "eq8", "params": fd.eq_params([(3, 100.0, -2.0, 1.0)])}], 5.0)[0], {})

    def test_phone_end_to_end(self):
        rack = [{"type": "eq8", "params": fd.eq_params([(2, 200.0, -8.0, 0.71), (3, 3000.0, 3.0, 1.0)])}]
        d = voice_desk(resonance=None, rack=rack)
        res = run(d, "phone", "bit")
        self.assertEqual(res["state"], "done", res["text"])
        p = d.track("Sam")["devices"][0]["params"]
        self.assertEqual((p["a1_gain"], p["a2_gain"]), (-5.0, 0.0))

    def test_wet_and_dry_move_the_send_2_or_4_db(self):
        returns = [{"name": "Lead Room", "devices": []}]
        d = fd.FakeDesk({"Sam": {"role": "lead-vocal", "sends": [{"index": 0, "db": -14.0}], "devices": []}}, returns=returns)
        res = run(d, "wet", "bit")
        self.assertEqual(res["state"], "done", res["text"])
        self.assertEqual(d.track("Sam")["sends"], [{"index": 0, "db": -12.0}])
        item = [c for c in d.calls if c[0] == "ApplyPlan"][0][1]["items"][0]
        self.assertEqual((item["what"], item["send"], item["ramp"] > 0), ("send", 0, True))
        run(d, "dry", "clearly")
        self.assertEqual(d.track("Sam")["sends"], [{"index": 0, "db": -16.0}])

    def test_buried_and_loud_move_the_copilots_place_not_the_fader(self):
        d = voice_desk(role="piano")
        res = run(d, "buried", "bit")
        self.assertEqual(res["state"], "done")
        self.assertEqual(singers.place_offsets()["Sam"], 1.5)
        run(d, "loud", "clearly")
        self.assertEqual(singers.place_offsets()["Sam"], -1.5)
        self.assertEqual(d.track("Sam")["volume"], 0.0)
        self.assertFalse([c for c in d.calls if c[0] in ("ApplyPlan", "SetStrip")])
        d = voice_desk(role="lead-vocal")
        self.assertEqual(run(d, "buried")["state"], "needs-you")      # the lead is what the rest are placed against

    def test_the_offset_is_limited(self):
        for _ in range(10):
            singers.add_place_offset("X", 3.0)
        self.assertEqual(singers.place_offsets()["X"], singers.PLACE_LIMIT_DB)


class Claiming(unittest.TestCase):
    def test_the_existing_band_within_a_third_of_an_octave_comes_first(self):
        p = fd.eq_params([(3, 700.0, -1.0, 2.0)])
        c = eqplan.claim(p, "bell", 655.0, -3.0, 4.0, live=False)
        self.assertEqual((c.how, c.band, c.gain), ("existing", 1, -4.0))
        self.assertNotIn("a1_freq", c.changes)                      # its frequency and Q stay

    def test_else_a_free_band_else_all_8_in_use(self):
        p = fd.eq_params([(3, 100.0 * 2 ** k, 0.0, 1.0) for k in range(8)])
        c = eqplan.claim(p, "bell", 655.0, -3.0, 4.0, live=False)   # a band is within 1/3 octave? 100*2^k: 800 is 0.29 oct away
        self.assertEqual(c.how, "existing")
        p = fd.eq_params([(3, 100.0 * 3 ** k, 0.0, 1.0) for k in range(8)])
        p["a1_freq"] = 1.0
        # A full EQ (2026-11-28): a broad move goes onto the nearest band of its kind within 2/3 octave (900 Hz)...
        c = eqplan.claim(p, "bell", 655.0, -3.0, 4.0, live=False)
        self.assertTrue(c.ok and c.how == "existing" and "EQ full" in c.why)
        # ...and is refused only when none is that near (1.6 kHz: 0.83 octave from 900 Hz, 0.75 from 2.7 kHz).
        c = eqplan.claim(p, "bell", 1600.0, -3.0, 4.0, live=False)
        self.assertFalse(c.ok)
        self.assertEqual(c.why, "all 8 EQ bands are in use")
        self.assertEqual(c.changes, {})

    def test_the_9_db_cap_counts_every_band_at_that_frequency(self):
        p = fd.eq_params([(3, 660.0, -7.0, 4.0), (3, 655.0, -2.0, 4.0)])
        got = eqplan.claim(p, "bell", 655.0, -5.0, 4.0, live=False, cut_cap_db=9.0)
        self.assertFalse(got.ok) if limits.cut_depth_at(limits.eq_bands_of(p), 655.0) >= 9 else None
        p2 = fd.eq_params([(3, 900.0, -8.0, 0.7)])
        got = eqplan.claim(p2, "bell", 900.0, -5.0, 4.0, live=False, cut_cap_db=9.0)
        self.assertTrue(got.ok)
        self.assertGreaterEqual(got.gain, -9.05)                     # held to 9 dB in all

    def test_cut_goes_to_the_first_eq_and_boost_to_the_last(self):
        devs = [{"type": "eq8", "params": fd.eq_params([])}, {"type": "compressor", "params": {}},
                {"type": "eq8", "params": fd.eq_params([])}]
        self.assertEqual(eqplan.pick_eq(devs, -3.0), 0)
        self.assertEqual(eqplan.pick_eq(devs, 2.0), 2)


class Memory(State):
    FINDING = {"hz": 655.0, "cut_db": 3.0, "q": 4.0, "prominence_db": 9.3, "kind": "narrow"}

    def test_remember_stamps_the_correction_like_the_places(self):
        d = voice_desk()
        run(d, "boxy", "bit", mic="SM58", room="Sanctuary")
        self.assertTrue(sounds.remember_last())
        got = singers.load()
        self.assertEqual(len(got), 1)
        c = got[0]
        for k in ("singer", "channel", "mic", "room", "date", "hz", "cut_db", "q", "prominence_db"):
            self.assertIn(k, c)
        self.assertEqual((c["singer"], c["channel"], c["mic"], c["room"]), ("Sam", "Sam", "SM58", "Sanctuary"))

    def test_nothing_to_remember_without_a_fix_or_a_singer(self):
        self.assertFalse(sounds.remember_last(say=lambda *a, **k: None))
        d = voice_desk(singer="")
        run(d, "boxy")
        self.assertFalse(sounds.remember_last(say=lambda *a, **k: None))
        self.assertEqual(singers.load(), [])

    def test_corrections_follow_the_singer_not_the_channel(self):
        c = singers.stamp("Sam", "GRACE", "SM58", "Sanctuary", self.FINDING)
        singers.remember(c)
        got = singers.for_strip(singers.load(), "Sam")
        self.assertEqual(len(got), 1)
        self.assertEqual(singers.for_strip(singers.load(), "Grace"), [])
        self.assertEqual(singers.for_strip(singers.load(), ""), [])

    def test_decide_applies_only_if_still_there_net_of_the_rack(self):
        corr = singers.stamp("Sam", "c", "m", "r", self.FINDING)
        here = [{"hz": 660.0}]
        self.assertEqual(singers.decide(corr, here, lambda hz: 0.0)[:2], ("apply", 3.0))
        self.assertEqual(singers.decide(corr, here, lambda hz: 2.0)[:2], ("apply", 1.0))
        self.assertEqual(singers.decide(corr, here, lambda hz: 2.8)[0], "skip-covered")
        v, net, sentence = singers.decide(corr, [{"hz": 900.0}], lambda hz: 0.0)
        self.assertEqual(v, "skip-gone")
        self.assertIn("no resonance there now", sentence)

    def test_room_corrections_are_for_the_room(self):
        c = singers.stamp("", "c", "m", "Sanctuary", self.FINDING, scope="room")
        singers.remember(c)
        self.assertEqual(len(singers.for_strip(singers.load(), "Anyone", "Sanctuary")), 1)
        self.assertEqual(singers.for_strip(singers.load(), "Anyone", "Chapel"), [])

    def test_remembering_again_replaces_it_and_forget_removes_it(self):
        singers.remember(singers.stamp("Sam", "c", "m", "r", self.FINDING))
        singers.remember(singers.stamp("Sam", "c", "m", "r", {**self.FINDING, "hz": 660.0}))
        self.assertEqual(len(singers.load()), 1)
        self.assertEqual(singers.forget("Sam"), 1)
        self.assertEqual(singers.load(), [])


if __name__ == "__main__":
    unittest.main()
