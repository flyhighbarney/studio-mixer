"""Tests for limits.py (plan S5, 3.2, 8b.2): a trimmed plan must pass what the desk's plan-limits.hpp checks.

  python tools/automix/test_limits.py

`desk_accepts` below is a plain re-statement of plan-limits.hpp checkEqBands / checkEqResult; the random cases
trim a plan and ask it. The EQ responses are compared with numbers printed by the C++ eqResponseDb.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import random
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import limits  # noqa: E402
import runs  # noqa: E402
import saturation  # noqa: E402

HZ = [50, 100, 250, 1000, 1500, 2000, 3000, 4000, 8000, 12000, 18000]


def band(type_, freq, gain=0.0, q=0.71, on=True):
    return {"n": 1, "type": type_, "freq": freq, "gain": gain, "q": q, "on": on}


def eq_params(bands: dict) -> dict:
    p = {}
    for n in range(1, 9):
        on, t, f, g, q = bands.get(n, (0, 3, 1000.0, 0.0, 1.0))
        p.update({f"a{n}_on": float(on), f"a{n}_type": float(t), f"a{n}_freq": f, f"a{n}_gain": g, f"a{n}_q": q})
    return p


def desk_of(bands: dict, role: str = "lead-vocal") -> dict:
    return {"tracks": [{"id": "t1", "name": "Lead", "role": role,
                        "devices": [{"type": "eq8", "params": eq_params(bands)}]}]}


def eq_item(p, v):
    return runs.item("t1", "param", v, device=0, param=p, type="eq8")


def apply(bands: dict, kept: list[dict]) -> dict:
    after = eq_params(bands)
    for it in kept:
        after[it["param"]] = it["value"]
    return after


def desk_accepts(before: dict, after: dict, mode: str, lead: bool) -> str:
    """"" when plan-limits.hpp would accept the change, else why not (checkEqBands, then checkEqResult)."""
    limit = limits.REQUEST_EQ_GAIN_DB if mode == "sounds" else limits.LIVE["eq_gain_db"]
    eps = 1e-6
    bb, ab = limits.eq_bands_of(before), limits.eq_bands_of(after)
    for a, b in zip(bb, ab):
        ea = a["gain"] if a["on"] and limits.has_gain(a["type"]) else 0.0
        eb = b["gain"] if b["on"] and limits.has_gain(b["type"]) else 0.0
        if a["on"] and b["on"]:
            if a["type"] != b["type"]:
                return "type"
            if abs(eb - ea) > limit + eps:
                return "gain"
            if abs(math.log2(b["freq"] / a["freq"])) > limits.LIVE["eq_freq_octave"] + 1e-4:
                return "freq"
            if mode != "sounds" and max(b["q"] / a["q"], a["q"] / b["q"]) > limits.LIVE["eq_q_factor"] + 1e-4:
                return "q"
        elif not a["on"] and b["on"]:
            if mode != "sounds" and not limits.has_gain(b["type"]):
                return "on filter"
            if abs(eb) > limit + eps:
                return "on gain"
        elif a["on"] and not b["on"]:
            if not limits.has_gain(a["type"]):
                return "off filter"
            if abs(ea) > limit + eps:
                return "off gain"
    if mode == "sounds" and limits.cap_violation(bb, ab) is not None:
        return "cap"
    if lead and limits.presence_cut_db(bb, ab) > limits.LIVE["lead_presence_cut_db"] + 1e-3:
        return "presence"
    return ""


class Rounding(unittest.TestCase):
    """W1: rounding never takes a value past a limit (the desk allows 1e-6)."""

    def test_a_gain_that_rounds_up_past_3_db_stays_inside(self):
        b = {1: (1, 3, 1000.0, 1.236, 1.0)}
        kept, _ = limits.trim_items([eq_item("a1_gain", 10)], True, desk_of(b, "x"))
        self.assertLessEqual(kept[0]["value"] - 1.236, 3.0 + 1e-9)
        self.assertEqual(desk_accepts(eq_params(b), apply(b, kept), "tweak", False), "")

    def test_a_frequency_that_rounds_past_a_third_of_an_octave_stays_inside(self):
        b = {1: (1, 3, 99.98, 0.0, 1.0)}
        kept, _ = limits.trim_items([eq_item("a1_freq", 500)], True, desk_of(b, "x"))
        self.assertLessEqual(math.log2(kept[0]["value"] / 99.98), 1 / 3 + 1e-4)
        kept, _ = limits.trim_items([eq_item("a1_freq", 10)], True, desk_of(b, "x"))
        self.assertLessEqual(math.log2(99.98 / kept[0]["value"]), 1 / 3 + 1e-4)

    def test_a_q_that_rounds_past_a_factor_of_two_stays_inside(self):
        b = {1: (1, 3, 1000.0, 0.0, 0.7073)}
        kept, _ = limits.trim_items([eq_item("a1_q", 10)], True, desk_of(b, "x"))
        self.assertLessEqual(kept[0]["value"] / 0.7073, 2.0 + 1e-4)

    def test_round_in(self):
        self.assertEqual(limits.round_in(4.2399, 0.0, 4.236, 2), 4.23)
        self.assertEqual(limits.round_in(-4.2399, -4.236, 0.0, 2), -4.23)
        self.assertEqual(limits.round_in(1.234, 0.0, 5.0, 2), 1.23)

    def test_compressor_and_saturation_numbers_round_toward_the_inside(self):
        got, _ = limits.clamp_compressor({"threshold": -20.0004, "output": 0.0004}, {"threshold": -40.0, "output": -9.0})
        self.assertGreaterEqual(got["threshold"], -24.0004 - 1e-9)
        self.assertGreaterEqual(got["output"], 0.0004 - 3.0 - 1e-9)
        got, _ = limits.clamp_saturation({"drive": 6.004, "mix": 50.004}, {"drive": 9.0, "mix": 80.0})
        self.assertLessEqual(got["drive"], 6.004)
        self.assertLessEqual(got["mix"], 50.004)


class BandRules(unittest.TestCase):
    """W3: which bands may be switched on or off live."""

    def test_only_a_bell_or_a_shelf_may_be_switched_on(self):
        kept, why = limits.trim_items([eq_item("a1_type", 0), eq_item("a1_on", 1)], True, desk_of({}, "x"))
        self.assertNotIn("a1_on", [k["param"] for k in kept])
        self.assertTrue(any("bell or a shelf" in w for w in why))
        kept, _ = limits.trim_items([eq_item("a1_on", 1), eq_item("a1_type", 3)], True, desk_of({}, "x"))   # order does not matter
        self.assertIn("a1_on", [k["param"] for k in kept])

    def test_a_filter_may_not_be_switched_off(self):
        kept, why = limits.trim_items([eq_item("a1_on", 0)], True, desk_of({1: (1, 1, 100.0, 0.0, 0.71)}, "x"))
        self.assertEqual(kept, [])
        self.assertTrue(why)

    def test_a_band_over_3_db_may_not_be_switched_off(self):
        kept, _ = limits.trim_items([eq_item("a1_on", 0)], True, desk_of({1: (1, 3, 1000.0, 8.0, 1.0)}, "x"))
        self.assertEqual(kept, [])
        kept, _ = limits.trim_items([eq_item("a1_on", 0)], True, desk_of({1: (1, 3, 1000.0, 2.5, 1.0)}, "x"))
        self.assertEqual(len(kept), 1)

    def test_a_new_band_starts_at_3_db_at_most_and_stored_gain_over_that_blocks_it(self):
        kept, _ = limits.trim_items([eq_item("a1_on", 1), eq_item("a1_gain", 9)], True, desk_of({}, "x"))
        self.assertEqual({k["param"]: k["value"] for k in kept}, {"a1_on": 1.0, "a1_gain": 3.0})
        kept, _ = limits.trim_items([eq_item("a1_on", 1)], True, desk_of({1: (0, 3, 1000.0, 8.0, 1.0)}, "x"))
        self.assertEqual(kept, [])

    def test_the_band_type_cannot_change_while_it_plays(self):
        kept, _ = limits.trim_items([eq_item("a1_type", 5)], True, desk_of({1: (1, 3, 1000.0, 0.0, 1.0)}, "x"))
        self.assertEqual(kept[0]["value"], 3.0)

    def test_values_outside_the_eqs_own_range_are_held(self):
        kept, _ = limits.trim_items([eq_item("a1_freq", 5), eq_item("a2_q", 99), eq_item("a2_gain", 40)], False, None)
        self.assertEqual([k["value"] for k in kept], [10.0, 18.0, 15.0])


class WholeEq(unittest.TestCase):
    """W2: the lead's 1-4 kHz cut and the 9 dB cap are met on the desk's grid, narrow bells included."""

    def test_a_narrow_bell_between_the_old_25_points_is_caught(self):
        # Q 18 bell at 2.2 kHz: the old 25-point grid (1/12 octave) steps over it; the 1/48 grid does not.
        before = {1: (1, 3, 2200.0, 0.0, 18.0)}
        desk = desk_of(before)
        kept, _ = limits.trim_items([eq_item("a1_gain", -3.0)], True, desk)
        self.assertEqual(desk_accepts(eq_params(before), apply(before, kept), "tweak", True), "")
        self.assertLessEqual(limits.presence_cut_db(limits.eq_bands_of(eq_params(before)), limits.eq_bands_of(apply(before, kept))), 2.0)

    def test_the_leads_cut_is_scaled_back_not_refused(self):
        before = {1: (1, 3, 2500.0, -1.0, 1.0)}
        kept, why = limits.trim_items([eq_item("a1_gain", -4.0)], True, desk_of(before))
        self.assertAlmostEqual(kept[0]["value"], -3.0, delta=0.05)
        self.assertTrue(any("scaled back" in w for w in why))

    def test_a_cut_on_a_non_lead_is_not_scaled(self):
        before = {1: (1, 3, 2500.0, -1.0, 1.0)}
        kept, _ = limits.trim_items([eq_item("a1_gain", -4.0)], True, desk_of(before, "guitar"))
        self.assertEqual(kept[0]["value"], -4.0)

    def test_the_9_db_cap_in_a_request(self):
        before = {1: (1, 3, 655.0, -6.0, 4.0), 2: (1, 3, 660.0, -2.5, 4.0)}
        kept, _ = limits.trim_items([eq_item("a2_gain", -5.0)], False, desk_of(before, "guitar"), mode="sounds")
        self.assertEqual(desk_accepts(eq_params(before), apply(before, kept), "sounds", False), "")
        self.assertGreater(kept[0]["value"], -5.0)

    def test_the_grid_is_the_desks_rule(self):
        g = limits.presence_grid([], [])
        self.assertAlmostEqual(g[0], 1000.0)
        self.assertAlmostEqual(g[-1], 4000.0)
        self.assertEqual(len(g), 97)                                   # 2 octaves at 1/48
        g = limits.presence_grid([band(3, 2222.0)], [band(3, 1333.0, on=False)])
        self.assertIn(2222.0, g)
        self.assertNotIn(1333.0, g)
        cap = limits.cap_grid([])
        self.assertAlmostEqual(cap[0], 20.0)
        self.assertAlmostEqual(cap[-1], 20000.0)                       # hi appended when the last step falls short

    def test_random_plans_pass_the_desks_rules(self):
        rng = random.Random(7)
        for case in range(60):
            mode = rng.choice(["tweak", "sounds"])
            lead = rng.random() < 0.5
            bands = {}
            for n in range(1, 9):
                t = rng.choice([0, 1, 2, 3, 3, 3, 4, 5, 6, 7])
                bands[n] = (rng.random() < 0.5, t, rng.choice([100, 655, 1000, 2500, 3000, 8000]) * rng.uniform(0.8, 1.2),
                            rng.choice([0, -1, -3, 2, -6, 4.123]) if limits.has_gain(t) else 0.0, rng.choice([0.71, 1, 4, 8]))
            items = []
            for _ in range(rng.randint(1, 6)):
                f = rng.choice(["gain", "gain", "freq", "q", "on", "type"])
                v = {"gain": rng.uniform(-15, 15), "freq": rng.uniform(20, 20000), "q": rng.uniform(0.1, 18),
                     "on": rng.choice([0, 1]), "type": rng.randint(0, 7)}[f]
                items.append(eq_item(f"a{rng.randint(1, 8)}_{f}", v))
            kept, _ = limits.trim_items(items, True, desk_of(bands, "lead-vocal" if lead else "x"), mode=mode)
            why = desk_accepts(eq_params(bands), apply(bands, kept), mode, lead)
            self.assertEqual(why, "", (case, mode, lead, bands, [(k["param"], k["value"]) for k in kept]))


class Responses(unittest.TestCase):
    """W9: band_response equals the C++ eqResponseDb (numbers printed by plan-limits.hpp at 48 kHz)."""

    CASES = [
        # (type, hz, gain, q): response at HZ
        ((0, 100, 0, .71), [-48.2, -3.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]),
        ((4, 3000, 0, 4.0), [-0.0, -0.0, -0.0, -0.0, -0.1, -0.4, -180.0, -0.7, -0.0, -0.0, -0.0]),
        ((6, 8000, 0, .71), [0.0, 0.0, 0.0, 0.0, -0.0, -0.0, -0.1, -0.2, -3.0, -10.0, -24.9]),
        ((7, 8000, 0, .71), [0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -3.0, -38.2, -99.4]),
        ((6, 900, 0, .71), [0.0, 0.0, -0.0, -4.0, -9.4, -14.1, -21.1, -26.3, -39.6, -49.2, -64.5]),
        ((3, 2000, -9, 8.0), [-0.0, -0.0, -0.0, -0.1, -0.5, -9.0, -0.2, -0.1, -0.0, -0.0, -0.0]),
        ((5, 6000, 5, .71), [-0.0, -0.0, -0.0, 0.0, 0.0, 0.0, 0.3, 0.8, 3.9, 4.9, 5.0]),
    ]

    def test_every_shape_matches(self):
        for (t, f, g, q), want in self.CASES:
            got = limits.band_response(band(t, f, g, q), HZ)
            for a, b in zip(got, want):
                self.assertAlmostEqual(a, b, delta=0.06, msg=(t, f, g, q))

    def test_a_filter_has_no_gain(self):
        self.assertEqual(limits.band_response(band(0, 100, 9.0), [1000.0]), limits.band_response(band(0, 100, 0.0), [1000.0]))

    def test_the_rack_model_uses_the_same_maths(self):
        import rackmodel as rm
        p = eq_params({1: (1, 4, 3000.0, 0.0, 4.0), 2: (1, 7, 8000.0, 0.0, 0.71)})
        got = rm.eq8_response_db(p, [3000.0, 18000.0])
        self.assertLess(got[0], -60.0)             # a real notch, not a 30 dB bell
        self.assertLess(got[1], -90.0)             # a real 48 dB high cut
        import numpy as np
        y = rm.eq8_render(np.sin(2 * np.pi * 3000 * np.arange(48000) / 48000)[None, :], 48000, p)
        self.assertLess(float(np.abs(y[0, 24000:]).max()), 0.01)


class Odd(unittest.TestCase):
    def test_nan_keeps_the_current_value_never_the_top(self):
        cur = {"type": 3, "freq": 1000.0, "gain": 1.0, "q": 1.0, "on": True}
        got, notes = limits.clamp_eq_band(cur, {"gain": float("nan"), "freq": float("inf")})
        self.assertEqual(got, {})
        self.assertEqual(len(notes), 2)
        got, _ = limits.clamp_compressor({"threshold": -20.0}, {"threshold": float("nan")})
        self.assertEqual(got, {})
        got, _ = limits.clamp_saturation({"drive": 3.0}, {"drive": float("nan")})
        self.assertEqual(got, {})
        self.assertEqual(limits.clamp(float("nan"), 0.0, 5.0), 0.0)

    def test_a_nan_ramp_or_start_is_zero_not_the_maximum(self):
        kept, _ = limits.trim_items([runs.item("t1", "volume", -3.0, ramp=float("nan"), start=float("inf"))], False, None)
        self.assertEqual((kept[0]["ramp"], kept[0]["start"]), (0.0, 0.0))

    def test_a_device_the_desk_does_not_have_is_skipped_with_a_reason(self):
        desk = desk_of({})
        kept, why = limits.trim_items([runs.item("t1", "param", 1.0, device=5, param="a1_gain", type="eq8"),
                                       runs.item("nobody", "param", 1.0, device=0, param="a1_gain", type="eq8")], True, desk)
        self.assertEqual(kept, [])
        self.assertEqual(len(why), 2)
        self.assertIn("not found", why[0])

    def test_modes(self):
        v = runs.item("t1", "volume", -3.0)
        self.assertEqual(len(limits.trim_items([v], True, None, mode="build-live")[0]), 1)
        self.assertEqual(limits.trim_items([v], True, None, mode="tweak")[0], [])
        self.assertEqual(limits.trim_items([v], False, None, mode="sounds")[0], [])
        send = runs.item("t1", "send", -10.0, send=0)
        desk = {"tracks": [{"id": "t1", "name": "Lead", "sends": [{"index": 0, "db": -20.0}], "devices": []}]}
        kept, _ = limits.trim_items([send], False, desk, mode="sounds")
        self.assertEqual(kept[0]["value"], -16.0)                      # 4 dB from -20
        self.assertFalse(limits.mode_param_allowed("compressor", "lookahead", "build-live"))
        self.assertTrue(limits.mode_param_allowed("compressor", "lookahead", "build"))
        self.assertTrue(limits.mode_param_allowed("deesser", "threshold", "sounds"))
        self.assertFalse(limits.mode_param_allowed("compressor", "threshold", "sounds"))
        with self.assertRaises(ValueError):
            limits.trim_items([], True, None, mode="nonsense")

    def test_saturation_caps_clamp_nan_and_negative_drive(self):
        got, notes = saturation.cap_params("kick", {"drive": float("nan"), "mix": -5.0})
        self.assertEqual(got, {"drive": 0.0, "mix": 0.0})
        self.assertEqual(len(notes), 2)
        got, _ = saturation.cap_params("kick", {"drive": -3.0})
        self.assertEqual(got["drive"], 0.0)
        got, _ = saturation.cap_params("kick", {"drive": 9.0, "mix": 50.0})
        self.assertEqual(got, {"drive": 5.0, "mix": 50.0})


if __name__ == "__main__":
    unittest.main()
