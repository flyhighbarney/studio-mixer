"""A whole service, offline (plan §6.1): the fake desk plays scripted material while the runner (copilot.py, the mix
bot) and the modelled engine (fakedesk.FakeEngine: track bots, human fades, range, surge, a voice alone) work.

  python tools/automix/test_service.py

The script: the rehearsal start, a song with a quiet verse and a loud chorus, a gap, a second song where the Sounds
offset lifts a part and the operator moves a fader, a gap, a sermon. Checked from the desk's own block trace
(every 21 ms): the range limits, the fade times and speeds, the parallel fades, the "sticks together" rules in every
request sent, the operator's move kept and eased back, the tone layer silent on instruments in the sermon, and the
Copilot (assist) that only catches and gives back.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import contextlib
import io
import json
import math
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import copilot as cp  # noqa: E402
import fakedesk as fd  # noqa: E402
import mixprofile as mp  # noqa: E402
import singers  # noqa: E402
import styles  # noqa: E402

ROLES = {"Lead": "lead-vocal", "BGV1": "bgv", "BGV2": "bgv", "Piano": "piano", "Organ": "organ", "AGtr": "acoustic-guitar",
         "AGtr2": "acoustic-guitar", "AGtr3": "acoustic-guitar", "EGtr": "electric-guitar", "Bass": "bass-guitar", "Kick": "kick", "Snare": "snare", "PR": "bgv"}
VOCAL = {"Lead", "BGV1", "BGV2", "PR"}
BLOCK = fd.BLOCK_S


def bound_s(d: float) -> float:
    """The most a fade of d dB may take (owner): 2 s up to 4 dB, 3 s up to 8 dB, then 0.25 s a dB."""
    d = abs(d)
    return 2.0 if d <= 4.0 else (3.0 if d <= 8.0 else 3.0 + 0.25 * (d - 8.0))


class Service:
    """The runner and the desk, played together."""

    def __init__(self, role="autopilot", with_fix=False):
        styles.reset()
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["STUDIO_MIXER_STATE"] = self.tmp.name
        self.role_of = {n: ("lead-vocal" if n == "Lead" else r) for n, r in ROLES.items()}
        self.place = mp.track_levels({n: r for n, r in self.role_of.items() if n != "PR"}, ["Lead"])
        self.desk = fd.FakeDesk({n: {"role": r} for n, r in ROLES.items()}, live=True)
        self.base_level = {}
        for k, n in enumerate(ROLES):
            if n == "Lead":
                self.base_level[n] = -20.0
            elif n == "PR":
                self.base_level[n] = -22.0
            else:      # the input sits 1-3 dB off where it should be: the engine has something to do, inside its range
                self.base_level[n] = -20.0 + self.place[n] - (-1.5, 1.0, -0.5, 1.2, 0.3, -1.0, 0.6)[k % 7]
        self.cur_scene = "silence"
        self.desk.signal = {n: (lambda t, n=n: self.level(n, t)) for n in ROLES}
        self.pilot = cp.CoPilot(self.desk, apply=True, interval=0.5, role=role)
        self.pilot.clock = self.desk.now
        self.pilot.offsets_file = Path(self.tmp.name) / "offsets.json"
        self.songs = []
        self.log = io.StringIO()
        self.passes = 0
        self.fading_counts = []
        self.chips = []

    # ---- the script (times in desk seconds)
    SONG1_VERSE = (0.0, 50.0)
    SONG1_CHORUS = (50.0, 90.0)
    GAP1 = (90.0, 105.0)
    SONG2 = (105.0, 165.0)
    GAP2 = (165.0, 177.0)
    SERMON = (177.0, 215.0)
    SONG3 = (215.0, 275.0)

    def level(self, name, t):
        lo, hi = self.SONG1_VERSE[0], self.SONG1_CHORUS[1]
        if lo <= t < self.SONG1_VERSE[1]:
            return None if name == "PR" else self.base_level[name] - 8.0
        if self.SONG1_CHORUS[0] <= t < hi:
            return None if name == "PR" else self.base_level[name]
        if self.SONG2[0] <= t < self.SONG2[1]:
            if name in ("PR", "Organ"):
                return None
            return self.base_level[name] - 3.0
        if self.SERMON[0] <= t < self.SERMON[1]:
            return self.base_level["PR"] if name == "PR" else None
        if self.SONG3[0] <= t < self.SONG3[1]:
            return None if name == "PR" else self.base_level[name]
        return None

    def run_to(self, t_end, on_pass=None):
        while self.desk.now() < t_end - fd.BLOCK_S:
            self.desk.advance(0.5)
            with contextlib.redirect_stdout(self.log):
                self.pilot.step()
            self.passes += 1
            rep = self.desk.engine.report()
            self.fading_counts.append(sum(1 for r in rep["tracks"] if r["fading"]))
            if self.pilot.chip:
                self.chips.append((self.desk.now(), self.pilot.chip))
            if on_pass:
                on_pass(self)

    def close(self):
        os.environ.pop("STUDIO_MIXER_STATE", None)
        self.tmp.cleanup()

    # ---- readings
    def requests(self):
        return [r for r in self.desk.engine.requests if "tracks" in r]

    def idx(self, name):
        return list(ROLES).index(name)

    def heard_lu(self, name):
        e = self.desk.engine
        b = e.bot(self.idx(name))
        return b.slow + self.desk.track(name)["volume"] + b.auto - e.ref


class WholeService(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.svc = Service()
        s = cls.svc
        cls.snap = {}
        s.run_to(60.0)
        cls.snap["chorus_start"] = {n: s.desk.engine.bot(s.idx(n)).auto for n in ROLES}
        s.run_to(80.0)
        cls.snap["chorus_end"] = {n: s.desk.engine.bot(s.idx(n)).auto for n in ROLES}
        s.run_to(100.0)                                       # the gap
        cls.snap["gap_phase"] = s.desk.engine.phase
        s.run_to(125.0)
        # Sounds' "Buried": a lift of the acoustic guitar by 3 dB (the file the runner follows)
        singers.add_place_offset("AGtr", 6.0, s.pilot.offsets_file)
        s.run_to(138.0)
        cls.snap["guitar_lifted"] = [r for r in s.requests() if r["t"] >= 125.0]
        # the operator pushes the Piano fader up 3 dB
        s.desk.operator_fader("Piano", 3.0)
        s.run_to(141.0)
        cls.snap["piano_after_touch"] = s.heard_lu("Piano")
        cls.snap["piano_place_sent"] = next(t["place"] for t in s.requests()[-1]["tracks"] if t["index"] == s.idx("Piano"))
        cls.snap["piano_touch_level"] = s.heard_lu("Piano")
        s.run_to(160.0)
        cls.snap["piano_kept"] = s.heard_lu("Piano")
        s.run_to(176.0)                                       # the gap
        cls.snap["gap2_phase"] = s.desk.engine.phase
        s.run_to(214.0)                                       # the sermon
        cls.snap["pr_alone"] = s.desk.engine.report()["tracks"][s.idx("PR")]
        cls.snap["pr_alone_heard"] = s.heard_lu("PR")
        s.run_to(222.0)
        cls.snap["piano_back_start"] = s.heard_lu("Piano")
        s.run_to(270.0)                                       # the third song: the piano is back at the benchmark
        cls.snap["piano_back"] = s.heard_lu("Piano")

    @classmethod
    def tearDownClass(cls):
        cls.svc.close()

    # ---- the limits
    def test_range_holds_every_block(self):
        e = self.svc.desk.engine
        for name in ROLES:
            i = self.svc.idx(name)
            lim = 10.0 if name in VOCAL else 4.0
            worst = max(abs(a - e.bot(i).start) for a in e.trace[i])
            self.assertLessEqual(worst, lim + 1e-6, name)

    def test_the_engine_gets_one_request_with_the_profile_and_phase(self):
        first = self.svc.requests()[0]
        self.assertEqual(first["profile"], "engineer")
        self.assertEqual(first["phase"], "song")
        self.assertTrue(first["on"])

    def test_the_lead_never_gets_a_gain(self):
        self.assertTrue(all(abs(a) < 1e-9 for a in self.svc.desk.engine.trace[0]))

    # ---- the fade times hold
    def segments(self):
        """Contiguous movement of each track's automatic gain, from the block trace alone: (track, t0, dur, net dB)."""
        e = self.svc.desk.engine
        out = []
        surge = {(s["track"]) for s in e.surges}
        for i, tr in e.trace.items():
            if i in surge:
                continue
            start, last = None, None
            for k in range(1, len(tr)):
                moving = abs(tr[k] - tr[k - 1]) > 1e-6
                if moving and start is None:
                    start = k - 1
                if (not moving or k == len(tr) - 1) and start is not None:
                    end = k if moving else k - 1
                    out.append((i, start * BLOCK, (end - start) * BLOCK, tr[end] - tr[start]))
                    start = None
        return out

    def test_every_move_takes_at_least_a_second_and_no_move_is_a_jump(self):
        segs = self.segments()
        self.assertGreater(len(segs), 5)
        for i, t0, dur, net in segs:
            if abs(net) < 0.02:
                continue
            self.assertGreaterEqual(dur, 1.0 - 3 * BLOCK, f"track {i} at {t0:.1f}: {net:+.2f} dB in {dur:.2f} s")
        e = self.svc.desk.engine
        for i, tr in e.trace.items():
            for k in range(1, len(tr)):
                self.assertLessEqual(abs(tr[k] - tr[k - 1]) / BLOCK, 4.6, f"track {i} block {k}")   # eased: 1.5 x D / T at most

    def test_no_corner_in_a_fade(self):
        e = self.svc.desk.engine
        for i, tr in e.trace.items():
            for k in range(2, len(tr)):
                acc = (tr[k] - 2 * tr[k - 1] + tr[k - 2]) / (BLOCK * BLOCK)
                started = any(abs(f["t0"] / BLOCK - (k - 1)) < 1.5 and f["track"] == i for f in e.fades)
                if not started:
                    self.assertLessEqual(abs(acc), 16.0, f"track {i} block {k}")

    def test_isolated_fades_take_the_table_time_and_never_more_than_the_owner_allows(self):
        e = self.svc.desk.engine
        checked = 0
        for f in e.fades:
            if f["t1"] is None or f["bent"]:
                continue
            d = abs(f["x1"] - f["x0"])
            dur = f["t1"] - f["t0"]
            self.assertLessEqual(dur, bound_s(d) + 2 * BLOCK, f)
            self.assertGreaterEqual(dur, 1.0 - 2 * BLOCK, f)
            if f["v0"] == 0.0:
                # the table's time, or the time the order asked for (fade_s) inside [1 s, cap] (D4)
                want = fd.engine_fade_seconds(d) if not f["asked"] else min(max(1.0, f["asked"]), fd.engine_fade_cap(d))
                self.assertAlmostEqual(dur, want, delta=2 * BLOCK)
            checked += 1
        self.assertGreater(checked, 3)

    def test_a_new_target_in_a_fade_bends_it_and_never_stops_dead(self):
        e = self.svc.desk.engine
        bent = [f for f in e.fades if f["bent"] and f["t1"] is not None]
        for f in bent:
            k = int(round(f["t0"] / BLOCK))
            tr = e.trace[f["track"]]
            if 1 <= k < len(tr) - 3:
                before = (tr[k] - tr[k - 1]) / BLOCK
                after = (tr[k + 1] - tr[k]) / BLOCK
                self.assertLessEqual(abs(after - before), 2.5, f)       # the speed continues: no stop, no kick

    # ---- the team works in parallel
    def test_orders_on_two_tracks_fade_at_the_same_time_and_the_bot_never_waits(self):
        e = self.svc.desk.engine
        pairs = []
        for r in self.svc.requests():
            movers = [t for t in r["tracks"] if "fade_s" in t]
            if len(movers) >= 2:
                pairs.append((r["t"], {t["index"] for t in movers}))
        self.assertTrue(pairs, "the lift of the guitar should have been paired with an ease of the others")
        t_req, idx = pairs[0]
        starts = [f for f in e.fades if f["track"] in idx and abs(f["t0"] - t_req) < 0.1]
        self.assertGreaterEqual(len(starts), 2)
        self.assertLessEqual(max(f["t0"] for f in starts) - min(f["t0"] for f in starts), BLOCK + 1e-9)   # the same audio block
        self.assertTrue(all(f["t1"] is None or f["t1"] > max(g["t0"] for g in starts) for f in starts))   # they overlap
        self.assertGreaterEqual(max(self.svc.fading_counts), 2)
        self.assertEqual(len(starts) and len({round(r["fade_s"], 2) for r in next(x for x in self.svc.requests()
                                              if x["t"] == t_req)["tracks"] if "fade_s" in r}), 1)       # one shared time

    # ---- it sticks together
    def places(self, req):
        return {t["index"]: t["place"] for t in req["tracks"] if t["managed"]}

    def test_no_order_brings_a_part_over_the_lead(self):
        for r in self.svc.requests():
            for t in r["tracks"]:
                if t["managed"]:
                    self.assertLess(t["place"], -1.0, (r["t"], t))

    def test_the_mix_total_never_rises_more_than_1_lu_in_one_set(self):
        reqs = self.svc.requests()
        for a, b in zip(reqs, reqs[1:]):
            tot = lambda r: mp.esum([0.0] + list(self.places(r).values()))   # noqa: E731
            self.assertLessEqual(tot(b) - tot(a), 1.0 + 1e-6, b["t"])

    def test_a_paired_move_keeps_the_bus_total(self):
        reqs = self.svc.requests()
        found = False
        for a, b in zip(reqs, reqs[1:]):
            movers = {t["index"] for t in b["tracks"] if "fade_s" in t}
            if len(movers) < 2:
                continue
            buses = {mp.bus_of(self.svc.role_of[list(ROLES)[i]]) for i in movers}
            for bus in buses:
                members = [i for i, n in enumerate(ROLES) if mp.bus_of(self.svc.role_of[n]) == bus and i in self.places(a)]
                if len(members) < 2 or not (set(members) & movers):
                    continue
                before = mp.esum([self.places(a)[i] for i in members])
                after = mp.esum([self.places(b)[i] for i in members if i in self.places(b)])
                self.assertLessEqual(after - before, 0.5 + 1e-6, (b["t"], bus))
                found = True
        self.assertTrue(found)

    def test_the_band_stays_against_the_voices(self):
        gap = mp.LEVELS["vocals_over_instruments"]
        for r in self.svc.requests():
            p = self.places(r)
            names = list(ROLES)
            voc = mp.esum([0.0] + [v for i, v in p.items() if names[i] in VOCAL])
            ins = mp.esum([v for i, v in p.items() if names[i] not in VOCAL])
            self.assertLessEqual(ins - voc, -gap + 0.5 + 1e-6, r["t"])

    # ---- the song, the gap, your hand
    def test_a_quiet_verse_is_not_pushed_up_to_the_chorus(self):
        a, b = self.snap["chorus_start"], self.snap["chorus_end"]
        for name in ROLES:
            if name in ("Lead", "PR"):
                continue
            self.assertLessEqual(abs(b[name] - a[name]), 2.0, name)

    def test_the_phases_follow_the_music(self):
        self.assertEqual(self.snap["gap_phase"], "between")
        self.assertEqual(self.snap["gap2_phase"], "between")
        phases = [r["phase"] for r in self.desk_requests() if "phase" in r]
        self.assertIn("between", phases)
        self.assertIn("song", phases)

    def desk_requests(self):
        return self.svc.desk.engine.requests

    def test_the_operators_move_is_kept_for_the_song(self):
        self.assertAlmostEqual(self.snap["piano_kept"], self.snap["piano_touch_level"], delta=0.6)
        self.assertGreater(self.snap["piano_kept"], self.svc.place["Piano"] + 1.5)    # still the 3 dB over the benchmark

    def test_the_operators_move_changes_no_place(self):
        # D3: the desk keeps the fader move as your offset on its base; the place sent stays the benchmark's
        self.assertAlmostEqual(self.snap["piano_place_sent"], self.svc.place["Piano"], delta=1.0)

    def test_a_rebase_for_the_piano_goes_out_once_at_the_gap(self):
        rebases = [(r["t"], t["index"]) for r in self.desk_requests() for t in r.get("tracks", []) if t.get("rebase")]
        self.assertEqual([i for _, i in rebases], [self.svc.idx("Piano")])
        self.assertTrue(165.0 < rebases[0][0] < 180.0, rebases)

    def test_at_the_gap_it_eases_back_to_the_benchmark(self):
        # (a track that isn't playing is held: the piano comes back when the music does, in the next song)
        self.assertAlmostEqual(self.snap["piano_back"], self.svc.place["Piano"], delta=1.8)
        self.assertEqual(self.svc.desk.track("Piano")["volume"], 3.0)             # the operator's fader is never moved

    def test_the_sounds_lift_moved_the_guitar_and_eased_the_others(self):
        reqs = self.snap["guitar_lifted"]
        self.assertTrue(reqs)
        last = reqs[-1]
        names = list(ROLES)
        self.assertGreater(self.places(last)[names.index("AGtr")], self.svc.place["AGtr"] + 0.5)

    # ---- the sermon
    def test_a_voice_alone_goes_to_the_lead_level(self):
        pr = self.snap["pr_alone"]
        self.assertTrue(pr["alone"])
        self.assertAlmostEqual(self.snap["pr_alone_heard"], 0.0, delta=3.0)

    def test_the_chip_says_what_it_does(self):
        texts = {c[1][0] for c in self.svc.chips}
        self.assertIn("Autopilot: holding the mix", texts)
        self.assertTrue(any(t.startswith("Autopilot: ") and (" up " in t or " down " in t) and "fading" in t for t in texts), texts)
        self.assertTrue(any("keeping your Piano level" in t for t in self.svc.pilot.fix_log), self.svc.pilot.fix_log)


class SermonHasNoToneSteps(unittest.TestCase):
    """Speech: no tone steps on instruments (plan §3.5), checked with the live fix stubbed."""

    def test_no_instrument_is_nudged_while_a_voice_preaches(self):
        import livefix
        from unittest import mock
        started = []

        class FakeFix:
            def __init__(self, obs, **kw):
                self.kw = kw

            def run(self, only=None, why=""):
                started.append((self.kw.get("who"), only, bool(self.kw.get("nudge"))))
                return livefix.FixResult("done", "nothing", plan=livefix.FixPlan())

        problems = lambda desk, an, targets: {s["id"]: [("tone", 6.0)] for s in desk["tracks"]}   # noqa: E731
        with mock.patch.object(livefix, "LiveFix", FakeFix), mock.patch.object(livefix, "scan_problems", problems):
            s = Service()
            s.pilot.autofix = True
            try:
                s.run_to(100.0)
                before = len(started)
                self.assertGreater(before, 0)                       # in a song the tone layer works (nudge mode, Autopilot)
                self.assertTrue(all(w == "Autopilot" and n for w, _, n in started))
                s.run_to(176.0)
                n_gap = len(started)
                started.clear()
                s.run_to(214.0)                                      # the sermon
                names = {n for _, only, _ in started for n in (only or [])}
                self.assertFalse(names & (set(ROLES) - VOCAL), names)
            finally:
                if s.pilot.fix_thread is not None:
                    s.pilot.fix_thread.join(2.0)
                s.close()


class CopilotAssist(unittest.TestCase):
    """The assistant: no places, no riding toward a benchmark, gains always return to the fader."""

    def setUp(self):
        self.s = Service(role="assist")

    def tearDown(self):
        self.s.close()

    def test_it_sends_the_assist_profile_and_the_desk_never_rides(self):
        s = self.s
        s.run_to(60.0)
        self.assertEqual(s.desk.engine.profile, "assist")
        # The script's chorus comes in at 50 s, 8 dB louder on every track. Until it does, no place riding at all: nothing
        # moves (every track is inside +-2 dB of its set level). After it, only the set-level hold (O11) may move a gain,
        # and it only ever brings a louder track DOWN, together and by about the same, to within 1 dB of its set level:
        # that is not a place riding (a place would also lift, and would move the quiet ones differently).
        moved = {}
        for i, n in enumerate(ROLES):
            tr = s.desk.engine.trace[i]
            first = next((k for k, a in enumerate(tr) if abs(a) > 1e-9), None)
            self.assertTrue(first is None or first * BLOCK >= 50.0, (n, first))         # nothing before the chorus enters
            self.assertLessEqual(max(tr), 1e-9, n)                                       # never a lift
            self.assertGreaterEqual(min(tr), -2.1, n)                                    # back to within 1 dB of the set level
            moved[n] = min(tr)
        for n in ("Lead", "PR"):
            self.assertEqual(moved[n], 0.0, n)                                           # the lead and the silent PR are never held
        held = [v for n, v in moved.items() if n not in ("Lead", "PR")]
        self.assertLess(max(held) - min(held), 0.1)                                      # all of them by the same amount

    def test_it_never_moves_an_effect_a_place_or_a_fader(self):
        s = self.s
        s.run_to(100.0)
        self.assertEqual([c for c in s.desk.calls if c[0] in ("SetStrip", "SetParam", "SetParams", "ApplyPlan", "AddDevice")
                          and c[1].get("origin") == "copilot" and c[0] != "AddDevice"], [])
        self.assertFalse([c for c in s.desk.calls if c[0] == "BeginRun"])

    def test_a_surge_is_caught_fast_and_given_back_with_the_human_fade(self):
        s = self.s
        s.run_to(20.0)
        s.desk.engine.inject_surge("Piano")
        s.run_to(21.0)
        self.assertLess(s.desk.engine.bot(s.idx("Piano")).auto, -5.0)         # caught within about 0.2 s
        s.run_to(40.0)
        self.assertAlmostEqual(s.desk.engine.bot(s.idx("Piano")).auto, 0.0, places=6)    # back at the operator's level
        texts = {c[1][0] for c in s.chips}
        self.assertIn("Copilot: caught a sudden jump on Piano", texts)
        self.assertIn("Copilot: holding your levels", texts)
        f = [f for f in s.desk.engine.fades if f["track"] == s.idx("Piano")][-1]
        self.assertGreaterEqual(f["t1"] - f["t0"], 1.0)

    def test_a_voice_alone_comes_up_and_goes_back_to_the_fader(self):
        s = self.s
        s.run_to(176.0)
        s.run_to(200.0)                                                         # the sermon: PR alone
        self.assertTrue(s.desk.engine.report()["tracks"][s.idx("PR")]["alone"])
        self.assertAlmostEqual(s.heard_lu("PR"), 0.0, delta=3.0)               # at the lead's level
        s.run_to(214.5)
        s.desk.signal["PR"] = lambda t: None                                     # the sermon ends
        s.desk.signal["Piano"] = lambda t: -24.0
        s.run_to(240.0)
        self.assertAlmostEqual(s.desk.engine.bot(s.idx("PR")).auto, 0.0, places=6)

    def test_needs_you_when_the_lead_is_buried_for_20_s(self):
        s = self.s
        s.run_to(10.0)
        s.desk.signal = {n: (lambda t: None) for n in ROLES}
        # The lead 17 dB under the band. The set-level hold (O11) eases the SWELLING BASS (not the lead: the hold never
        # holds the lead) by the whole 4 dB of its range as it swells, which takes 4 dB off the band the lead is compared
        # with; so the swell ends 2 dB higher and the lead 2 dB lower than they would without the hold (-18 / -31 before it).
        s.desk.signal["Lead"] = lambda t: -33.0
        s.desk.signal["Bass"] = lambda t: min(-16.0, -34.1 + 0.47 * (t - 10.0))   # a swell, not a jump (a jump is a surge, D2c)
        s.run_to(20.0)
        self.assertFalse([c for c in s.chips if c[1][1] == "needs"])
        s.run_to(70.0)
        self.assertLess(min(s.desk.engine.trace[s.idx("Bass")]), -3.5)            # the hold did ease the bass: the reason for the retune
        self.assertEqual(max(abs(a) for a in s.desk.engine.trace[s.idx("Lead")]), 0.0)
        needs = [c for c in s.chips if c[1][1] == "needs"]
        self.assertTrue(needs)
        self.assertEqual(needs[0][1][0], "Needs you: the lead is buried under the band")

    def test_needs_you_when_a_muted_track_plays(self):
        s = self.s
        s.desk.signal["Piano"] = lambda t: -15.0
        s.run_to(5.0)
        s.desk.track("Piano")["muted"] = True
        s.run_to(20.0)
        needs = [c for c in s.chips if c[1][1] == "needs"]
        self.assertTrue(any("Piano is muted" in c[1][0] for c in needs))

# ---------------------------------------------------------------------------------------------------------------
# Regression tests from the second review (fix list 2): the black-box repros, run offline against the modelled engine.

class Rig:
    """A small desk (name -> role) played with a signal function, the runner stepped every 0.5 s."""

    def __init__(self, roles, sig, role="autopilot", volumes=None):
        styles.reset()
        self.tmp = tempfile.TemporaryDirectory()
        os.environ["STUDIO_MIXER_STATE"] = self.tmp.name
        self.roles, self.names = roles, list(roles)
        self.desk = fd.FakeDesk({n: {"role": r, "volume": (volumes or {}).get(n, 0.0)} for n, r in roles.items()}, live=True)
        self.desk.signal = {n: (lambda t, n=n: sig(n, t)) for n in roles}
        self.pilot = cp.CoPilot(self.desk, apply=True, interval=0.5, role=role)
        self.pilot.clock = self.desk.now
        self.pilot.offsets_file = Path(self.tmp.name) / "offsets.json"
        self.log = io.StringIO()
        self.chips = []
        self.err = None

    def run_to(self, t_end, hook=None):
        while self.desk.now() < t_end - fd.BLOCK_S:
            self.desk.advance(0.5)
            with contextlib.redirect_stdout(self.log):
                self.pilot.step()
            if self.pilot.chip:
                self.chips.append((self.desk.now(), self.pilot.chip))
            if hook:
                hook(self)

    def close(self):
        os.environ.pop("STUDIO_MIXER_STATE", None)
        self.tmp.cleanup()

    def i(self, name):
        return self.names.index(name)

    def auto(self, name):
        return self.desk.engine.bot(self.i(name)).auto

    def heard(self, name):
        """Its level against the lead as heard now (the slow level + fader + gain - the lead)."""
        e = self.desk.engine
        b = e.bot(self.i(name))
        return b.slow + self.desk.track(name)["volume"] + b.auto - e.ref

    def fades(self, name, since=0.0):
        return [f for f in self.desk.engine.fades if f["track"] == self.i(name) and f["t0"] >= since]

    def max_dev(self, name):
        e = self.desk.engine
        b = e.bot(self.i(name))
        return max(abs(a - b.start) for a in e.trace[self.i(name)])


BAND7 = {"Lead": "lead-vocal", "BGV1": "bgv", "Piano": "piano", "AGtr": "acoustic-guitar", "EGtr": "electric-guitar",
         "Bass": "bass-guitar", "Kick": "kick"}


def at_place(roles):
    """The input levels that already sit at the style's places (the lead at -20 LUFS)."""
    pl = mp.track_levels({n: r for n, r in roles.items()}, [n for n, r in roles.items() if r == "lead-vocal"][:1])
    return lambda n, t: -20.0 if roles[n] == "lead-vocal" else -20.0 + pl[n]


class TheRunnerDoesNotCrash(unittest.TestCase):
    """K1: a desk with a lead and no other voice; and any pass that raises is a failed line, not the end."""

    def test_a_lead_with_few_or_no_other_parts_runs(self):
        for roles in ({"Lead": "lead-vocal"}, {"Lead": "lead-vocal", "Piano": "piano"},
                      {"Lead": "lead-vocal", "BGV": "bgv"},
                      {"Lead": "lead-vocal", "Piano": "piano", "Bass": "bass-guitar", "Kick": "kick", "AGtr": "acoustic-guitar"}):
            sig = at_place(roles)
            r = Rig(roles, sig)
            try:
                r.run_to(40)
                self.assertIsNone(r.err)
                self.assertGreater(len(r.desk.engine.requests), 0)
            finally:
                r.close()

    def test_a_lead_flagged_alone_by_a_desk_is_harmless(self):
        roles = {"Lead": "lead-vocal", "Piano": "piano"}
        r = Rig(roles, at_place(roles))
        try:
            real = r.desk.engine.report

            def report():
                rep = real()
                rep["tracks"][0]["alone"] = True
                return rep
            r.desk.engine.report = report
            r.run_to(20)
        finally:
            r.close()

    def test_a_failing_pass_is_a_failed_line_and_it_keeps_running_then_stops_after_three(self):
        class P:
            def __init__(self, fails):
                self.fails, self.steps, self.who, self.lines = fails, 0, "Autopilot", []
                self.chip = ("x", "done")

            def step(self):
                self.steps += 1
                if self.steps in self.fails:
                    raise KeyError("Lead")
                return []

            def pass_failed(self, e, n, final):
                self.lines.append((type(e).__name__, n, final))
                self.chip = None

        p = P({2})
        self.assertEqual(cp.run_loop(p, 0.0, cycles=5, sleep=lambda s: None), 0)
        self.assertEqual((p.steps, p.lines), (5, [("KeyError", 1, False)]))
        p = P({2, 3})
        self.assertEqual(cp.run_loop(p, 0.0, cycles=6, sleep=lambda s: None), 0)
        self.assertEqual(len(p.lines), 2)
        p = P({2, 3, 4, 5, 6, 7})
        self.assertEqual(cp.run_loop(p, 0.0, cycles=20, sleep=lambda s: None), 1)
        self.assertEqual(p.lines[-1], ("KeyError", 3, True))
        self.assertEqual(p.steps, 4)
        p = P({2, 3, 5, 6})                                          # not three in a row: it goes on
        self.assertEqual(cp.run_loop(p, 0.0, cycles=8, sleep=lambda s: None), 0)

    def test_the_same_log_line_is_printed_once_a_minute_at_most(self):
        class P:
            def __init__(self):
                self.t = 0.0

            def clock(self):
                return self.t

            def step(self):
                self.t += 13.0                                       # a pass every 13 s, the same line each time
                return ["the material changed: no fix for 20 s", f"pass {int(self.t)}"]

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            cp.run_loop(P(), 0.0, cycles=10, sleep=lambda s: None)   # 130 s
        lines = out.getvalue().splitlines()
        self.assertEqual(len([x for x in lines if "material" in x]), 2)      # at 13 and 78 s: once a minute
        self.assertEqual(len([x for x in lines if "pass" in x]), 10)         # different lines all print

    def test_pass_failed_prints_a_failed_progress_line_and_the_chip_says_it_again(self):
        roles = {"Lead": "lead-vocal", "Piano": "piano"}
        r = Rig(roles, at_place(roles))
        try:
            r.run_to(5)
            out = io.StringIO()
            err = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                r.pilot.pass_failed(KeyError("Lead"), 1, False)
            line = json.loads(out.getvalue().split("@progress ", 1)[1])
            self.assertEqual((line["kind"], line["state"]), ("copilot", "failed"))
            self.assertIn("still running", line["text"])
            self.assertIsNone(r.pilot.chip)
            with contextlib.redirect_stdout(out):
                r.run_to(8)
            self.assertIsNotNone(r.pilot.chip)
        finally:
            r.close()


class YourFaderIsKept(unittest.TestCase):
    """D3 / B1 / K2 / B6: the desk keeps your fader move as your offset; the runner never doubles it or fights it."""

    def moved(self, name, db):
        sig = at_place(BAND7)
        r = Rig(BAND7, sig)
        try:
            r.run_to(30)
            h0 = r.heard(name)
            r.desk.operator_fader(name, db)
            r.run_to(100)
            return r, h0, r.heard(name)
        except Exception:
            r.close()
            raise

    def test_a_move_of_any_size_stays_exactly_what_you_set_and_nothing_fights_it(self):
        for name, db in (("Piano", -3.0), ("Piano", -8.0), ("Piano", -20.0), ("Piano", 4.0), ("BGV1", -8.0), ("AGtr", -8.0)):
            r, h0, h1 = self.moved(name, db)
            try:
                self.assertAlmostEqual(h1 - h0, db, delta=0.8, msg=f"{name} {db:+}")       # heard moves by what you moved
                self.assertAlmostEqual(r.auto(name), 0.0, delta=0.05, msg=f"{name} {db:+}")      # the gain didn't join in
                texts = {c[1][0] for c in r.chips}
                self.assertFalse([t for t in texts if t.startswith("Needs you")], (name, db, texts))
                self.assertIn(f"Autopilot: keeping your {name} level", texts)
            finally:
                r.close()

    def test_the_desk_got_no_place_change_and_no_fade_for_the_move(self):
        r, h0, h1 = self.moved("Piano", -8.0)
        try:
            sent = [t for q in r.desk.engine.requests if q["t"] > 30.0 for t in q.get("tracks", []) if t["index"] == r.i("Piano")]
            self.assertEqual(sent, [])                                  # nothing to say: the place is the benchmark's
            self.assertEqual(r.fades("Piano", 30.0), [])
        finally:
            r.close()

    def test_a_touch_in_the_gap_is_rebased_and_eases_back_with_a_human_fade(self):
        def sig(n, t):
            base = at_place(BAND7)(n, t)
            return None if 60 <= t < 85 else base                       # the song stops for 25 s, then it goes on
        r = Rig(BAND7, sig)
        try:
            r.run_to(30)
            r.desk.operator_fader("Piano", -3.0)
            r.run_to(58)
            self.assertEqual([q for q in r.desk.engine.requests if any(t.get("rebase") for t in q.get("tracks", []))], [])
            r.run_to(75)
            rb = [(q["t"], t) for q in r.desk.engine.requests for t in q.get("tracks", []) if t.get("rebase")]
            self.assertEqual([t["index"] for _, t in rb], [r.i("Piano")])          # once, only the touched track
            self.assertGreaterEqual(rb[0][0], 68.0)                               # not before 8 s of no music
            r.run_to(150)
            self.assertAlmostEqual(r.heard("Piano"), mp.track_levels(BAND7, ["Lead"])["Piano"], delta=1.8)   # back at the benchmark
            self.assertEqual(r.desk.track("Piano")["volume"], -3.0)              # (the fader itself is never moved)
            for f in r.fades("Piano", 85.0):
                self.assertGreaterEqual(f["t1"] - f["t0"], 1.0 - 2 * BLOCK) if f["t1"] else None
        finally:
            r.close()

    def test_a_chorus_entry_does_not_clear_what_you_moved(self):
        late = {"Kick", "AGtr", "EGtr", "Piano"}                  # the band comes in at 50 s: the material changes

        def sig(n, t):
            base = at_place(BAND7)(n, t)
            if n in late and t < 50:
                return None
            return base
        r = Rig(BAND7, sig)
        try:
            r.run_to(30)
            r.desk.operator_fader("BGV1", -6.0)
            r.run_to(45)
            r.run_to(110)
            reqs = r.desk.engine.requests
            self.assertEqual({q["phase"] for q in reqs if "phase" in q}, {"song"})        # never "between" in the song
            self.assertEqual([q for q in reqs if any(t.get("rebase") for t in q.get("tracks", []))], [])
            self.assertAlmostEqual(r.auto("BGV1"), 0.0, delta=0.05)
            self.assertIn("BGV1", r.pilot.bot.adopted)
        finally:
            r.close()

    def test_a_fader_pulled_to_the_bottom_is_off_and_left_alone(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            r.desk.operator_fader("Piano", -90.0)
            r.run_to(80)
            self.assertAlmostEqual(r.auto("Piano"), 0.0, delta=0.05)
            self.assertFalse([c for _, c in r.chips if c[0].startswith("Needs you")])
        finally:
            r.close()

    def test_the_fader_comes_from_the_same_report_as_touched(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            seen = []
            real = r.pilot.bot.decide

            def spy(state):
                seen.append({t.name: t.volume for t in state.tracks})
                return real(state)
            r.pilot.bot.decide = spy
            rep = r.desk.engine.report

            def report():
                x = rep()
                x["tracks"][r.i("Piano")]["fader_db"] = -4.25            # what the track bot read with its counter
                return x
            r.desk.engine.report = report
            r.run_to(5)
            self.assertEqual(seen[-1]["Piano"], -4.25)
            self.assertEqual(seen[-1]["Kick"], 0.0)
        finally:
            r.close()


class TheLeadFader(unittest.TestCase):
    """D1 / W1 / K3: pulling the lead down far is "lead off": nothing follows; a smaller move is followed with human fades."""

    def test_the_lead_pulled_far_down_or_to_the_bottom_holds_every_gain(self):
        for db in (-12.0, -30.0, -60.0, -90.0):
            r = Rig(BAND7, at_place(BAND7))
            try:
                r.run_to(30)
                before = {n: r.auto(n) for n in BAND7}
                r.desk.operator_fader("Lead", db)
                r.run_to(100)
                after = {n: r.auto(n) for n in BAND7}
                for n in BAND7:
                    self.assertAlmostEqual(after[n], before[n], delta=0.05, msg=f"{n} at lead {db}")
                self.assertEqual([f for f in r.desk.engine.fades if f["t0"] > 30.0 and f.get("catch")], [])
                self.assertFalse([c for _, c in r.chips if c[0].startswith("Needs you")], db)
                self.assertTrue(r.desk.engine.report()["lead_off"])
            finally:
                r.close()

    def test_the_lead_back_up_is_followed_with_human_fades_and_never_a_catch(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            r.desk.operator_fader("Lead", -30.0)
            r.run_to(60)
            r.desk.operator_fader("Lead", 0.0)
            r.run_to(120)
            self.assertFalse([f for f in r.desk.engine.fades if f.get("catch")])
            for n in BAND7:
                self.assertAlmostEqual(r.auto(n), 0.0, delta=0.05, msg=n)      # it came back to where it was
        finally:
            r.close()

    def test_a_lead_lowered_6_db_is_followed_inside_every_range_and_never_with_a_catch(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            r.desk.operator_fader("Lead", -6.0)
            r.run_to(100)
            self.assertFalse([f for f in r.desk.engine.fades if f.get("catch")])
            self.assertFalse(r.desk.engine.surges)
            for n in BAND7:
                self.assertLessEqual(r.max_dev(n), (10.0 if n in ("Lead", "BGV1") else 4.0) + 1e-6, n)
            followed = [n for n in BAND7 if n != "Lead" and r.auto(n) < -0.5]
            self.assertTrue(followed)
            for n in followed:
                for f in r.fades(n, 30.0):
                    if f["t1"] is not None:
                        self.assertGreaterEqual(f["t1"] - f["t0"], 1.0 - 2 * BLOCK, (n, f))
        finally:
            r.close()


class AShout(unittest.TestCase):
    """D2 / W3 / W4 / K6: the surge is a track against its own last 10 s; it lets go 2 s after, with the human fade."""

    def test_a_shout_is_caught_held_and_released_within_2_s_plus_its_fade(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(40)
            before = r.auto("Piano")
            r.desk.engine.inject_surge("Piano", db=14.0, secs=3.0)
            r.run_to(41)
            self.assertLess(r.auto("Piano"), before - 6.0)                       # caught fast
            fast = [f for f in r.fades("Piano", 39.0) if f.get("catch")]
            self.assertTrue(fast)
            self.assertLessEqual(fast[0]["T"], 0.25)
            r.run_to(46)                                                         # the shout ended at 43; held until 45
            self.assertTrue(r.desk.engine.report()["tracks"][r.i("Piano")]["surge"] is False)
            r.run_to(46 + 3.5 + 1.0)
            self.assertAlmostEqual(r.auto("Piano"), before, delta=0.5)           # let go with the human fade
            back = [f for f in r.fades("Piano", 44.0) if not f.get("catch")]
            self.assertTrue(back)
            self.assertGreaterEqual(back[0]["T"], 1.0)
        finally:
            r.close()

    def test_the_shout_stays_out_of_the_slow_level_so_nothing_drifts_after_it(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(40)
            before = r.auto("Piano")
            r.desk.engine.inject_surge("Piano", db=14.0, secs=3.0)
            r.run_to(120)
            self.assertAlmostEqual(r.auto("Piano"), before, delta=0.5)
            lowest = min(r.desk.engine.trace[r.i("Piano")][int(50 / BLOCK):])
            self.assertGreater(lowest, before - 0.6)                            # no long pull-down after the release
        finally:
            r.close()

    def test_a_lowered_place_is_a_human_fade_never_a_catch(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            singers.add_place_offset("Piano", -8.0, r.pilot.offsets_file)         # "Too loud": a place 8 dB lower
            r.run_to(100)
            self.assertFalse([f for f in r.desk.engine.fades if f.get("catch")])
            self.assertFalse(r.desk.engine.surges)
            fades = r.fades("Piano", 30.0)
            self.assertTrue(fades)
            for f in fades:
                if f["t1"] is not None:
                    self.assertGreaterEqual(f["t1"] - f["t0"], 1.0 - 2 * BLOCK)
        finally:
            r.close()


class SurgeNeedsPlaceToo(unittest.TestCase):
    """D2b: a catch needs the track 6 dB over its own last 10 s AND 6 dB over its place against the lead."""

    def test_the_whole_band_and_the_lead_lifting_together_is_not_a_surge(self):
        base = at_place(BAND7)
        r = Rig(BAND7, lambda n, t: base(n, t) - (8.0 if t < 40 else 0.0))
        try:
            r.run_to(100)
            self.assertEqual(r.desk.engine.surges, [])
            self.assertFalse([f for f in r.desk.engine.fades if f.get("catch")])
        finally:
            r.close()

    def test_one_guitar_jumping_8_db_alone_is_caught(self):
        base = at_place(BAND7)
        r = Rig(BAND7, lambda n, t: base(n, t) + (8.0 if (n == "AGtr" and t >= 40) else 0.0))
        try:
            r.run_to(42)
            self.assertEqual([s["track"] for s in r.desk.engine.surges], [r.i("AGtr")])
            self.assertLess(r.auto("AGtr"), -1.5)
        finally:
            r.close()

    def test_the_leads_fader_never_causes_a_catch(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            r.desk.operator_fader("Lead", 6.0)
            r.run_to(60)
            self.assertEqual(r.desk.engine.surges, [])
        finally:
            r.close()


class SurgeD2c(unittest.TestCase):
    """D2c: a surge is a SUSTAINED jump of the 400 ms level above the track's own recent LOUD level (not its average),
    over its place too, held 150 ms, once per 20 s unless 12 dB over. The rig's cajon (crest factor 20 dB) was caught
    75 times in 20 minutes by the old rule; these are the shapes that must not be caught, and the ones that must."""

    def test_a_drum_like_60_ms_spike_is_not_caught(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(40)
            for k in range(6):                                                    # a hit every 5 s, 60 ms, +15 dB
                r.desk.engine.inject_surge("Kick", db=15.0, secs=0.06)
                r.run_to(40 + 5 * (k + 1))
            self.assertEqual(r.desk.engine.surges, [])
            self.assertFalse([f for f in r.desk.engine.fades if f.get("catch")])
        finally:
            r.close()

    def test_a_shout_held_2_s_is_caught_within_300_ms(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(40)
            r.desk.engine.inject_surge("BGV1", db=12.0, secs=2.0)
            r.run_to(40.3)
            self.assertEqual([s["track"] for s in r.desk.engine.surges], [r.i("BGV1")])
            self.assertTrue([f for f in r.fades("BGV1", 39.0) if f.get("catch")])
            self.assertLess(r.desk.engine.surges[0]["t0"], 40.3)
        finally:
            r.close()

    def test_once_per_20_s_unless_12_db_over(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(40)
            r.desk.engine.inject_surge("Piano", db=10.0, secs=1.0)
            r.run_to(46)
            self.assertEqual(len(r.desk.engine.surges), 1)
            r.desk.engine.inject_surge("Piano", db=10.0, secs=1.0)                # 6 s later, only 10 dB over
            r.run_to(52)
            self.assertEqual(len(r.desk.engine.surges), 1)
            r.desk.engine.inject_surge("Piano", db=13.0, secs=1.0)                # 13 dB over: caught at once
            r.run_to(58)
            self.assertEqual(len(r.desk.engine.surges), 2)
            r.run_to(90)
            r.desk.engine.inject_surge("Piano", db=10.0, secs=1.0)                # long after: caught again
            r.run_to(95)
            self.assertEqual(len(r.desk.engine.surges), 3)
        finally:
            r.close()

    def test_a_phrase_starting_after_a_pause_is_compared_with_the_last_phrase_not_silence(self):
        def sig(n, t):
            base = at_place(BAND7)(n, t)
            if n == "BGV1" and 50 <= t < 70:
                return None                                                       # a 20 s pause
            return base
        r = Rig(BAND7, sig)
        try:
            r.run_to(120)
            self.assertEqual(r.desk.engine.surges, [])
        finally:
            r.close()

    def test_a_squeal_on_one_guitar_for_2_s_is_caught_and_a_loud_chorus_of_everything_is_not(self):
        base = at_place(BAND7)
        r = Rig(BAND7, lambda n, t: base(n, t) + (8.0 if 40 <= t < 50 else 0.0))   # the whole band and lead +8 dB
        try:
            r.run_to(120)
            self.assertEqual(r.desk.engine.surges, [])
            r.run_to(125)                                                         # the chorus is out of its 60 s memory
            r.desk.engine.inject_surge("AGtr", db=12.0, secs=2.0)
            r.run_to(128)
            self.assertEqual([s["track"] for s in r.desk.engine.surges], [r.i("AGtr")])
        finally:
            r.close()


class AVoiceAlone(unittest.TestCase):
    """K4 / W5: a speaker on a BGV mic is not pulled down first; a phrase gap does not make it pump."""

    ROLES = dict(BAND7, PR="bgv")

    def test_the_first_words_are_never_pulled_down(self):
        base = at_place(self.ROLES)

        def sig(n, t):
            if n == "PR":
                return -22.0 if t >= 20 else None
            return base(n, t) if t < 20 else None
        r = Rig(self.ROLES, sig)
        try:
            r.run_to(40)
            tr = r.desk.engine.trace[r.i("PR")]
            self.assertGreater(min(tr), -0.05)                                  # never a dip below where it was
            self.assertAlmostEqual(r.heard("PR"), 0.0, delta=3.0)                # at the lead's level
            up = [f for f in r.fades("PR") if f["x1"] > f["x0"]]
            self.assertEqual(len(r.fades("PR")), len(up))
        finally:
            r.close()

    def test_phrase_gaps_do_not_pump(self):
        base = at_place(self.ROLES)

        def sig(n, t):
            if n == "PR":
                if t < 20:
                    return None
                return -22.0 if (t - 20.0) % 6.0 < 4.0 else None              # 4 s phrases, 2 s breaths
            return base(n, t) if t < 20 else None
        r = Rig(self.ROLES, sig)
        try:
            flips = []
            last = [False]

            def hook(rig):
                a = rig.desk.engine.bot(rig.i("PR")).alone
                if a != last[0]:
                    flips.append((rig.desk.now(), a))
                    last[0] = a
            r.run_to(80, hook)
            self.assertLessEqual(len(flips), 1, flips)                           # alone once, and it stays through the gaps
            late = r.desk.engine.trace[r.i("PR")][int(40 / BLOCK):]
            self.assertLess(max(late) - min(late), 1.0)                          # no swing with the breaths
            self.assertEqual([f for f in r.fades("PR", 40.0)], [])
        finally:
            r.close()

    def test_the_hangover_ends_after_4_s_with_no_voice_or_when_another_voice_plays(self):
        base = at_place(self.ROLES)

        def sig(n, t):
            if n == "PR":
                return -22.0 if 20 <= t < 40 else None
            if n == "Lead":
                return -20.0 if (t < 20 or t >= 52) else None
            return base(n, t) if t < 20 else None
        r = Rig(self.ROLES, sig)
        try:
            r.run_to(39)
            self.assertTrue(r.desk.engine.bot(r.i("PR")).alone)
            r.run_to(42)
            self.assertTrue(r.desk.engine.bot(r.i("PR")).alone)                  # a 2 s gap: still alone
            r.run_to(45)
            self.assertFalse(r.desk.engine.bot(r.i("PR")).alone)                 # 4 s with no voice: not alone
        finally:
            r.close()


class BadReadings(unittest.TestCase):
    """K7 / W8 / P7: a non-finite level is ignored; it never pulls a part and never reaches an order."""

    def test_an_infinite_or_nan_level_is_ignored_in_the_engine_and_the_runner(self):
        for val in (float("inf"), float("nan"), float("-inf"), None):
            r = Rig(BAND7, lambda n, t, val=val: val if (n == "Piano" and t > 10) else at_place(BAND7)(n, t))
            try:
                r.run_to(60)
                self.assertIsNone(r.err)
                self.assertAlmostEqual(r.auto("Piano"), 0.0, delta=0.05, msg=str(val))
                for q in r.desk.engine.requests:
                    for t in q.get("tracks", []):
                        self.assertTrue(math.isfinite(t["place"]))
                for n in BAND7:
                    self.assertTrue(math.isfinite(r.auto(n)))
            finally:
                r.close()

    def test_non_finite_numbers_in_the_desks_reports_are_ignored(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            rep = r.desk.engine.report

            def report():
                x = rep()
                p = x["tracks"][r.i("Piano")]
                p["slow_db"], p["auto_db"], p["fader_db"], p["fade_left_s"] = float("inf"), float("nan"), float("nan"), float("inf")
                return x
            r.desk.engine.report = report
            an = r.desk.r_GetAnalysis

            def analysis(data):
                x = an(data)
                x["tracks"][r.i("Kick")]["momentary_lufs"] = float("inf")
                x["tracks"][r.i("Kick")]["short_lufs"] = float("inf")
                x["tracks"][r.i("Kick")]["post_short_lufs"] = float("inf")
                return x
            r.desk.r_GetAnalysis = analysis
            r.run_to(30)
            for q in r.desk.engine.requests:
                for t in q.get("tracks", []):
                    self.assertTrue(math.isfinite(t["place"]) and t["place"] < 0 or t["lead"])
        finally:
            r.close()


class NeedsYou(unittest.TestCase):
    """K5 / B10: what needs you stays while it is true, a buried part at the range edge gets a line, in plain words."""

    def test_buried_parts_at_the_range_edge_are_said_and_stay(self):
        roles = {"Lead": "lead-vocal", "BGV1": "bgv", "BGV2": "bgv", "Piano": "piano", "AGtr": "acoustic-guitar",
                 "EGtr": "electric-guitar", "Bass": "bass-guitar", "Kick": "kick"}
        base = at_place(roles)
        shift = {"BGV1": -20.0, "Piano": -12.0, "EGtr": 14.0}
        # A slow drift over 60 s: a sudden +14 dB on one track is a surge and is caught (D2c), a drift is not.
        r = Rig(roles, lambda n, t: base(n, t) + (shift.get(n, 0.0) * min(1.0, (t - 10.0) / 60.0) if t > 10 else 0.0))
        try:
            r.run_to(200)
            keys = set(r.pilot.needs)
            self.assertEqual(keys, {"under:BGV1", "under:Piano", "over:EGtr"})
            self.assertEqual(r.pilot.needs["under:BGV1"], "BGV1 is much quieter than it should be")
            self.assertEqual(r.pilot.needs["over:EGtr"], "EGtr is much louder than it should be")
            self.assertEqual(len([e for e in r.pilot.fix_log if "Needs you" in e]), 3)
            r.run_to(260)
            self.assertEqual(set(r.pilot.needs), keys)                           # still true: still there
            chip = r.pilot.chip[0]
            self.assertTrue(chip.startswith("Needs you: ") and chip.endswith("(and 2 more)"), chip)
            self.assertEqual(r.pilot.chip[1], "needs")
        finally:
            r.close()

    def test_a_line_about_a_part_over_its_range_stays_while_true_and_is_said_once(self):
        roles = {"Lead": "lead-vocal", "Piano": "piano", "Organ": "organ", "Bass": "bass-guitar"}
        r = Rig(roles, at_place(roles))
        try:
            r.run_to(10)
            singers.add_place_offset("Piano", -6.0, r.pilot.offsets_file)      # 6 dB lower: the range (4 dB) can't reach it
            r.run_to(45)                                                        # (the engine rides places from 30 s of playing: D9)
            self.assertEqual([k for k in r.pilot.needs if k.endswith(":Piano")], ["over:Piano"])
            r.run_to(80)
            self.assertEqual([k for k in r.pilot.needs if k.endswith(":Piano")], ["over:Piano"])    # not dropped after one pass
            self.assertEqual(len([e for e in r.pilot.fix_log if "Needs you" in e]), 1)              # and said once
        finally:
            r.close()

    def test_the_words_are_plain(self):
        banned = ("place", "surge", "rack", "benchmark", "tone step", "numpy", "scipy")
        roles = {"Lead": "lead-vocal", "Piano": "piano", "Bass": "bass-guitar"}
        r = Rig(roles, at_place(roles))
        try:
            r.run_to(20)
            r.desk.engine.inject_surge("Piano")
            r.run_to(30)
            r.desk.operator_fader("Bass", -5.0)
            r.run_to(40)
            texts = {c[0] for _, c in r.chips} | set(r.pilot.fix_log)
            self.assertTrue(any("sudden jump on Piano" in t for t in texts), texts)
            for t in texts:
                self.assertFalse([w for w in banned if w in t.lower()], t)
        finally:
            r.close()

    def test_without_the_add_on_libraries_the_line_names_the_role_in_plain_words(self):
        import builtins
        real = builtins.__import__

        def no_livefix(name, *a, **k):
            if name == "livefix":
                raise ImportError("No module named 'numpy'")
            return real(name, *a, **k)
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.pilot.autofix = True
            builtins.__import__ = no_livefix
            try:
                r.run_to(5)
            finally:
                builtins.__import__ = real
            chips = [c[0] for _, c in r.chips]
            self.assertIn("Needs you: Autopilot is not keeping the tone: the add-on libraries are missing", chips)
            self.assertFalse(any("numpy" in c or "scipy" in c for c in chips))
        finally:
            builtins.__import__ = real
            r.close()


class FakeEngineModel(unittest.TestCase):
    """The modelled engine itself (so the tests above mean something): D3 rebase, D4 fade_s, D7 frozen, E9 non-finite."""

    def desk(self, roles=None, level=-26.0):
        roles = roles or {"Lead": "lead-vocal", "Piano": "piano"}
        d = fd.FakeDesk({n: {"role": r} for n, r in roles.items()}, live=True)
        d.signal = {n: (lambda t, n=n: -20.0 if n == "Lead" else level) for n in roles}
        return d

    def rules(self, d, **piano):
        d.mixer("SetCopilot", {"on": True, "profile": "engineer", "phase": "song", "tracks": [
            {"index": 0, "managed": False, "place": 0.0, "lead": True, "vocal": True},
            {"index": 1, "managed": True, "place": -6.0, "lead": False, "vocal": False, **piano}]})

    def test_the_operators_offset_stays_on_top_of_the_base_and_a_rebase_takes_it_as_the_new_base(self):
        d = self.desk()                                  # the piano sits 6 dB under the lead: exactly at its place
        self.rules(d)
        d.advance(40.0)
        self.assertAlmostEqual(d.engine.bot(1).auto, 0.0, delta=0.01)
        d.operator_fader("Piano", -5.0)
        d.advance(40.0)
        self.assertAlmostEqual(d.engine.bot(1).auto, 0.0, delta=0.01)             # not fought
        self.rules(d, rebase=True)
        d.advance(40.0)
        self.assertAlmostEqual(d.engine.bot(1).auto, 4.0, delta=0.05)             # eases back toward the place, in its range
        d.mixer("SetCopilot", {"tracks": [{"index": 1, "managed": True, "place": -6.0, "lead": False, "vocal": False}]})
        d.advance(10.0)
        self.assertAlmostEqual(d.engine.bot(1).auto, 4.0, delta=0.05)             # the rebase was one-shot

    def test_fade_s_is_one_shot_clamped_to_1_s_and_the_cap_and_bypasses_the_dead_band(self):
        d = self.desk()
        self.rules(d)
        d.advance(40.0)
        e = d.engine
        engine_t = fd.engine_fade_seconds
        n0 = len(e.fades)
        self.rules(d, place=-6.8, fade_s=7.0)                 # 0.8 dB: inside the 1.5 dB dead band, but it carries fade_s
        d.advance(0.1)
        self.assertEqual(len(e.fades), n0 + 1)
        self.assertAlmostEqual(e.fades[-1]["T"], 2.0)           # clamped to the cap (2 s), not the 7 asked
        d.advance(3.0)
        self.assertAlmostEqual(e.bot(1).auto, -0.8, delta=0.02)
        self.rules(d, place=-7.0)                              # no fade_s now: a 0.2 dB change stays inside the dead band
        d.advance(3.0)
        self.assertEqual(len(e.fades), n0 + 1)
        self.rules(d, place=-14.0)                             # no fade_s: the table's time, not the stale one (the range cuts it to -4)
        d.advance(0.1)
        self.assertAlmostEqual(e.fades[-1]["T"], engine_t(3.2), delta=0.05)
        self.rules(d, place=-9.0, fade_s=0.2)                  # asked under 1 s: 1 s
        d.advance(4.0)
        self.assertAlmostEqual(e.fades[-1]["T"], 1.0, delta=0.05)

    def test_frozen_holds_the_place_riding_but_the_surge_guard_still_works(self):
        d = self.desk()
        self.rules(d)
        d.advance(40.0)
        d.mixer("SetCopilot", {"frozen": True})
        d.signal["Piano"] = lambda t: -20.0             # the piano is 6 dB louder than its place wants: it should ride down
        d.advance(10.0)
        self.assertAlmostEqual(d.engine.bot(1).auto, 0.0, delta=0.01)             # frozen: no riding
        d.engine.inject_surge("Piano", db=14.0, secs=3.0)
        d.advance(1.0)
        self.assertLess(d.engine.bot(1).auto, -4.0)                                # the guard acts while frozen
        d.mixer("SetCopilot", {"frozen": False})

    def test_a_non_finite_place_is_ignored_and_a_bad_block_is_skipped(self):
        d = self.desk()
        self.rules(d)
        d.advance(20.0)
        self.rules(d, place=float("nan"))
        self.rules(d, place=float("inf"))
        d.advance(20.0)
        self.assertTrue(math.isfinite(d.engine.bot(1).auto))
        self.assertEqual(d.engine.rules[1]["place"], -6.0)
        d.signal["Piano"] = lambda t: float("nan") if t < 45 else -26.0
        d.advance(30.0)
        self.assertTrue(math.isfinite(d.engine.bot(1).auto))
        self.assertGreater(d.engine.bot(1).slow, -100.0)

    def test_a_shout_is_judged_against_the_tracks_own_last_10_s_not_the_place(self):
        d = self.desk()
        self.rules(d, place=-6.0)
        d.advance(40.0)
        self.rules(d, place=-20.0)                       # a place 14 dB lower: a ride down, never a catch
        d.advance(30.0)
        self.assertFalse(d.engine.surges)
        self.assertFalse([f for f in d.engine.fades if f.get("catch")])


# ---------------------------------------------------------------------------------------------------------------
# The runner's commands from the desk (stdin), D6.

class DeskCommands(unittest.TestCase):
    def test_the_commands_are_applied_between_passes_and_the_state_is_kept(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            r.run_to(30)
            r.desk.operator_fader("Piano", -6.0)
            r.run_to(35)
            self.assertIn("Piano", r.pilot.bot.adopted)
            snap_ordered = dict(r.pilot.bot.ordered)
            n_req = len(r.desk.engine.requests)
            bot_id, nudge_bot = id(r.pilot.bot), id(r.pilot.sched)
            r.pilot.submit("style modern-worship\n")
            r.pilot.submit("tweak-now\n")
            self.assertEqual(len(r.desk.engine.requests), n_req)                    # nothing is applied until the pass
            r.run_to(40)
            self.assertEqual(r.pilot.style, "modern-worship")
            self.assertTrue(r.pilot.tweak_requested or r.pilot.sched is not None)
            self.assertEqual((id(r.pilot.bot), id(r.pilot.sched)), (bot_id, nudge_bot))      # the same bot, the same scheduler
            self.assertIn("Piano", r.pilot.bot.adopted)                               # your move is remembered
            self.assertNotEqual(snap_ordered, r.pilot.bot.ordered)                    # the style moved the places
            self.assertGreater(len(r.desk.engine.requests), n_req)
            sent = [t for q in r.desk.engine.requests[n_req:] for t in q.get("tracks", []) if "fade_s" in t]
            self.assertTrue(sent)                                                      # eased with human fades, no restart
        finally:
            r.close()

    def test_every_command_and_a_bad_one(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            p = r.pilot
            self.assertIn("fix the tone now", p.apply_command("tweak-now"))
            self.assertTrue(p.tweak_requested)
            self.assertIn("ignored", p.apply_command("style no-such-style"))
            self.assertEqual(p.style, "church-acoustic")
            self.assertIn("style modern-worship", p.apply_command("style modern-worship"))
            self.assertTrue(p.learned)                                                 # that style has its own targets
            own = p.learned
            f = Path(r.tmp.name) / "t.json"
            f.write_text(json.dumps({"targets": {"piano": {"level_lu": -9.0}}}), encoding="utf-8")
            self.assertIn("targets", p.apply_command(f"targets {f}"))
            self.assertEqual(p.learned, {"piano": {"level_lu": -9.0}})
            self.assertIs(p.targets, p.learned)
            p.apply_command("targets -")
            self.assertEqual(p.learned, own)                                           # back to the style's own
            self.assertIn("failed", p.apply_command(f"targets {Path(r.tmp.name) / 'missing.json'}"))
            self.assertEqual(p.learned, own)                                           # a bad file leaves it as it was
            self.assertIn("ignored", p.apply_command("fly"))
            self.assertIn("ignored", Rig(BAND7, at_place(BAND7), role="assist").pilot.apply_command("tweak-now"))
        finally:
            r.close()

    def test_the_reader_thread_hands_lines_to_the_pilot(self):
        r = Rig(BAND7, at_place(BAND7))
        try:
            stream = io.StringIO("tweak-now\n\nstyle pop\n")
            t = cp.start_command_reader(r.pilot, stream)
            t.join(2.0)
            self.assertEqual(r.pilot.commands.get_nowait().strip(), "tweak-now")
            self.assertEqual(r.pilot.commands.get_nowait().strip(), "style pop")
            self.assertTrue(r.pilot.commands.empty())
        finally:
            r.close()


# ---------------------------------------------------------------------------------------------------------------
# Labels, presets, start-up hold, instrument-too-loud, speed (CONTRACT3 §1-§2): the runner and the modelled engine.

LABELS = {"Lead": "lead-vocal", "BGV": "bgv", "Piano": "piano", "AGtr": "acoustic-guitar", "Bass": "bass-guitar",
          "AUX": "aux"}


LABELS_PLACED = {n: ("lead-vocal" if n == "Lead" else r) for n, r in LABELS.items() if n != "AUX"}


def steady(roles, shift=None, quiet=("AUX",)):
    """Every part at its place (the lead at -20 LUFS), AUX far down; `shift` moves chosen parts (dB)."""
    base = at_place({n: r for n, r in roles.items() if n not in quiet})
    shift = shift or {}
    return lambda n, t: (-45.0 if n in quiet else base(n, t) + (shift(n, t) if callable(shift) else shift.get(n, 0.0)))


class NoOrdersBeforeWarm(unittest.TestCase):
    """The start-up swing (rig, 2026-11-27): the mix bot sends no fade and the track bots ride nothing until every part that
    plays has played 30 s since the profile began (D9: the balance average's time constant is 30 s)."""

    def test_no_order_and_no_riding_in_the_first_30_s_then_it_works(self):
        r = Rig(LABELS, steady(LABELS, {"AGtr": 3.0, "Piano": -3.0}))
        try:
            singers.add_place_offset("Bass", 3.0, r.pilot.offsets_file)           # a place change at once: it must wait
            r.run_to(10.0)
            self.assertTrue(r.pilot.bot.cold_said)                                  # "start-up: no orders until ..."
            r.run_to(29.0)
            for n in LABELS:
                if n != "AUX":
                    self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i(n)]), n)
            early = [t for q in r.desk.engine.requests for t in q.get("tracks", []) if "fade_s" in t and q["t"] < 29.0]
            self.assertEqual(early, [])
            self.assertFalse(all(t["warm"] for t in r.desk.engine.report()["tracks"] if t["name"] != "AUX"))
            r.run_to(60.0)
            self.assertTrue(all(t["warm"] for t in r.desk.engine.report()["tracks"] if t["name"] != "AUX"))
            self.assertTrue(any(abs(a) > 0.5 for n in ("AGtr", "Piano", "Bass") for a in r.desk.engine.trace[r.i(n)]))
        finally:
            r.close()


class SetLevelHold(unittest.TestCase):
    """O11 (the Copilot, profile assist): a managed track stays within 2 dB of its set level."""

    def test_inside_2_db_nothing_moves_and_outside_it_comes_back_to_within_1_db_with_a_human_fade(self):
        drop = lambda n, t: (-1.5 if 30 <= t < 80 else (-4.5 if t >= 80 else 0.0)) if n == "Piano" else 0.0   # noqa: E731
        r = Rig(LABELS, steady(LABELS, drop), role="assist")
        try:
            r.run_to(79.0)
            self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i("Piano")]))     # -1.5 dB: inside 2 dB
            ref = r.desk.engine.report()["tracks"][r.i("Piano")]["ref_db"]
            self.assertIsNotNone(ref)
            r.run_to(150.0)
            auto = r.desk.engine.bot(r.i("Piano")).auto
            self.assertGreater(auto, 2.5)                                      # brought back to within 1 dB of the set level
            self.assertLessEqual(auto, 4.0 + 1e-9)                             # inside its range
            f = [f for f in r.fades("Piano") if not f["catch"]]
            self.assertTrue(f)
            self.assertTrue(all(x["t1"] - x["t0"] >= 1.0 - 1e-9 for x in f if x["t1"] is not None))
            self.assertEqual(r.pilot.chip[0], "Copilot: holding your levels")
        finally:
            r.close()

    def test_the_operators_move_is_the_new_set_level(self):
        r = Rig(LABELS, steady(LABELS), role="assist")
        try:
            r.run_to(40.0)
            ref0 = r.desk.engine.report()["tracks"][r.i("Piano")]["ref_db"]
            r.desk.operator_fader("Piano", -5.0)
            r.run_to(60.0)
            rep = r.desk.engine.report()["tracks"][r.i("Piano")]
            self.assertAlmostEqual(rep["ref_db"], ref0 - 5.0, delta=0.5)       # taken again at the new fader
            self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i("Piano")]))     # and nothing fights the hand
        finally:
            r.close()


class TooLoudByMistake(unittest.TestCase):
    """L10: an instrument over -6 dB on its peak meter is eased (voices exempt, a raised fader is intended)."""

    def setUp(self):
        self.place = mp.track_levels(LABELS_PLACED, ["Lead"])["AGtr"]
        # The guitar's input sits so that its peak meter reads -3 dBFS at the fader's 0 dB (level + 8 dB of crest): over -6.
        self.hot = lambda n, t: (9.0 - self.place) if n == "AGtr" else 0.0

    def test_a_guitar_9_db_hot_is_eased_in_both_roles_and_the_chip_says_so(self):
        for role in ("assist", "autopilot"):
            r = Rig(LABELS, steady(LABELS, self.hot), role=role)
            try:
                r.run_to(40.0)
                rep = r.desk.engine.report()["tracks"][r.i("AGtr")]
                self.assertTrue(rep["too_loud"], role)
                self.assertFalse(rep["loud_intended"])
                self.assertLessEqual(rep["peak_avg_db"], -5.9, role)
                self.assertLess(r.auto("AGtr"), -2.0, role)
                texts = {c[1][0] for c in r.chips}
                who = "Copilot" if role == "assist" else "Autopilot"
                self.assertIn(f"{who}: eased AGtr (too loud)", texts)
                f = [f for f in r.fades("AGtr") if not f["catch"]]
                self.assertTrue(all(x["t1"] - x["t0"] >= 1.0 - 1e-9 for x in f if x["t1"] is not None))   # a human fade
            finally:
                r.close()

    def test_a_voice_is_never_eased(self):
        r = Rig(LABELS, steady(LABELS, {"BGV": 14.0}), role="assist")                # loud: peak over -6
        try:
            r.run_to(40.0)
            rep = r.desk.engine.report()["tracks"][r.i("BGV")]
            self.assertGreater(rep["peak_avg_db"], -6.0)
            self.assertFalse(rep["too_loud"])
            self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i("BGV")]))
        finally:
            r.close()

    def test_a_fader_the_operator_raised_is_intended_and_left_alone(self):
        r = Rig(LABELS, steady(LABELS, {"AGtr": 3.0 - self.place}), role="assist")
        try:
            r.run_to(5.0)
            r.desk.operator_fader("AGtr", 6.0)                                         # raised on purpose: peak over -6 now
            r.run_to(40.0)
            rep = r.desk.engine.report()["tracks"][r.i("AGtr")]
            self.assertGreater(rep["peak_avg_db"], -6.0)
            self.assertTrue(rep["loud_intended"])
            self.assertFalse(rep["too_loud"])
            self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i("AGtr")]))
        finally:
            r.close()

    def test_it_comes_back_by_the_normal_rules_under_minus_7(self):
        loud = lambda n, t: ((9.0 - self.place) if t < 30 else 0.0) if n == "AGtr" else 0.0      # noqa: E731
        r = Rig(LABELS, steady(LABELS, loud), role="assist")
        try:
            r.run_to(28.0)
            self.assertTrue(r.desk.engine.report()["tracks"][r.i("AGtr")]["too_loud"])
            r.run_to(60.0)
            self.assertFalse(r.desk.engine.report()["tracks"][r.i("AGtr")]["too_loud"])
        finally:
            r.close()


class AuxStaysAtZero(unittest.TestCase):
    def test_aux_is_hands_off_for_the_engine_and_the_runner_and_says_it_when_not_at_0_db(self):
        for role in ("assist", "autopilot"):
            r = Rig(LABELS, steady(LABELS), role=role, volumes={"AUX": -4.0})
            try:
                r.run_to(60.0)
                self.assertEqual(r.desk.track("AUX")["volume"], -4.0, role)           # never moved
                self.assertTrue(all(abs(a) < 1e-9 for a in r.desk.engine.trace[r.i("AUX")]))
                sent = [t for q in r.desk.engine.requests for t in q.get("tracks", []) if t["index"] == r.i("AUX")]
                self.assertTrue(sent and all(t.get("hands_off") and not t["managed"] for t in sent), role)
                moved = [c for c in r.desk.calls if c[0] in ("SetStrip", "ApplyPlan")
                         and "AUX" in json.dumps(c[1], default=str) and c[1].get("origin") != "x"]
                self.assertEqual(moved, [], role)
                said = [l for l in r.pilot.fix_log if "AUX is not at 0 dB" in l]
                self.assertEqual(len(said), 1, (role, r.pilot.fix_log))               # said once
                self.assertEqual(r.pilot.chip[1], "needs")
                self.assertEqual(r.pilot.chip[0], "Needs you: AUX is not at 0 dB")
                self.assertTrue(r.desk.engine.report()["tracks"][r.i("AUX")]["hands_off"])
            finally:
                r.close()

    def test_aux_at_0_is_untouched_and_quiet(self):
        r = Rig(LABELS, steady(LABELS), role="autopilot")
        try:
            r.run_to(60.0)
            self.assertEqual(r.desk.track("AUX")["volume"], 0.0)
            self.assertFalse([l for l in r.pilot.fix_log if "AUX" in l])
            self.assertFalse(r.pilot.needs)
        finally:
            r.close()


class OnlyGetCopilotEveryPass(unittest.TestCase):
    """Speed budget 1: GetCopilot every pass; GetDesk / GetAnalysis every 2.5 s or when something changed."""

    def test_the_big_reads_are_rare_and_a_touch_or_a_structure_change_reads_at_once(self):
        r = Rig(LABELS, steady(LABELS))
        try:
            r.run_to(60.0)
            count = lambda k: sum(1 for c in r.desk.calls if c[0] == k)             # noqa: E731
            self.assertGreaterEqual(count("GetCopilot"), 115)
            self.assertLessEqual(count("GetDesk"), 28)
            self.assertLessEqual(count("GetAnalysis"), 28)
            n = count("GetDesk")
            r.desk.operator_fader("Piano", -2.0)
            r.run_to(60.6)
            self.assertEqual(count("GetDesk"), n + 1)                               # the next pass read it
            r.run_to(61.2)
            self.assertEqual(count("GetDesk"), n + 1)
            r.desk.bump_structure()
            r.run_to(61.8)
            self.assertEqual(count("GetDesk"), n + 2)
        finally:
            r.close()

    def test_without_the_engines_reports_every_pass_reads_everything(self):
        r = Rig(LABELS, steady(LABELS))
        try:
            r.pilot.engine = False
            r.run_to(10.0)
            self.assertGreaterEqual(sum(1 for c in r.desk.calls if c[0] == "GetDesk"), 19)
        finally:
            r.close()

    def test_the_planning_never_freezes_the_loop_or_the_riding(self):
        """A fix that takes seconds runs on its own thread; the passes go on and the desk is not frozen while it plans."""
        import threading
        import time
        import livefix
        from unittest import mock
        gate = threading.Event()
        frozen_seen = []

        class SlowFix:
            def __init__(self, obs, **kw):
                self.kw = kw

            def run(self, only=None, why=""):
                gate.wait(5.0)
                return livefix.FixResult("done", "nothing", plan=livefix.FixPlan())

        with mock.patch.object(livefix, "LiveFix", SlowFix):
            s = Service()
            s.pilot.autofix = True
            try:
                s.pilot.request_tweak()
                s.run_to(10.0, on_pass=lambda sv: frozen_seen.append(sv.desk.frozen))
                self.assertIsNotNone(s.pilot.fix_thread)
                self.assertTrue(s.pilot.fix_thread.is_alive())                       # planning is still going on ...
                self.assertGreaterEqual(s.passes, 19)                                # ... and the passes went on
                self.assertFalse(any(frozen_seen))                                   # the desk was never frozen for it
            finally:
                gate.set()
                if s.pilot.fix_thread is not None:
                    s.pilot.fix_thread.join(3.0)
                s.close()


if __name__ == "__main__":
    unittest.main()
