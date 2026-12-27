"""A full band (rig run 2026-11-27, 14 stems: kick, snare, hi-hat, two toms, an overhead, bass, electric, acoustic,
stereo piano, a lead and three BGVs): the kit and guitar pans, the start's pan step, the shared Drum room, the limits
on an instrument's own reverb, toms never ridden, and the runner switching the engine on after a start.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE."""

from __future__ import annotations

import math
import os
import sys
import tempfile
import unittest
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import livechain  # noqa: E402
import mixbot as mb  # noqa: E402
import mixprofile as mp  # noqa: E402
import startup  # noqa: E402

BAND = {"KICK": "kick", "SNARE": "snare", "HIHAT": "hihat", "TOM 2": "tom", "TOM 3": "tom", "OVERHEAD": "overheads",
        "BASS": "bass-guitar", "ELECTRIC": "electric-guitar", "ACOUSTIC": "acoustic-guitar", "PIANO": "piano",
        "WL 2": "lead-vocal", "WL 1": "lead-vocal", "FEM BGV": "bgv", "MALE BGV": "bgv"}


class Pans(unittest.TestCase):
    def test_full_kit_each_part_its_own_place(self):
        p = mp.decide_pans(BAND, ["WL 2"], stereo={"PIANO"})
        for n in ("KICK", "SNARE", "BASS", "WL 2", "WL 1", "PIANO"):
            self.assertEqual(p[n], 0.0, n)               # centre: kick, snare, bass, both leads, a stereo piano
        self.assertEqual(p["HIHAT"], -1.0)               # owner: the hi-hat at the extreme left
        self.assertEqual(p["OVERHEAD"], 1.0)             # ... and the overhead at the extreme right
        self.assertLess(p["TOM 2"], p["TOM 3"])          # high tom left of the floor tom
        self.assertGreater(p["TOM 3"], 0.0)
        self.assertLess(p["ACOUSTIC"], 0.0)              # acoustic left, electric right
        self.assertGreater(p["ELECTRIC"], 0.0)
        bgv = [p[n] for n in ("FEM BGV", "MALE BGV")]
        self.assertEqual(len(set(bgv)), 2)               # every BGV its own place
        self.assertTrue(all(0.0 < abs(v) <= 0.5 for v in bgv))   # owner: never past 50%

    def test_six_bgvs_all_within_half(self):
        p = mp.decide_pans({f"B{i}": "bgv" for i in range(6)}, [])
        self.assertEqual(len(set(p.values())), 6)
        self.assertTrue(all(abs(v) <= 0.5 for v in p.values()))

    def test_second_lead_centred_just_under_the_lead(self):
        p = mp.decide_pans({"WL 2": "lead-vocal", "WL 1": mp.SECOND_LEAD, "B": "bgv"}, ["WL 2"])
        self.assertEqual(p["WL 1"], 0.0)
        lv = mp.track_levels({"WL 2": "lead-vocal", "WL 1": mp.SECOND_LEAD, "B": "bgv", "K": "kick"}, ["WL 2"])
        self.assertEqual(lv["WL 2"], 0.0)
        self.assertAlmostEqual(lv["WL 1"], -4.0, delta=0.01)    # 4 dB under the main lead (owner, 2026-11-28)
        # (Where the BGVs sit against it is the style's BGV rule: church acoustic puts one BGV 2.5 under the lead.)

    def test_acoustic_left_whatever_the_desk_order(self):
        p = mp.decide_pans({"EG": "electric-guitar", "AG": "acoustic-guitar", "K": "kick"}, [])
        self.assertLess(p["AG"], 0.0)
        self.assertGreater(p["EG"], 0.0)

    def test_toms_in_number_order_and_two_overheads_wide(self):
        p = mp.kit_pans({"TOM 10": "tom", "TOM 2": "tom", "TOM 3": "tom", "OH L": "overheads", "OH R": "overheads"})
        self.assertLess(p["TOM 2"], p["TOM 3"])
        self.assertLess(p["TOM 3"], p["TOM 10"])         # 10 after 3 (number order, not text order)
        self.assertEqual((p["OH L"], p["OH R"]), (-1.0, 1.0))

    def test_old_rules_kept(self):
        one = mp.decide_pans({"G": "acoustic-guitar", "K": "piano", "V": "lead-vocal", "B": "bass-guitar"}, ["V"])
        self.assertEqual((one["G"], one["K"]), (0.5, -0.5))


class StartPans(unittest.TestCase):
    def test_only_centred_tracks_move_and_a_stereo_stem_stays(self):
        d = tempfile.mkdtemp()
        stereo = os.path.join(d, "PIANO.wav")
        with wave.open(stereo, "wb") as w:
            w.setnchannels(2); w.setsampwidth(2); w.setframerate(48000); w.writeframes(b"\0" * 400)
        desk = {"tracks": [
            {"id": "a", "name": "ACOUSTIC", "role": "acoustic-guitar", "pan": 0.0},
            {"id": "e", "name": "ELECTRIC", "role": "electric-guitar", "pan": 0.8},       # yours: kept
            {"id": "p", "name": "PIANO", "role": "piano", "pan": 0.0, "input": {"channels": 0, "device": stereo}},
            {"id": "h", "name": "HIHAT", "role": "hihat", "pan": 0.0},
            {"id": "x", "name": "AUX", "role": "aux", "pan": 0.0},                      # hands off
            {"id": "u", "name": "MYSTERY", "pan": 0.0}]}                                  # unlabelled
        self.assertEqual(startup.stereo_tracks(desk), {"PIANO"})
        items = {it["strip"]: it for it in startup.pan_items(desk)}
        self.assertEqual(set(items), {"a", "h"})
        self.assertTrue(all(it["what"] == "pan" and it["ramp"] >= 1.0 for it in items.values()))
        self.assertLess(items["a"]["value"], 0.0)


class Reverbs(unittest.TestCase):
    def test_drum_room_is_short_and_cut(self):
        r = mp.DRUM_ROOM
        self.assertLess(r["decay"], 1.0)                 # its tail ends before the next beat
        self.assertGreaterEqual(r["lo_cut"], 250.0)      # no boom under the kick and bass
        self.assertLessEqual(r["hi_cut"], 8000.0)        # no cymbal wash over the vocals' air
        p = livechain.drum_room_params()
        self.assertEqual(p["type"], float(mp.REVERB_TYPES["Drum"]))
        self.assertEqual((p["lo_cut"], p["hi_cut"], p["dry_wet"]), (1.0, 1.0, 100.0))

    def test_who_sends_to_the_drum_room(self):
        for role in ("snare", "tom", "overheads"):
            self.assertIsNotNone(mp.drum_send_db(role), role)
        for role in ("kick", "hihat", "bass-guitar", "acoustic-guitar", "piano", "lead-vocal", "bgv"):
            self.assertIsNone(mp.drum_send_db(role), role)
        self.assertGreater(mp.drum_send_db("snare"), mp.drum_send_db("overheads"))

    def test_an_instruments_own_reverb_never_clashes(self):
        long = {"decay": 2.6, "dry_wet": 40.0}           # a learned acoustic reverb: long, wet, no cuts
        r = mp.limit_instrument_reverb("acoustic-guitar", long)
        self.assertLessEqual(r["decay"], 1.2)
        self.assertLessEqual(r["dry_wet"], 25.0)
        self.assertGreaterEqual(r["lo_cut"], 300.0)
        self.assertLessEqual(r["hi_cut"], 8000.0)
        p = livechain.reverb_params(r)
        self.assertEqual(p["lo_cut"], 1.0)               # the low cut is ON (it was off before)
        for role in ("kick", "bass-guitar", "hihat"):
            self.assertIsNone(mp.limit_instrument_reverb(role, long), role)

    def test_full_chain_uses_the_limit(self):
        targets = {"acoustic-guitar": {"insert_reverb": [{"dry_wet": 40.0, "decay": 2.6}]}}
        chain = livechain.full_chain("acoustic-guitar", None, targets, -12.0, [])
        rv = [c for c in chain if c[0] == "reverb"]
        self.assertEqual(len(rv), 1)
        self.assertLessEqual(rv[0][2]["decay"], 1.2)
        self.assertEqual(rv[0][2]["lo_cut"], 1.0)


class FullDesk(unittest.TestCase):
    def test_a_free_return_becomes_the_drum_room(self):
        import automix as am
        desk = {"returns": [{"name": "Return A", "devices": [{"type": "reverb"}]},
                            {"name": "Return B", "devices": [{"type": "delay"}, {"type": "eq8"}]},
                            {"name": "BGV Hall", "devices": [{"type": "eq8"}, {"type": "reverb"}]},
                            {"name": "Lead Room", "devices": [{"type": "eq8"}, {"type": "reverb"}]}],
                "tracks": [{"name": "BGV", "sends": [{"index": 0, "db": -70.0}, {"index": 2, "db": -8.0}]}]}
        self.assertEqual(am.free_return(desk), 0)        # Return A: nobody sends to it (-70 dB is off)
        desk["tracks"][0]["sends"][0]["db"] = -12.0      # someone uses it now
        self.assertIsNone(am.free_return(desk))          # the delay and the vocal reverbs are never taken


class LowsAndHomeBands(unittest.TestCase):
    """Owner, 2026-11-27: nothing under 100 Hz except the kick and the bass; the piano is the only king at 1 kHz."""

    def test_floor_for_every_part_but_kick_and_bass(self):
        import engine
        self.assertEqual(engine.floor_for("tom")["hz"], 60.0)          # a floor tom keeps its body (owner)
        for role in ("overheads", "snare", "acoustic-guitar", "electric-guitar", "piano", "lead-vocal", "bgv"):
            fl = engine.floor_for(role)
            self.assertIsNotNone(fl, role)
            self.assertGreaterEqual(fl["hz"], 100.0, role)
        self.assertEqual(engine.floor_for("hihat")["hz"], 350.0)
        for role in ("kick", "bass-guitar", "cajon"):
            self.assertIsNone(engine.floor_for(role), role)

    def test_kick_and_bass_keep_their_lows(self):
        import engine
        bass = engine.Plan("track", 0, "BASS", "bass-guitar")
        bass.moves = [engine.Move("low-cut-12", 89.0, 0.0, 0.71, "high-pass toward your mix")]
        engine.keep_lows(bass)
        self.assertEqual([(m.shape, m.hz) for m in bass.moves], [("low-cut-12", 30.0)])
        gtr = engine.Plan("track", 1, "AG", "acoustic-guitar")
        gtr.moves = [engine.Move("low-cut-12", 89.0, 0.0)]
        engine.keep_lows(gtr)
        self.assertEqual(gtr.moves[0].hz, 89.0)                    # only kick, cajon and bass

    def test_piano_is_the_king_at_1k(self):
        import engine
        M = engine.Move
        piano = engine.Plan("track", 0, "PIANO", "piano")
        piano.moves = [M("low-cut-48", 100.0, 0.0), M("bell", 1000.0, -9.0, 1.0, "toward your mix")]
        gtr = engine.Plan("track", 1, "EG", "electric-guitar")
        gtr.moves = [M("low-cut-48", 100.0, 0.0), M("bell", 1000.0, 2.0, 1.0, "toward your mix")]
        lead = engine.Plan("track", 2, "WL 2", "lead-vocal")
        lead.moves = [M("bell", 900.0, -4.0, 1.0, "box")]       # a deeper cut already there stays
        kick = engine.Plan("track", 3, "KICK", "kick")
        kick.moves = [M("bell", 1000.0, 1.0, 1.0, "click")]     # not a part of the piano's band: untouched
        engine.enforce_kings([piano, gtr, lead, kick])
        band = lambda p: [m for m in p.moves if m.shape == "bell" and 700 <= m.hz <= 1400]
        self.assertTrue(band(piano) and all(m.gain > 0 for m in band(piano)))
        self.assertTrue(band(gtr) and all(m.gain <= -2.0 for m in band(gtr)))
        self.assertEqual([m.gain for m in band(lead)], [-4.0])
        self.assertEqual([m.gain for m in band(kick)], [1.0])
        self.assertTrue(any(m.shape == "low-cut-48" for m in piano.moves))   # the floor stays

    def test_no_piano_no_king(self):
        import engine
        gtr = engine.Plan("track", 0, "EG", "electric-guitar")
        gtr.moves = [engine.Move("bell", 1000.0, 2.0, 1.0)]
        engine.enforce_kings([gtr])
        self.assertEqual(gtr.moves[0].gain, 2.0)

    def test_the_tone_layer_keeps_the_home_bands(self):
        import engine
        steps = [("bell", 1000.0, -0.5, 1.0), ("bell", 4000.0, -0.5, 1.0)]
        self.assertEqual(engine.king_limits("piano", {"piano"}, steps), [("bell", 4000.0, -0.5, 1.0)])
        self.assertEqual(engine.king_limits("acoustic-guitar", {"piano"}, [("bell", 1000.0, 0.5, 1.0)]), [])
        self.assertEqual(engine.king_limits("piano", set(), steps), steps)   # no piano on the desk: no rule


class Resonances(unittest.TestCase):
    """Owner, 2026-11-27: find each part's ringing frequencies (vocals around 1 kHz +-100 Hz) and cut them 3-6 dB."""

    def spec(self, bumps):
        import engine
        hz = [round(25 * 2 ** (k / 6), 1) for k in range(58)]           # 1/6 octave, 25 Hz to 16 kHz
        db = [-20.0 - 3.0 * abs(math.log2(f / 800.0)) for f in hz]      # a smooth body around 800 Hz
        for f0, amt in bumps:
            i = min(range(len(hz)), key=lambda k: abs(math.log2(hz[k] / f0)))
            db[i] += amt
        return engine.Spectrum(hz, db)

    def test_a_ringing_vocal_is_cut_3_to_6_db(self):
        import engine
        cuts = engine.resonance_cuts("bgv", self.spec([(1000.0, 4.0), (3150.0, 5.0)]))
        self.assertEqual(len(cuts), 2)
        lead = engine.resonance_cuts("lead-vocal", self.spec([(1000.0, 4.0), (3150.0, 5.0)]))
        self.assertEqual([900 <= m.hz <= 1100 for m in lead], [True])   # the lead keeps its presence: honk only
        for m in cuts:
            self.assertTrue(3.0 <= -m.gain <= 6.0, m)
            self.assertGreaterEqual(m.q, 3.0)                            # narrow: the ring, not the body
        self.assertTrue(any(900 <= m.hz <= 1100 for m in cuts))

    def test_the_owners_honk_zone_is_always_cut_on_a_voice(self):
        import engine
        cuts = engine.resonance_cuts("bgv", self.spec([]))
        self.assertEqual([round(-m.gain) for m in cuts if 900 <= m.hz <= 1100], [3])

    def test_a_smooth_instrument_is_left_alone_and_never_past_6(self):
        import engine
        self.assertEqual(engine.resonance_cuts("electric-guitar", self.spec([])), [])
        big = engine.resonance_cuts("tom", self.spec([(630.0, 12.0)]))
        self.assertEqual([m.gain for m in big], [-6.0])                  # never past 6 dB
        self.assertEqual(engine.resonance_cuts("piano", self.spec([(1000.0, 8.0)])), [])   # 1 kHz is the piano's home


class Balance(unittest.TestCase):
    """2026-11-28: the start measures each part after its rack and sets its fader at its place against the lead,
    exactly as the track bots measure, so the bots begin in place (no 5-10 dB pull right after the hold)."""

    def tracks(self):
        return [{"name": "WL 2", "role": "lead-vocal", "volume": -3.0},
                {"name": "WL 1", "role": "lead-vocal", "second_lead": True, "volume": -5.0},
                {"name": "BGV", "role": "bgv", "volume": -11.0},
                {"name": "KICK", "role": "kick", "volume": -6.0},
                {"name": "BASS", "role": "bass-guitar", "volume": -6.0},
                {"name": "PIANO", "role": "piano", "volume": -6.0},
                {"name": "TOM", "role": "tom", "volume": -6.0},
                {"name": "AUX", "role": "aux", "volume": 0.0}]

    def test_every_measured_part_lands_on_its_place(self):
        tr = self.tracks()
        roles = {"WL 2": "lead-vocal", "WL 1": mp.SECOND_LEAD, "BGV": "bgv", "KICK": "kick", "BASS": "bass-guitar",
                 "PIANO": "piano", "TOM": "tom"}
        place = mp.track_levels(roles, ["WL 2"])
        # The parts measured after their racks; the BGV 6 dB too loud for its place, the piano 4 dB too quiet.
        fader = {t["name"]: t["volume"] for t in tr}
        ref = (-20.0 + fader["KICK"]) - place["KICK"]                    # the kick's level sets the reference
        loud = {n: place[n] + ref - fader[n] for n in ("WL 2", "WL 1", "KICK", "BASS")}
        loud["BGV"] = place["BGV"] + ref - fader["BGV"] + 6.0
        loud["PIANO"] = place["PIANO"] + ref - fader["PIANO"] - 4.0
        loud["KICK"] = -20.0
        loud["BASS"] = place["BASS"] + ref - fader["BASS"]
        loud.pop("TOM", None)                                            # the toms did not play while measuring
        want, notes = startup.balance_targets(tr, loud)
        self.assertAlmostEqual(want["BGV"], fader["BGV"] - 6.0, delta=0.05)
        self.assertAlmostEqual(want["PIANO"], fader["PIANO"] + 4.0, delta=0.05)
        self.assertNotIn("KICK", want)                                   # the anchors stay
        self.assertNotIn("BASS", want)
        self.assertIn("TOM", want)                                       # balanced once (never ridden after):
        self.assertAlmostEqual(want["TOM"], fader["KICK"] + place["TOM"] - place["KICK"] - startup.BURST_UNDER_DB, delta=0.05)  # vs the kick, the owner's 12 dB under
        self.assertNotIn("AUX", want)                                    # hands off
        lvl = lambda n: loud[n] + want.get(n, fader[n])
        self.assertAlmostEqual(lvl("WL 1") - lvl("WL 2"), place["WL 1"], delta=0.05)   # the second lead just under
        self.assertTrue(any("balance:" in n for n in notes))

    def test_nothing_past_plus_3_and_the_balance_holds(self):
        tr = self.tracks()
        loud = {"WL 2": -40.0, "KICK": -20.0, "BASS": -22.0, "PIANO": -30.0}   # the lead far too quiet at the input
        want, notes = startup.balance_targets(tr, loud)
        self.assertLessEqual(max(want.values()), startup.FADER_MAX_DB + 1e-6)
        self.assertIn("KICK", want)                                      # everything came down together
        self.assertTrue(any("lower" in n for n in notes))

    def test_a_held_part_is_never_pushed_far_up(self):
        tr = self.tracks() + [{"name": "SNARE", "role": "snare", "volume": -6.0}]
        roles = {"WL 2": "lead-vocal", "KICK": "kick", "SNARE": "snare", "BASS": "bass-guitar"}
        place = mp.track_levels({**roles, "WL 1": mp.SECOND_LEAD, "BGV": "bgv", "PIANO": "piano", "TOM": "tom"}, ["WL 2"])
        ref = (-20.0 - 6.0) - place["KICK"]
        loud = {"KICK": -20.0, "WL 2": place["WL 2"] + ref + 3.0, "BASS": place["BASS"] + ref + 6.0,
                "SNARE": place["SNARE"] + ref + 6.0 - 9.0}                 # the snare read 9 dB low (a soft verse)
        want, notes = startup.balance_targets(tr, loud)
        self.assertAlmostEqual(want["SNARE"], -6.0 + startup.HELD_RAISE_MOST_DB, delta=0.05)
        self.assertTrue(any("never pushed far up" in n for n in notes))

    def test_an_idle_mic_does_not_pull_the_band_down(self):
        """2026-12-27 rehearsal: the pastor's open mic, nobody speaking, wanted +38 dB: every fader came down 32 dB and
        the stream sat at -34 LUFS."""
        tr = self.tracks() + [{"name": "PASTOR", "role": "speech", "volume": -3.0}]
        band = {"WL 2": -20.0, "WL 1": -20.0, "BGV": -20.0, "KICK": -24.0, "BASS": -20.0, "PIANO": -20.0}
        alone, _ = startup.balance_targets(tr, band)
        for level in (-59.0, -50.0, -44.0, -39.0):
            want, notes = startup.balance_targets(tr, {**band, "PASTOR": level})
            for n in alone:
                self.assertAlmostEqual(want[n], alone[n], delta=0.05, msg=f"{n} with the pastor's mic at {level}")
            self.assertLessEqual(want.get("PASTOR", -3.0), -3.0)
            self.assertTrue(any("PASTOR not heard" in n for n in notes), notes)

    def test_a_steady_bass_does_not_drop_the_others(self):
        """No drums and a bass with a low peak: the faders all move up with it, and nobody counts as idle for that."""
        tr = [t for t in self.tracks() if t["name"] not in ("KICK", "TOM")]
        loud = {"WL 2": -20.0, "WL 1": -20.0, "BGV": -21.0, "BASS": -20.0, "PIANO": -24.0}
        for peak in (-9.0, -13.0, -16.0):
            want, notes = startup.balance_targets(tr, loud, None, {"BASS": peak})
            self.assertFalse(any("not heard" in n for n in notes), notes)
            self.assertGreater(loud["PIANO"] + want["PIANO"], loud["WL 2"] + want["WL 2"] - 9.0)

    def test_a_part_that_rests_counts_at_its_level_from_the_listen(self):
        """The lead stops between songs while the balance is measured: its mic's bleed is not its level."""
        tr = self.tracks()
        band = {"WL 2": -20.0, "WL 1": -20.0, "BGV": -20.0, "KICK": -24.0, "BASS": -20.0, "PIANO": -20.0}
        peaks = {"KICK": -10.0, "BASS": -9.0}
        full, _ = startup.balance_targets(tr, band, None, peaks)
        for bleed in (-55.0, -40.0, -33.0):
            loud, pk = {**band, "WL 2": bleed}, dict(peaks)
            self.assertEqual(startup.fill_rests(tr, loud, pk, band), ["WL 2"])
            self.assertEqual(startup.balance_targets(tr, loud, None, pk)[0], full)
        loud, pk = {**band, "KICK": -45.0}, {"KICK": -35.0, "BASS": -9.0}
        startup.fill_rests(tr, loud, pk, band, peaks)
        self.assertEqual(startup.balance_targets(tr, loud, None, pk)[0], full)   # the kick rests: as in the listen
        loud, pk = {**band, "KICK": -45.0}, {"KICK": -35.0, "BASS": -9.0}
        startup.fill_rests(tr, loud, pk, band)
        self.assertNotIn("KICK", loud)                                   # its peak not known: no anchor
        kit = tr + [{"name": "SNARE", "role": "snare", "volume": -6.0}]
        a, b = {**band, "SNARE": -24.0}, {**band, "SNARE": -40.0}
        startup.fill_rests(kit, b, dict(peaks), a)
        self.assertEqual(startup.balance_targets(kit, a, None, peaks)[0], startup.balance_targets(kit, b, None, peaks)[0])

    def test_the_master_is_not_turned_up_for_noise(self):
        class Run:
            def wait(self, s): return True
            def check(self): pass

        class Obs:
            def mixer(self, kind, data=None):
                if kind == "GetDesk":
                    return {"desk": {"outs": [{"devices": [{"type": "limiter", "params": {"gain": 0.0}}]}]}, "live": False}
                return {"outs": [{"short_lufs": -45.0, "peak_db": -30.0}]}
        self.assertIsNone(startup.master_gain_to_aim(Obs(), Run(), -14.0, None))

    def test_an_open_unused_backing_mic_moves_nobody(self):
        tr = self.tracks()
        band = {"WL 2": -20.0, "WL 1": -20.0, "KICK": -24.0, "BASS": -20.0, "PIANO": -20.0}
        base, _ = startup.balance_targets(tr, band)
        for level in (-50.0, -37.0, -32.0):
            want, _ = startup.balance_targets(tr, {**band, "BGV": level}, None, None, {"BGV"})
            self.assertEqual({n: v for n, v in want.items() if n != "BGV"}, {n: v for n, v in base.items() if n != "BGV"})

    def test_the_speaker_is_not_the_lead_while_there_is_one(self):
        tr = self.tracks() + [{"name": "PASTOR", "role": "speech", "volume": -3.0}]
        self.assertEqual(startup.balance_targets(tr, {"PASTOR": -30.0, "PIANO": -20.0})[0], {})

    def test_a_silent_kick_is_no_anchor(self):
        """A ballad without drums: the kick's mic hears the room. The band is not set around it."""
        tr = self.tracks()
        band = {"WL 2": -20.0, "BGV": -20.0, "BASS": -20.0, "PIANO": -20.0}
        peaks = {"KICK": -45.0, "BASS": -8.0}
        want, _ = startup.balance_targets(tr, {**band, "KICK": -55.0}, None, peaks)
        base, _ = startup.balance_targets(tr, band, None, peaks)
        self.assertEqual({n: v for n, v in want.items() if n != "KICK"}, {n: v for n, v in base.items() if n != "KICK"})
        self.assertGreater(want["WL 2"], -15.0)

    def test_no_lead_no_change(self):
        want, notes = startup.balance_targets(self.tracks(), {"KICK": -20.0})
        self.assertEqual(want, {})


class Lift(unittest.TestCase):
    def test_the_lift_reads_the_masters_loud_part(self):
        """2026-11-28 rig run 11: the lift read one loud moment and the stream sat 3-4 dB under the aim."""
        class Run:
            def wait(self, s): return True
            def check(self): pass

        class Obs:
            k = 0
            def mixer(self, kind, data=None):
                Obs.k += 1
                return {"outs": [{"short_lufs": -18.0 if Obs.k % 4 == 0 else -26.0, "peak_db": -10.0}]}
        loud = startup.master_loud(Obs(), Run(), 8.0)
        self.assertAlmostEqual(loud, -18.0, delta=0.5)                   # the loud part, not the average

        class Silent(Obs):
            def mixer(self, kind, data=None):
                return {"outs": [{"short_lufs": -120.0}]}
        self.assertIsNone(startup.master_loud(Silent(), Run(), 4.0))


class LiftGuard(unittest.TestCase):
    def test_a_master_limiter_holds_the_ceiling(self):
        self.assertTrue(startup.master_has_limiter({"outs": [{"devices": [{"type": "eq8"}, {"type": "limiter"}]}]}))
        self.assertFalse(startup.master_has_limiter({"outs": [{"devices": [{"type": "limiter"}, {"type": "eq8"}]}]}))
        self.assertFalse(startup.master_has_limiter({"outs": [{"devices": [{"type": "limiter", "on": False}]}]}))
        self.assertFalse(startup.master_has_limiter({"outs": []}))


class PeakAnchor(unittest.TestCase):
    """Rule H2 (owner, 2026-11-28): the kick and bass together PEAK at -6 dBFS after gain staging and their faders (not
    their faders at -6); every other part is set around them; the master's gain takes the loudness, not a fader lift."""

    def setUp(self):
        self.addCleanup(setattr, startup, "ANCHOR_PEAK_DB", startup.ANCHOR_PEAK_DB)
        startup.ANCHOR_PEAK_DB = -6.0

    def test_kick_and_bass_together_peak_at_minus_6(self):
        tr = [{"name": "WL 2", "role": "lead-vocal", "volume": 0.0}, {"name": "KICK", "role": "kick", "volume": -6.0},
              {"name": "BASS", "role": "bass-guitar", "volume": -6.0}, {"name": "PIANO", "role": "piano", "volume": -6.0}]
        roles = {"WL 2": "lead-vocal", "KICK": "kick", "BASS": "bass-guitar", "PIANO": "piano"}
        place = mp.track_levels(roles, ["WL 2"])
        loud = {"WL 2": -20.0, "KICK": -22.0, "BASS": -21.0, "PIANO": -24.0}
        peaks = {"KICK": -8.0, "BASS": -10.0}                    # after their racks, before the faders
        want, notes = startup.balance_targets(tr, loud, None, peaks)
        together = 20 * math.log10(10 ** ((peaks["KICK"] + want["KICK"]) / 20) + 10 ** ((peaks["BASS"] + want["BASS"]) / 20))
        self.assertAlmostEqual(together, -6.0, delta=0.05)
        self.assertAlmostEqual(want["KICK"] - (-6.0), want["BASS"] - (-6.0), delta=0.01)   # both by one amount
        lvl = lambda n: loud[n] + want.get(n, 0.0)
        ref = sum(lvl(a) - place[a] for a in ("KICK", "BASS")) / 2                  # the anchors' reference
        self.assertAlmostEqual(lvl("PIANO") - ref, place["PIANO"], delta=0.05)    # the piano at its place around them
        self.assertTrue(any("peak together" in n for n in notes))

    def test_the_master_takes_the_loudness_in_steps_checked_for_live(self):
        class Run:
            def __init__(self): self.waits = 0
            def wait(self, s): self.waits += 1; return True
            def check(self): pass

        sent, guards = [], []

        class Obs:
            def mixer(self, kind, data=None):
                if kind == "GetDesk":
                    guards.append(1)
                    return {"desk": {"outs": [{"devices": [{"type": "eq8"}, {"type": "limiter", "params": {"gain": 0.0}}]}]},
                            "live": False}
                if kind == "GetAnalysis":
                    return {"outs": [{"short_lufs": -19.0, "peak_db": -8.0}]}
                return {"ok": True}

        class Am:
            def set_params(self, obs, strip, at, params, run=None):
                sent.append(params["gain"])

        moved = startup.master_gain_to_aim(Obs(), Run(), -14.0, Am())
        self.assertAlmostEqual(moved, 5.0, delta=0.05)               # -19 LUFS -> +5 dB to -14
        self.assertEqual(sent, [1.0, 2.0, 3.0, 4.0, 5.0])             # 1 dB steps, no jump on the stream
        self.assertGreaterEqual(len(guards), len(sent))              # live checked before every step


class FullEq(unittest.TestCase):
    def test_a_full_eq_takes_a_broad_move_on_the_nearest_band(self):
        import eqplan
        params = {}
        for n, f in enumerate((100, 250, 500, 1000, 2000, 4000, 8000, 12000), start=1):
            params.update({f"a{n}_type": 3.0, f"a{n}_freq": float(f), f"a{n}_gain": -2.0, f"a{n}_q": 1.0, f"a{n}_on": 1.0})
        c = eqplan.claim(params, "bell", 1400.0, -0.5, 1.0, live=True)   # 1.4 kHz: no band within 1/3 octave
        self.assertTrue(c.ok, c.why)
        self.assertEqual(c.band, 4)                                      # the 1 kHz band
        self.assertIn("EQ full", c.why)
        far = eqplan.claim(params, "bell", 3000.0 * 2 ** 0.5, -0.5, 1.0, live=True)
        self.assertTrue(far.ok)                                          # 4.2 kHz: the 4 kHz band is near


class Master(unittest.TestCase):
    def test_one_stream_limiter_on_the_master(self):
        import livechain
        steps = livechain.rack_steps(["eq8", "compressor", "limiter", "limiter"], ["eq8", "compressor", "limiter"],
                                     frozenset({"limiter"}))
        self.assertEqual(steps, [("remove", 3)])
        self.assertEqual(livechain.rack_steps(["eq8", "limiter"], ["eq8"]), [])   # a track's own limiter stays


class KickAndToms(unittest.TestCase):
    """Owner 2026-11-28: "the kick sounds like a tom" (its punch was boosted at 99 Hz) and "the toms sound cheap"."""

    def test_kick_punch_low_and_its_tom_tone_cut(self):
        import json
        with open(Path(__file__).with_name("rules.json"), encoding="utf-8") as f:
            r = json.load(f)
        kick = r["roles"]["kick"]
        punch = next(m for m in kick["moves"] if m["name"] == "punch")
        self.assertLessEqual(punch["hz"][1], 80)
        tone = next(m for m in kick["moves"] if m["name"] == "tom-tone")
        self.assertEqual((tone["kind"], tone["hz"]), ("cut-if-excess", [120, 250]))
        tom = {m["name"]: m for m in r["roles"]["tom"]["moves"]}
        self.assertGreaterEqual(tom["attack"]["db"], 4.0)

    def test_home_bands_fold_into_the_target(self):
        import engine
        hz = [round(25 * 2 ** (k / 6), 1) for k in range(58)]
        flat = [0.0] * len(hz)
        i1k = min(range(len(hz)), key=lambda k: abs(math.log2(hz[k] / 1000)))
        self.assertAlmostEqual(engine.with_home_bands(flat, hz, "piano", {"piano"})[i1k], 1.5, delta=0.1)
        self.assertAlmostEqual(engine.with_home_bands(flat, hz, "lead-vocal", {"piano"})[i1k], -2.0, delta=0.1)
        self.assertEqual(engine.with_home_bands(flat, hz, "lead-vocal", {"kick"}), flat)   # no piano: no rule


class TopRings(unittest.TestCase):
    """Owner, 2026-11-28: cut each part's top three ringing frequencies; the refinements: found anywhere in its range,
    never in what makes the part itself, and a voice's moving rings left to the Resonance effect."""

    def spec(self, bumps):
        import engine
        hz = [round(25 * 2 ** (k / 6), 1) for k in range(58)]
        db = [-20.0 - 3.0 * abs(math.log2(f / 800.0)) for f in hz]
        for f0, amt in bumps:
            i = min(range(len(hz)), key=lambda k: abs(math.log2(hz[k] / f0)))
            db[i] += amt
        return engine.Spectrum(hz, db)

    def test_an_instruments_top_three_anywhere(self):
        import engine
        cuts = engine.resonance_cuts("acoustic-guitar", self.spec([(180, 3.0), (1600, 6.0), (5000, 4.0), (7000, 2.5)]))
        self.assertEqual(len(cuts), 3)
        found = sorted(round(m.hz, -2) for m in cuts)
        self.assertTrue(any(1500 <= m.hz <= 1700 for m in cuts) and any(4800 <= m.hz <= 5200 for m in cuts), found)
        self.assertTrue(all(3.0 <= -m.gain <= 6.0 for m in cuts))

    def test_never_in_what_makes_the_part_itself(self):
        import engine
        kick = engine.resonance_cuts("kick", self.spec([(63, 8.0), (400, 4.0)]))
        self.assertFalse(any(m.hz < 100 for m in kick))                   # the kick's weight is kept
        self.assertTrue(any(350 <= m.hz <= 450 for m in kick))
        lead = engine.resonance_cuts("lead-vocal", self.spec([(3150, 6.0), (6300, 4.0)]))
        self.assertFalse(any(2500 <= m.hz <= 4000 for m in lead))       # the lead's presence is kept
        bass = engine.resonance_cuts("bass-guitar", self.spec([(80, 7.0)]))
        self.assertFalse(any(m.hz <= 130 for m in bass))                 # the bass's fundamental is kept

    def test_a_voice_has_two_fixed_cuts_and_the_resonance_effect(self):
        import engine
        cuts = engine.resonance_cuts("bgv", self.spec([(1000, 4.0), (2000, 5.0), (5000, 4.0), (300, 3.0)]))
        self.assertEqual(len(cuts), 2)
        self.assertTrue(any(900 <= m.hz <= 1100 for m in cuts))         # the owner's honk always among them
        chain = livechain.full_chain("bgv", None, {}, -12.0, [])
        slots = [c[0] for c in chain]
        self.assertIn("resonance", slots)
        self.assertLess(slots.index("resonance"), slots.index("compressor"))
        params = next(c[2] for c in chain if c[0] == "resonance")
        self.assertLessEqual(params["depth"], 6.0)
        self.assertGreaterEqual(params["low"], 200.0)
        self.assertNotIn("resonance", [c[0] for c in livechain.full_chain("piano", None, {}, -12.0, [])])


class TomGain(unittest.TestCase):
    def test_a_tom_is_gain_staged_by_its_hits_not_its_bleed(self):
        """2026-11-28 rig: by loudness a mostly-silent tom mic (-50 LUFS of bleed, peak -24) got +21.6 dB."""
        slot = livechain.gain_slot("tom", -24.0, -50.0)
        self.assertEqual(slot[1]["gain"], 6.0)                             # at most +6 dB up
        slot = livechain.gain_slot("tom", -6.0, -40.0)                      # loud hits
        self.assertEqual(slot[1]["gain"], -6.0)                            # hits to -12 dBFS
        self.assertGreater(livechain.gain_slot("bgv", -20.0, -40.0)[1]["gain"], 6.0)   # other parts unchanged


class SnareBody(unittest.TestCase):
    def test_the_snares_body_and_fat_are_never_ring_cut(self):
        """Owner 2026-11-28: "the snare sounds thin": its 250-500 Hz fat had lost 10 dB to a -6 dB ring cut at 445 Hz."""
        import engine
        hz = [round(25 * 2 ** (k / 6), 1) for k in range(58)]
        db = [-20.0 - 3.0 * abs(math.log2(f / 800.0)) for f in hz]
        for f0, amt in ((200, 6.0), (445, 6.0), (2000, 5.0)):
            i = min(range(len(hz)), key=lambda k: abs(math.log2(hz[k] / f0)))
            db[i] += amt
        cuts = engine.resonance_cuts("snare", engine.Spectrum(hz, db))
        self.assertFalse(any(150 <= m.hz <= 450 for m in cuts))         # body and fat kept
        self.assertTrue(all(-m.gain <= 3.0 for m in cuts))               # its other rings at most 3 dB


class Toms(unittest.TestCase):
    def test_toms_are_never_ridden(self):
        tracks = [mb.TrackIn("WL 2", 0, "lead-vocal", lead=True, place=0.0),
                  mb.TrackIn("SNARE", 1, "snare", place=-9.0),
                  mb.TrackIn("TOM 2", 2, "tom", place=-13.0),
                  mb.TrackIn("BASS", 3, "bass-guitar", place=-3.0),
                  mb.TrackIn("BGV", 4, "bgv", place=-8.0)]
        bot = mb.MixBot()
        orders = bot.decide(mb.MixState(tracks, "song"))
        by = {o.name: o for o in orders.tracks}
        self.assertFalse(by["TOM 2"].managed)            # no ride, no surge catch: the start's fader holds it
        self.assertFalse(by["SNARE"].managed)            # the kit is set once and held (run 9: the snare pumped)
        self.assertTrue(by["BASS"].managed and by["BGV"].managed)


class SecondLead(unittest.TestCase):
    def test_the_desk_label_reads_as_a_lead_with_a_flag(self):
        import obsws
        got = obsws.second_lead_as_lead({"desk": {"tracks": [{"name": "WL 1", "role": "second-lead"},
                                                             {"name": "WL 2", "role": "lead-vocal"}]}})
        a, b = got["desk"]["tracks"]
        self.assertEqual((a["role"], a.get("second_lead")), ("lead-vocal", True))
        self.assertEqual((b["role"], b.get("second_lead")), ("lead-vocal", None))
        for m in ("mixer", "call", "close", "_handshake"):     # the helper lives outside the class (2026-11-27 slip)
            self.assertTrue(hasattr(obsws.Obs, m), m)

    def test_the_labelled_second_lead_sits_just_under_the_lead(self):
        """Owner, 2026-11-27: the main lead is the one YOU label Lead vocal (WL 2, the quieter mic here); the one
        labelled Second lead is ridden just under it, never the reference."""
        import copilot as cp
        import test_copilot as tc

        class Flagged(tc.EngineObs):
            def mixer(self, kind, data=None):
                out = super().mixer(kind, data)
                if kind == "GetDesk":
                    for t in out["desk"]["tracks"]:
                        if t["name"] == "WL 1":
                            t["second_lead"] = True
                return out

        obs = Flagged({"WL 2": tc.track("lead-vocal", level=-24.0), "WL 1": tc.track("lead-vocal", level=-18.0),
                       "BGV": tc.track("bgv"), "Keys": tc.track("piano")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        tc.run(pilot, 20)
        last = {r["index"]: r for r in obs.copilot[-1]["tracks"]}
        self.assertTrue(last[0]["lead"] and not last[1]["lead"])   # WL 2 leads although WL 1 is louder
        self.assertTrue(last[1]["managed"] and last[1]["vocal"])
        self.assertAlmostEqual(last[1]["place"], -4.0, delta=0.05)

    def test_start_fader_just_under_the_lead(self):
        import presets
        f = presets.start_faders(startup.fader_roles([
            {"name": "WL 2", "role": "lead-vocal"}, {"name": "WL 1", "role": "lead-vocal", "second_lead": True},
            {"name": "K", "role": "kick"}]))
        self.assertAlmostEqual(f["WL 2"] - f["WL 1"], 4.0, delta=0.05)


class EngineStart(unittest.TestCase):
    def test_runner_switches_the_engine_on_after_a_start(self):
        """A start leaves the engine off; off, it reports every track silent. The runner must still find the lead and
        send its rules (rig 2026-11-27: it waited for the lead forever)."""
        import copilot as cp
        import test_copilot as tc

        class OffSilentObs(tc.EngineObs):
            def mixer(self, kind, data=None):
                if kind == "GetCopilot":
                    return {"ok": True, "on": self.engine_on,
                            "tracks": [{"index": i, "name": n, "playing": self.engine_on, "warm": False}
                                       for i, n in enumerate(self.tracks)]}
                return super().mixer(kind, data)

        obs = OffSilentObs({"Lead": tc.track("lead-vocal"), "BGV": tc.track("bgv"), "Keys": tc.track("piano")})
        pilot = cp.CoPilot(obs, apply=True, interval=0.5)
        tc.run(pilot, 10)
        self.assertTrue(obs.engine_on)
        self.assertTrue(any(c.get("on") for c in obs.copilot))


if __name__ == "__main__":
    unittest.main()
