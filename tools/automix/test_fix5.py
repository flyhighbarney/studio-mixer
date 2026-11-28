"""Fix list 5 (2026-11-27): the modelled engine in fakedesk.py as the engine decisions D8-D12 describe it, the mix bot's
rebase (P4), the "EQ is full" note and rest (P5), the Copilot's seam to the engine (P6), and the planner's memory and
threads (P8).

  python tools/automix/test_fix5.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import threading
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import copilot as cp  # noqa: E402
import fakedesk as fd  # noqa: E402
import fixsched as fs  # noqa: E402
import livefix as lf  # noqa: E402
import mixbot as mb  # noqa: E402
import rackmodel as rm  # noqa: E402
import styles  # noqa: E402
import test_mixbot as tmb  # noqa: E402
import test_service as ts  # noqa: E402


# ---------------------------------------------------------------- the modelled engine (D8-D12)

def engine_desk(tracks: dict, crest: dict | None = None, signal: dict | None = None, profile: str = "assist"):
    """A fake desk with the engine on in `profile`; tracks name -> {role, volume?}; rules: the first is the lead (vocal),
    the others are managed instruments unless `vocal` is given."""
    d = fd.FakeDesk(tracks, live=True)
    d.crest = dict(crest or {})
    d.signal = dict(signal or {})
    rules = []
    for i, (name, t) in enumerate(tracks.items()):
        lead = bool(t.get("lead"))
        rules.append({"index": i, "managed": not lead and not t.get("hands_off"), "lead": lead, "vocal": bool(t.get("vocal", lead)),
                      "place": 0.0, "hands_off": bool(t.get("hands_off"))})
    d.mixer("SetCopilot", {"on": True, "profile": profile, "alone_s": 2.0, "tracks": rules})
    return d


def run(d: fd.FakeDesk, seconds: float) -> None:
    d.advance(seconds)


def rep(d: fd.FakeDesk, name: str) -> dict:
    return next(r for r in d.mixer("GetCopilot")["tracks"] if r["name"] == name)


def loud_guitar_desk(**kw):
    """A lead and a guitar whose peaks (crest 19 dB) average -3 dBFS: the too-loud rule cuts it by 3.5 dB at 3 s."""
    return engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Gtr": {"role": "electric-guitar"}},
                       crest={"Gtr": 19.0}, signal={"Lead": lambda t: -20.0, "Gtr": lambda t: -22.0}, **kw)


class SetHoldReference(unittest.TestCase):
    """D8: the reference R is the slow level + the fader and EXCLUDES the automatic gain."""

    def test_the_reference_excludes_a_too_loud_cut_that_is_on_when_it_is_taken(self):
        # THE test that fails if the fake's set-hold reference includes the gain (the engine's did, before D8).
        d = loud_guitar_desk()
        run(d, 36.0)                                                    # past the 30 s warm-up
        r = rep(d, "Gtr")
        self.assertTrue(r["warm"])
        self.assertTrue(r["too_loud"])
        self.assertLess(r["auto_db"], -3.0)                             # the cut is on (about -3.5 dB) when R was taken
        self.assertIsNotNone(r["ref_db"])
        natural = r["slow_db"] + d.track("Gtr")["volume"]
        self.assertAlmostEqual(r["ref_db"], natural, delta=0.3)         # R = slow level + fader
        self.assertGreater(r["ref_db"], natural + r["auto_db"] + 3.0)   # a reference with the gain in it would sit 3.5 dB lower

    def test_the_track_returns_to_its_true_level_when_the_source_gets_quieter(self):
        level = {"v": -22.0}
        d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Gtr": {"role": "electric-guitar"}}, crest={"Gtr": 19.0},
                        signal={"Lead": lambda t: -20.0, "Gtr": lambda t: level["v"]})
        run(d, 40.0)
        self.assertTrue(rep(d, "Gtr")["too_loud"])
        level["v"] = -34.0                                               # the part gets 12 dB quieter: no longer a mistake
        run(d, 120.0)
        r = rep(d, "Gtr")
        self.assertFalse(r["too_loud"])                                  # released on the normal gain, not on the eased average
        # The set hold now lifts the quiet part back toward its set level inside its +4 dB range, never a stale cut.
        self.assertGreater(r["auto_db"], -1.0)

    def test_the_too_loud_release_looks_at_the_normal_gain_not_the_eased_average(self):
        # A guitar held at -6.5 dB average by the cut: the eased average never falls under -7, so a release on IT would
        # never come. The release is u + the gain the normal rules want < -7 (C3 of the review).
        level = {"v": -22.0}
        d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Gtr": {"role": "electric-guitar"}}, crest={"Gtr": 19.0},
                        signal={"Lead": lambda t: -20.0, "Gtr": lambda t: level["v"]}, profile="assist")
        run(d, 10.0)
        r = rep(d, "Gtr")
        self.assertTrue(r["too_loud"])
        self.assertAlmostEqual(r["peak_avg_db"], -6.5, delta=0.7)       # eased to the aim
        run(d, 20.0)
        self.assertTrue(rep(d, "Gtr")["too_loud"])                       # steady: it does not flicker off at -6.5
        level["v"] = -25.0                                               # 3 dB quieter at the source: u = -6, normal ~ 0: still on
        run(d, 20.0)
        self.assertTrue(rep(d, "Gtr")["too_loud"])
        level["v"] = -33.0                                               # u = -14: even the normal gain (+4) sits under -7
        run(d, 30.0)
        self.assertFalse(rep(d, "Gtr")["too_loud"])

    def test_a_chorus_4_db_up_is_still_held(self):
        louder = {"v": -30.0}
        d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Pno": {"role": "piano"}},
                        signal={"Lead": lambda t: -20.0, "Pno": lambda t: louder["v"]})
        run(d, 40.0)
        self.assertAlmostEqual(rep(d, "Pno")["auto_db"], 0.0, places=6)
        louder["v"] = -26.0                                              # +4 dB for a long time (a chorus)
        run(d, 60.0)
        self.assertLess(rep(d, "Pno")["auto_db"], -2.0)                  # the hold brings it back toward the set level

    def test_the_reference_is_retaken_when_the_operator_touches_the_fader(self):
        d = loud_guitar_desk()
        run(d, 36.0)
        before = rep(d, "Gtr")["ref_db"]
        d.operator_fader("Gtr", -5.0)
        run(d, 3.0)
        after = rep(d, "Gtr")
        self.assertAlmostEqual(after["ref_db"], before - 5.0, delta=0.4)   # slow level + the NEW fader, the cut not in it
        self.assertEqual(after["touched"], 1)

    def test_the_reference_is_retaken_on_rebase_and_when_the_phase_becomes_between(self):
        d = loud_guitar_desk()
        run(d, 36.0)
        d.track("Gtr")["volume"] = -3.0                                  # moved without the operator's hand (a preset, a recall)
        self.assertEqual(rep(d, "Gtr")["touched"], 0)                    # D11: not a touch
        stale = rep(d, "Gtr")["ref_db"]
        d.mixer("SetCopilot", {"tracks": [{"index": 1, "rebase": True, "managed": True, "lead": False, "vocal": False, "place": 0.0}]})
        run(d, 2.0)
        self.assertAlmostEqual(rep(d, "Gtr")["ref_db"], stale - 3.0, delta=0.4)
        d.track("Gtr")["volume"] = -6.0
        d.mixer("SetCopilot", {"phase": "between"})                       # a new song: a new set level
        run(d, 2.0)
        self.assertAlmostEqual(rep(d, "Gtr")["ref_db"], stale - 6.0, delta=0.5)
        again = rep(d, "Gtr")["ref_db"]
        d.mixer("SetCopilot", {"phase": "between"})                       # the same phase again is not a new one
        d.track("Gtr")["volume"] = -9.0
        run(d, 2.0)
        self.assertAlmostEqual(rep(d, "Gtr")["ref_db"], again, delta=0.2)


class WarmAndLoneSpeaker(unittest.TestCase):
    """D9: warm after 30 s of playing. D10: a lone speaker acts before warm."""

    def test_warm_at_30_s_not_before(self):
        d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Pno": {"role": "piano"}},
                        signal={"Lead": lambda t: -20.0, "Pno": lambda t: -26.0})
        run(d, 28.5)
        self.assertFalse(rep(d, "Pno")["warm"])
        run(d, 3.0)
        self.assertTrue(rep(d, "Pno")["warm"])

    def test_a_lone_speaker_is_brought_up_before_it_is_warm_in_both_profiles(self):
        for profile in ("assist", "engineer"):
            d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "PR": {"role": "bgv", "vocal": True}},
                            signal={"Lead": lambda t: -20.0 if t < 8.0 else None, "PR": lambda t: None if t < 8.0 else -32.0},
                            profile=profile)
            run(d, 24.0)
            r = rep(d, "PR")
            self.assertFalse(r["warm"], profile)                         # it has played 16 s: not warm
            self.assertTrue(r["alone"], profile)
            self.assertGreater(r["auto_db"], 5.0, profile)               # a lone speaker is safety, not riding: no 30 s wait

    def test_the_engineer_rides_no_place_before_warm_but_does_after(self):
        d = engine_desk({"Lead": {"role": "lead-vocal", "lead": True}, "Pno": {"role": "piano"}},
                        signal={"Lead": lambda t: -20.0, "Pno": lambda t: -36.0}, profile="engineer")
        run(d, 25.0)
        self.assertAlmostEqual(rep(d, "Pno")["auto_db"], 0.0, places=6)
        run(d, 40.0)
        self.assertGreater(rep(d, "Pno")["auto_db"], 1.0)


class OperatorOnly(unittest.TestCase):
    """D11: `touched` and `loud_intended` come only from the operator's hand."""

    def test_a_plan_a_run_s_strip_write_and_a_copilot_write_are_not_a_touch(self):
        d = loud_guitar_desk()
        run(d, 10.0)
        run_ = d.mixer("BeginRun", {"client": "autopilot", "kind": "build"})
        gid = d.track("Gtr")["id"]
        d.mixer("ApplyPlan", {"token": run_["token"], "label": "x", "live": False,
                              "items": [{"strip": gid, "what": "volume", "value": 4.0, "ramp": 1.0, "start": 0.0}]})
        d.mixer("SetStrip", {"token": run_["token"], "strip": {"kind": "track", "index": 1}, "volume": 4.5})
        d.mixer("EndRun", {"token": run_["token"]})
        d.mixer("SetStrip", {"origin": "copilot", "strip": {"kind": "track", "index": 1}, "volume": 5.0})
        run(d, 6.0)
        r = rep(d, "Gtr")
        self.assertEqual(r["touched"], 0)
        self.assertFalse(r["loud_intended"])
        self.assertTrue(r["too_loud"])                                   # still a mistake: the guitar is eased, not left alone

    def test_the_operators_raise_makes_it_intended_and_a_lowering_does_not(self):
        d = loud_guitar_desk()
        run(d, 10.0)
        self.assertTrue(rep(d, "Gtr")["too_loud"])
        d.operator_fader("Gtr", 3.0)                                     # raised by hand: loud on purpose
        run(d, 5.0)
        r = rep(d, "Gtr")
        self.assertTrue(r["loud_intended"])
        self.assertFalse(r["too_loud"])
        d2 = loud_guitar_desk()
        run(d2, 10.0)
        d2.operator_fader("Gtr", -4.0)                                   # lowered by hand: not an intention to be loud
        run(d2, 5.0)
        self.assertFalse(rep(d2, "Gtr")["loud_intended"])


class RoleChangeBumpsTheStructure(unittest.TestCase):
    """D12: a label change bumps structure_rev, and the runner reads the desk again at once (P6)."""

    def test_setstrip_with_a_role_bumps_structure_rev(self):
        d = loud_guitar_desk()
        was = d.mixer("GetCopilot")["structure_rev"]
        d.mixer("SetStrip", {"strip": {"kind": "track", "index": 1}, "role": "aux"})
        self.assertEqual(d.mixer("GetCopilot")["structure_rev"], was + 1)
        d.mixer("SetStrip", {"strip": {"kind": "track", "index": 1}, "role": "aux"})          # the same label: no change
        self.assertEqual(d.mixer("GetCopilot")["structure_rev"], was + 1)

    def test_the_runner_reads_the_desk_at_once_when_a_track_is_relabelled_and_sends_hands_off(self):
        r = ts.Rig(ts.BAND7, ts.at_place(ts.BAND7))
        try:
            t = 3.0
            r.run_to(t)
            seen = r.pilot.refreshes
            while r.pilot.refreshes == seen and t < 12.0:                # step until a refresh has just happened
                t += 0.5
                r.run_to(t)
            n0 = r.pilot.refreshes
            self.assertGreater(n0, seen)
            r.run_to(t + 0.5)                                           # one more pass, inside the 2.5 s refresh period
            self.assertEqual(r.pilot.refreshes, n0)
            r.desk.mixer("SetStrip", {"strip": {"kind": "track", "index": r.i("BGV1")}, "role": "aux"})
            r.run_to(t + 1.0)                                           # the very next pass
            self.assertEqual(r.pilot.refreshes, n0 + 1)
            last = [q for q in r.desk.engine.requests if "tracks" in q][-1]
            self.assertTrue(next(t for t in last["tracks"] if t["index"] == r.i("BGV1")).get("hands_off"))
        finally:
            r.close()

    def test_the_fader_comes_from_the_desk_when_the_engine_does_not_report_fader_db(self):
        r = ts.Rig(ts.BAND7, ts.at_place(ts.BAND7))
        try:
            seen = []
            real = r.pilot.bot.decide

            def spy(state):
                seen.append({t.name: t.volume for t in state.tracks})
                return real(state)
            r.pilot.bot.decide = spy
            rep0 = r.desk.engine.report

            def report():
                x = rep0()
                for t in x["tracks"]:
                    t.pop("fader_db", None)                               # an older plug-in
                return x
            r.desk.engine.report = report
            r.desk.track("Piano")["volume"] = -7.5
            r.run_to(5.0)
            self.assertEqual(seen[-1]["Piano"], -7.5)
        finally:
            r.close()


# ---------------------------------------------------------------- P4: the rebase and the adopted set

class RebaseSurvivesTheColdReturn(unittest.TestCase):
    def setup_gap_with_a_cold_track(self):
        b = tmb.Bot()
        base = b.place("Keys")
        b.by["Keys"].touched += 1
        b.by["Keys"].level_lu = base - 3.0
        b.pass_()
        self.assertIn("Keys", b.bot.adopted)
        b.by["Bass"].playing, b.by["Bass"].warm = True, False         # a part that has not played 30 s yet
        return b, base

    def test_a_gap_in_the_start_up_hold_still_sends_the_rebase_and_keeps_the_adopted_set(self):
        b, base = self.setup_gap_with_a_cold_track()
        o = b.pass_("between")
        self.assertTrue(b.bot.cold_said)                                # the cold-start return was taken
        self.assertEqual(o.rebase, ["Keys"])
        req = {r["index"]: r for r in o.request_tracks()}
        self.assertTrue(req[b.order("Keys").index].get("rebase"))       # the order CARRIES it
        self.assertIn("Keys", b.bot.adopted)                            # not cleared before it went out

    def test_it_is_offered_again_until_the_caller_says_it_went_out_and_then_it_is_done(self):
        b, base = self.setup_gap_with_a_cold_track()
        o = b.pass_("between")
        o2 = b.pass_("between")                                          # the send failed: nothing was confirmed
        self.assertEqual(o2.rebase, ["Keys"])
        self.assertIn("Keys", b.bot.adopted)
        b.by["Bass"].warm = True                                         # now it is warm: the normal path
        o3 = b.pass_("between")
        self.assertEqual(o3.rebase, ["Keys"])
        self.assertTrue(b.order("Keys").rebase)
        b.bot.sent(o3)                                                   # sent
        self.assertNotIn("Keys", b.bot.adopted)
        o4 = b.pass_("between")
        self.assertEqual(o4.rebase, [])
        self.assertNotIn("rebase", {k for r in o4.request_tracks() for k in r})

    def test_a_touch_after_the_gap_is_not_cleared_by_an_earlier_send(self):
        b, base = self.setup_gap_with_a_cold_track()
        o = b.pass_("between")
        b.by["Piano"].touched += 1                                       # a second track touched after the gap
        b.by["Bass"].warm = True
        o2 = b.pass_("between")
        b.bot.sent(o2)
        self.assertIn("Piano", b.bot.adopted)                            # only the names the order carried are cleared
        self.assertNotIn("Keys", b.bot.adopted)

    def test_the_log_line_matches_the_requests_that_carried_the_rebase(self):
        r = ts.Rig({"Lead": "lead-vocal", "Piano": "piano", "Organ": "organ", "Bass": "bass-guitar", "Kick": "kick"},
                   lambda n, t: (-20.0 if n == "Lead" else -26.0) if t < 60.0 or t > 75.0 else None)
        try:
            lines = []
            step = r.pilot.step
            r.pilot.step = lambda: (lambda got: (lines.extend(l for l in got if "taken as the new base" in l), got)[1])(step())
            r.run_to(45.0)
            r.desk.operator_fader("Piano", 3.0)
            r.run_to(110.0)
            carried = [q for q in r.desk.engine.requests if any(t.get("rebase") for t in q.get("tracks", []))]
            self.assertEqual(len(lines), len(carried))                   # logged exactly when a request carried it
            self.assertGreaterEqual(len(carried), 1)
        finally:
            r.close()


# ---------------------------------------------------------------- P5: "EQ is full"

def full_eq() -> dict:
    """Eight bands in use, none near 655 Hz (so no band can be claimed for the box cut)."""
    bands = [(0, 100.0, 0.0, 0.71), (3, 250.0, -0.5, 1.0), (3, 2500.0, -1.0, 1.0), (3, 4000.0, -0.5, 1.0),
             (3, 6000.0, 0.5, 1.0), (3, 8000.0, 0.5, 1.0), (3, 10000.0, 0.5, 1.0), (3, 12000.0, 0.5, 1.0)]
    return fd.eq_params(bands)


class EqFullIsNotSilent(unittest.TestCase):
    def test_a_scheduler_rests_an_eq_full_track_2_min_not_10_and_says_it_once(self):
        sch = fs.FixScheduler(nudge=True)
        t = 0.0

        def due_after(t, secs=31):
            for _ in range(secs):
                t += 1.0
                sch.update(t, {"k": fs.TrackObs("Lead", True, [("box", 8.0)])})
            return t, sch.due(t)
        t, due = due_after(t)
        self.assertTrue(due)
        sch.started(t, due)
        sch.finished(t + 1.0, {"k": "eq-full"})
        self.assertEqual(sch.take_messages(), ["Needs you: Lead: EQ is full"])
        self.assertEqual(sch.eq_full, {"k": "Lead"})
        self.assertLess(fs.EQ_FULL_REST_S, fs.REST_S)
        t += fs.NUDGE_COOLDOWN_S
        t, due = due_after(t, 31)                                        # inside the 2 min rest: not due
        self.assertEqual(due, [])
        t += fs.EQ_FULL_REST_S
        t, due = due_after(t)
        self.assertTrue(due)                                             # due again after 2 min, not 10
        sch.started(t, due)
        sch.finished(t + 1.0, {"k": "eq-full"})
        self.assertEqual(sch.take_messages(), [])                        # once per track
        sch.started(t + 200, due)
        sch.finished(t + 201.0, {"k": "none"})                           # a plan that finds the EQ no longer full clears the note
        self.assertEqual(sch.eq_full, {})

    def test_an_eq_full_plan_names_the_track_and_the_text_names_the_tracks(self):
        d = ts_desk_with_full_eq()
        f = fixer(d)
        res = f.run()
        self.assertEqual(res.state, "done")
        self.assertFalse(res.applied)
        self.assertEqual(res.plan.eq_full, ["Lead"])
        self.assertIn("No clearly better mix found on", res.text)
        self.assertIn("Lead", res.text)
        self.assertIn("EQ is full on Lead", res.text)

    def test_the_copilot_keeps_a_needs_you_while_the_eq_is_full_and_says_it_once(self):
        import livefix
        from unittest import mock
        import test_copilot as tc

        class FullFix:
            def __init__(self, obs, **kw):
                self.kw = kw

            def run(self, only=None, why=""):
                plan = livefix.FixPlan()
                plan.eq_full = ["Keys"]
                return livefix.FixResult("done", "No clearly better mix found on Keys (EQ is full on Keys): left as it was", plan=plan)

        with mock.patch.object(livefix, "LiveFix", FullFix), \
                mock.patch.object(livefix, "scan_problems", lambda desk, an, targets: {"Keys": [("box", 9.0)]}):
            obs = tc.FakeObs({"Lead": tc.track("lead-vocal"), "Keys": tc.track("piano")})
            c = tc.Clocked(obs, autofix=True)
            c.run(40)
            if c.pilot.fix_thread is not None:
                c.pilot.fix_thread.join(2.0)
            c.run(3)
            said = [e for e in c.pilot.fix_log if "Keys: EQ is full" in e]
            self.assertEqual(len(said), 1, c.pilot.fix_log)
            self.assertIn("eqfull:Keys", c.pilot.needs)
            self.assertEqual(c.pilot.needs["eqfull:Keys"], "Keys: EQ is full")
            c.run(60)
            self.assertEqual(len([e for e in c.pilot.fix_log if "Keys: EQ is full" in e]), 1)    # still one line


def ts_desk_with_full_eq():
    import test_livefix as tl
    tracks = {
        "Lead": {"role": "lead-vocal", "volume": 0.0, "singer": "Sam",
                 "devices": [{"type": "eq8", "params": full_eq()}, {"type": "compressor", "params": fd.compressor(-24.0, 3.0, 0.0, makeup=1.0)}],
                 "audio": fd.synth_voice(tl.NOTES, resonance=655.0, seed=1)},
        "Keys": {"role": "piano", "volume": -3.0, "devices": [{"type": "eq8", "params": dict(tl.EQ)}, {"type": "compressor", "params": fd.compressor(-30.0, 2.0)}],
                 "audio": fd.synth_voice([130, 165, 196, 247, 330, 262, 196], level=0.03, seed=2)},
    }
    return fd.FakeDesk(tracks)


def fixer(d):
    import test_livefix as tl
    return tl.fixer(d)


# ---------------------------------------------------------------- P8: threads and memory

class PlannerThreadsAndMemory(unittest.TestCase):
    def test_at_most_two_workers(self):
        self.assertLessEqual(lf.PLAN_WORKERS, 2)
        self.assertGreaterEqual(lf.PLAN_WORKERS, 1)

    def test_the_band_memo_is_let_go_after_a_plan(self):
        d = ts_desk_with_full_eq()
        f = fixer(d)
        f.dry_run = True
        f.run()
        self.assertEqual(len(rm._BAND_MEMO), 0)

    def test_the_shared_nudge_is_safe_under_the_workers_threads(self):
        nudge = lf.Nudge(lambda: 0.0)
        rack = [{"type": "eq8", "on": True, "params": fd.eq_params([(3, 1000.0, 0.0, 1.0)])}]
        desk = {"tracks": [{"id": f"t{k}", "name": f"T{k}", "devices": rack} for k in range(6)]}
        nudge.observe(desk, 0.0)
        nudge.origin = {f"t{k}": rack for k in range(6)}
        errors = []

        def reader(k):
            try:
                for _ in range(300):
                    out, notes = nudge.clamp(f"t{k}", rack, {0: {"a1_gain": -3.0, "a1_freq": 1000.0, "a1_type": 3.0, "a1_q": 1.0, "a1_on": 1.0}}, 0.0)
                    gain = out.get(0, {}).get("a1_gain")
                    if gain is not None and not (-0.5 - 1e-9 <= gain <= 0.0):
                        errors.append(f"step {gain}")
            except Exception as e:   # pragma: no cover
                errors.append(repr(e))

        def writer():
            try:
                for n in range(300):
                    nudge.observe(desk, float(n))
                    nudge.applied("t0", {0: {"a1_gain": 0.0}}, float(n))
                    nudge.forget("t1", float(n))
            except Exception as e:   # pragma: no cover
                errors.append(repr(e))
        threads = [threading.Thread(target=reader, args=(k,)) for k in range(4)] + [threading.Thread(target=writer)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(30.0)
        self.assertEqual(errors, [])
        self.assertFalse([t for t in threads if t.is_alive()])


if __name__ == "__main__":
    unittest.main()
