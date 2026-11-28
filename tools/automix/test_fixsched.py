"""Tests for when the Copilot fixes the effects by itself (fixsched.py, plan §3.0), with a fake clock.

  python tools/automix/test_fixsched.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fixsched as fs  # noqa: E402


def obs(loud=True, kind="box", sev=8.0, name="Keys"):
    return {"k": fs.TrackObs(name, loud, [(kind, sev)] if kind else [])}


class Sched(unittest.TestCase):
    def feed(self, sch, t0, seconds, o):
        t = t0
        for _ in range(int(seconds)):
            t += 1.0
            sch.update(t, o)
        return t

    def test_a_problem_must_hold_30_s_of_loud_playing(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 29, obs())
        self.assertEqual(sch.due(t), [])
        t = self.feed(sch, t, 2, obs())
        due = sch.due(t)
        self.assertEqual([(d.track, d.kinds) for d in due], [("k", ["box"])])

    def test_quiet_playing_neither_counts_nor_resets(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 20, obs())
        t = self.feed(sch, t, 60, obs(loud=False))          # a quiet verse
        self.assertEqual(sch.due(t), [])
        t = self.feed(sch, t, 11, obs())                    # back to loud: 20 + 11 s
        self.assertTrue(sch.due(t))

    def test_a_flicker_doesnt_reset_but_a_long_absence_does(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 20, obs())
        t = self.feed(sch, t, 5, obs(kind=None))            # 5 s clean: still counted
        t = self.feed(sch, t, 12, obs())
        self.assertTrue(sch.due(t))
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 20, obs())
        t = self.feed(sch, t, 16, obs(kind=None))           # 16 s clean: back to zero
        t = self.feed(sch, t, 12, obs())
        self.assertEqual(sch.due(t), [])

    def test_each_track_once_in_five_minutes(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 31, obs())
        trig = sch.due(t)
        sch.started(t, trig)
        self.assertEqual(sch.due(t), [])                    # busy
        sch.finished(t + 50, {"k": "applied"}, {"k": ["box"]})
        t += 50
        t = self.feed(sch, t, 60, obs(sev=11.0))            # held again (needs the re-arm margin), but cooling
        self.assertEqual(sch.due(t), [])
        t = self.feed(sch, t, 150, obs(sev=11.0))
        self.assertEqual(sch.due(t), [])                    # 260 s after the start: still inside the 5 minutes
        t = self.feed(sch, t, 60, obs(sev=11.0))
        self.assertTrue(sch.due(t))                         # 320 s: due again

    def test_any_attempt_counts_even_one_that_found_nothing(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 31, obs())
        sch.started(t, sch.due(t))
        sch.finished(t + 40, {"k": "none"})
        t = self.feed(sch, t + 40, 100, obs())
        self.assertEqual(sch.due(t), [])                    # inside the 5 minutes

    def test_hysteresis_a_problem_after_a_fix_needs_more_over_the_bar(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 31, obs(sev=5.5))
        sch.started(t, sch.due(t))
        sch.finished(t, {"k": "applied"}, {"k": ["box"]})
        t = self.feed(sch, t, 400, obs(sev=5.5))            # still just over the bar to start: not enough now
        self.assertEqual(sch.due(t), [])
        t = self.feed(sch, t, 40, obs(sev=7.0))             # 1.5 dB worse than the bar: counts
        self.assertTrue(sch.due(t))

    def test_never_in_the_first_20_s_after_the_material_changes(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 40, obs())
        self.assertTrue(sch.due(t))
        sch.material_changed(t)
        self.assertEqual(sch.due(t + 1), [])
        t = self.feed(sch, t, 25, obs())
        self.assertEqual(sch.due(t), [])                    # the count started again: 25 s of 30
        t = self.feed(sch, t, 6, obs())
        self.assertTrue(sch.due(t))

    def test_the_pause_itself_lasts_20_s(self):
        sch = fs.FixScheduler(hold_s=5.0)
        t = self.feed(sch, 0, 3, obs())
        sch.material_changed(t)
        t = self.feed(sch, t, 10, obs())
        self.assertEqual(sch.due(t), [])                    # 10 s in: 5 s held, but the pause isn't over
        t = self.feed(sch, t, 11, obs())
        self.assertTrue(sch.due(t))

    def test_two_fixes_that_didnt_hold_stop_that_track_and_it_says_so(self):
        sch = fs.FixScheduler(cooldown_s=10.0)
        t = 0.0
        for n in range(3):
            t = self.feed(sch, t, 31, obs(sev=9.0))
            trig = sch.due(t)
            if not trig:
                break
            sch.started(t, trig)
            sch.finished(t, {"k": "applied"}, {"k": ["box"]})
            t += 20
        self.assertTrue(sch.tracks["k"].given_up)
        msgs = sch.take_messages()
        self.assertEqual(len(msgs), 1)
        self.assertIn("Keys", msgs[0])
        t = self.feed(sch, t, 300, obs(sev=9.0))
        self.assertEqual(sch.due(t), [])                    # never again
        self.assertEqual(sch.take_messages(), [])

    def test_a_rolled_back_fix_didnt_hold(self):
        sch = fs.FixScheduler(cooldown_s=10.0)
        t = 0.0
        for _ in range(2):
            t = self.feed(sch, t, 31, obs(sev=9.0))
            sch.started(t, sch.due(t))
            sch.finished(t, {"k": "rolled-back"})
            t += 20
        self.assertTrue(sch.tracks["k"].given_up)

    def test_one_fix_at_a_time_and_off_means_off(self):
        sch = fs.FixScheduler()
        t = self.feed(sch, 0, 31, obs())
        sch.busy = True
        self.assertEqual(sch.due(t), [])
        self.assertIsNone(sch.force(t))
        sch.busy = False
        sch.enabled = False
        self.assertEqual(sch.due(t), [])

    def test_tweak_live_now_ignores_the_waits_but_not_a_running_fix(self):
        sch = fs.FixScheduler()
        self.feed(sch, 0, 3, obs())
        trig = sch.force(3.0)
        self.assertEqual([x.track for x in trig], ["k"])    # no 30 s, no cooldown needed
        sch.started(3.0, trig)
        self.assertIsNone(sch.force(4.0))
        sch.finished(5.0, {"k": "none"})
        self.assertTrue(sch.force(6.0))                     # the 5 minutes don't bind it either


class Material(unittest.TestCase):
    def run_watch(self, w, t0, secs, level, playing):
        t, changed = t0, False
        for _ in range(int(secs)):
            t += 1.0
            changed = w.update(t, level, playing) or changed
        return t, changed

    def test_silence_then_music_is_a_change_but_not_the_first_start(self):
        w = fs.MaterialWatch()
        t, ch = self.run_watch(w, 0, 10, -80.0, [])
        self.assertFalse(ch)
        t, ch = self.run_watch(w, t, 3, -20.0, ["a", "b"])
        self.assertFalse(ch)                                 # the first music ever
        t, ch = self.run_watch(w, t, 10, -80.0, [])
        self.assertTrue(ch)                                  # the music stopped
        t, ch = self.run_watch(w, t, 3, -20.0, ["a", "b"])
        self.assertTrue(ch)                                  # and started again

    def test_a_ten_db_step_in_the_master_is_a_change(self):
        w = fs.MaterialWatch()
        t, _ = self.run_watch(w, 0, 25, -20.0, ["a", "b"])
        t, ch = self.run_watch(w, t, 12, -32.0, ["a", "b"])  # preaching starts, the band stops
        self.assertTrue(ch)

    def test_half_the_parts_changing_is_a_change(self):
        w = fs.MaterialWatch()
        t, _ = self.run_watch(w, 0, 25, -20.0, ["a", "b", "c", "d"])
        t, ch = self.run_watch(w, t, 20, -20.0, ["e", "f", "g", "h"])
        self.assertTrue(ch)

    def test_steady_music_is_no_change(self):
        w = fs.MaterialWatch()
        t, ch = self.run_watch(w, 0, 90, -20.0, ["a", "b", "c"])
        self.assertFalse(ch)

    # The rig's shapes (Easter stems looping, 2026-11-27): the instruments play all the time (the cajon drops out for
    # a moment now and then), the voices come and go with the phrases, the master sits at -14 to -18 LUFS.
    BAND = ["CAJON", "GUITAR", "KEYS"]
    VOICES = ["DAVID", "SAMUEL", "PR", "GRACE", "MIRIAM"]

    def rig_pass(self, w, t):
        k = int(t)
        voices = [v for i, v in enumerate(self.VOICES) if ((k // (3 + i)) + i) % 3 != 0]   # phrases of 3 to 7 s
        band = [b for b in self.BAND if not (b == "CAJON" and k % 17 == 0)]
        level = -16.0 + 2.0 * ((k % 25) / 25.0 - 0.5)
        return w.update(t, level, band + voices, band)

    def test_phrases_and_loop_points_are_no_change_on_the_rigs_shapes(self):
        w = fs.MaterialWatch()
        fired = [t for t in range(1, 1201) if self.rig_pass(w, float(t))]
        self.assertEqual(fired, [])                          # the old test fired about every 13 s here

    def test_the_voices_alone_changing_is_no_change_even_without_the_band_hint(self):
        w = fs.MaterialWatch()
        t, ch = self.run_watch(w, 0, 60, -16.0, ["a", "b", "c", "d", "e", "f"])
        t, ch = self.run_watch(w, t, 12, -16.0, ["a", "b", "c", "d"])    # two parts rest for a verse
        self.assertFalse(ch)

    def test_the_whole_band_changing_for_good_is_a_change(self):
        w = fs.MaterialWatch()
        fired = []
        for t in range(1, 200):
            band = self.BAND if t < 100 else ["PIANO", "PAD", "BASS"]        # a new song, another band
            if w.update(float(t), -16.0, band, band):
                fired.append(t)
        self.assertEqual(len(fired), 1)
        self.assertTrue(100 < fired[0] < 125)

    def test_the_band_stopping_and_starting_is_still_a_change(self):
        w = fs.MaterialWatch()
        for t in range(1, 60):
            self.assertFalse(w.update(float(t), -16.0, self.BAND, self.BAND))
        hits = [t for t in range(60, 80) if w.update(float(t), -80.0, [], [])]
        self.assertEqual(len(hits), 1)
        self.assertTrue(w.update(80.0, -16.0, self.BAND, self.BAND))


class WastedListens(unittest.TestCase):
    """Fix list 3: a track whose last two plans found nothing clearly better rests for 10 minutes."""

    def due_after(self, sch, t, o):
        for _ in range(31):
            t += 1.0
            sch.update(t, o)
        return t, sch.due(t)

    def test_two_plans_that_found_nothing_make_the_track_rest_ten_minutes(self):
        sch = fs.FixScheduler(nudge=True)
        t = 0.0
        for n in range(2):
            t, due = self.due_after(sch, t, obs())
            self.assertTrue(due, n)
            sch.started(t, due)
            sch.finished(t + 1.0, {"k": "none"})
            t += fs.NUDGE_COOLDOWN_S                                 # the 60 s cooldown is over
        t, due = self.due_after(sch, t, obs())
        self.assertEqual(due, [])                                    # resting: not listened for, not planned
        t += fs.REST_S
        t, due = self.due_after(sch, t, obs())
        self.assertTrue(due)

    def test_a_step_that_was_applied_resets_the_count(self):
        sch = fs.FixScheduler(nudge=True)
        t = 0.0
        for what in ("none", "applied", "none"):
            t, due = self.due_after(sch, t, obs())
            self.assertTrue(due, what)
            sch.started(t, due)
            sch.finished(t + 1.0, {"k": what}, {"k": ["box"]})
            t += fs.NUDGE_COOLDOWN_S
        t, due = self.due_after(sch, t, obs(sev=12.0))
        self.assertTrue(due)                                         # one "nothing" in a row is not two

    def test_tweak_live_now_ignores_the_rest(self):
        sch = fs.FixScheduler(nudge=True)
        t, due = self.due_after(sch, 0.0, obs())
        sch.started(t, due)
        sch.finished(t, {"k": "none"})
        t, due = self.due_after(sch, t + 61, obs())
        sch.started(t, due)
        sch.finished(t, {"k": "none"})
        self.assertTrue(sch.force(t))


if __name__ == "__main__":
    unittest.main()
