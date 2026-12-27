"""Tests for the live co-pilot's decisions, with a fake OBS (no OBS needed).

  python tools/automix/test_copilot.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import copilot as cp  # noqa: E402


class FakeObs:
    """A desk and an Analyzer the test controls; records what the co-pilot sets."""

    def __init__(self, tracks):
        # tracks: name -> {"role", "volume", "short", "momentary"}
        self.tracks = tracks
        self.calls = []
        self.out_lufs = -30.0
        self.master_devices = []

    def mixer(self, kind, data=None):
        data = data or {}
        names = list(self.tracks)
        if kind == "GetDesk":
            return {"desk": {"tracks": [{"id": n, "name": n, "role": t["role"], "volume": t["volume"]}
                                        for n, t in self.tracks.items()],
                             "live": getattr(self, "live", False),
                             "outs": [{"devices": [dict(d) for d in self.master_devices]}]}}
        if kind == "GetAnalysis":
            return {"tracks": [{"id": n, "momentary_lufs": t["momentary"], "short_lufs": t["short"]}
                               for n, t in self.tracks.items()],
                    "outs": [{"short_lufs": self.out_lufs}]}
        if kind == "SetStrip":
            n = names[data["strip"]["index"]]
            if "volume" in data:
                self.tracks[n]["volume"] = data["volume"]
            self.calls.append((kind, n, data))
            return {"ok": True}
        if kind == "AddDevice":
            self.calls.append((kind, data))
            self.master_devices.append({"type": data["type"], "params": {"gain": 0.0}})
            return {"ok": True, "device": len(self.master_devices) - 1}
        if kind == "SetParam" and data.get("strip", {}).get("kind") == "out" and "id" in data:
            self.master_devices[data["device"]]["params"][data["id"]] = data["value"]
        self.calls.append((kind, data))
        return {"ok": True}


def track(role, volume=0.0, level=-20.0):
    return {"role": role, "volume": volume, "short": level, "momentary": level}


def run(pilot, n):
    for _ in range(n):
        pilot.step()


class EngineObs(FakeObs):
    """A plug-in with the real-time engine (SetCopilot / GetCopilot)."""

    def __init__(self, tracks):
        super().__init__(tracks)
        self.copilot = []
        self.engine_on = False

    def mixer(self, kind, data=None):
        if kind == "GetCopilot":
            return {"ok": True, "on": self.engine_on, "tracks": []}
        if kind == "SetCopilot":
            self.copilot.append(data)
            self.engine_on = bool(data.get("on", False))
            return {"ok": True, "on": self.engine_on, "tracks": []}
        return super().mixer(kind, data)


class EngineTests(unittest.TestCase):
    """With the plug-in's engine, the tool sends the rules and never moves a fader itself."""

    def test_sends_rules_once_and_moves_no_fader(self):
        obs = EngineObs({"Lead": track("lead-vocal"), "BGV": track("bgv"), "Keys": track("piano")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        self.assertTrue(pilot.engine)
        run(pilot, 10)
        self.assertEqual(len(obs.copilot), 1)  # rules sent once (they didn't change)
        rules = {r["index"]: r for r in obs.copilot[0]["tracks"]}
        self.assertTrue(obs.copilot[0]["on"])
        self.assertTrue(rules[0]["lead"] and not rules[0]["managed"])
        levels = cp.track_levels({"Lead": "lead-vocal", "BGV": "bgv", "Keys": "piano"}, ["Lead"])
        self.assertAlmostEqual(rules[1]["place"], levels["BGV"], delta=0.01)
        self.assertTrue(rules[1]["vocal"] and not rules[2]["vocal"])
        self.assertFalse(any(c[0] == "SetStrip" and "volume" in c[2] for c in obs.calls if len(c) == 3))
        self.assertTrue(any(c[0] == "AddDevice" for c in obs.calls))  # the master still gets its limiter

    def test_without_the_lead_another_voice_stands_in_until_it_sings(self):
        """1.3.1: a dead lead mic, or a service that opens with someone speaking, left the desk alone while the chip
        said "holding the mix"."""
        obs = EngineObs({"Lead": track("lead-vocal", level=-120.0), "Pastor": track("speech"), "Keys": track("piano")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5, role="autopilot")
        run(pilot, 4)
        self.assertFalse(obs.engine_on)
        self.assertIn("waiting for the lead vocal", pilot.chip[0])
        run(pilot, int(cp.LEAD_WAIT_S / 0.5) + 2)
        self.assertTrue(obs.engine_on)
        rules = {r["index"]: r for r in obs.copilot[-1]["tracks"]}
        self.assertTrue(rules[1]["lead"] and rules[1]["vocal"])
        obs.tracks["Lead"].update(short=-20.0, momentary=-20.0)
        run(pilot, 3)
        rules = {r["index"]: r for r in obs.copilot[-1]["tracks"]}
        self.assertTrue(rules[0]["lead"] and not rules[1]["lead"])
        self.assertTrue(rules[1]["vocal"])                          # the pastor is a voice, not an instrument
        self.assertIn("holding the mix", pilot.chip[0])

    def test_new_rules_when_the_lead_changes(self):
        obs = EngineObs({"Lead": track("lead-vocal"), "BGV": track("bgv")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        run(pilot, 3)
        obs.tracks["Lead"]["role"], obs.tracks["BGV"]["role"] = "bgv", "lead-vocal"
        run(pilot, 3)
        self.assertEqual(len(obs.copilot), 2)
        self.assertTrue({r["index"]: r for r in obs.copilot[-1]["tracks"]}[1]["lead"])


class FollowsTheAutopilot(unittest.TestCase):
    """The Copilot holds what the Autopilot set last, never an older mix (owner, 2026-11-27)."""

    def places(self, tmp, desk, style="church-acoustic", bgv=-9.0):
        import json
        f = Path(tmp) / "build-places.json"
        f.write_text(json.dumps({"made": "now", "style": style, "desk": desk,
                                 "places": {"BGV": bgv, "Keys": -4.0}}), encoding="utf-8")
        return f

    def setUp(self):
        self.obs = EngineObs({"Lead": track("lead-vocal"), "BGV": track("bgv"), "Keys": track("piano")})
        self.desk = [["Lead", "lead-vocal"], ["BGV", "bgv"], ["Keys", "piano"]]

    def rules(self):
        return {r["index"]: r["place"] for r in self.obs.copilot[-1]["tracks"]}

    def test_holds_builds_places_and_follows_a_new_build(self):
        import os
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            pilot = cp.CoPilot(self.obs, apply=True, interval=0.5)
            pilot.places_file = self.places(tmp, self.desk)
            run(pilot, 2)
            self.assertAlmostEqual(self.rules()[1], -9.0)
            f = self.places(tmp, self.desk, bgv=-3.0)  # Build runs again
            os.utime(f, (f.stat().st_atime, f.stat().st_mtime + 5))
            run(pilot, 2)
            self.assertAlmostEqual(self.rules()[1], -3.0)

    def test_ignores_places_from_another_desk_or_style(self):
        import tempfile
        levels = cp.track_levels({"Lead": "lead-vocal", "BGV": "bgv", "Keys": "piano"}, ["Lead"])
        for desk, style in ((self.desk[:2] + [["Organ", "organ"]], "church-acoustic"), (self.desk, "rock")):
            with tempfile.TemporaryDirectory() as tmp:
                self.setUp()
                pilot = cp.CoPilot(self.obs, apply=True, interval=0.5)
                pilot.places_file = self.places(tmp, desk, style)
                run(pilot, 2)
                self.assertAlmostEqual(self.rules()[1], levels["BGV"], delta=0.01)  # the style's own place

    def test_engine_switched_off_from_outside_comes_back(self):
        pilot = cp.CoPilot(self.obs, apply=True, interval=0.5)
        run(pilot, 2)
        self.obs.engine_on = False  # an Autopilot run switched it off
        run(pilot, 2)
        self.assertTrue(self.obs.engine_on)
        self.assertEqual(len(self.obs.copilot), 2)


class CoPilotTests(unittest.TestCase):
    def test_bgv_and_band_go_to_their_groups_slowly(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "BGV": track("bgv"), "Keys": track("piano")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        pilot.step()
        self.assertLessEqual(abs(obs.tracks["BGV"]["volume"]), 0.75 + 1e-9)  # at most 1.5 dB/s
        run(pilot, 20)
        levels = cp.track_levels({"Lead": "lead-vocal", "BGV": "bgv", "Keys": "piano"}, ["Lead"])
        self.assertAlmostEqual(levels["BGV"], cp.LEVELS["bgv_vs_lead"] - cp.LEVELS.get("lead_lift_db", 0.0), delta=0.01)
        self.assertAlmostEqual(obs.tracks["BGV"]["volume"], levels["BGV"], delta=0.4)    # the BGV bus 3 under the lead
        self.assertAlmostEqual(obs.tracks["Keys"]["volume"], levels["Keys"], delta=0.4)  # the band 2.5 under the vocal bus
        self.assertEqual(obs.tracks["Lead"]["volume"], 0.0)  # the lead's fader is never moved

    def test_your_limit_holds_until_you_push_back(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "BGV": track("bgv")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        run(pilot, 20)
        obs.tracks["BGV"]["volume"] = -12.0  # you pull it down
        run(pilot, 20)
        self.assertLessEqual(obs.tracks["BGV"]["volume"], -11.9)  # Auto stays under your level
        obs.tracks["BGV"]["volume"] = 3.0    # you push it back up past Auto's level
        run(pilot, 20)
        self.assertAlmostEqual(obs.tracks["BGV"]["volume"], cp.LEVELS["bgv_vs_lead"] - cp.LEVELS.get("lead_lift_db", 0.0),
                               delta=0.4)  # the limit is gone

    def test_a_speaker_on_a_bgv_mic_comes_up_to_the_lead(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "PR": track("bgv")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        run(pilot, 20)
        obs.tracks["Lead"]["momentary"] = obs.tracks["Lead"]["short"] = -70.0  # the lead stops
        run(pilot, 20)
        self.assertGreater(obs.tracks["PR"]["volume"], -1.0)  # alone: the lead's level

    def test_a_silent_track_is_never_pushed_up(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "BGV": track("bgv", volume=-20.0, level=-70.0)})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        run(pilot, 20)
        self.assertEqual(obs.tracks["BGV"]["volume"], -20.0)

    def test_suggest_only_moves_nothing(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "BGV": track("bgv")})
        pilot = cp.CoPilot(obs, apply=False, interval=0.5)
        run(pilot, 10)
        self.assertFalse([c for c in obs.calls if c[0] in ("SetStrip", "AddDevice", "SetParam")])

    def test_master_gets_a_limiter_at_minus_3(self):
        obs = FakeObs({"Lead": track("lead-vocal")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        pilot.step()
        self.assertTrue(any(c[0] == "AddDevice" and c[1]["type"] == "limiter" for c in obs.calls))
        run(pilot, 5)
        self.assertEqual(sum(1 for c in obs.calls if c[0] == "AddDevice"), 1)  # added once
        ceilings = [c[1]["value"] for c in obs.calls if c[0] == "SetParam" and c[1].get("id") == "ceiling"]
        self.assertEqual(ceilings, [-3.0])
        self.assertEqual(obs.master_devices[0]["params"]["gain"], 0.0)  # the ride waits for 30 s of the loud part (C7)

    def test_loudest_singer_leads_when_none_is_chosen(self):
        obs = FakeObs({"A": track("bgv", level=-18.0), "B": track("bgv", level=-26.0)})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        run(pilot, 12)  # the 4 s hold
        self.assertEqual(pilot.auto_leads, ["A"])


class Clocked:
    """A pilot with a clock the test moves."""

    def __init__(self, obs, **kw):
        self.t = 100.0
        self.pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        self.pilot.clock = lambda: self.t
        for k, v in kw.items():
            setattr(self.pilot, k, v)

    def run(self, seconds):
        for _ in range(int(seconds / 0.5)):
            self.t += 0.5
            self.pilot.step()


class MasterRideTests(unittest.TestCase):
    """Plan C7: the stream master's ride reads the loud part of a long window and moves slowly."""

    def feed(self, ride, t0, seconds, short, gain, dt=0.5):
        t, g, moved = t0, gain, []
        for _ in range(int(seconds / dt)):
            t += dt
            new = ride.step(t, short, g)
            if new is not None:
                moved.append((t, new - g))
                g = new
        return t, g, moved

    def test_nothing_moves_until_30_s_of_playing_have_been_heard(self):
        r = cp.MasterRide()
        t, g, moved = self.feed(r, 0, 29, -24.0, 0.0)
        self.assertEqual(moved, [])
        t, g, moved = self.feed(r, t, 20, -24.0, g)
        self.assertTrue(moved)

    def test_at_most_a_tenth_of_a_db_a_second(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 31, -30.0, 0.0)
        t0, g0 = t, g
        t, g, moved = self.feed(r, t, 40, -30.0, g)     # 16 dB under the aim: it wants to go up fast
        self.assertLessEqual(abs(g - g0), 0.1 * (t - t0) + 0.11)
        self.assertGreater(g - g0, 2.5)                 # and it does go that way
        for _, step in moved:
            self.assertLessEqual(abs(step), 0.15)

    def test_stays_within_3_db_of_where_it_was_set(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 400, -30.0, 1.0)
        self.assertAlmostEqual(g, 4.0, delta=0.15)
        t, g, _ = self.feed(r, t, 200, -30.0, g)
        self.assertLessEqual(g, 4.05)

    def test_a_hot_mix_comes_down_to_the_aim_within_the_span(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 400, -6.0, 0.0)
        self.assertAlmostEqual(g, -3.0, delta=0.15)

    def test_it_reads_the_loud_part_not_the_last_seconds(self):
        r = cp.MasterRide()
        t = 0.0
        for k in range(100):                              # 50 s: a loud chorus (-14) with a quiet verse (-26)
            t += 0.5
            r.step(t, -14.0 if k % 4 else -26.0, 0.0)
        loud = r.loud_part(t)
        self.assertAlmostEqual(loud, -14.0, delta=0.6)

    def test_never_up_in_a_quiet_section(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 40, -22.0, 0.0)          # the loud part: -22, 8 under the aim
        t0, g0 = t, g
        t, g, moved = self.feed(r, t, 6, -40.0, g)           # a quiet moment (18 dB under the loud part)
        self.assertEqual([m for m in moved if m[1] > 0], [])
        t, g, moved = self.feed(r, t, 20, -22.0, g)          # loud again: up is allowed
        self.assertGreater(g, g0)

    def test_held_still_while_a_live_fix_listens_and_no_catching_up_afterwards(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 40, -30.0, 0.0)
        r.frozen = True
        t, g2, moved = self.feed(r, t, 40, -30.0, g)
        self.assertEqual(moved, [])
        r.frozen = False
        t, g3, moved = self.feed(r, t, 3, -30.0, g2)
        self.assertLessEqual(g3 - g2, 0.31)                  # 0.1 dB/s, not 4 dB at once

    def test_a_gain_you_set_by_hand_is_the_new_origin(self):
        r = cp.MasterRide()
        t, g, _ = self.feed(r, 0, 400, -30.0, 0.0)           # up to +3
        self.assertAlmostEqual(g, 3.0, delta=0.15)
        t, g, _ = self.feed(r, t, 5, -30.0, -6.0)           # you pull it to -6
        t, g, _ = self.feed(r, t, 400, -30.0, g)
        self.assertAlmostEqual(g, -3.0, delta=0.2)           # +3 from where you put it

    def test_closed_loop_it_settles_and_does_not_hunt(self):
        """2026-11-28 rig run 11: through verses and choruses the stream gain swung +2 to +8 dB. Here the reading IS the
        music plus the gain (closed loop), as on the rig: the start left the gain at +5; 2-minute choruses at -19 and
        2-minute verses at -24, for twelve minutes. The old ride swung across its whole +2..+8 span with the song."""
        r = cp.MasterRide()
        t, g, seen = 0.0, 5.0, []
        while t < 720:
            t += 0.5
            music = -19.0 if int(t // 120) % 2 == 0 else -24.0
            new = r.step(t, music + g, g)
            if new is not None:
                g = new
            if t > 360:
                seen.append(g)
        self.assertLessEqual(max(seen) - min(seen), 1.0)       # settled: no hunting with the arrangement
        self.assertAlmostEqual(-19.0 + seen[-1], -14.0, delta=1.0)   # the choruses at the aim

    def test_refused_writes_never_walk_the_span(self):
        """Writes refused while a live fix holds the desk (the gain stays) must not read as your hand: the span keeps
        its centre. Closed loop, music at -26 (12 under the aim), every second write refused, 10 minutes."""
        r = cp.MasterRide()
        t, g, k, seen = 0.0, 0.0, 0, []
        while t < 600:
            t += 0.5
            new = r.step(t, -26.0 + g, g)
            if new is not None:
                k += 1
                if k % 2:
                    g = new                       # landed
            seen.append(g)
        self.assertLessEqual(max(seen), 3.0 + 0.15)    # never past the origin's +3 dB

    def test_the_copilot_rides_with_it(self):
        obs = FakeObs({"Lead": track("lead-vocal")})
        c = Clocked(obs)
        c.run(5)
        self.assertEqual(obs.master_devices[0]["params"]["gain"], 0.0)
        c.run(60)
        self.assertGreater(obs.master_devices[0]["params"]["gain"], 0.5)
        self.assertLessEqual(obs.master_devices[0]["params"]["gain"], 0.1 * 65 + 0.2)

    def test_no_limiter_is_added_mid_service(self):
        obs = FakeObs({"Lead": track("lead-vocal")})
        obs.live = True
        c = Clocked(obs)
        c.run(10)
        self.assertFalse([x for x in obs.calls if x[0] == "AddDevice"])    # the desk builds it with the desk
        obs.live = False
        c.run(2)
        self.assertTrue([x for x in obs.calls if x[0] == "AddDevice"])      # not live: as before


class LiveFixScheduling(unittest.TestCase):
    """The Copilot starts the live fix by itself, on the scheduler's terms (plan §3.0)."""

    def setUp(self):
        import livefix
        from unittest import mock
        self.started = []
        outer = self

        class FakeFix:
            def __init__(self, obs, **kw):
                self.kw = kw

            def run(self, only=None, why=""):
                outer.started.append((only, why))
                self.kw["hold"](True)
                self.kw["hold"](False)
                return livefix.FixResult("done", "nothing", plan=livefix.FixPlan())

        self.patches = [mock.patch.object(livefix, "LiveFix", FakeFix),
                        mock.patch.object(livefix, "scan_problems", lambda desk, an, targets: {"Keys": [("box", 9.0)]})]
        for p in self.patches:
            p.start()

    def tearDown(self):
        for p in self.patches:
            p.stop()

    def pilot(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "Keys": track("piano")})
        return obs, Clocked(obs, autofix=True)

    def settle(self, c):
        if c.pilot.fix_thread is not None:
            c.pilot.fix_thread.join(2.0)

    def test_it_waits_for_the_problem_to_hold_then_fixes_once(self):
        obs, c = self.pilot()
        c.run(25)
        self.assertEqual(self.started, [])
        c.run(15)
        self.settle(c)
        self.assertEqual(len(self.started), 1)
        self.assertEqual(self.started[0][0], ["Keys"])
        c.run(120)
        self.settle(c)
        self.assertEqual(len(self.started), 1)            # a track at most once in 5 minutes

    def test_not_without_apply_or_the_flag(self):
        obs = FakeObs({"Lead": track("lead-vocal"), "Keys": track("piano")})
        c = Clocked(obs)                                   # autofix off by default
        c.run(60)
        self.assertEqual(self.started, [])
        c.pilot.autofix = True
        c.pilot.apply = False
        c.run(60)
        self.assertEqual(self.started, [])

    def test_tweak_live_now_runs_at_once(self):
        obs, c = self.pilot()
        c.run(2)
        c.pilot.request_tweak()
        c.run(1)
        self.settle(c)
        self.assertEqual(len(self.started), 1)
        self.assertFalse(c.pilot.tweak_requested)

    def test_levels_are_held_while_the_fix_listens(self):
        obs, c = self.pilot()
        c.pilot.hold(True)
        self.assertTrue(c.pilot.frozen and c.pilot.ride.frozen)
        obs.tracks["Keys"]["volume"] = -20.0
        c.run(10)
        self.assertEqual(obs.tracks["Keys"]["volume"], -20.0)    # no fader riding while frozen
        c.pilot.hold(False)
        self.assertFalse(c.pilot.frozen or c.pilot.ride.frozen)


class StdinPipe(unittest.TestCase):
    """Rig, 2026-11-27: the desk starts the runner with an open stdin pipe (to send it commands). About half the
    time the main thread froze inside `import numpy` while the reader thread waited on the pipe, and the runner said
    "applying" and never moved a fader. Every other test uses an in-process fake, so none could see it.

    HONEST LIMIT: the freeze is a race that an offline test could not reproduce (the old reader passes this smoke
    test too). It was measured on the rig, the real runner with a silent pipe against a desk: the old code switched
    the engine on in 4 of 8 trials, the fixed one in 12 of 12. The fix is structural: main() imports everything the
    loop needs before the reader starts, and the reader uses os.read, not the text wrapper. If this runner is
    changed again, repeat that rig trial."""

    def test_a_late_import_beside_the_reader_finishes(self):
        import subprocess
        code = (
            "import sys\n"
            f"sys.path.insert(0, {str(HERE)!r})\n"
            "import copilot as cp\n"
            "class P:\n"
            "    def submit(self, line): pass\n"
            "cp.start_command_reader(P())\n"
            "import numpy, scipy.signal\n"        # a fresh import beside a thread blocked on stdin
            "print('imported')\n"
        )
        proc = subprocess.Popen([sys.executable, "-I", "-c", code], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        try:
            out, err = proc.communicate(timeout=60)     # stdin stays open: the reader is blocked the whole time
        except subprocess.TimeoutExpired:
            proc.kill()
            self.fail("the main thread froze while the stdin reader waited")
        self.assertIn("imported", out, err)

    def test_the_reader_hands_over_whole_lines_from_a_pipe(self):
        import os
        got = []

        class P:
            def submit(self, line):
                got.append(line)

        r, w = os.pipe()

        class F:                                        # a file-like with a real descriptor
            def fileno(self):
                return r

        t = cp.start_command_reader(P(), F())
        os.write(w, b"tweak-now\nstyle modern-worship\ntargets -")
        os.write(w, b"\n")
        os.close(w)
        t.join(5)
        os.close(r)
        self.assertEqual(got, ["tweak-now", "style modern-worship", "targets -"])


if __name__ == "__main__":
    unittest.main()
