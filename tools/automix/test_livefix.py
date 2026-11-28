"""Tests for the live fix (livefix.py, plan §3.1-3.2): the plan, the judging on the same audio, the limits, the
no-harm check and the rollback, against a fake desk (no OBS).

  python tools/automix/test_livefix.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fakedesk as fd  # noqa: E402
import limits  # noqa: E402
import livefix as lf  # noqa: E402
import rackmodel as rm  # noqa: E402
import saturation as sat  # noqa: E402

RATE = fd.RATE
NOTES = [196, 220, 247, 262, 294, 330, 392]
EQ = fd.eq_params([(0, 100.0, 0.0, 0.71), (3, 2500.0, -1.0, 1.0)])      # a high-pass and a presence dip; 6 bands free


def lead_rack():
    return [{"type": "eq8", "params": dict(EQ)},
            {"type": "compressor", "params": fd.compressor(-24.0, 3.0, 0.0, makeup=1.0)},
            {"type": "saturation", "params": {"drive": 3.0, "mix": 40.0, "character": 0.0, "auto_gain": 1.0}}]


def desk(resonance=655.0, keys_level=0.03, lead_rack_=None, singer="Sam", **kw):
    tracks = {
        "Lead": {"role": "lead-vocal", "volume": 0.0, "singer": singer, "devices": lead_rack_ or lead_rack(),
                 "audio": fd.synth_voice(NOTES, resonance=resonance, seed=1)},
        "Keys": {"role": "piano", "volume": -3.0, "devices": [{"type": "eq8", "params": dict(EQ)}, {"type": "compressor", "params": fd.compressor(-30.0, 2.0)}],
                 "audio": fd.synth_voice([130, 165, 196, 247, 330, 262, 196], level=keys_level, seed=2)},
    }
    return fd.FakeDesk(tracks, **kw)


def fixer(d, **kw):
    clock = fd.FakeClock()
    says = []
    held = []
    f = lf.LiveFix(d, listen_s=28.0, check_s=10.0, sleep=clock.sleep, clock=clock, heartbeat_s=60.0,
                   say=lambda *a, **k: says.append((a, k)), hold=held.append, corrections=kw.pop("corrections", []), **kw)
    f.says, f.held, f.clock_ = says, held, clock
    return f


class WholeRun(unittest.TestCase):
    def test_a_box_resonance_is_cut_net_inside_the_limits_and_nothing_else_is_touched(self):
        d = desk()
        f = fixer(d)
        res = f.run()
        self.assertEqual(res.state, "done", res.text)
        self.assertTrue(res.applied)
        self.assertFalse(res.rolled_back)
        # The text names the APPLIED step (the open-items design: "Lead: -2.9 dB at 654 Hz", never the candidate's name),
        # so the old `assertIn("box cut at", ...)` can no longer hold; what it protected (WHICH fix ran, on WHICH band) is
        # asserted exactly instead: the one winning verdict is the box cut, and the step is the 3 dB box cut at the 655 Hz tone.
        self.assertRegex(res.text, r"^Lead: -[23]\.\d dB at 65\d Hz$")
        self.assertEqual([(v.track, v.kind) for v in res.plan.verdicts if v.win], [("Lead", "box")])
        eq = d.track("Lead")["devices"][0]["params"]
        bands = [b for b in limits.eq_bands_of(eq) if b["on"] and b["type"] == 3 and 600 < b["freq"] < 700]
        self.assertEqual(len(bands), 1)                                    # a free band claimed
        self.assertAlmostEqual(bands[0]["gain"], -3.0, delta=0.15)        # T9: about 3 dB
        self.assertAlmostEqual(bands[0]["q"], 4.0, delta=0.3)
        # Never adds, removes or moves an effect; never touches faders, pans, sends.
        kinds = {c[0] for c in d.calls}
        self.assertFalse(kinds & {"AddDevice", "RemoveDevice", "MoveDevice", "SetStrip", "SetParam"})
        plan = [c for c in d.calls if c[0] == "ApplyPlan"]
        self.assertEqual(len(plan), 1)                                     # one ApplyPlan for the whole fix
        self.assertTrue(plan[0][1]["live"])
        for it in plan[0][1]["items"]:
            self.assertEqual(it["what"], "param")
            self.assertRegex(it["param"], r"^a[1-8]_(type|freq|gain|q|on)$|^(threshold|ratio|attack|release|output|drive|mix)$")
            self.assertEqual(it["ramp"], 0.0 if it["param"].endswith(("_type", "_on")) else lf.RAMP_S)
        self.assertEqual(d.track("Lead")["volume"], 0.0)
        # The listen was before the racks, and the Copilot's riding was held, then released.
        cap = [c for c in d.calls if c[0] == "CaptureTracks" and c[1].get("seconds")]
        self.assertEqual(cap[0][1]["tap"], "pre")
        self.assertEqual(cap[0][1]["seconds"], 28.0)
        self.assertEqual(f.held, [True, False])
        frozen = [c[1]["frozen"] for c in d.calls if c[0] == "SetCopilot"]
        self.assertEqual(frozen, [True, False])
        self.assertIsNone(d.run)                                           # the lease was ended
        # The banner: listening, working, done with Undo.
        states = [a[3] for a, _ in f.says]
        self.assertIn("listening", states)
        self.assertEqual(f.says[-1][0][3], "done")
        self.assertTrue(f.says[-1][0][4])                                  # undo offered

    def test_no_harm_check_runs_10_s_and_a_clean_run_keeps_the_change(self):
        d = desk()
        f = fixer(d)
        t0 = f.clock_()
        res = f.run()
        self.assertFalse(res.rolled_back)
        self.assertGreaterEqual(f.clock_() - t0, 4.0 + 10.0)               # the ramp, then the 10 s check
        self.assertFalse([c for c in d.calls if c[0] == "Undo"])

    def test_a_new_peak_over_the_ceiling_rolls_the_change_back_with_undo(self):
        d = desk()
        d.peak_after_apply = -1.0                                          # the Analyzer sees -1 dBFS after the change
        f = fixer(d)
        before = [dict(x["params"]) for x in d.track("Lead")["devices"]]
        res = f.run()
        self.assertTrue(res.rolled_back)
        self.assertEqual(res.state, "needs-you")
        self.assertIn("ceiling", res.text)
        self.assertEqual([c[0] for c in d.calls].count("Undo"), 1)
        self.assertEqual([dict(x["params"]) for x in d.track("Lead")["devices"]], before)   # back as it was

    def test_saturation_over_its_limit_rolls_back(self):
        d = desk()
        f = fixer(d)

        orig = d.r_ApplyPlan

        def apply_then_distort(data):
            out = orig(data)
            d.meter[("Lead", 2)] = -5.0               # the desk's meter now reads far over the limit
            return out
        d.r_ApplyPlan = apply_then_distort
        res = f.run()
        self.assertTrue(res.rolled_back)
        self.assertIn("saturation", res.text)

    def test_nothing_clearly_better_leaves_it_as_it_was(self):
        d = desk(resonance=None)
        f = fixer(d)
        res = f.run()
        self.assertEqual(res.state, "done")
        self.assertFalse(res.applied)
        self.assertIn("No clearly better mix found", res.text)
        self.assertFalse([c for c in d.calls if c[0] == "ApplyPlan"])
        self.assertEqual(f.held, [])                                      # riding is held only for the check after a change (D7)

    def test_nothing_playing(self):
        d = fd.FakeDesk({"Lead": {"role": "lead-vocal", "devices": lead_rack(), "audio": np.zeros(RATE * 28)}})
        f = fixer(d)
        res = f.run()
        self.assertEqual(res.state, "needs-you")
        self.assertIn("Couldn't hear the band", res.text)
        self.assertFalse([c for c in d.calls if c[0] == "ApplyPlan"])

    def test_dry_run_plans_but_applies_nothing(self):
        d = desk()
        f = fixer(d, dry_run=True)
        res = f.run()
        self.assertTrue(res.plan.any)
        self.assertFalse(res.applied)
        self.assertFalse([c for c in d.calls if c[0] == "ApplyPlan"])

    def test_a_desk_that_wont_start_a_run_is_reported(self):
        d = desk()
        d.r_BeginRun({"client": "other", "kind": "build"})                 # somebody else holds the lease
        f = fixer(d)
        res = f.run()
        self.assertEqual(res.state, "failed")
        self.assertFalse([c for c in d.calls if c[0] == "CaptureTracks"])

    def test_the_operator_taking_over_ends_the_run_without_rolling_back(self):
        d = desk()
        f = fixer(d)
        orig = d.r_ApplyPlan

        def apply_then_revoke(data):
            out = orig(data)
            d.run = None                              # the desk revoked the lease (an operator rack edit)
            return out
        d.r_ApplyPlan = apply_then_revoke
        f.heartbeat_s = 0.01
        res = f.run()
        self.assertFalse([c for c in d.calls if c[0] == "Undo"])
        self.assertIn(res.state, ("needs-you", "failed", "done"))


class Levels(unittest.TestCase):
    """Levels only come down (G6, D4); the limits apply to the net change (§3.1 step 3)."""

    def ctx(self, devices, role="piano", rate=RATE):
        x = fd.synth_voice(NOTES, level=0.1, seed=4)
        return lf.Ctx("k", "Keys", role, "", 0.0, devices, rm.as2d(x), rate)

    def wins(self, c, cand):
        v, rack = lf.judge(c, c.devices, cand)
        return v, rack

    def improving(self):
        calls = {"n": 0}

        def measure(y):
            calls["n"] += 1
            return 10.0 if calls["n"] == 1 else 0.0         # the first reading (old rack) is bad, the next good
        return measure

    def test_a_boost_that_makes_it_louder_is_compensated_on_the_compressor_output(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([]))},
                   {"type": "compressor", "params": fd.compressor(-30.0, 2.0, 0.0)}]
        c = self.ctx(devices)
        cand = lf.Candidate("Keys", "tone", "tone: +3 dB at 1 kHz", [("bell", 1000.0, 3.0, 1.0)], measure=self.improving())
        v, rack = self.wins(c, cand)
        self.assertTrue(v.win, v.why)
        y_old = rm.render_rack(c.x, RATE, devices)[0]
        y_new = rm.render_rack(c.x, RATE, rack)[0]
        self.assertLessEqual(rm.loudness(y_new, RATE) - rm.loudness(y_old, RATE), lf.LOUDER_TOLERANCE_DB + 0.05)
        out = rack[1]["params"]["output"]
        self.assertLess(out, 0.0)
        self.assertGreaterEqual(out, -limits.LIVE["comp_output_down_db"])          # at most 3 dB down

    def test_without_a_compressor_the_boost_is_scaled_back_not_applied_louder(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([]))}]
        c = self.ctx(devices)
        cand = lf.Candidate("Keys", "tone", "tone: +3 dB at 1 kHz", [("bell", 1000.0, 3.0, 1.0)], measure=self.improving())
        v, rack = self.wins(c, cand)
        if v.win:
            y_old = rm.render_rack(c.x, RATE, devices)[0]
            y_new = rm.render_rack(c.x, RATE, rack)[0]
            self.assertLessEqual(rm.loudness(y_new, RATE) - rm.loudness(y_old, RATE), lf.LOUDER_TOLERANCE_DB + 0.05)
            gain = [b["gain"] for b in limits.eq_bands_of(rack[0]["params"]) if b["on"]][0]
            self.assertLess(gain, 3.0)
        else:
            self.assertIn("louder", v.why)

    def test_a_cut_that_makes_it_quieter_is_left_to_the_copilot(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([]))}, {"type": "compressor", "params": fd.compressor(-30.0, 2.0, 0.0)}]
        c = self.ctx(devices)
        cand = lf.Candidate("Keys", "mask", "room for the lead", [("bell", 1000.0, -3.0, 1.4)], measure=self.improving())
        v, rack = self.wins(c, cand)
        self.assertTrue(v.win, v.why)
        self.assertEqual(rack[1]["params"]["output"], 0.0)                         # no make-up given back

    def test_the_band_gain_never_moves_more_than_3_db_in_one_tweak(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([(3, 1000.0, -1.0, 1.0)]))}]
        c = self.ctx(devices)
        cand = lf.Candidate("Keys", "mask", "x", [("bell", 1000.0, -9.0, 1.4)], measure=self.improving())
        v, rack = self.wins(c, cand)
        gain = limits.eq_bands_of(rack[0]["params"])[0]["gain"]
        self.assertGreaterEqual(gain, -4.0 - 1e-6)                                  # -1 -> at most -4

    def test_a_missing_effect_is_reported_never_added(self):
        d = desk(lead_rack_=[{"type": "compressor", "params": fd.compressor(-24.0, 3.0)}])      # no EQ on the lead
        f = fixer(d)
        res = f.run()
        self.assertFalse(res.applied)
        self.assertTrue(any("no EQ to tweak" in line for line in res.lines), res.lines)
        self.assertFalse([c for c in d.calls if c[0] == "AddDevice"])

    def test_the_leads_1_to_4_khz_is_never_cut_more_than_2_db_in_total(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([(3, 2500.0, -1.5, 1.0)]))}]
        c = self.ctx(devices, role="lead-vocal")
        cand = lf.Candidate("Keys", "tone", "x", [("bell", 2500.0, -3.0, 1.0)], measure=self.improving())
        v, _ = self.wins(c, cand)
        self.assertFalse(v.win)
        self.assertIn("1-4 kHz", v.why)

    def test_peaks_over_the_ceiling_refuse_the_change(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([]))}]
        x = fd.synth_voice(NOTES, level=0.1, seed=4)
        c = lf.Ctx("k", "Keys", "piano", "", 0.0, devices, rm.as2d(x), RATE)
        cand = lf.Candidate("Keys", "tone", "x", [("bell", 400.0, 3.0, 0.7)], measure=self.improving())
        old = lf.CEILING_DB
        lf.CEILING_DB = -25.0                                                      # the part already peaks over this
        try:
            v, _ = self.wins(c, cand)
        finally:
            lf.CEILING_DB = old
        self.assertFalse(v.win)

    def test_a_change_must_clearly_win_by_its_margin(self):
        devices = [{"type": "eq8", "params": dict(fd.eq_params([]))}]
        c = self.ctx(devices)
        vals = iter([5.0, 4.9])
        cand = lf.Candidate("Keys", "mask", "x", [("bell", 1000.0, -2.0, 1.4)], measure=lambda y: next(vals))
        v, _ = self.wins(c, cand)
        self.assertFalse(v.win)
        self.assertIn("not clearly better", v.why)


class Saturation(unittest.TestCase):
    def test_a_saturator_over_its_meter_limit_is_only_turned_down(self):
        d = desk(resonance=None)
        d.meter[("Lead", 2)] = -10.0                    # limit -24: 14 dB over
        orig = d.r_ApplyPlan

        def apply_then_calm(data):
            out = orig(data)
            d.meter[("Lead", 2)] = -30.0                # turned down: the meter now reads under the limit
            return out
        d.r_ApplyPlan = apply_then_calm
        f = fixer(d)
        res = f.run()
        self.assertTrue(res.applied, res.text)
        p = d.track("Lead")["devices"][2]["params"]
        self.assertLess(p["drive"], 3.0)
        self.assertLessEqual(p["mix"], 40.0)
        self.assertGreaterEqual(p["drive"], 3.0 - limits.LIVE["sat_drive_down_db"])

    def test_a_saturator_over_its_roles_cap_comes_down_to_the_cap(self):
        rack = [{"type": "eq8", "params": dict(fd.eq_params([]))},
                {"type": "saturation", "params": {"drive": 12.0, "mix": 100.0, "character": 0.0, "auto_gain": 1.0}}]
        c = lf.Ctx("b", "Bass", "bass-guitar", "", 0.0, rack, rm.as2d(fd.synth_voice([55, 65, 73, 82], level=0.1)), RATE)
        cand = lf.sat_candidate(c, {})
        self.assertIsNotNone(cand)
        self.assertEqual(cand.sat["drive"], sat.CAPS["bass-guitar"][0])

    def test_never_saturation_on_a_bgv_it_is_turned_off(self):
        rack = [{"type": "saturation", "params": {"drive": 2.0, "mix": 30.0}}]
        c = lf.Ctx("g", "BGV", "bgv", "", 0.0, rack, rm.as2d(fd.synth_voice(NOTES, level=0.1)), RATE)
        cand = lf.sat_candidate(c, {})
        self.assertEqual(cand.sat["mix"], 0.0)

    def test_a_saturator_inside_its_limits_is_left_alone(self):
        rack = [{"type": "saturation", "params": {"drive": 2.0, "mix": 30.0}}]
        c = lf.Ctx("l", "Lead", "lead-vocal", "", 0.0, rack, rm.as2d(fd.synth_voice(NOTES, level=0.1)), RATE)
        self.assertIsNone(lf.sat_candidate(c, {0: -40.0}))


class Remembered(unittest.TestCase):
    CORR = {"scope": "singer", "singer": "Sam", "hz": 655.0, "cut_db": 3.0, "q": 4.0, "date": "2026-11-27"}

    def test_a_remembered_correction_applies_only_if_the_resonance_is_still_there(self):
        d = desk(resonance=655.0)
        res = fixer(d, corrections=[self.CORR]).run()
        self.assertTrue(res.applied)
        d2 = desk(resonance=None)
        res2 = fixer(d2, corrections=[self.CORR]).run()
        self.assertFalse(res2.applied)
        self.assertTrue(any("no resonance there now" in line for line in res2.lines), res2.lines)

    def test_a_correction_for_another_singer_is_ignored(self):
        d = desk(resonance=None, singer="Grace")
        res = fixer(d, corrections=[self.CORR]).run()
        self.assertFalse(any("Sam" in line for line in res.lines))

    def test_a_correction_the_rack_already_makes_is_skipped(self):
        rack = lead_rack()
        rack[0]["params"] = fd.eq_params([(0, 100.0, 0.0, 0.71), (3, 655.0, -3.5, 4.0)])
        d = desk(resonance=655.0, lead_rack_=rack)
        res = fixer(d, corrections=[self.CORR]).run()
        self.assertTrue(any("already cuts" in line for line in res.lines), res.lines)


class Problems(unittest.TestCase):
    """The scan that starts the scheduler (no audio): what is lastingly off, by track."""

    def analysis(self, bump_at=None, bump=0.0):
        import math
        centres = [1000.0 * 2 ** (k / 6) for k in range(-32, 26)]
        lv = []
        for c in centres:
            v = -30.0 - 4 * math.log2(max(c, 400) / 400)
            if bump_at:
                v += bump * math.exp(-0.5 * (math.log2(c / bump_at) / (1 / 6)) ** 2)
            lv.append(v)
        return {"bands": centres, "tracks": [{"id": "t0", "long": [{"db": v} for v in lv]}]}

    def test_a_box_bump_on_a_vocal(self):
        deskj = {"tracks": [{"id": "t0", "name": "Lead", "role": "lead-vocal", "volume": 0.0, "devices": []}]}
        got = lf.scan_problems(deskj, self.analysis(655.0, 9.0))
        self.assertIn("box", [k for k, _ in got["t0"]])
        self.assertNotIn("t0", lf.scan_problems(deskj, self.analysis()))

    def test_a_saturator_over_its_limit_by_3_db_or_more(self):
        deskj = {"tracks": [{"id": "t0", "name": "Lead", "role": "lead-vocal", "volume": 0.0,
                             "devices": [{"type": "saturation", "on": True, "params": {}, "distortion_db": -15.0}]}]}
        got = lf.scan_problems(deskj, self.analysis())
        self.assertEqual([k for k, _ in got["t0"]], ["sat"])
        deskj["tracks"][0]["devices"][0]["distortion_db"] = -22.0           # over by 2: not yet a problem
        self.assertEqual(lf.scan_problems(deskj, self.analysis()), {})


class PlanItems(unittest.TestCase):
    def test_gain_ramps_over_4_s_and_band_switches_dont_ramp(self):
        d = desk()
        f = fixer(d, dry_run=True)
        res = f.run()
        deskj = d.mixer("GetDesk")["desk"]
        rec = [lf.Ctx(s["id"], s["name"], s["role"], "", 0.0, lf.rack_of(s), np.zeros((1, 10)), RATE) for s in deskj["tracks"]]
        items = lf.plan_items(res.plan, rec)
        self.assertTrue(items)
        for it in items:
            if it["param"].endswith(("_type", "_on")):
                self.assertEqual(it["ramp"], 0.0)
            else:
                self.assertEqual(it["ramp"], 4.0)


class AppliedStepAndQuietListening(unittest.TestCase):
    def test_the_label_says_the_applied_step_not_the_candidate(self):
        devs = [{"type": "eq8", "params": {**fd.eq_params([(3, 1000.0, 0.0, 1.0)]), "a1_on": 1.0}}]
        self.assertEqual(lf.applied_label(devs, {0: {"a1_gain": -0.5}}), "-0.5 dB at 1000 Hz")
        # a new band that starts from nothing
        self.assertEqual(lf.applied_label(devs, {0: {"a2_type": 3.0, "a2_freq": 2500.0, "a2_gain": -1.0, "a2_q": 1.0, "a2_on": 1.0}}),
                         "-1.0 dB at 2500 Hz")
        comp = [{"type": "compressor", "params": fd.compressor(-20.0, 3.0)}]
        self.assertEqual(lf.applied_label(comp, {0: {"threshold": -21.0}}), "compressor threshold -1.0 dB")
        self.assertEqual(lf.applied_label(devs, {0: {"a1_gain": 0.0}}), "")

    def test_a_nudged_plan_names_the_applied_step_in_its_summary_and_the_undo_label(self):
        d = desk()
        nudge = lf.Nudge(lambda: 0.0)
        nudge.between = True                  # the larger between-songs step (1.5 dB): a fix that clears the win margin
        f = fixer(d, nudge=nudge)
        nudge.observe(d.mixer("GetDesk")["desk"], 0.0)
        res = f.run()
        # Nothing is conditional: the fixture MUST apply a nudged step (the 0.5 dB step of a song is under the 0.3 dB margin).
        self.assertTrue(res.applied, res.text)
        self.assertEqual(len(res.plan.summary), 1)
        said = res.plan.summary[0]
        self.assertRegex(said, r"^Lead: -1\.5 dB at 65\d Hz$")      # the step that was applied, not the candidate's -3 dB
        self.assertNotIn("-3.0 dB", said)
        label = next(c[1]["label"] for c in d.calls if c[0] == "ApplyPlan")
        self.assertEqual(label, "Live fix: " + said)

    def test_listening_is_said_once_then_every_10_s_with_the_seconds_left(self):
        d = desk(resonance=None)
        f = fixer(d)
        f.run()
        lines = [a[1] for a, k in f.says if a[3] == "listening"]
        self.assertLessEqual(len(lines), 4, lines)
        self.assertTrue(lines[0].startswith("Copilot: listening to the band (28 s)"))
        self.assertTrue(all("s left" in x for x in lines[1:]), lines)


if __name__ == "__main__":
    unittest.main()
