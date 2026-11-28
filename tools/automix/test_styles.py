"""Tests for the mix styles (styles.py).

  python -m unittest tools/automix/test_styles.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import copy
import sys
import json
import math
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import livechain as lc  # noqa: E402
import mixprofile as mp  # noqa: E402
import styles  # noqa: E402
from engine import SHAPES  # noqa: E402

ROLES = ["lead-vocal", "speech", "bgv", "choir", "kick", "snare", "tom", "cajon", "bass-guitar", "acoustic-guitar",
         "electric-guitar", "piano", "keys", "organ", "hihat", "overheads", "sax", "playback"]


class Styles(unittest.TestCase):
    def tearDown(self):
        styles.reset()

    def test_the_six_styles(self):
        self.assertEqual(set(styles.names()),
                         {"church-acoustic", "church-rock", "modern-worship", "rock", "gospel-acoustic", "pop", "indie"})
        for s in styles.names():
            self.assertTrue(styles.STYLE_NOTES.get(s), s)

    def test_church_acoustic_is_the_owners_rules_unchanged(self):
        before = {n: copy.deepcopy(getattr(mp, n)) for n in styles._PARTS}
        styles.apply("church-acoustic")
        for n in styles._PARTS:
            self.assertEqual(getattr(mp, n), before[n], n)
        self.assertEqual(styles.eq_moves("lead-vocal"), [])

    def test_reset_restores_everything_and_keeps_identity(self):
        ids = {n: id(getattr(mp, n)) for n in styles._PARTS}
        base = {n: copy.deepcopy(getattr(mp, n)) for n in styles._PARTS}
        for s in styles.names():
            styles.apply(s)
            styles.reset()
            for n in styles._PARTS:
                self.assertEqual(getattr(mp, n), base[n], (s, n))
                self.assertEqual(id(getattr(mp, n)), ids[n], n)  # modules that imported the dict still see it

    def test_styles_change_what_they_say(self):
        styles.apply("pop")
        self.assertLess(mp.LEVELS["bgv_vs_lead"], -6.0)        # doubles well under the lead
        self.assertEqual(mp.LEAD_DELAY["time_ms"], 110.0)       # slap
        styles.apply("gospel-acoustic")
        self.assertGreater(mp.LEVELS["bgv_vs_lead"], -1.0)      # choir forward
        self.assertNotIn("organ", mp.COMPRESSOR)                # organ not compressed
        styles.apply("rock")
        self.assertIn("snare", mp.SATURATION)
        styles.apply("indie")
        self.assertEqual(mp.VOCAL_COMP["ratio"], 2.0)

    def test_fixed_rules_hold_in_every_style(self):
        for s in styles.names():
            styles.apply(s)
            self.assertEqual(mp.VOCAL_REVERB["lead"]["type"], "Room", s)
            self.assertEqual(mp.VOCAL_REVERB["bgv"]["type"], "Hall", s)
            self.assertEqual(mp.STREAM["lufs"], -14.0, s)

    def test_every_style_builds_valid_chains(self):
        order = list(mp.CHAIN_ORDER) + ["reverb"]
        for s in styles.names():
            styles.apply(s)
            for role in ROLES:
                moves = styles.eq_moves(role)
                for m in moves:
                    self.assertIn(m.shape, SHAPES, (s, role))
                chain = lc.full_chain(role, None, {}, -12.0, moves)
                got = [slot for slot, *_ in chain]
                self.assertEqual(got, sorted(got, key=order.index), (s, role))
                for _, kind, params, _ in chain:
                    for k, v in params.items():
                        self.assertIsInstance(v, float if not isinstance(v, int) else int, (s, role, k))

    def test_style_eq_reaches_the_chain(self):
        styles.apply("church-rock")
        chain = {slot: p for slot, _, p, _ in lc.full_chain("kick", None, {}, -6.0, styles.eq_moves("kick"))}
        boosts = [chain["eq_boost"][f"a{n}_freq"] for n in range(1, 9) if chain["eq_boost"][f"a{n}_on"]]
        cuts = [chain["eq_cut"][f"a{n}_freq"] for n in range(1, 9) if chain["eq_cut"][f"a{n}_on"]]
        self.assertIn(60.0, boosts)
        self.assertIn(600.0, cuts)

    def test_unknown_style(self):
        with self.assertRaises(ValueError):
            styles.apply("metal")


    def test_modern_worship_puts_the_piano_over_the_guitar(self):
        # Owner, 2026-11-27: the guitar was the loudest instrument, the piano barely heard. Pro mix: 3.5 LU apart.
        roles = {"LEAD": "lead-vocal", "B1": "bgv", "CAJ": "cajon", "GTR": "acoustic-guitar", "PNO": "piano"}
        styles.apply("church-acoustic")
        base = mp.track_levels(roles, ["LEAD"])
        self.assertAlmostEqual(base["GTR"], base["PNO"], places=6)     # church acoustic: level with each other
        styles.apply("modern-worship")
        mw = mp.track_levels(roles, ["LEAD"])
        self.assertAlmostEqual(mw["PNO"] - mw["GTR"], 3.5, places=6)
        # The two buses keep their total: the band against the voices doesn't move.
        total = lambda d: 10 * math.log10(10 ** (d["GTR"] / 10) + 10 ** (d["PNO"] / 10))
        mw_flat = mp.track_levels(roles, ["LEAD"], {"bus_over": {}})
        self.assertAlmostEqual(total(mw), total(mw_flat), places=6)
        styles.reset()

    def test_modern_worship_brings_its_own_tone_targets(self):
        styles.apply("modern-worship")
        f = styles.targets_file("modern-worship")
        self.assertIsNotNone(f)
        t = json.loads(Path(f).read_text(encoding="utf-8"))
        bands = t["bands"]
        for role in ("lead-vocal:male", "lead-vocal:female", "bgv", "piano", "acoustic-guitar"):
            self.assertEqual(len(t["targets"][role]["shape"]), len(bands), role)
            self.assertNotIn("level_lu", t["targets"][role])     # the style's bus rules set the levels
        self.assertGreater(t["targets"]["lead-vocal"]["ref_pitch_hz"], 200)  # rule T10 keeps a lower singer's chest
        lead, bgv = t["targets"]["lead-vocal"]["shape"], t["targets"]["bgv"]["shape"]
        for c, a, b in zip(bands, lead, bgv):
            self.assertAlmostEqual(a - b, 3.0 if c >= 5000 else (1.5 if c >= 4400 else 0.0), places=1)
        self.assertEqual(styles.targets_file("modern-worship", "mine.json"), "mine.json")  # the user's own wins
        self.assertIsNone(styles.targets_file("church-acoustic"))
        styles.reset()


if __name__ == "__main__":
    unittest.main()
