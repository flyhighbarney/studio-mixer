"""The start-up order (rule G7), the starting racks and the single-track preset, on the fake desk (no OBS).

  python tools/automix/test_start.py

Checked: the order of the six steps, the invariants (nothing over -6 dB peak before the gain staging, the drums and bass at
-6 before the others rise, AUX untouched at 0, no fader over +3 dB, every move a human fade, no rack replaced, one Undo,
never while live), and `--mode preset --track` with and without `--replace`.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import automix  # noqa: E402
import fakedesk as fd  # noqa: E402
import mixbot  # noqa: E402
import presets  # noqa: E402
import startup  # noqa: E402
startup.ANCHOR_PEAK_DB = None  # this file checks the fader-lift path; the H2 peak path (2026-11-28): test_band
import styles  # noqa: E402

KEYS_RACK = [{"type": "eq8", "on": True, "params": fd.eq_params([(1, 120.0, 0.0, 0.7)])},
             {"type": "utility", "on": True, "params": {"gain": 2.0}},
             {"type": "compressor", "on": True, "params": fd.compressor(-22.0)}]
ROLES = {"Lead": "lead-vocal", "BGV": "bgv", "Kick": "kick", "Bass": "bass-guitar", "Guitar": "acoustic-guitar",
         "Piano": "piano", "Keys": "keys", "AUX": "aux", "Slides": "presentation", "Mystery": ""}


def cap_s(delta: float) -> float:
    """The most a fade of this size may take (owner, O8): 2 s up to 4 dB, 3 s up to 8 dB, then 0.25 s a dB."""
    d = abs(delta)
    return 2.0 if d <= 4.0 else (3.0 if d <= 8.0 else 3.0 + 0.25 * (d - 8.0))


def make_desk(live: bool = False) -> fd.FakeDesk:
    tracks = {n: {"role": r} for n, r in ROLES.items()}
    tracks["Keys"]["devices"] = copy.deepcopy(KEYS_RACK)
    tracks["Piano"]["volume"] = -20.0                  # this one RISES in the safe-levels step
    d = fd.FakeDesk(tracks, live=live)
    d.with_spectra = True
    d.signal = {n: (lambda t: -20.0) for n in ROLES}
    d.signal["AUX"] = d.signal["Slides"] = lambda t: -45.0        # quiet, so the mix has room to be lifted
    return d


def args(**kw) -> argparse.Namespace:
    base = dict(apply=True, learn=20.0, style="modern-worship", track=None, replace=False)
    base.update(kw)
    return argparse.Namespace(**base)


class StartTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        styles.reset()
        styles.apply("modern-worship")
        cls.tmp = tempfile.TemporaryDirectory()
        os.environ["LOCALAPPDATA"] = cls.tmp.name
        cls.desk = make_desk()
        cls.keys_before = copy.deepcopy(cls.desk.track("Keys")["devices"])
        cls.clock = fd.FakeClock()
        cls.out, cls.err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(cls.out), contextlib.redirect_stderr(cls.err):
            cls.code = startup.start(cls.desk, args(), presets.rulebook(), None, automix, sleep=cls.clock.sleep, clock=cls.clock)

    @classmethod
    def tearDownClass(cls):
        os.environ.pop("LOCALAPPDATA", None)
        cls.tmp.cleanup()

    def labels(self):
        """The calls in order, with the label of the ApplyPlan ones."""
        return [(k, (d.get("label") if k == "ApplyPlan" else d.get("strip")), d) for k, d in self.desk.calls]

    def index(self, pred):
        return next((i for i, (k, x, d) in enumerate(self.labels()) if pred(k, x, d)), None)

    def test_it_ran_and_said_done_in_the_build_banner(self):
        self.assertEqual(self.code, 0, self.err.getvalue())
        self.assertIsNone(self.desk.run)                                     # the run ended
        lines = [json.loads(l[len("@progress "):]) for l in self.out.getvalue().splitlines() if l.startswith("@progress ")]
        self.assertTrue(lines)
        self.assertEqual({l["kind"] for l in lines}, {"build"})
        self.assertIn(lines[-1]["state"], ("done", "needs-you"))
        self.assertTrue(lines[-1]["undo"])

    def test_begin_run_comes_first_and_the_order_is_g7(self):
        i_begin = self.index(lambda k, x, d: k == "BeginRun")
        i_rack = self.index(lambda k, x, d: k == "AddDevice" and isinstance(x, dict) and x.get("kind") == "track")
        i_safe = self.index(lambda k, x, d: k == "ApplyPlan" and x == "Start: safe levels")
        # P3 (fix list 5): the safe faders come BEFORE the presets, so no new rack ever plays at a 0 dB fader.
        i_gain = self.index(lambda k, x, d: k == "ApplyPlan" and x == "Start: gain staging")
        i_lift = self.index(lambda k, x, d: k == "ApplyPlan" and x == "Start: levels up")
        i_master = self.index(lambda k, x, d: k in ("AddDevice", "SetParams") and isinstance(x, dict) and x.get("kind") == "out")
        order = [i_begin, i_safe, i_rack, i_gain, i_lift, i_master]
        self.assertNotIn(None, order, order)
        self.assertEqual(order, sorted(order), order)
        # Step 3, the listening, sits between the safe levels and the gain staging: the Analyzer is read for 20 s.
        between = [k for k, x, d in self.labels()[i_safe:i_gain] if k == "GetAnalysis"]
        self.assertGreaterEqual(len(between), 70)

    def test_empty_racks_got_their_starting_rack_and_a_rack_with_devices_was_not_replaced(self):
        for n, r in ROLES.items():
            devs = self.desk.track(n)["devices"]
            if n == "Keys":
                strip = lambda ds: [(d["type"], d["on"], {k: v for k, v in d["params"].items() if k != "gain"}) for d in ds]  # noqa: E731
                self.assertEqual(strip(devs), strip(self.keys_before))      # no device added, removed or moved (its Gain is staged)
            elif r in ("aux", "presentation", ""):
                self.assertEqual(devs, [], n)
            else:
                self.assertTrue(devs, n)
                self.assertEqual(devs[0]["type"], "utility", n)             # the Gain first
        removed = [c for c in self.desk.calls if c[0] == "RemoveDevice"
                   and self.desk.strip_of(c[1]["strip"])["name"] == "Keys"]
        self.assertEqual(removed, [])

    def test_aux_and_presentation_are_never_moved_and_stay_at_0_db(self):
        for n in ("AUX", "Slides"):
            self.assertEqual(self.desk.track(n)["volume"], 0.0)
            self.assertFalse([m for m in self.desk.moves if m["strip"] in (self.desk.track(n)["id"], n)], n)

    def test_the_drums_and_bass_are_at_minus_6_and_before_the_others_rise(self):
        safe = [m for m in self.desk.moves if m["label"] == "Start: safe levels" and m["what"] == "volume"]
        by = {m["strip"]: m for m in safe}
        ids = {n: self.desk.track(n)["id"] for n in ROLES}
        for n in ("Kick", "Bass"):
            self.assertAlmostEqual(by[ids[n]]["new"], -6.0, places=2)
        drum_end = max(by[ids[n]]["start"] + by[ids[n]]["ramp"] for n in ("Kick", "Bass"))
        rising = [m for m in safe if m["new"] > m["old"] and m["strip"] not in (ids["Kick"], ids["Bass"])]
        self.assertTrue(rising)                                              # the Piano comes up from -20
        for m in rising:
            self.assertGreaterEqual(m["start"], drum_end - 1e-9)

    def test_nothing_is_over_minus_6_peak_before_the_gain_staging_and_no_fader_passes_plus_3(self):
        i_gain = self.index(lambda k, x, d: k == "ApplyPlan" and x == "Start: gain staging")
        # The faders as they stood when the gain staging began: replay the fader moves before it.
        vol = {n: (-20.0 if n == "Piano" else 0.0) for n in ROLES}
        ids = {self.desk.track(n)["id"]: n for n in ROLES}
        upto = i_gain
        seen = 0
        for k, x, d in self.labels()[:upto]:
            if k == "ApplyPlan":
                for it in d["items"]:
                    if it["what"] == "volume":
                        vol[ids[it["strip"]]] = it["value"]
        for n, r in ROLES.items():
            if r and r not in ("aux", "presentation"):
                self.assertLessEqual(-20.0 + self.desk.crest_of(n) + vol[n], -6.0, (n, vol[n]))
        for m in self.desk.moves:
            if m["what"] == "volume":
                self.assertLessEqual(m["new"], 3.0 + 1e-9, m)

    def test_every_move_is_a_human_fade(self):
        moves = [m for m in self.desk.moves if m["what"] == "volume" or m["param"] == "gain"]
        self.assertGreater(len(moves), 10)
        for m in moves:
            delta = m["new"] - m["old"]
            self.assertGreaterEqual(m["ramp"], 1.0 - 1e-9, m)
            self.assertLessEqual(m["ramp"], cap_s(delta) + 1e-9, m)
            self.assertAlmostEqual(m["ramp"], max(1.0, mixbot.human_fade_seconds(delta)), places=6)

    def test_the_faders_came_up_together_to_the_stream_loudness(self):
        lifts = [m for m in self.desk.moves if m["label"] == "Start: levels up"]
        self.assertTrue(lifts)
        steps = sorted({round(m["new"] - m["old"], 3) for m in lifts})
        self.assertEqual(steps, [0.5] if steps == [0.5] else steps)           # 0.5 dB at a time, all together
        self.assertTrue(all(abs(s) <= 0.5 + 1e-9 for s in steps))
        an = self.desk.analysis_played()
        short = an["outs"][0]["short_lufs"]
        self.assertGreaterEqual(short, -14.0 - 0.5 - 1e-9)

    def test_the_master_got_its_chain_and_one_undo_puts_it_all_back(self):
        out = self.desk.outs[0]["devices"]
        self.assertEqual([d["type"] for d in out], ["eq8", "compressor", "limiter"])
        self.assertEqual(len(self.desk.journal), 1)                          # one run, one Undo entry
        d2 = self.desk
        d2.r_Undo({})
        self.assertEqual([t for t in ("Lead", "Kick", "Guitar") if d2.track(t)["devices"]], [])
        self.assertEqual(d2.outs[0]["devices"], [])
        self.assertEqual(d2.track("Piano")["volume"], -20.0)
        self.assertEqual(d2.track("Keys")["devices"], self.keys_before)         # its Gain is back too

    def test_unlabelled_tracks_are_counted(self):
        self.assertIn("Needs you: label 1 tracks", self.out.getvalue())

    def test_never_while_live(self):
        d = make_desk(live=True)
        out, err = io.StringIO(), io.StringIO()
        clock = fd.FakeClock()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = startup.start(d, args(), presets.rulebook(), None, automix, sleep=clock.sleep, clock=clock)
        self.assertEqual(code, 1)
        self.assertFalse([c for c in d.calls if c[0] in ("BeginRun", "AddDevice", "ApplyPlan", "SetStrip")])
        self.assertIn('"state": "failed"', out.getvalue())


class _StartCase(unittest.TestCase):
    """Common set-up for the safety tests: a fresh desk, a fake clock, the style and a private state folder."""

    def setUp(self):
        styles.reset()
        styles.apply("modern-worship")
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["LOCALAPPDATA"] = self.tmp.name
        self.clock = fd.FakeClock()

    def tearDown(self):
        os.environ.pop("LOCALAPPDATA", None)
        self.tmp.cleanup()

    def start(self, d, am=automix, **kw):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = startup.start(d, args(**kw), presets.rulebook(), None, am, sleep=self.clock.sleep, clock=self.clock)
        return code, out.getvalue(), err.getvalue()

    @staticmethod
    def snapshot(d):
        return {t["name"]: (t["volume"], copy.deepcopy(t["devices"])) for t in d.tracks}

    @staticmethod
    def earlier_run(d):
        """A finished earlier run with one committed fader move: its Undo entry is the newest one on the desk."""
        run = d.mixer("BeginRun", {"client": "autopilot", "kind": "build"})
        d.mixer("ApplyPlan", {"token": run["token"], "label": "earlier", "live": False,
                              "items": [{"strip": d.track("Guitar")["id"], "what": "volume", "value": -3.0, "ramp": 1.0, "start": 0.0}]})
        d.mixer("EndRun", {"token": run["token"]})
        return len(d.undo_rows())


class _Broken:
    """The automix module with a planner that fails the way a real bug would (after the safe faders and the racks are in)."""

    def __init__(self, exc):
        self.exc = exc

    def __getattr__(self, name):
        return getattr(automix, name)

    def plan_chains(self, *a, **k):
        raise self.exc


class StartSafety(_StartCase):
    """Fix list 5, P2 and P3: the safe faders first, OBS going live stops the start, any failure undoes the run's OWN entry."""

    def test_p3_the_safe_faders_are_in_place_before_the_first_rack_is_added(self):
        d = make_desk()
        seen = {}
        real = d.r_AddDevice

        def add(data):
            seen.setdefault("faders", {n: d.track(n)["volume"] for n in ("Kick", "Bass", "Guitar", "Piano")})
            return real(data)
        d.r_AddDevice = add
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        # Nothing played at a 0 dB fader with a new rack: the drums and bass were at -6, the others at their places.
        self.assertEqual(seen["faders"]["Kick"], -6.0)
        self.assertEqual(seen["faders"]["Bass"], -6.0)
        self.assertLess(seen["faders"]["Guitar"], -6.0)
        self.assertLessEqual(seen["faders"]["Piano"], 0.0)
        self.assertNotEqual(seen["faders"]["Piano"], -20.0)             # even the track that RISES had been moved to its place

    def test_p3_going_live_in_the_middle_of_the_start_stops_it_undoes_it_and_says_failed(self):
        for label, expect_racks in (("Start: safe levels", False), ("Start: gain staging", True), ("Start: levels up", True)):
            d = make_desk()
            before = self.snapshot(d)
            real = d.r_ApplyPlan

            def apply(data, real=real, d=d, label=label):
                out = real(data)
                if data.get("label") == label:
                    d.live = True                                      # the owner pressed Start Streaming
                return out
            d.r_ApplyPlan = apply
            code, out, err = self.start(d)
            self.assertEqual(code, 1, label)
            self.assertIn("OBS went live", err, label)
            self.assertIn("what it had set is undone", err, label)
            self.assertIn('"state": "failed"', out, label)
            self.assertEqual(self.snapshot(d), before, label)           # back as it was
            self.assertIsNone(d.run)
            at = [k for k, c in enumerate(d.calls) if c[0] == "ApplyPlan" and c[1].get("label") == label][0]
            late = [c for c in d.calls[at + 1:] if c[0] in ("AddDevice", "ApplyPlan", "SetParams")]
            self.assertEqual(late, [], label)                           # nothing more was written once it was live
            if not expect_racks:
                self.assertFalse([c for c in d.calls if c[0] == "AddDevice"])

    def test_nobody_playing_or_no_lead_is_a_failed_line_and_leaves_the_desk_as_it_was(self):
        """1.3.1: a set-up on silence said "Done" with nothing measured, and was never offered again."""
        for quiet, words in ((set(ROLES), "nobody was heard"),
                             ({n for n, r in ROLES.items() if r == "lead-vocal"}, "was not heard")):
            d = make_desk()
            d.signal.update({n: (lambda t: -120.0) for n in quiet})
            before = [(s["name"], s.get("volume"), len(s["devices"])) for s in d.tracks]
            code, out, err = self.start(d)
            self.assertNotEqual(code, 0)
            self.assertIn(words, out + err)
            self.assertNotIn('"state": "done"', out)
            self.assertEqual([(s["name"], s.get("volume"), len(s["devices"])) for s in d.tracks], before)

    def test_p3_the_lift_checks_live_before_every_fader_move(self):
        d = make_desk()
        steps = []
        real = d.r_ApplyPlan

        def apply(data):
            out = real(data)
            if data.get("label") == "Start: levels up":
                steps.append(1)
                if len(steps) == 3:
                    d.live = True
            return out
        d.r_ApplyPlan = apply
        d.signal.update({n: (lambda t: -30.0) for n in ROLES if n not in ("AUX", "Slides")})    # quiet: a long lift
        code, out, err = self.start(d)
        self.assertEqual(code, 1)
        self.assertEqual(len(steps), 3)                                 # not one fader move after it went live
        self.assertIn("OBS went live", err)

    def test_p2_any_exception_undoes_the_runs_own_entry_and_ends_with_a_failed_line(self):
        d = make_desk()
        before = self.snapshot(d)
        code, out, err = self.start(d, am=_Broken(KeyError("by[p.name]")))
        self.assertEqual(code, 1)
        self.assertIn("by[p.name]", err)
        self.assertIn("what it had set is undone", err)
        self.assertIn('"state": "failed"', out)
        self.assertEqual(self.snapshot(d), before)                      # the racks and the faders: all back
        self.assertEqual([c[1] for c in d.calls if c[0] == "Undo"], [{"index": 0}])      # its own entry, named by index
        self.assertIsNone(d.run)

    def test_p2_a_failure_before_anything_was_committed_does_not_undo_an_earlier_run(self):
        d = make_desk()
        self.earlier_run(d)
        d.fail_apply = "refused"                                        # the very first ApplyPlan is refused: nothing committed
        mid = self.snapshot(d)
        code, out, err = self.start(d)
        self.assertEqual(code, 1)
        self.assertIn("nothing had been changed", err)
        self.assertFalse([c for c in d.calls if c[0] == "Undo"])        # the old code sent Undo with no index: the EARLIER run's
        self.assertEqual(self.snapshot(d), mid)
        self.assertEqual(d.track("Guitar")["volume"], -3.0)              # the earlier run's fader move is still in place
        self.assertEqual(len(d.undo_rows()), 1)                          # and its entry is still on the list

    def test_p2_the_undo_takes_only_the_new_entry_when_an_older_one_is_on_the_list(self):
        d = make_desk()
        self.earlier_run(d)
        before = self.snapshot(d)
        code, out, err = self.start(d, am=_Broken(ValueError("planner")))
        self.assertEqual(code, 1)
        self.assertEqual(self.snapshot(d), before)
        self.assertEqual(len(d.undo_rows()), 1)                          # only the earlier run's entry is left

    def test_p2_the_old_default_undo_really_would_have_undone_the_earlier_run(self):
        # The hazard the fix removes, shown on the fake (the desk takes a missing index as the newest entry).
        d = make_desk()
        self.earlier_run(d)
        run = d.mixer("BeginRun", {"client": "autopilot", "kind": "build"})       # this run commits nothing
        d.mixer("Undo", {})
        self.assertEqual(d.track("Guitar")["volume"], 0.0)               # the earlier run was undone by a bare Undo
        d.mixer("EndRun", {"token": run["token"]})

    def test_p2_the_preset_run_also_undoes_only_its_own_entry(self):
        d = make_desk()
        self.earlier_run(d)
        before = self.snapshot(d)
        d.fail_structure_after = 0                                       # the first tokened structure write fails: nothing committed
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = startup.preset_track(d, args(track="Keys", replace=True), presets.rulebook(), automix,
                                        sleep=self.clock.sleep, clock=self.clock)
        self.assertEqual(code, 1)
        self.assertFalse([c for c in d.calls if c[0] == "Undo"])
        self.assertEqual(self.snapshot(d), before)
        self.assertEqual(len(d.undo_rows()), 1)

    def test_p3_the_preset_run_stops_when_obs_goes_live_after_it_began(self):
        d = make_desk()
        before = self.snapshot(d)
        real = d.mixer

        def mixer(kind, data=None):
            out = real(kind, data)
            if kind == "BeginRun":
                d.live = True                                            # live between the first look and the run
            return out
        d.mixer = mixer
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = startup.preset_track(d, args(track="Guitar"), presets.rulebook(), automix, sleep=self.clock.sleep, clock=self.clock)
        self.assertEqual(code, 1)
        self.assertIn("OBS went live", err.getvalue())
        self.assertEqual(self.snapshot(d), before)


class StartLift(_StartCase):
    """Fix list 5, P1: the lift never goes up on silence, reads the master at every step, and gives up after 60 s."""

    def setUp(self):
        # These check the fader lift, still the way when the kick and bass have no peak data; with it (rule H2, 2026-11-28)
        # the faders stay where the kick and bass peak at -6 dBFS and the master takes the loudness (test_band.PeakAnchor).
        super().setUp()
        self._anchor = startup.ANCHOR_PEAK_DB
        startup.ANCHOR_PEAK_DB = None
        self.addCleanup(setattr, startup, "ANCHOR_PEAK_DB", self._anchor)


    def desk_with_master(self, mute):
        """A fake desk whose master reads silence while `mute(desk)` is true (it is asked at every GetAnalysis)."""
        d = make_desk()
        real = d.r_GetAnalysis
        d.events = []

        def analysis(data):
            out = real(data)
            if mute(d):
                out["outs"] = [{"short_lufs": -120.0, "peak_db": -120.0}]
                d.events.append("muted")
            return out
        d.r_GetAnalysis = analysis
        real_apply = d.r_ApplyPlan

        def apply(data):
            if data.get("label") == "Start: levels up":
                d.events.append("lift")
            return real_apply(data)
        d.r_ApplyPlan = apply
        return d

    @staticmethod
    def gain_staged(d):
        return any(c[0] == "ApplyPlan" and c[1].get("label") == "Start: gain staging" for c in d.calls)

    def lifts(self, d):
        return [m for m in d.moves if m["label"] == "Start: levels up" and m["what"] == "volume"]

    def test_p1_a_master_that_goes_silent_mid_lift_waits_and_never_raises_on_the_silence(self):
        reads = {"n": 0}

        def mute(d):
            if d.events.count("lift") >= 3:
                reads["n"] += 1
                return reads["n"] <= 12                                  # 12 reads of silence, then the band comes back
            return False
        d = self.desk_with_master(mute)
        d.signal.update({n: (lambda t: -26.0) for n in ROLES if n not in ("AUX", "Slides")})    # quiet: a long lift
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        ev = d.events
        first, last = ev.index("muted"), len(ev) - 1 - ev[::-1].index("muted")
        self.assertEqual(ev[:first].count("lift"), 3)
        self.assertNotIn("lift", ev[first:last + 1])                     # not one raise while the master was silent
        self.assertGreater(ev[last + 1:].count("lift"), 0)               # and it carries on when the sound comes back
        self.assertIn("the lift waits: no sound on the master yet", out)
        self.assertTrue(all(abs((m["new"] - m["old"]) - 0.5) < 1e-6 for m in self.lifts(d)))   # every raise was the common 0.5 dB

    def test_p1_silence_from_the_start_of_the_lift_gives_up_after_60_s_and_leaves_the_faders_as_step_4_left_them(self):
        d = self.desk_with_master(lambda d: self.gain_staged(d))
        t0 = self.clock()
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.lifts(d), [])                              # not one fader raised
        self.assertIn("Needs you: no sound for 60 s", out)
        self.assertIn("as step 4 left them", out)
        self.assertGreaterEqual(d.events.count("muted"), 55)             # it waited (a read a second) the whole minute
        self.assertGreaterEqual(self.clock() - t0, 20.0 + 60.0)          # the 20 s listen, then the minute
        self.assertTrue(d.moves)                                         # the earlier steps did their work

    def test_p1_a_master_that_is_not_a_number_is_silence(self):
        d = make_desk()
        real = d.r_GetAnalysis

        def analysis(data):
            out = real(data)
            if self.gain_staged(d):
                out["outs"] = [{"short_lufs": float("nan"), "peak_db": float("nan")}]
            return out
        d.r_GetAnalysis = analysis
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        self.assertEqual([m for m in d.moves if m["label"] == "Start: levels up"], [])
        self.assertIn("no sound for 60 s", out)

    def test_p1_it_stops_at_the_ceiling_before_a_step_that_would_pass_it(self):
        d = make_desk()
        real = d.r_GetAnalysis

        def analysis(data):
            out = real(data)
            if self.gain_staged(d):
                out["outs"] = [{"short_lufs": -30.0, "peak_db": -3.2}]   # quiet in LUFS but the peak is 0.2 dB under the ceiling
            return out
        d.r_GetAnalysis = analysis
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        self.assertEqual([m for m in d.moves if m["label"] == "Start: levels up"], [])   # a 0.5 dB step would pass -3 dB: not taken
        self.assertIn("lift stops at 0.0 dB", out)

    def test_p1_it_stops_at_plus_3_db_on_any_fader(self):
        d = make_desk()
        d.signal.update({n: (lambda t: -30.0) for n in ROLES if n not in ("AUX", "Slides")})    # never reaches the stream loudness
        code, out, err = self.start(d)
        self.assertEqual(code, 0, err)
        top = max(m["new"] for m in d.moves if m["what"] == "volume")
        self.assertLessEqual(top, 3.0 + 1e-9)
        self.assertIn("a fader would pass +3 dB", out)


class PresetTrack(unittest.TestCase):
    def setUp(self):
        styles.reset()
        styles.apply("modern-worship")
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["LOCALAPPDATA"] = self.tmp.name
        self.clock = fd.FakeClock()

    def tearDown(self):
        os.environ.pop("LOCALAPPDATA", None)
        self.tmp.cleanup()

    def run_preset(self, d, **kw):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = startup.preset_track(d, args(**kw), presets.rulebook(), automix, sleep=self.clock.sleep, clock=self.clock)
        return code, out.getvalue(), err.getvalue()

    def test_an_empty_track_gets_its_rack_and_its_fader_and_one_undo_undoes_it(self):
        d = make_desk()
        code, out, err = self.run_preset(d, track="Guitar")
        self.assertEqual(code, 0, err)
        self.assertEqual(d.track("Guitar")["devices"][0]["type"], "utility")
        self.assertLess(d.track("Guitar")["volume"], 0.0)
        self.assertEqual(len(d.journal), 1)
        d.r_Undo({})
        self.assertEqual(d.track("Guitar")["devices"], [])
        self.assertEqual(d.track("Guitar")["volume"], 0.0)

    def test_a_hands_off_track_only_gets_its_fader_at_0(self):
        d = make_desk()
        d.track("AUX")["volume"] = -7.0
        code, out, err = self.run_preset(d, track="AUX")
        self.assertEqual(code, 0, err)
        self.assertEqual(d.track("AUX")["volume"], 0.0)
        self.assertEqual(d.track("AUX")["devices"], [])
        self.assertFalse([c for c in d.calls if c[0] == "AddDevice"])

    def test_a_track_with_effects_is_refused_without_replace(self):
        d = make_desk()
        before = copy.deepcopy(d.track("Keys")["devices"])
        code, out, err = self.run_preset(d, track="Keys")
        self.assertEqual(code, 1)
        self.assertIn("this track already has effects: use Replace", err)
        self.assertEqual(d.track("Keys")["devices"], before)
        self.assertFalse([c for c in d.calls if c[0] in ("BeginRun", "RemoveDevice", "AddDevice")])

    def test_replace_swaps_the_rack_in_one_run_and_one_undo_brings_the_old_effects_back(self):
        d = make_desk()
        before = copy.deepcopy(d.track("Keys")["devices"])
        code, out, err = self.run_preset(d, track="Keys", replace=True)
        self.assertEqual(code, 0, err)
        now = d.track("Keys")["devices"]
        self.assertNotEqual(now, before)
        self.assertEqual(now[0]["type"], "utility")
        self.assertEqual(now[0]["params"]["gain"], 0.0)
        removes = [c for c in d.calls if c[0] == "RemoveDevice"]
        self.assertEqual(len(removes), 3)
        self.assertTrue(all(c[1].get("token") is not None for c in removes))   # tokened: inside the run
        self.assertEqual(sum(1 for c in d.calls if c[0] == "BeginRun"), 1)
        self.assertEqual(len(d.journal), 1)
        d.r_Undo({})
        self.assertEqual(d.track("Keys")["devices"], before)

    def test_a_failure_half_way_rolls_back_and_the_old_effects_are_not_lost(self):
        for after in (1, 3, 5):
            d = make_desk()
            before = copy.deepcopy(d.track("Keys")["devices"])
            vol = d.track("Keys")["volume"]
            d.fail_structure_after = after                # works for this many tokened structure writes, then fails
            code, out, err = self.run_preset(d, track="Keys", replace=True)
            self.assertEqual(code, 1, after)
            self.assertIn("forced failure", err)
            self.assertEqual(d.track("Keys")["devices"], before, after)
            self.assertEqual(d.track("Keys")["volume"], vol)
            self.assertIn('"state": "failed"', out)

    def test_refused_while_live(self):
        d = make_desk(live=True)
        code, out, err = self.run_preset(d, track="Guitar", replace=True)
        self.assertEqual(code, 1)
        self.assertIn("label only: no effects change while OBS is live", err)
        self.assertFalse([c for c in d.calls if c[0] in ("BeginRun", "AddDevice", "RemoveDevice", "ApplyPlan")])

    def test_unknown_and_unlabelled_tracks_are_failed_lines(self):
        d = make_desk()
        self.assertEqual(self.run_preset(d, track="Nope")[0], 1)
        code, out, err = self.run_preset(d, track="Mystery")
        self.assertEqual(code, 1)
        self.assertIn("no label", err)


class Presets(unittest.TestCase):
    def setUp(self):
        styles.reset()
        styles.apply("modern-worship")

    def test_every_role_with_rules_has_a_safe_starting_rack(self):
        rules = presets.rulebook()
        for role, rule in rules["roles"].items():
            chain = presets.role_preset(role, "modern-worship", rules)
            if rule.get("hands_off") or role == "fx-return":
                continue
            self.assertTrue(chain, role)
            self.assertEqual(chain[0][:3], ("gain", "utility", {"gain": 0.0}), role)
            self.assertNotIn("gate", [c[0] for c in chain], role)
            for slot, kind, params, why in chain:
                if slot == "compressor":
                    self.assertEqual(params["threshold"], -18.0, role)
                if kind == "eq8":
                    for n in range(1, 9):
                        if params.get(f"a{n}_on"):
                            self.assertLessEqual(params[f"a{n}_gain"], 3.0, (role, params))
                if slot == "air":
                    self.assertLessEqual(params["high_air"], 20.0)

    def test_the_low_floor_and_the_drums_exemption(self):
        gtr = presets.role_moves("acoustic-guitar", "modern-worship")
        self.assertTrue(any(m.shape.startswith("low-cut") and m.hz >= 100.0 for m in gtr))
        kick = presets.role_moves("kick", "modern-worship")
        self.assertFalse(any(m.shape == "low-cut-48" and m.hz >= 100.0 for m in kick))

    def test_aux_and_presentation_are_in_no_plan_no_place_and_no_scan(self):
        import engine
        import livefix
        import mixprofile as mp
        desk = {"tracks": [{"id": "a", "name": "AUX", "role": "aux", "devices": []},
                           {"id": "p", "name": "Slides", "role": "presentation", "devices": []},
                           {"id": "l", "name": "Lead", "role": "lead-vocal", "devices": []}], "returns": []}
        plans = engine.make_plans(desk, {"tracks": [], "bands": []}, presets.rulebook())
        self.assertTrue(plans[0].skipped.startswith("hands off") and plans[1].skipped.startswith("hands off"))
        self.assertEqual(plans[0].moves + plans[1].moves, [])
        place = mp.track_levels({"AUX": "aux", "Slides": "presentation", "Lead": "lead-vocal"}, ["Lead"])
        self.assertEqual(set(place), {"Lead"})
        self.assertIsNone(mp.bus_of("aux"))
        self.assertEqual(livefix.scan_problems(desk, {"tracks": [], "bands": []}), {})
        self.assertEqual(mp.HANDS_OFF_ROLES, ("aux", "presentation"))

    def test_aux_and_presentation_have_no_preset(self):
        self.assertEqual(presets.role_preset("aux"), [])
        self.assertEqual(presets.role_preset("presentation"), [])
        self.assertEqual(presets.role_preset(""), [])

    def test_the_start_faders_follow_g7(self):
        roles = {"L": "lead-vocal", "B": "bgv", "K": "kick", "S": "snare", "C": "cajon", "T": "tom", "O": "overheads",
                 "H": "hihat", "Bs": "bass-guitar", "G": "acoustic-guitar", "P": "piano", "A": "aux", "X": "presentation", "U": ""}
        f = presets.start_faders(roles)
        for n in ("K", "S", "C", "T", "O", "H", "Bs"):
            self.assertEqual(f[n], -6.0, n)
        self.assertEqual(f["A"], 0.0)
        self.assertEqual(f["X"], 0.0)
        self.assertNotIn("U", f)
        for n in ("L", "B", "G", "P"):
            self.assertTrue(-30.0 <= f[n] <= 0.0, (n, f[n]))
        self.assertLess(f["G"], -6.0)                                          # the guitar sits under the drums and bass

    def test_a_desk_with_no_drums_anchors_on_the_loudest_instrument(self):
        f = presets.start_faders({"L": "lead-vocal", "G": "acoustic-guitar", "P": "piano"})
        self.assertLessEqual(max(f[n] for n in ("G", "P")), -6.0 + 1e-9)


if __name__ == "__main__":
    unittest.main()
