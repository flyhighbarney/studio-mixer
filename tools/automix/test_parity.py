"""Parity between the C++ limits and the Python ones (F27): the numbers in src/console/plan-limits.hpp and
src/dsp/satguard.hpp are read with regular expressions and compared with limits.py and saturation.py. A change on
one side only fails here, loudly, with both numbers.

  python tools/automix/test_parity.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import limits  # noqa: E402
import saturation  # noqa: E402

SRC = HERE.parent.parent / "src"
PLAN = (SRC / "console" / "plan-limits.hpp").read_text(encoding="utf-8")
GUARD = (SRC / "dsp" / "satguard.hpp").read_text(encoding="utf-8")
EQ8 = (SRC / "dsp" / "eq8.cpp").read_text(encoding="utf-8")


def number(text: str) -> float:
    """"1.0 / 3.0", "-24.0", "1e-6"."""
    text = text.strip()
    if "/" in text:
        a, b = text.split("/")
        return float(a) / float(b)
    return float(text)


def constants(text: str) -> dict[str, float]:
    """Every `constexpr <type> kName = value, kOther = value;` in the file."""
    out: dict[str, float] = {}
    for stmt in re.finditer(r"constexpr\s+(?:double|int|size_t|float)\s+([^;]+);", text):
        for m in re.finditer(r"(k\w+)\s*=\s*([-+\d.eE]+(?:\s*/\s*[\d.]+)?)", stmt.group(1)):
            out[m.group(1)] = number(m.group(2))
    return out


def function_body(text: str, name: str) -> str | None:
    m = re.search(r"inline\s+\w+\s+" + re.escape(name) + r"\s*\([^)]*\)\s*\{(.*?)\n\}", text, re.S)
    return m.group(1) if m else None


def role_table(text: str, fn: str, roles: list[str]) -> dict[str, float]:
    """The value a role-keyed `if (role == "x" || ...) return N;` chain gives each role (the first matching if
    wins, the last bare return is the default)."""
    body = function_body(text, fn)
    if body is None:
        raise AssertionError(f"satguard.hpp has no function {fn}()")
    ifs = re.findall(r"if\s*\(([^)]*)\)\s*return\s+(-?[\d.]+)\s*;", body)
    default = re.findall(r"^\s*return\s+(-?[\d.]+)\s*;", body, re.M)
    if not default:
        raise AssertionError(f"{fn}(): no default return found")
    out = {}
    for role in roles:
        out[role] = next((float(v) for cond, v in ifs if re.search(r'role\s*==\s*"' + re.escape(role) + '"', cond)),
                         float(default[-1]))
    return out


class PlanLimits(unittest.TestCase):
    def setUp(self):
        self.k = constants(PLAN)

    def same(self, cname: str, py: float):
        self.assertIn(cname, self.k, f"{cname} is not in plan-limits.hpp any more")
        self.assertAlmostEqual(self.k[cname], py, places=9, msg=f"{cname}: C++ {self.k[cname]} but limits.py has {py}")

    def test_the_live_limits_match(self):
        L = limits.LIVE
        self.same("kEqGainTweak", L["eq_gain_db"])
        self.same("kEqFreqOctaves", L["eq_freq_octave"])
        self.same("kEqQFactor", L["eq_q_factor"])
        self.same("kLeadPresenceCutDb", L["lead_presence_cut_db"])
        self.same("kCompThresholdDb", L["comp_threshold_db"])
        self.same("kCompRatioMin", L["comp_ratio"][0])
        self.same("kCompRatioMax", L["comp_ratio"][1])
        self.same("kCompAttackMin", L["comp_attack_ms"][0])
        self.same("kCompAttackMax", L["comp_attack_ms"][1])
        self.same("kCompReleaseMin", L["comp_release_ms"][0])
        self.same("kCompReleaseMax", L["comp_release_ms"][1])
        self.same("kCompOutputDownDb", L["comp_output_down_db"])
        self.same("kSatDriveDownDb", L["sat_drive_down_db"])

    def test_the_request_limits_match(self):
        self.same("kEqGainClearly", limits.REQUEST_EQ_GAIN_DB)
        self.same("kEqGainClearly", limits.REQUEST["amount_db"]["clearly"])
        self.same("kDeesserThresholdDb", limits.DEESSER_THRESHOLD_DB)
        self.same("kSendClearlyDb", limits.SEND_MOVE_DB)
        self.same("kSendClearlyDb", limits.REQUEST["send_db"]["clearly"])
        self.same("kCutCapDb", limits.REQUEST["cut_cap_db"])

    def test_the_check_grids_match(self):
        self.same("kGridPerOctave", 1.0 / limits.GRID_STEP_OCT)
        self.same("kCapLoHz", limits.CAP_GRID_HZ[0])
        self.same("kCapHiHz", limits.CAP_GRID_HZ[1])
        self.same("kPresenceLoHz", limits.LIVE["lead_presence_hz"][0])
        self.same("kPresenceHiHz", limits.LIVE["lead_presence_hz"][1])

    def test_the_latency_parameters_match(self):
        body = function_body(PLAN, "isLatencyParam")
        self.assertIsNotNone(body, "isLatencyParam() not found")
        self.assertEqual(set(re.findall(r'id\s*==\s*"(\w+)"', body)), set(limits.LATENCY_PARAMS))

    def test_the_tweak_whitelist_matches(self):
        body = function_body(PLAN, "paramAllowed")
        self.assertIsNotNone(body, "paramAllowed() not found")
        comp = re.search(r'type == "compressor"\)\s*\n?\s*return ([^;]+);', body)
        self.assertIsNotNone(comp, "the compressor whitelist was not found")
        self.assertEqual(set(re.findall(r'"(\w+)"', comp.group(1))), set(limits.LIVE_PARAMS["compressor"]))
        sat = re.search(r'type == "saturation"\)\s*\n?\s*return ([^;]+);', body)
        self.assertIsNotNone(sat, "the saturation whitelist was not found")
        self.assertEqual(set(re.findall(r'"(\w+)"', sat.group(1))), set(limits.LIVE_PARAMS["saturation"]))
        self.assertIn('"deesser"', body)
        self.assertEqual(set(limits.REQUEST_PARAMS["deesser"]), {"threshold"})

    def test_the_equalizers_own_ranges_match(self):
        for field, label in (("freq", "Freq"), ("gain", "Gain"), ("q", "Q")):
            m = re.search(r'"_' + field + r'",\s*n \+ " ' + label + r'",\s*([-\d.]+),\s*([-\d.]+)', EQ8)
            self.assertIsNotNone(m, f"eq8.cpp {field} range not found")
            self.assertEqual((float(m.group(1)), float(m.group(2))), limits.EQ_ABS[field], field)

    def test_the_desks_modes_are_the_ones_python_knows(self):
        m = re.search(r"enum class Mode\s*\{([^}]*)\}", PLAN)
        self.assertIsNotNone(m)
        names = [n.strip().lower() for n in m.group(1).split(",") if n.strip()]
        self.assertEqual(names, [x.replace("-", "") for x in limits.MODES])


class SaturationGuard(unittest.TestCase):
    ROLES = sorted(set(saturation.CAPS) | set(saturation.LIMIT_DB) | {"snare", "cajon", "tom", "guitar", "vocal", "speech", "room"})

    def test_the_distortion_limit_per_role_matches(self):
        cpp = role_table(GUARD, "distortionLimitDb", self.ROLES)
        for role in self.ROLES:
            self.assertEqual(cpp[role], saturation.limit_db(role), f"{role}: satguard.hpp {cpp[role]} dB, saturation.py {saturation.limit_db(role)} dB")

    def test_the_drive_caps_match(self):
        cpp = role_table(GUARD, "driveCapDb", list(saturation.CAPS))
        for role, (drive, _mix) in saturation.CAPS.items():
            self.assertEqual(cpp[role], drive, f"{role}: satguard.hpp drive cap {cpp[role]} dB, saturation.py {drive} dB")

    def test_the_mix_caps_match(self):
        fn = re.search(r"inline\s+double\s+(\w*[Mm]ix\w*[Cc]ap\w*|\w*[Cc]ap\w*[Mm]ix\w*)\s*\(", GUARD)
        self.assertIsNotNone(fn, "satguard.hpp has no mix cap function (lead 40 %, keys 60 %): F6 is not done yet")
        cpp = role_table(GUARD, fn.group(1), list(saturation.CAPS))
        for role, (_drive, mix) in saturation.CAPS.items():
            self.assertEqual(cpp[role], mix, f"{role}: satguard.hpp mix cap {cpp[role]} %, saturation.py {mix} %")

    def test_the_guards_constants_match(self):
        k = constants(GUARD)
        self.assertEqual(k["kStepDb"], saturation.STEP_DB)
        self.assertEqual((k["kOverDb"], k["kOverSeconds"]), (3.0, 2.0))   # the plan's 3 dB for 2 s (S4 section 4.4)


if __name__ == "__main__":
    unittest.main()
