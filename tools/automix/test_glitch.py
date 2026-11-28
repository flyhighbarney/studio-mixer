"""Tests for the glitch check (glitch_check.py, plan §2.3) on synthetic tones with injected glitches, and the
scripted driver against a fake desk.

  python tools/automix/test_glitch.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fakedesk as fd  # noqa: E402
import glitch_check as gc  # noqa: E402
import simulate as sim  # noqa: E402

RATE = 48000


def tone(seconds=3.0, f=440.0, a=0.3):
    t = np.arange(int(RATE * seconds)) / RATE
    return a * np.sin(2 * np.pi * f * t)


class Detect(unittest.TestCase):
    def test_a_clean_tone_passes(self):
        self.assertTrue(gc.detect(tone(), RATE).ok)

    def test_a_smooth_fader_glide_passes(self):
        x = tone()
        t = np.arange(x.size) / RATE
        g = 1.0 - 0.5 * np.clip((t - 1.0) / 1.5, 0, 1)
        self.assertTrue(gc.detect(x * g, RATE).ok)

    def test_an_instant_level_jump_is_a_step(self):
        x = tone()
        i = int(1.5 * RATE) + 12                       # a point on the wave that is not a zero crossing
        y = x.copy()
        y[i:] *= 0.5
        rep = gc.detect(y, RATE)
        self.assertFalse(rep.ok)
        self.assertEqual(rep.events[0].kind, "step")
        self.assertAlmostEqual(rep.events[0].t, i / RATE, delta=0.002)

    def test_a_dc_click_is_a_step(self):
        y = tone()
        y[int(2 * RATE):] += 0.1
        rep = gc.detect(y, RATE)
        self.assertEqual([e.kind for e in rep.events], ["step"])

    def test_a_5_ms_gap_is_a_dip(self):
        y = tone()
        a = int(1.2 * RATE)
        y[a:a + int(0.005 * RATE)] = 0.0
        rep = gc.detect(y, RATE)
        self.assertIn("dip", [e.kind for e in rep.events])
        self.assertAlmostEqual([e for e in rep.events if e.kind == "dip"][0].t, 1.2025, delta=0.01)

    def test_a_level_that_changes_and_stays_changed_is_not_a_dip(self):
        t = np.arange(int(3 * RATE)) / RATE
        g = np.where(t < 1.5, 1.0, 0.3)
        g = np.convolve(g, np.ones(480) / 480, mode="same")      # a 10 ms ramp: quick but not a click
        rep = gc.detect(tone() * g, RATE)
        self.assertNotIn("dip", [e.kind for e in rep.events])

    def test_stereo_and_wav_files(self):
        y = tone()
        y[int(2 * RATE):] += 0.1
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "out.wav"
            sim.write_wav(p, np.vstack([y, y]), RATE)
            self.assertFalse(gc.check_wav(p).ok)
            sim.write_wav(p, np.vstack([tone(), tone()]), RATE)
            self.assertTrue(gc.check_wav(p).ok)

    def test_the_summary_names_the_events(self):
        y = tone()
        y[int(2 * RATE):] += 0.1
        self.assertIn("step at 2.000 s", gc.detect(y, RATE).summary())
        self.assertEqual(gc.detect(tone(), RATE).summary(), "clean")


class Detect2(unittest.TestCase):
    """F28: the steps the first detector missed (high tones, small level steps, small clicks, opposite-phase clicks)."""

    def test_a_2_to_4_khz_level_step_is_found(self):
        for f in (2000.0, 3000.0, 4000.0):
            y = tone(f=f)
            y[int(1.5 * RATE) + 7:] *= 10 ** (-3 / 20)
            rep = gc.detect(y, RATE)
            self.assertIn("step", [e.kind for e in rep.events], f)

    def test_a_2_db_step_in_a_low_tone_is_found(self):
        y = tone()
        y[int(1.5 * RATE) + 12:] *= 10 ** (-2 / 20)
        self.assertFalse(gc.detect(y, RATE).ok)

    def test_a_3_ms_dropout_in_a_high_tone_is_found(self):
        y = tone(f=3000.0)
        a = int(1.2 * RATE)
        y[a:a + int(0.003 * RATE)] = 0.0
        rep = gc.detect(y, RATE)
        self.assertFalse(rep.ok)
        self.assertAlmostEqual(rep.events[0].t, 1.2, delta=0.01)

    def test_a_small_click_is_found(self):
        y = tone() + np.random.default_rng(1).normal(0, 0.0005, int(RATE * 3.0))
        y[int(1.7 * RATE)] += 0.01
        self.assertFalse(gc.detect(y, RATE).ok)

    def test_opposite_phase_clicks_are_not_cancelled(self):
        l, r = tone(), tone()
        l[int(1.7 * RATE)] += 0.05
        r[int(1.7 * RATE)] -= 0.05
        self.assertFalse(gc.detect(np.vstack([l, r]), RATE).ok)

    def test_a_click_in_one_channel_only_is_found(self):
        l, r = tone(), tone()
        l[int(2.1 * RATE)] += 0.05
        rep = gc.detect(np.vstack([l, r]), RATE)
        self.assertEqual(len([e for e in rep.events if e.kind == "step"]), 1)   # one glitch, one event

    def test_nan_and_inf_are_glitches(self):
        for bad in (float("nan"), float("inf")):
            y = tone()
            y[int(1.0 * RATE)] = bad
            rep = gc.detect(y, RATE)
            self.assertIn("nonfinite", [e.kind for e in rep.events])

    def test_a_recording_that_starts_from_digital_silence_is_not_a_step(self):
        y = tone()
        y[: int(0.4 * RATE)] = 0.0
        self.assertTrue(gc.detect(y, RATE).ok)

    def test_a_clean_noisy_high_tone_passes(self):
        y = tone(f=3500.0) + np.random.default_rng(2).normal(0, 0.001, int(RATE * 3.0))
        self.assertTrue(gc.detect(y, RATE).ok)


class Cli(unittest.TestCase):
    def run_main(self, argv):
        import contextlib
        import io
        err, out = io.StringIO(), io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(out):
            try:
                rc = gc.main(argv)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue(), err.getvalue()

    def test_an_unreadable_wav_is_rc_2_not_a_glitch(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.wav"
            bad.write_bytes(b"this is not a wav file at all")
            rc, _, err = self.run_main(["--wav", str(bad)])
            self.assertEqual(rc, 2)
            self.assertIn("Can't check", err)
            rc, _, err = self.run_main(["--wav", str(Path(tmp) / "missing.wav")])
            self.assertEqual(rc, 2)

    def test_a_glitch_is_rc_1_and_clean_is_rc_0(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "o.wav"
            y = tone()
            sim.write_wav(p, np.vstack([y, y]), RATE)
            self.assertEqual(self.run_main(["--wav", str(p)])[0], 0)
            y[int(2 * RATE):] += 0.1
            sim.write_wav(p, np.vstack([y, y]), RATE)
            self.assertEqual(self.run_main(["--wav", str(p)])[0], 1)

    def test_wav_with_run_is_an_argument_error(self):
        rc, _, err = self.run_main(["--wav", "x.wav", "--run"])
        self.assertEqual(rc, 2)
        self.assertIn("together", err)


class Script(unittest.TestCase):
    def test_the_driver_records_the_outs_while_each_change_is_made_and_finds_the_bad_one(self):
        d = fd.FakeDesk({"T": {"role": "keys", "devices": [{"type": "compressor", "params": fd.compressor()}]}}, poll_s=1.0)
        made = []

        def good(obs, ctx):
            made.append("good")

        def bad(obs, ctx):
            made.append("bad")
            d.glitch = True

        def out_signal(desk):
            x = tone(6.0)
            if getattr(desk, "glitch", False):
                x[int(3 * RATE):] += 0.1
                desk.glitch = False
            return x

        d.out_signal = out_signal
        steps = [gc.Step("a change that is fine", good), gc.Step("a change that blips", bad)]
        lines = []
        res = gc.run_script(d, steps, {}, seconds=6.0, act_at=2.0, sleep=lambda s: None, say=lines.append)
        self.assertEqual(made, ["good", "bad"])
        self.assertTrue(all(r.ok for r in res["a change that is fine"].values()))
        self.assertTrue(any(not r.ok for r in res["a change that blips"].values()))
        caps = [c[1] for c in d.calls if c[0] == "CaptureTracks" and c[1].get("seconds")]
        self.assertEqual(len(caps), 2)
        self.assertTrue(all(c["outs"] and c["tap"] == "post" for c in caps))     # the outs are recorded (CaptureTracks outs: true)
        self.assertIn("step", lines[1])

    def test_the_action_is_made_part_way_into_the_recording(self):
        d = fd.FakeDesk({"T": {"role": "keys", "devices": []}}, poll_s=1.0)
        seen = []
        steps = [gc.Step("x", lambda o, c: seen.append(d.capture["recorded"]))]
        gc.run_script(d, steps, {}, seconds=6.0, act_at=2.0, sleep=lambda s: None, say=lambda s: None)
        self.assertEqual(len(seen), 1)
        self.assertGreaterEqual(seen[0], 2.0)
        self.assertLess(seen[0], 6.0)

    def test_the_default_script_covers_the_changes_in_the_plan(self):
        d = fd.FakeDesk({"T": {"role": "keys", "devices": [{"type": "compressor", "params": fd.compressor()}]}})
        steps, ctx = gc.default_steps(d.mixer("GetDesk")["desk"])
        names = " | ".join(s.name for s in steps)
        for word in ("off", "on", "add", "move", "remove", "batch", "fader", "pan", "Copilot on", "Copilot off", "Undo"):
            self.assertIn(word, names)
        for s in steps:                                       # each one can run against the fake desk
            if s.name in ("add an effect", "move an effect", "remove an effect"):
                continue
            s.action(d, ctx)
        kinds = [c[0] for c in d.calls]
        self.assertIn("ApplyPlan", kinds)
        self.assertIn("Undo", kinds)

    def test_no_track_with_an_effect_means_no_script(self):
        d = fd.FakeDesk({"T": {"role": "keys", "devices": []}})
        self.assertEqual(gc.default_steps(d.mixer("GetDesk")["desk"])[0], [])


if __name__ == "__main__":
    unittest.main()
