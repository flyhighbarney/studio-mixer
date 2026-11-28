"""Tests for the client side of the live-safe protocol (plan §1, §5): the lease and its heartbeat, tokened rack writes,
the Copilot's origin, Build's order, the limits a build run keeps, and the command lines' failures.

  python tools/automix/test_livesafe.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import sys
import tempfile
import time as _time
import types
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import automix  # noqa: E402
import copilot as cp  # noqa: E402
import fakedesk as fd  # noqa: E402
import limits  # noqa: E402
import livefix  # noqa: E402
import mixprofile  # noqa: E402
import runs  # noqa: E402
import singers  # noqa: E402
import sounds  # noqa: E402
import stagedmix  # noqa: E402
from obsws import ObsError  # noqa: E402

NOTES = [196, 220, 247, 262, 294, 330, 392]


def progress_lines(text: str) -> list[dict]:
    return [json.loads(ln[len("@progress "):]) for ln in text.splitlines() if ln.startswith("@progress ")]


class Seq:
    """An obs whose Heartbeat answers come from a list: an exception is raised, a dict is returned."""

    def __init__(self, answers):
        self.answers = list(answers)
        self.calls = []

    def mixer(self, kind, data=None):
        self.calls.append((kind, data))
        if kind == "BeginRun":
            return {"ok": True, "token": 7}
        if kind == "Heartbeat" and self.answers:
            a = self.answers.pop(0)
            if isinstance(a, Exception):
                raise a
            return a
        return {"ok": True}


class Heartbeat(unittest.TestCase):
    def run_of(self, answers):
        r = runs.Run(Seq(answers), "t", "tweak", say=lambda *a, **k: None)
        r.begin()
        r._stop.set()   # no background thread in these tests: beat() by hand
        return r

    def test_a_transport_error_is_retried_not_revoked(self):
        r = self.run_of([ObsError("OBS closed the connection"), {"ok": True}])
        self.assertTrue(r.beat())
        self.assertFalse(r.revoked.is_set())
        self.assertTrue(r.beat())
        self.assertEqual(r.misses, 0)

    def test_a_busy_reply_is_retried_not_revoked(self):
        r = self.run_of([ObsError("Heartbeat: busy: OBS is in the middle of something"), {"ok": True}])
        self.assertTrue(r.beat())
        self.assertFalse(r.revoked.is_set())

    def test_two_misses_in_a_row_revoke(self):
        r = self.run_of([OSError("reset"), TimeoutError("timed out")])
        self.assertTrue(r.beat())
        self.assertFalse(r.beat())
        self.assertTrue(r.revoked.is_set())

    def test_a_success_between_misses_resets_the_count(self):
        r = self.run_of([OSError("x"), {"ok": True}, OSError("x"), {"ok": True}])
        self.assertTrue(all(r.beat() for _ in range(4)))
        self.assertFalse(r.revoked.is_set())

    def test_an_explicit_refusal_revokes_at_once(self):
        r = self.run_of([ObsError("Heartbeat: the run was revoked, or its lease expired")])
        self.assertFalse(r.beat())
        self.assertTrue(r.revoked.is_set())
        r2 = self.run_of([{"ok": True, "valid": False}])
        self.assertFalse(r2.beat())

    def test_the_thread_retries_soon_after_a_miss(self):
        obs = Seq([OSError("blip"), {"ok": True}, {"ok": True}])
        r = runs.Run(obs, "t", "tweak", heartbeat_s=0.05, say=lambda *a, **k: None).begin()
        _time.sleep(0.4)
        r.end()
        self.assertFalse(r.revoked.is_set())
        self.assertGreaterEqual(len([c for c in obs.calls if c[0] == "Heartbeat"]), 3)


class Protocol(unittest.TestCase):
    def test_end_run_reads_the_pending_reply(self):
        d = fd.FakeDesk({"A": {"role": "kick"}})
        d.pending_on_end = 3
        r = runs.Run(d, "t", "build", say=lambda *a, **k: None).begin()
        r.end()
        self.assertEqual(r.pending, 3)

    def test_a_nan_fraction_is_null(self):
        self.assertIsNone(json.loads(runs.progress("x", "t", float("nan"), "working", out=io.StringIO())[10:])["fraction"])
        self.assertIsNone(json.loads(runs.progress("x", "t", float("inf"), "working", out=io.StringIO())[10:])["fraction"])

    def test_a_build_run_keeps_volume_pan_send_and_on_even_live(self):
        items = [runs.item("t0", "volume", -4.0), runs.item("t0", "pan", 0.3), runs.item("t0", "send", -20.0, send=0),
                 runs.item("t0", "on", 1.0, device=0), runs.item("t0", "param", 9.0, device=0, param="a1_gain", type="eq8")]
        for live in (False, True):
            kept, why = runs.trim_for("build", items, live)
            self.assertEqual([i["what"] for i in kept], ["volume", "pan", "send", "on", "param"], live)
        kept, _ = runs.trim_for("tweak", items, True)          # the live fix's whitelist still drops them
        self.assertEqual([i["what"] for i in kept], ["param"])

    def test_a_build_run_never_sends_a_latency_parameter_while_live(self):
        items = [runs.item("t0", "param", 4.0, device=0, param="lookahead", type="compressor"),
                 runs.item("t0", "volume", -3.0)]
        kept, why = runs.trim_for("build", items, True)
        self.assertEqual([i["what"] for i in kept], ["volume"])
        self.assertTrue(any("lookahead" in w for w in why))
        kept, _ = runs.trim_for("build", items, False)
        self.assertEqual(len(kept), 2)

    def test_apply_plan_counts_what_it_dropped(self):
        d = fd.FakeDesk({"A": {"role": "kick", "devices": [{"type": "compressor", "params": fd.compressor()}]}}, live=True)
        with runs.Run(d, "t", "build", say=lambda *a, **k: None) as run:
            got = run.apply_plan([runs.item("t0", "volume", -4.0),
                                  runs.item("t0", "param", 4.0, device=0, param="lookahead", type="compressor")],
                                 "x", live=True, desk=d.desk_json())
        self.assertEqual((got["sent"], got["dropped"]), (1, 1))
        self.assertEqual(d.track("A")["volume"], -4.0)

    def test_the_run_structure_call_carries_the_token(self):
        d = fd.FakeDesk({"A": {"role": "kick"}})
        with runs.Run(d, "t", "build", say=lambda *a, **k: None) as run:
            run.structure("AddDevice", {"strip": {"kind": "track", "index": 0}, "type": "eq8", "params": {"mode": 0.0}, "on": True})
        self.assertEqual(len(d.token_writes), 1)
        self.assertEqual(d.operator_writes, [])


class DeskRules(unittest.TestCase):
    def test_confirmation_is_consumed_at_begin_run(self):
        d = fd.FakeDesk({"A": {"role": "kick"}}, live=True)
        d.require_confirm, d.confirmed = True, True
        runs.Run(d, "t", "build", say=lambda *a, **k: None).begin()
        self.assertFalse(d.confirmed)
        self.assertTrue(d.run["confirmed"])

    def test_copilot_structure_is_refused_while_a_run_is_busy(self):
        d = fd.FakeDesk({"A": {"role": "kick", "devices": [{"type": "eq8", "params": {}}]}}, live=False)
        runs.Run(d, "t", "build", say=lambda *a, **k: None).begin()
        with self.assertRaises(ObsError):
            d.mixer("RemoveDevice", {"strip": {"kind": "track", "index": 0}, "device": 0, "origin": "copilot"})


class Structure(unittest.TestCase):
    def test_added_positions_follow_the_moves(self):
        import livechain
        cur = ["eq8", "compressor"]
        want = ["gate", "eq8", "compressor", "limiter"]
        steps = livechain.rack_steps(cur, want)
        pos = automix.added_positions(cur, steps)
        self.assertEqual(sorted(pos.values()), [0, 3])
        # applying the steps to the types gives the wanted order, and the add numbers land where the types say
        rack = list(cur)
        for st in steps:
            if st[0] == "add":
                rack.insert(st[2], st[1])
            elif st[0] == "move":
                rack.insert(st[2], rack.pop(st[1]))
        self.assertEqual(rack, want)

    def test_a_rack_is_built_in_one_batch_with_settings_and_on(self):
        d = fd.FakeDesk({"Lead": {"role": "lead-vocal", "devices": [{"type": "eq8", "params": fd.eq_params([])}]}})
        strip = {"kind": "track", "index": 0}
        wanted = ["gate", "eq8", "compressor"]
        params = {0: {"threshold": -40.0}, 2: {"threshold": -20.0, "ratio": 3.0}}
        with runs.Run(d, "autopilot", "build", say=lambda *a, **k: None) as run:
            done = automix.sync_rack(d, strip, ["eq8"], wanted, run, params)
            automix.set_params(d, strip, 1, {"output": 1.0}, run)
        self.assertEqual(done, {0, 2})
        adds = [c[1] for c in d.calls if c[0] == "AddDevice"]
        self.assertEqual([a["type"] for a in adds], ["gate", "compressor"])
        self.assertTrue(all(a["on"] is True and a["token"] is not None for a in adds))
        self.assertEqual(adds[0]["params"], {"threshold": -40.0})
        self.assertFalse([c for c in d.calls if c[0] == "SetParam"])          # never one SetParam per parameter
        self.assertEqual([c[0] for c in d.calls if c[0] == "SetParams"], ["SetParams"])
        self.assertEqual(d.operator_writes, [])
        self.assertEqual([x["type"] for x in d.track("Lead")["devices"]], wanted)

    def test_set_params_drops_a_parameter_the_desk_does_not_know_and_sends_the_rest(self):
        class Strict(fd.FakeDesk):
            def r_SetParams(self, data):
                for k in data["values"]:
                    if k == "nope":
                        raise ObsError("SetParams: no such parameter: nope")
                return super().r_SetParams(data)
        d = Strict({"A": {"role": "kick", "devices": [{"type": "compressor", "params": {}}]}})
        with contextlib.redirect_stdout(io.StringIO()):
            with runs.Run(d, "t", "build", say=lambda *a, **k: None) as run:
                automix.set_params(d, {"kind": "track", "index": 0}, 0, {"ratio": 2.0, "nope": 1.0}, run)
        self.assertEqual(d.track("A")["devices"][0]["params"], {"ratio": 2.0})


def shim_time(clock):
    return types.SimpleNamespace(time=clock, sleep=clock.sleep, monotonic=clock, strftime=_time.strftime)


class BuildEndToEnd(unittest.TestCase):
    """automix.py --mode build --apply against the fake desk, with a clock the test moves."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["STUDIO_MIXER_STATE"] = self.tmp.name
        os.environ["LOCALAPPDATA"] = self.tmp.name
        self.keep = (automix.time, automix.Obs, dict(mixprofile.GAIN_STAGE))
        self.clock = fd.FakeClock()
        automix.time = shim_time(self.clock)
        mixprofile.GAIN_STAGE["match_s"] = 0.2

    def tearDown(self):
        automix.time, automix.Obs = self.keep[0], self.keep[1]
        mixprofile.GAIN_STAGE.update(self.keep[2])
        os.environ.pop("STUDIO_MIXER_STATE", None)
        self.tmp.cleanup()

    def desk(self, **kw):
        d = fd.FakeDesk({"Kick": {"role": "kick", "audio": fd.synth_voice([60, 70, 65], seed=2)},
                         "Lead": {"role": "lead-vocal", "singer": "Sam", "audio": fd.synth_voice(NOTES, seed=1)}},
                        poll_s=5.0, **kw)
        d.close = lambda: None
        d.copilot_on = True
        automix.Obs = lambda *a, **k: d
        return d

    def go(self, d, *extra):
        buf, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(err):
            rc = automix.main(["--mode", "build", "--apply", "--learn", "1", "--capture", "10", *extra])
        return rc, buf.getvalue(), err.getvalue()

    def test_the_live_gate_is_answered_before_anything_changes(self):
        d = self.desk(live=True)
        d.require_confirm = True
        rc, out, err = self.go(d)
        self.assertEqual(rc, 1)
        kinds = [c[0] for c in d.calls]
        self.assertEqual(kinds.index("BeginRun"), min(i for i, k in enumerate(kinds) if k not in ("GetDesk",)))
        for k in ("AddDevice", "MoveDevice", "RemoveDevice", "SetParam", "SetParams", "SetStrip", "ApplyPlan", "AddReturn"):
            self.assertNotIn(k, kinds)
        last = progress_lines(out)[-1]
        self.assertEqual(last["state"], "failed")
        self.assertIn("didn't start", last["text"])
        self.assertEqual(d.operator_writes, [])

    def test_the_racks_are_tokened_the_faders_staged_and_the_copilot_comes_back(self):
        d = self.desk(live=False)
        d.copilot_on = True
        rc, out, err = self.go(d)
        self.assertEqual(rc, 0, out + err)
        kinds = [c[0] for c in d.calls]
        self.assertEqual(kinds.index("BeginRun"), 1)                      # right after the desk was read
        self.assertEqual(kinds[-1], "EndRun")
        self.assertEqual(d.operator_writes, [], d.operator_writes[:3])    # nothing the desk would take for the operator
        self.assertTrue(d.token_writes)
        self.assertNotIn("SetParam", kinds)                               # SetParams, one per device
        adds = [c[1] for c in d.calls if c[0] == "AddDevice"]
        self.assertTrue(adds and all(a.get("params") and a["on"] is True for a in adds))
        self.assertEqual(len([c for c in d.calls if c[0] == "ApplyPlan"]), 1)
        self.assertTrue(d.copilot_on)                                     # off during the build, back on after it
        sets = [c[1]["on"] for c in d.calls if c[0] == "SetCopilot" and "on" in c[1]]
        self.assertEqual(sets, [False, True])
        self.assertEqual(progress_lines(out)[-1]["state"], "done")

    def test_p2_an_unexpected_error_in_a_build_undoes_the_runs_own_entry_and_says_failed(self):
        from unittest import mock
        d = self.desk(live=False)
        before = [(t["volume"], list(t["devices"])) for t in d.tracks]
        # The staged faders are committed first; then the master chain fails the way a real bug would (a KeyError).
        with mock.patch.object(automix, "master_chain", side_effect=KeyError("by[name]")):
            rc, out, err = self.go(d)
        self.assertEqual(rc, 1)
        self.assertTrue(any(c[0] == "ApplyPlan" for c in d.calls))                      # something WAS committed
        self.assertEqual(progress_lines(out)[-1]["state"], "failed")
        self.assertIn("by[name]", progress_lines(out)[-1]["text"])
        self.assertIn("what it had set is undone", progress_lines(out)[-1]["text"])
        self.assertEqual([(t["volume"], t["devices"]) for t in d.tracks], before)       # the faders it had built are back
        self.assertEqual([c[1] for c in d.calls if c[0] == "Undo"], [{"index": 0}])      # its own entry, by index
        self.assertIsNone(d.run)

    def test_a_live_build_the_owner_confirmed_sets_the_faders(self):
        d = self.desk(live=True)
        d.require_confirm, d.confirmed = True, True
        rc, out, err = self.go(d)
        self.assertEqual(rc, 0, out + err)
        plan = next(c[1] for c in d.calls if c[0] == "ApplyPlan")
        self.assertTrue(plan["live"])
        self.assertIn("volume", {i["what"] for i in plan["items"]})
        self.assertTrue(any(abs(t["volume"]) > 1e-9 for t in d.tracks))
        self.assertEqual(progress_lines(out)[-1]["state"], "done")
        self.assertNotIn("changes were not applied", out)

    def test_a_plan_that_lost_items_is_not_called_done(self):
        d = self.desk(live=True)
        d.require_confirm, d.confirmed = True, True
        real = runs.trim_for
        runs.trim_for = lambda kind, items, live, desk=None: (real(kind, items, live, desk)[0][:-1], ["cut for the test"])
        try:
            rc, out, err = self.go(d)
        finally:
            runs.trim_for = real
        last = progress_lines(out)[-1]
        self.assertEqual(last["state"], "needs-you")
        self.assertIn("were not applied", last["text"])
        self.assertNotIn("done", [p["state"] for p in progress_lines(out)])

    def test_a_revoked_run_ends_with_a_failed_line(self):
        d = self.desk(live=False)
        real = d.r_ApplyPlan

        def revoke_after(data):
            got = real(data)
            d.run = None                       # the desk dropped the lease
            return got
        d.r_ApplyPlan = revoke_after
        rc, out, err = self.go(d)
        last = progress_lines(out)[-1]
        self.assertIn(last["state"], ("failed",))


class NarrateRevoke(unittest.TestCase):
    def test_it_names_the_groups_not_applied(self):
        d = fd.FakeDesk({"Kick": {"role": "kick"}, "Snare": {"role": "snare"}, "Gtr": {"role": "electric-guitar"}})
        roles = {"Kick": "kick", "Snare": "snare", "Gtr": "electric-guitar"}
        said = []
        clock = fd.FakeClock()
        items, sched = stagedmix.staged_items({n: -3.0 for n in roles}, roles, {t["name"]: t["id"] for t in d.tracks})
        with runs.Run(d, "autopilot", "build", say=lambda *a, **k: said.append(a), sleep=clock.sleep, clock=clock) as run:
            real_wait = run.wait

            def wait(sec, step=0.25):
                run.revoked_why = "the operator took over"
                run.revoked.set()
                return real_wait(sec, step)
            run.wait = wait
            ok = stagedmix.narrate(run, sched, done_text="Done")
        self.assertFalse(ok)
        self.assertEqual(said[-1][3], "failed")
        self.assertIn("not applied: Snare", said[-1][1])
        self.assertIn("Gtr", said[-1][1])
        self.assertNotIn("Kick", said[-1][1].split("not applied:")[1])


class CopilotOrigin(unittest.TestCase):
    def make(self, live=False, apply=True):
        d = fd.FakeDesk({"Lead": {"role": "lead-vocal", "volume": 0.0}, "Gtr": {"role": "electric-guitar", "volume": -20.0}},
                        live=live)
        d.outs[0]["devices"] = []
        d.engine_off = True
        return d

    def pilot(self, d, apply=True):
        class Obs:
            def __init__(self, desk):
                self.desk = desk

            def mixer(self, kind, data=None):
                if kind == "GetCopilot":
                    raise ObsError("GetCopilot: unknown request")          # an older desk: the Copilot rides itself
                if kind == "GetAnalysis":
                    return {"ok": True, "tracks": [{"id": t["id"], "momentary_lufs": -18.0 if t["name"] == "Lead" else -30.0,
                                                    "short_lufs": -18.0 if t["name"] == "Lead" else -30.0}
                                                   for t in self.desk.tracks], "outs": [{"short_lufs": -14.0}]}
                return self.desk.mixer(kind, data)
        p = cp.CoPilot(Obs(d), apply, 0.5)
        return p

    def test_every_write_says_it_is_the_copilot(self):
        d = self.make()
        p = self.pilot(d)
        with contextlib.redirect_stdout(io.StringIO()):
            for _ in range(6):
                p.step()
        writes = d.copilot_writes
        self.assertTrue(writes, "the Copilot made no write at all")
        self.assertEqual(d.operator_writes, [], d.operator_writes[:2])
        self.assertIn("AddDevice", {w[0] for w in writes})                  # the limiter (not live)
        self.assertIn("SetStrip", {w[0] for w in writes})                   # the pans or a fader

    def test_no_limiter_is_added_while_live_and_a_refusal_is_not_a_crash(self):
        d = self.make(live=True)
        p = self.pilot(d)
        with contextlib.redirect_stdout(io.StringIO()):
            for _ in range(4):
                p.step()
        self.assertNotIn("AddDevice", [c[0] for c in d.calls])
        d2 = self.make(live=False)
        p2 = self.pilot(d2)
        d2.run = {"token": 1, "client": "x", "kind": "build", "beats": 0}   # a run holds the lease: the desk refuses
        with contextlib.redirect_stdout(io.StringIO()):
            for _ in range(2):
                p2.step()   # must not raise
        self.assertEqual(d2.outs[0]["devices"], [])


class CopilotOffsets(unittest.TestCase):
    def test_the_buried_offset_moves_that_tracks_place_and_follows_the_file(self):
        tmp = tempfile.TemporaryDirectory()
        os.environ["STUDIO_MIXER_STATE"] = tmp.name
        try:
            d = fd.FakeDesk({"Lead": {"role": "lead-vocal"}, "Gtr": {"role": "electric-guitar"}})
            sent = []

            class Obs:
                def mixer(self, kind, data=None):
                    if kind == "GetCopilot":
                        return {"ok": True, "on": True, "tracks": []}
                    if kind == "GetAnalysis":
                        return {"ok": True, "tracks": [{"id": t["id"], "momentary_lufs": -20.0, "short_lufs": -20.0} for t in d.tracks],
                                "outs": [{"short_lufs": -14.0}]}
                    if kind == "SetCopilot" and "tracks" in data:
                        sent.append(data["tracks"])
                    return d.mixer(kind, data)
            p = cp.CoPilot(Obs(), True, 0.5)
            with contextlib.redirect_stdout(io.StringIO()):
                p.step()
            base = sent[-1][1]["place"]
            self.assertAlmostEqual(base, sent[-1][1]["place"])
            singers.add_place_offset("Gtr", 3.0)                           # "Buried, clearly"
            with contextlib.redirect_stdout(io.StringIO()):
                p.step()
            # The mix bot keeps the lead on top and the band against the voices where the style puts it: the lift
            # goes up, but not to the lead and not past what the band may take (mixbot.py).
            self.assertGreater(sent[-1][1]["place"], base)
            self.assertLess(sent[-1][1]["place"], -1.0)
            first = sent[-1][1]["place"]
            self.assertEqual(sent[-1][0]["place"], sent[-2][0]["place"])     # the lead's own place is untouched
            singers.add_place_offset("Gtr", 9.0)                           # more than the limit: clamped
            with contextlib.redirect_stdout(io.StringIO()):
                p.step()
            self.assertGreaterEqual(sent[-1][1]["place"], first)
            self.assertLess(sent[-1][1]["place"], -1.0)
        finally:
            os.environ.pop("STUDIO_MIXER_STATE", None)
            tmp.cleanup()


class Chip(unittest.TestCase):
    def test_the_chip_prints_without_the_live_fix_flag(self):
        d = fd.FakeDesk({"Lead": {"role": "lead-vocal"}})

        class Obs:
            def mixer(self, kind, data=None):
                if kind == "GetCopilot":
                    return {"ok": True, "on": True, "tracks": []}
                if kind == "GetAnalysis":
                    return {"ok": True, "tracks": [{"id": "t0", "momentary_lufs": -20.0, "short_lufs": -20.0}], "outs": [{"short_lufs": -14.0}]}
                return d.mixer(kind, data)
        buf = io.StringIO()
        for apply, text in ((True, "Autopilot: holding the mix"), (False, "Autopilot: suggest only")):
            p = cp.CoPilot(Obs(), apply, 0.5)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                p.step()
            self.assertIn(text, [x["text"] for x in progress_lines(buf.getvalue())])


class CompressorCharacter(unittest.TestCase):
    def test_a_non_default_character_is_left_alone_and_said(self):
        import numpy as np
        comp = fd.compressor(-20.0, 3.0)
        comp["character"] = 3.0                      # Opto
        ctx = livefix.Ctx("t0", "Sam", "lead-vocal", "Sam", 0.0, [{"type": "compressor", "on": True, "params": comp}],
                          np.zeros((1, 48000)), 48000)
        notes = []
        # force the swing over the trigger so only the character can stop it
        import rackmodel as rm
        real = rm.swing_db
        rm.swing_db = lambda y, rate: 30.0
        try:
            self.assertIsNone(livefix.comp_candidate(ctx, ctx.x, notes))
            comp["character"] = 0.0
            self.assertIsNotNone(livefix.comp_candidate(ctx, ctx.x, []))
        finally:
            rm.swing_db = real
        self.assertTrue(any("character not modelled: left alone" in n for n in notes))


class Cli(unittest.TestCase):
    def run_main(self, main, argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                rc = main(argv)
            except SystemExit as e:
                rc = e.code
        return rc, out.getvalue(), err.getvalue()

    def assert_failed_line(self, rc, out, err, code=2):
        self.assertEqual(rc, code, out + err)
        self.assertNotIn("Traceback", err)
        lines = progress_lines(out)
        self.assertTrue(lines and lines[-1]["state"] == "failed", out)

    def test_every_cli_reports_a_missing_targets_file(self):
        for main, extra in ((automix.main, []), (livefix.main, []), (sounds.main, ["--strip", "A", "--word", "boxy"]),
                            (cp.main, [])):
            rc, out, err = self.run_main(main, ["--targets", "Z:/no/such/targets.json", *extra])
            self.assert_failed_line(rc, out, err)

    def test_bad_style_and_bad_numbers_are_failed_lines(self):
        for main, bad in ((automix.main, ["--style", "polka"]), (automix.main, ["--learn", "0"]), (automix.main, ["--capture", "-3"]),
                          (livefix.main, ["--seconds", "-1"]), (livefix.main, ["--style", "polka"]),
                          (sounds.main, ["--strip", "A", "--word", "boxy", "--seconds", "0"]),
                          (cp.main, ["--interval", "0"]), (cp.main, ["--interval", "-1"]), (cp.main, ["--style", "polka"])):
            rc, out, err = self.run_main(main, bad)
            self.assert_failed_line(rc, out, err)

    def test_automix_forwards_the_sounds_and_tweak_options(self):
        seen = {}
        real_s, real_l = sounds.main, livefix.main
        sounds.main = lambda argv: seen.setdefault("sounds", list(argv)) and 0
        livefix.main = lambda argv: seen.setdefault("tweak", list(argv)) and 0
        try:
            self.run_main(automix.main, ["--mode", "sounds", "--strip", "Sam", "--word", "boxy", "--seconds", "12",
                                        "--dry-run", "--client", "ui", "--singer", "Sam"])
            self.run_main(automix.main, ["--mode", "sounds", "--remember"])
            self.run_main(automix.main, ["--mode", "tweak", "--apply", "--seconds", "11", "--client", "ui"])
        finally:
            sounds.main, livefix.main = real_s, real_l
        a = seen["sounds"]
        self.assertEqual(float(a[a.index("--seconds") + 1]), 12.0)
        for flag in ("--dry-run", "--client", "--singer"):
            self.assertIn(flag, a)
        t = seen["tweak"]
        self.assertEqual(float(t[t.index("--seconds") + 1]), 11.0)
        self.assertNotIn("--dry-run", t)
        self.assertIn("--client", t)


class OnlyAndDryRun(unittest.TestCase):
    def desk(self):
        eq = fd.eq_params([(0, 100.0, 0.0, 0.71)])
        return fd.FakeDesk({"Sam": {"role": "lead-vocal", "singer": "Sam",
                                       "devices": [{"type": "eq8", "params": eq}, {"type": "compressor", "params": fd.compressor(-24.0, 3.0)}],
                                       "audio": fd.synth_voice(NOTES, resonance=655.0, seed=1)}}, poll_s=2.0)

    def test_an_unknown_only_is_a_failed_line_and_no_lease(self):
        d = self.desk()
        says = []
        res = livefix.LiveFix(d, say=lambda *a, **k: says.append(a)).run(["Nobody"], "")
        self.assertEqual(res.state, "failed")
        self.assertIn("No track called 'Nobody' on the desk", res.text)
        self.assertNotIn("BeginRun", [c[0] for c in d.calls])

    def test_a_dry_run_takes_no_lease_and_writes_nothing(self):
        d = self.desk()
        clock = fd.FakeClock()
        res = livefix.LiveFix(d, dry_run=True, listen_s=28.0, check_s=2.0, sleep=clock.sleep, clock=clock,
                              say=lambda *a, **k: None).run(None, "")
        self.assertNotEqual(res.state, "failed", res.text)
        kinds = {c[0] for c in d.calls}
        self.assertFalse(kinds & {"BeginRun", "Heartbeat", "EndRun", "ApplyPlan", "SetCopilot", "SetParam", "SetParams", "SetStrip", "Undo"}, kinds)
        self.assertEqual(d.operator_writes, [])

    def test_a_sounds_dry_run_takes_no_lease(self):
        d = self.desk()
        clock = fd.FakeClock()
        out = sounds.run_sounds(d, "Sam", "boxy", "bit", seconds=28.0, sleep=clock.sleep, clock=clock, dry_run=True,
                                say=lambda *a, **k: None)
        self.assertNotEqual(out["state"], "failed", out["text"])
        kinds = {c[0] for c in d.calls}
        self.assertFalse(kinds & {"BeginRun", "Heartbeat", "EndRun", "ApplyPlan"}, kinds)

    def test_a_null_device_is_tolerated(self):
        d = self.desk()
        clock = fd.FakeClock()
        real = d.desk_json
        d.desk_json = lambda: {**real(), "tracks": [{**t, "devices": t["devices"] + [None]} for t in real()["tracks"]]}
        out = sounds.run_sounds(d, "Sam", "boxy", "bit", seconds=28.0, sleep=clock.sleep, clock=clock, dry_run=True,
                                say=lambda *a, **k: None)
        self.assertNotEqual(out["state"], "failed", out["text"])
        res = livefix.LiveFix(d, dry_run=True, listen_s=28.0, check_s=2.0, sleep=clock.sleep, clock=clock,
                              say=lambda *a, **k: None).run(None, "")
        self.assertNotEqual(res.state, "failed", res.text)
        self.assertEqual(livefix.rack_of({"devices": [None]}), [{"type": "", "on": True, "params": {}}])
        self.assertEqual(livefix.scan_problems({"tracks": [{"id": "t0", "role": "lead-vocal", "devices": [None]}]}, {"tracks": []}), {})


if __name__ == "__main__":
    unittest.main()
