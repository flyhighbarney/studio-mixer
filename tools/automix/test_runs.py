"""Tests for the run helper (runs.py) and the limits (limits.py): leases, heartbeats, trimmed plans, progress lines.

  python tools/automix/test_runs.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import io
import json
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fakedesk as fd  # noqa: E402
import limits  # noqa: E402
import runs  # noqa: E402
from obsws import ObsError  # noqa: E402


def desk_with_eq():
    eq = fd.eq_params([(3, 655.0, 0.0, 4.0), (3, 2500.0, -1.0, 1.0)])
    comp = fd.compressor(threshold=-20.0, ratio=3.0, output=0.0)
    return fd.FakeDesk({"Lead": {"role": "lead-vocal", "devices": [
        {"type": "eq8", "params": eq}, {"type": "compressor", "params": comp},
        {"type": "saturation", "params": {"drive": 3.0, "mix": 40.0}}]}})


class Progress(unittest.TestCase):
    def test_the_line_is_the_contracts_format(self):
        buf = io.StringIO()
        line = runs.progress("tweak", "Listening: 30 s", 0.25, "listening", False, out=buf)
        self.assertTrue(line.startswith("@progress "))
        body = json.loads(line[len("@progress "):])
        self.assertEqual(set(body), {"kind", "text", "fraction", "state", "undo"})
        self.assertEqual((body["kind"], body["fraction"], body["state"], body["undo"]), ("tweak", 0.25, "listening", False))
        self.assertEqual(buf.getvalue().strip(), line)

    def test_fraction_may_be_null_and_is_clamped(self):
        b = json.loads(runs.progress("x", "t", None, "working", out=io.StringIO())[10:])
        self.assertIsNone(b["fraction"])
        self.assertEqual(json.loads(runs.progress("x", "t", 4.0, "done", True, out=io.StringIO())[10:])["fraction"], 1.0)

    def test_bad_state_is_a_bug(self):
        with self.assertRaises(ValueError):
            runs.progress("x", "t", None, "weird", out=io.StringIO())

    def test_extra_field_for_remember(self):
        b = json.loads(runs.progress("sounds", "Done", 1.0, "done", True, out=io.StringIO(), remember="Sam")[10:])
        self.assertEqual(b["remember"], "Sam")


class Leases(unittest.TestCase):
    def test_begin_heartbeat_apply_end(self):
        desk = desk_with_eq()
        run = runs.Run(desk, "test", "tweak", heartbeat_s=0.02, say=lambda *a, **k: None).begin()
        time.sleep(0.15)
        self.assertGreaterEqual(run.beats, 3)             # the thread beats while the main thread works
        got = run.apply_plan([runs.item("t0", "param", -9.0, device=0, param="a2_gain", type="eq8")], "x", live=True,
                             desk=desk.mixer("GetDesk")["desk"])
        self.assertTrue(got["ok"])
        # 3 dB from -1 would cut the lead's 1-4 kHz by 3 dB; the desk's 2 dB total holds it to -3 (F26)
        self.assertAlmostEqual(desk.track("Lead")["devices"][0]["params"]["a2_gain"], -3.0, delta=0.05)
        run.end()
        self.assertIsNone(desk.run)
        kinds = [c[0] for c in desk.calls]
        self.assertEqual(kinds[0], "BeginRun")
        self.assertEqual(kinds[-1], "EndRun")
        self.assertEqual(desk.calls[0][1], {"client": "test", "kind": "tweak"})

    def test_the_plan_is_trimmed_before_it_is_sent(self):
        desk = desk_with_eq()
        with runs.Run(desk, "t", "tweak", say=lambda *a, **k: None) as run:
            items = [runs.item("t0", "param", 20.0, device=0, param="a1_gain", type="eq8"),         # +20 dB: held to +3
                     runs.item("t0", "param", 9.0, device=1, param="lookahead", type="compressor"),   # latency: never live
                     runs.item("t0", "volume", -3.0),                                                   # not part of a live fix
                     runs.item("t0", "param", float("nan"), device=0, param="a1_gain", type="eq8")]
            got = run.apply_plan(items, "x", live=True, desk=desk.mixer("GetDesk")["desk"])
        sent = [c for c in desk.calls if c[0] == "ApplyPlan"][0][1]
        self.assertEqual(len(sent["items"]), 1)
        self.assertEqual(sent["items"][0]["value"], 3.0)
        self.assertNotIn("type", sent["items"][0])      # the helper-only field never goes to the desk
        self.assertEqual(sent["live"], True)
        self.assertEqual(len(got["trimmed"]), 4)   # one held, three dropped

    def test_a_refused_plan_is_a_logged_bug(self):
        desk = desk_with_eq()
        desk.fail_apply = "the plan is over the limit"
        err = io.StringIO()
        real = sys.stderr
        sys.stderr = err
        try:
            with runs.Run(desk, "t", "tweak", say=lambda *a, **k: None) as run:
                with self.assertRaises(runs.RunRefused):
                    run.apply_plan([runs.item("t0", "param", 1.0, device=0, param="a1_gain", type="eq8")], "x", live=True)
        finally:
            sys.stderr = real
        self.assertIn("BUG", err.getvalue())

    def test_a_revoked_lease_stops_the_run(self):
        desk = desk_with_eq()
        run = runs.Run(desk, "t", "tweak", heartbeat_s=0.02, say=lambda *a, **k: None).begin()
        desk.revoke_next = True
        time.sleep(0.12)
        self.assertTrue(run.revoked.is_set())
        with self.assertRaises(runs.RunError):
            run.apply_plan([runs.item("t0", "volume", 0.0)], "x")
        self.assertFalse(run.wait(1.0))
        run.end()

    def test_a_second_run_is_refused_while_one_holds_the_desk(self):
        desk = desk_with_eq()
        first = runs.Run(desk, "a", "tweak", say=lambda *a, **k: None).begin()
        with self.assertRaises(runs.RunError):
            runs.Run(desk, "b", "build").begin()
        first.end()
        runs.Run(desk, "b", "build").begin().end()

    def test_try_run_is_none_on_a_desk_without_runs(self):
        class Old:
            def mixer(self, kind, data=None):
                raise ObsError("BeginRun: unknown request type")
        self.assertIsNone(runs.try_run(Old(), "x", "build"))

    def test_kind_must_be_one_of_the_contracts(self):
        with self.assertRaises(ValueError):
            runs.Run(desk_with_eq(), "x", "wander")

    def test_wait_keeps_time_with_a_fake_clock(self):
        clock = fd.FakeClock()
        run = runs.Run(desk_with_eq(), "x", "tweak", sleep=clock.sleep, clock=clock, say=lambda *a, **k: None).begin()
        t0 = clock()
        self.assertTrue(run.wait(4.0))
        self.assertAlmostEqual(clock() - t0, 4.0, delta=0.3)
        run.end()


class Limits(unittest.TestCase):
    def test_whitelist_live(self):
        self.assertTrue(limits.param_allowed("eq8", "a3_gain", True))
        self.assertTrue(limits.param_allowed("compressor", "threshold", True))
        for bad in ("lookahead", "character", "model", "dry_wet", "makeup"):
            self.assertFalse(limits.param_allowed("compressor", bad, True), bad)
        self.assertFalse(limits.param_allowed("limiter", "gain", True))      # the Master limiter is the Copilot's
        self.assertFalse(limits.param_allowed("air", "high_air", True))
        self.assertFalse(limits.param_allowed("reverb", "decay", True))
        self.assertTrue(limits.param_allowed("limiter", "gain", False))

    def test_eq_band_limits_are_relative_to_where_it_is(self):
        cur = {"type": 3, "freq": 1000.0, "gain": -2.0, "q": 1.0, "on": True}
        got, notes = limits.clamp_eq_band(cur, {"gain": -9.0, "freq": 2000.0, "q": 8.0, "type": 5})
        self.assertEqual(got["gain"], -5.0)                       # +-3 dB from -2
        self.assertAlmostEqual(got["freq"], 1000 * 2 ** (1 / 3), delta=0.2)
        self.assertEqual(got["q"], 2.0)
        self.assertEqual(got["type"], 3)                          # no type change while live
        self.assertEqual(len(notes), 4)

    def test_a_free_band_starts_from_zero(self):
        got, _ = limits.clamp_eq_band({"on": False}, {"gain": -8.0, "freq": 655.0, "q": 4.0})
        self.assertEqual(got["gain"], -3.0)
        self.assertEqual(got["freq"], 655.0)

    def test_compressor_limits(self):
        cur = {"threshold": -20.0, "ratio": 6.0, "attack": 10.0, "release": 100.0, "output": 2.0}
        got, _ = limits.clamp_compressor(cur, {"threshold": -40.0, "ratio": 8.0, "attack": 0.5, "release": 1000.0, "output": 5.0})
        self.assertEqual(got["threshold"], -24.0)
        self.assertEqual(got["ratio"], 4.0)
        self.assertEqual(got["attack"], 1.0)
        self.assertEqual(got["release"], 600.0)
        self.assertEqual(got["output"], 2.0)                      # the output never goes up
        got, _ = limits.clamp_compressor(cur, {"output": -9.0})
        self.assertEqual(got["output"], -1.0)                     # at most 3 dB down
        got, _ = limits.clamp_compressor(cur, {"ratio": 1.0})
        self.assertEqual(got["ratio"], 1.5)

    def test_saturation_only_goes_down(self):
        got, _ = limits.clamp_saturation({"drive": 6.0, "mix": 50.0}, {"drive": 9.0, "mix": 80.0})
        self.assertEqual(got, {"drive": 6.0, "mix": 50.0})
        got, _ = limits.clamp_saturation({"drive": 12.0, "mix": 50.0}, {"drive": 0.0})
        self.assertEqual(got["drive"], 6.0)                        # at most 6 dB a fix

    def test_cut_depth_counts_all_bands_and_the_cap(self):
        bands = limits.eq_bands_of(fd.eq_params([(3, 655.0, -4.0, 4.0), (3, 655.0, -3.0, 4.0)]))
        depth = limits.cut_depth_at(bands, 655.0)
        self.assertAlmostEqual(depth, 7.0, delta=0.2)
        self.assertAlmostEqual(limits.room_for_cut(bands, 655.0, 5.0), 2.0, delta=0.3)   # 9 - 7
        self.assertEqual(limits.room_for_cut(limits.eq_bands_of(fd.eq_params([(3, 655.0, -9.5, 4.0)])), 655.0, 3.0), 0.0)

    def test_the_leads_presence_cut_is_measured_in_total(self):
        old = limits.eq_bands_of(fd.eq_params([(3, 2500.0, -1.0, 1.0)]))
        new = limits.eq_bands_of(fd.eq_params([(3, 2500.0, -4.0, 1.0)]))
        self.assertAlmostEqual(limits.presence_cut_db(old, new), 3.0, delta=0.4)
        self.assertEqual(limits.presence_cut_db(new, old), 0.0)

    def test_request_whitelist(self):
        self.assertTrue(limits.request_param_allowed("eq8", "a4_freq"))
        self.assertTrue(limits.request_param_allowed("deesser", "threshold"))
        self.assertFalse(limits.request_param_allowed("compressor", "threshold"))
        self.assertFalse(limits.request_param_allowed("eq8", "mode"))

    def test_item_count_is_limited(self):
        items = [runs.item("t0", "volume", -1.0) for _ in range(limits.MAX_ITEMS + 50)]
        kept, why = limits.trim_items(items, False)
        self.assertEqual(len(kept), limits.MAX_ITEMS)
        self.assertTrue(why)


if __name__ == "__main__":
    unittest.main()
