"""Tests for the detectors (detectors.py): fixed resonances, pitch groups, bleed, the room rule, "not sure".

  python tools/automix/test_detectors.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import detectors as d  # noqa: E402
import fakedesk as fd  # noqa: E402
import rackmodel as rm  # noqa: E402
import simulate as sim  # noqa: E402

RATE = fd.RATE
NOTES = [196, 220, 247, 262, 294, 330, 392]


class FixedResonances(unittest.TestCase):
    def test_a_resonance_that_stays_whatever_note_is_sung_is_found(self):
        s = d.Scan(fd.synth_voice(NOTES, resonance=655.0), RATE)
        f = d.box(s)
        self.assertEqual(f.kind, "narrow")
        self.assertAlmostEqual(f.hz, 655.0, delta=655 * 0.03)
        self.assertGreaterEqual(f.prominence_db, d.AUTO_PROMINENCE_DB)
        self.assertLessEqual(f.width_oct, d.NARROW_OCT)
        self.assertGreaterEqual(f.groups, d.MIN_GROUPS)
        self.assertEqual((f.cut_db, f.q), (3.0, 4.0))               # T9: about 3 dB, narrow (Q 4)

    def test_a_voice_with_no_resonance_has_none(self):
        f = d.box(d.Scan(fd.synth_voice(NOTES), RATE))
        self.assertFalse(f.found)
        self.assertEqual(f.kind, "none")

    def test_a_song_on_two_notes_is_not_sure(self):
        # Its tonic and fifth keep landing on the same harmonics: those look fixed. Three notes are needed.
        f = d.box(d.Scan(fd.synth_voice([220, 330] * 3, resonance=655.0), RATE))
        self.assertEqual(f.kind, "not-sure")
        self.assertIn("note", f.why)

    def test_too_little_clean_singing_is_not_sure(self):
        f = d.box(d.Scan(fd.synth_voice(NOTES[:3], secs_each=1.5, resonance=655.0), RATE))
        self.assertEqual(f.kind, "not-sure")

    def test_the_peak_is_net_of_what_the_rack_already_cuts(self):
        s = d.Scan(fd.synth_voice(NOTES, resonance=655.0), RATE)
        f = d.box(s, net_cut_at=lambda hz: 2.0)
        self.assertEqual(f.extra["already_cut_db"], 2.0)

    def test_a_broad_build_up_is_judged_against_the_roles_target_not_its_own_curve(self):
        base = fd.synth_voice(NOTES)
        target = [float(v) for v in rm.band_levels(base, RATE)]
        boosted = rm.eq8_render(rm.as2d(base), RATE, fd.eq_params([(3, 520.0, 8.0, 0.7)]))[0]
        s = d.Scan(boosted, RATE)
        f = d.box(s, list(sim.CENTRES), target)
        self.assertEqual(f.kind, "broad")
        self.assertAlmostEqual(f.hz, 520.0, delta=520 * 0.25)
        self.assertEqual((f.cut_db, f.q), (3.0, 1.4))               # T9: wide (Q 1.4), about 3 dB
        # Without a target a broad build-up can't be told from the voice: nothing is claimed.
        self.assertFalse(d.box(s).found)

    def test_a_voice_at_its_target_is_none_not_broad(self):
        base = fd.synth_voice(NOTES)
        target = [float(v) for v in rm.band_levels(base, RATE)]
        f = d.box(d.Scan(base, RATE), list(sim.CENTRES), target)
        self.assertEqual(f.kind, "none")

    def test_the_median_pitch(self):
        p = d.median_pitch(fd.synth_voice(NOTES), RATE)
        self.assertIsNotNone(p)
        self.assertTrue(180 < p < 420)


class Bleed(unittest.TestCase):
    def test_a_mic_that_is_mostly_another_singer_isnt_judged(self):
        loud = fd.synth_voice(NOTES, resonance=655.0, level=0.3, seed=1)
        bleed = 0.25 * loud + np.random.default_rng(3).normal(0, 0.0003, loud.size)   # this mic: 12 dB under the other
        s = d.Scan(bleed, RATE, others=[loud])
        self.assertLess(s.clean_s, d.MIN_CLEAN_S)
        f = d.box(s)
        self.assertEqual(f.kind, "not-sure")
        # The loud mic against a quiet other mic is clean.
        self.assertGreater(d.Scan(loud, RATE, others=[bleed]).clean_s, d.MIN_CLEAN_S)

    def test_only_frames_louder_than_every_other_mic_count(self):
        a = fd.synth_voice(NOTES, resonance=655.0, seed=1)
        s = d.Scan(a, RATE, others=[a * 0.9])        # another mic just as loud: nothing is clean
        self.assertEqual(s.clean_s, 0.0)


class Room(unittest.TestCase):
    def scans(self):
        a = fd.synth_voice(NOTES, resonance=655.0, seed=1)
        b = fd.synth_voice(NOTES[::-1], resonance=655.0, seed=2)
        quiet = np.zeros(a.size)
        xa, xb = np.concatenate([a, quiet]), np.concatenate([quiet, b])
        return {"A": d.Scan(xa, RATE, others=[xb]), "B": d.Scan(xb, RATE, others=[xa])}

    def test_a_peak_on_two_voices_alone_on_different_mics_is_the_room(self):
        f = d.room_peak(self.scans(), {"A": "SM58 left", "B": "SM58 right"})
        self.assertEqual(f.kind, "narrow")
        self.assertAlmostEqual(f.hz, 655.0, delta=655 * 0.04)
        self.assertEqual(sorted(f.extra["voices"]), ["A", "B"])

    def test_the_same_mic_position_is_not_enough(self):
        f = d.room_peak(self.scans(), {"A": "SM58", "B": "SM58"})
        self.assertFalse(f.found)

    def test_one_voice_is_never_the_room(self):
        f = d.room_peak({"A": self.scans()["A"]}, {"A": "x"})
        self.assertEqual(f.kind, "not-sure")


class Ess(unittest.TestCase):
    def test_sibilant_bursts_stand_out(self):
        rng = np.random.default_rng(5)
        x = fd.synth_voice(NOTES, secs_each=3.0)
        clean = d.ess_spike_db(x, RATE)
        n = x.size
        burst = rng.normal(0, 1, n)
        # high-passed noise bursts of 80 ms every 0.6 s
        from scipy.signal import butter, sosfilt
        hi = sosfilt(butter(4, [5000, 9000], "bandpass", fs=RATE, output="sos"), burst)
        env = np.zeros(n)
        for k in range(int(n / RATE / 0.6)):
            a = int(k * 0.6 * RATE)
            env[a:a + int(0.08 * RATE)] = 1.0
        spiky = d.ess_spike_db(x + 0.15 * hi * env, RATE)
        self.assertGreater(spiky, clean + 4.0)


class ShortReferences(unittest.TestCase):
    """F29: a bleed reference shorter than one frame, and a rack with a ratio of 1 or less."""

    def test_a_reference_shorter_than_one_frame_is_ignored_with_a_reason(self):
        x = fd.synth_voice(NOTES)
        for short in (np.zeros(1000), np.zeros(0), np.ones(d.FRAME - 1)):
            s = d.Scan(x, RATE, others=[short])
            self.assertTrue(s.notes)
            self.assertFalse(s.has_others)
            self.assertGreater(s.frames, 0)

    def test_a_good_reference_still_counts_next_to_a_short_one(self):
        x = fd.synth_voice(NOTES)
        s = d.Scan(x, RATE, others=[np.zeros(10), np.zeros(x.size)])
        self.assertTrue(s.has_others)
        self.assertEqual(len(s.other_db), 1)

    def test_a_nan_in_the_audio_does_not_crash_the_scan(self):
        x = fd.synth_voice(NOTES)
        x[50000] = np.nan
        self.assertGreater(d.Scan(x, RATE).frames, 0)

    def test_a_compressor_ratio_of_one_or_less_does_not_divide_by_zero_or_expand(self):
        x = np.vstack([0.3 * np.sin(2 * np.pi * 220 * np.arange(RATE) / RATE)])
        base = {"threshold": -30.0, "knee": 6.0, "attack": 5.0, "release": 100.0}
        ref = rm.compressor_render(x, RATE, {**base, "ratio": 1.0})
        for ratio in (0.0, -2.0, 0.5, float("nan")):
            y = rm.compressor_render(x, RATE, {**base, "ratio": ratio})
            self.assertTrue(np.all(np.isfinite(y)), ratio)
            self.assertLessEqual(float(np.abs(y).max()), float(np.abs(x).max()) * 1.01 + 1e-9 if ratio != ratio else 1.0)
        self.assertTrue(np.allclose(ref, x, atol=1e-6))


if __name__ == "__main__":
    unittest.main()
