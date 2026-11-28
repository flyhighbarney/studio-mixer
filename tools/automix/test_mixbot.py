"""Tests for the mix bot (mixbot.py): every "sticks together" rule of the plan, with no desk.

  python tools/automix/test_mixbot.py

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import mixbot as mb  # noqa: E402
import mixprofile as mp  # noqa: E402
import styles  # noqa: E402


def desk(roles: dict[str, str], lead: str = "Lead") -> list[mb.TrackIn]:
    """TrackIns for a desk (name -> role) with the style's places."""
    role_of = {n: ("lead-vocal" if n == lead else r) for n, r in roles.items()}
    places = mp.track_levels(role_of, [lead])
    return [mb.TrackIn(n, i, role_of[n], lead=(n == lead), place=places.get(n)) for i, n in enumerate(roles)]


BAND = {"Lead": "lead-vocal", "BGV1": "bgv", "BGV2": "bgv", "Piano": "piano", "Organ": "organ", "AGtr": "acoustic-guitar",
        "EGtr": "electric-guitar", "Bass": "bass-guitar", "Kick": "kick", "Snare": "snare", "Keys": "keys"}


def esum(vals):
    return mb.esum(vals)


class Bot:
    """A bot plus the tracks, passes called like the runner does."""

    def __init__(self, roles=None, lead="Lead", phase="song"):
        styles.reset()
        self.tracks = desk(roles or BAND, lead)
        self.by = {t.name: t for t in self.tracks}
        self.bot = mb.MixBot()
        self.phase = phase
        self.orders = self.pass_()

    def pass_(self, phase=None):
        if phase:
            self.phase = phase
        self.orders = self.bot.decide(mb.MixState(self.tracks, self.phase))
        return self.orders

    def place(self, name):
        return next(t.place for t in self.orders.tracks if t.name == name)

    def order(self, name):
        return next(t for t in self.orders.tracks if t.name == name)

    def bus_total(self, bus):
        return esum([t.place for t in self.orders.tracks if t.managed and mb.bus_of(t.role) == bus])


class Basics(unittest.TestCase):
    def test_human_fade_table(self):
        f = mb.human_fade_seconds
        self.assertEqual(f(0.3), 1.0)
        self.assertEqual(f(2.0), 1.0)
        self.assertAlmostEqual(f(3.0), 1.5)
        self.assertAlmostEqual(f(4.0), 2.0)
        self.assertAlmostEqual(f(5.0), 2.25)
        self.assertAlmostEqual(f(8.0), 3.0)
        self.assertAlmostEqual(f(10.0), 3.5)
        self.assertEqual(f(-4.0), f(4.0))

    def test_first_pass_sets_the_style_places_with_no_moves(self):
        b = Bot()
        style = mp.track_levels({n: ("lead-vocal" if n == "Lead" else r) for n, r in BAND.items()}, ["Lead"])
        for t in b.orders.tracks:
            if t.lead or t.role in mb.NOT_RIDDEN:      # the lead, and the drum kit (set once and held, 2026-11-28)
                self.assertFalse(t.managed)
            else:
                self.assertTrue(t.managed)
                self.assertAlmostEqual(t.place, style[t.name], places=6)
            self.assertIsNone(t.fade_s)
        self.assertEqual(b.orders.moves, [])
        self.assertEqual(b.orders.needs, [])

    def test_nothing_changes_nothing_is_sent_to_move(self):
        b = Bot()
        for _ in range(5):
            self.assertEqual(b.pass_().moves, [])

    def test_the_rules_carry_the_vocal_flag(self):
        b = Bot()
        rules = {r["index"]: r for r in b.orders.rules()}
        self.assertTrue(rules[1]["vocal"] and rules[0]["vocal"] and not rules[3]["vocal"])
        self.assertTrue(rules[0]["lead"])

    def test_a_track_with_no_place_is_not_managed(self):
        tracks = desk({"Lead": "lead-vocal", "Odd": ""})
        o = mb.MixBot().decide(mb.MixState(tracks))
        self.assertFalse(o.tracks[1].managed)


class LeadOnTop(unittest.TestCase):
    def test_no_place_reaches_the_lead(self):
        b = Bot()
        b.by["Piano"].offset = 20.0
        for _ in range(8):
            b.pass_()
        for t in b.orders.tracks:
            if not t.lead:
                self.assertLess(t.place, -1.0, t.name)

    def test_your_move_above_the_lead_is_held_under_it(self):
        b = Bot()
        t = b.by["Keys"]
        t.touched, t.level_lu = 1, 2.0                      # you pushed it over the lead
        b.pass_()
        self.assertLess(b.place("Keys"), -1.0)              # the place stays under the lead whatever the hand did


class PairedMoves(unittest.TestCase):
    FOUR = {"Lead": "lead-vocal", "G1": "acoustic-guitar", "G2": "acoustic-guitar", "G3": "acoustic-guitar",
            "G4": "acoustic-guitar"}

    def test_a_lift_eases_the_others_by_at_most_half_and_the_bus_holds(self):
        b = Bot(self.FOUR)
        before = b.bus_total("guitars")
        base = {n: b.place(n) for n in ("G1", "G2", "G3", "G4")}
        b.by["G1"].offset = 3.0
        o = b.pass_()
        for n in ("G2", "G3", "G4"):
            eased = base[n] - b.place(n)
            self.assertGreater(eased, 0.05, n)
            self.assertLessEqual(eased, 1.5 + 1e-6, n)           # at most half of the 3 dB lift
        self.assertGreater(b.place("G1"), base["G1"] + 2.0)
        self.assertLessEqual(abs(b.bus_total("guitars") - before), 0.5 + 1e-6)

    def test_a_pair_shares_one_fade_time_and_goes_out_in_one_request(self):
        b = Bot(self.FOUR)
        b.by["G1"].offset = 3.0
        o = b.pass_()
        fades = {t.name: t.fade_s for t in o.tracks if t.fade_s is not None}
        self.assertEqual(set(fades), {"G1", "G2", "G3", "G4"})
        self.assertEqual(len(set(fades.values())), 1)
        self.assertGreaterEqual(fades["G1"], 1.0)
        req = {r["index"]: r for r in o.request_tracks()}
        self.assertEqual({req[i].get("fade_s") for i in (1, 2, 3, 4)}, {fades["G1"]})
        self.assertNotIn("fade_s", req[0])

    def test_a_big_lift_in_a_small_bus_is_cut_so_the_bus_total_holds(self):
        b = Bot({"Lead": "lead-vocal", "Piano": "piano", "Organ": "organ"})
        before = b.bus_total("keyboard")
        base_piano = b.place("Piano")
        b.by["Piano"].offset = 4.0
        for _ in range(3):
            b.pass_()
        self.assertLessEqual(b.bus_total("keyboard") - before, 0.5 + 1e-6)
        self.assertGreater(b.place("Piano"), base_piano + 0.5)      # it still goes up, by what the bus can take
        self.assertLess(b.place("Piano"), base_piano + 4.0)         # but not the 4 dB asked for

    def test_the_eases_come_back_when_the_lift_goes(self):
        b = Bot(self.FOUR)
        base = {n: b.place(n) for n in ("G1", "G2", "G3", "G4")}
        b.by["G1"].offset = 3.0
        b.pass_()
        b.by["G1"].offset = 0.0
        o = b.pass_()
        for n in base:
            self.assertAlmostEqual(b.place(n), base[n], places=4)
        self.assertTrue(o.moves)
        fades = {t.fade_s for t in o.moves if t.kind in ("own", "pair")}
        self.assertEqual(len(fades), 1)                          # the drop and the releases share one time

    def test_a_lift_of_one_part_in_a_bus_alone_just_moves(self):
        b = Bot({"Lead": "lead-vocal", "Bass": "bass-guitar"})
        b.by["Bass"].offset = 0.5
        b.pass_()
        self.assertAlmostEqual(b.order("Bass").delta, 0.5, places=6)


class PairFadeTime(unittest.TestCase):
    """D4: a pair's shared time sits inside EVERY member's [1 s, cap]; a pair's eases count in one big fade per bus."""

    def test_the_helper_fits_every_member(self):
        self.assertAlmostEqual(mb.pair_fade_seconds([0.85, 6.0]), 2.0)        # the 0.85 dB ease caps it at 2 s
        self.assertAlmostEqual(mb.pair_fade_seconds([3.0, 3.0]), 1.5)
        self.assertAlmostEqual(mb.pair_fade_seconds([0.3]), 1.0)
        self.assertAlmostEqual(mb.pair_fade_seconds([10.0, 9.0]), 3.25)
        for ds in ([0.85, 6.0], [0.1, 12.0], [2.0, 2.0], [5.0, 1.0, 9.0]):
            t = mb.pair_fade_seconds(ds)
            for d in ds:
                self.assertGreaterEqual(t, 1.0)
                self.assertLessEqual(t, mb.fade_cap_seconds(d) + 1e-9)

    def test_no_pair_in_a_run_of_desks_breaks_a_members_cap(self):
        import random
        rng = random.Random(7)
        roles = {"Lead": "lead-vocal", "G1": "acoustic-guitar", "G2": "acoustic-guitar", "G3": "acoustic-guitar",
                 "P": "piano", "O": "organ"}
        for _ in range(200):
            b = Bot(roles)
            for _ in range(6):
                for n in ("G1", "G2", "G3", "P", "O"):
                    b.by[n].offset = rng.choice([-5.0, -2.0, 0.0, 0.0, 1.0, 3.0, 6.0])
                for t in b.pass_().moves:
                    self.assertIsNotNone(t.fade_s)
                    self.assertGreaterEqual(t.fade_s, 1.0 - 1e-9)
                    self.assertLessEqual(t.fade_s, mb.fade_cap_seconds(t.delta) + 1e-9, (t.name, t.delta, t.fade_s))

    def test_a_lift_with_a_big_ease_beside_another_big_move_waits(self):
        roles = {"Lead": "lead-vocal", "A": "acoustic-guitar", "B": "acoustic-guitar", "C": "acoustic-guitar"}
        b = Bot(roles)
        b.by["C"].offset = 6.0                  # a lift: A and B get eased
        b.by["A"].offset = -5.0                 # and A has an own drop of its own
        o = b.pass_()
        bigs = [t for t in o.moves if abs(t.delta) > mb.BIG_DB]
        self.assertLessEqual(len(bigs), 1, [(t.name, t.delta) for t in o.moves])
        self.assertTrue(any("one at a time" in s for s in o.held_back))
        for _ in range(8):                      # the rest goes out in later passes, still one big at a time
            o = b.pass_()
            self.assertLessEqual(len([t for t in o.moves if abs(t.delta) > mb.BIG_DB]), 1)


class BandAgainstVoices(unittest.TestCase):
    def test_a_set_that_breaks_the_band_is_scaled_down(self):
        b = Bot()
        style_gap = mp.LEVELS["vocals_over_instruments"]
        for n in ("Piano", "AGtr", "Bass", "Keys"):
            b.by[n].offset = 5.0
        for _ in range(4):
            b.pass_()
        voc = esum([0.0] + [t.place for t in b.orders.tracks if t.managed and t.role in mp.VOCAL_ROLES])
        ins = esum([t.place for t in b.orders.tracks if t.managed and t.role not in mp.VOCAL_ROLES])
        self.assertLessEqual(ins - voc, -style_gap + 0.5 + 1e-6)
        # and something did move: the set was scaled, not dropped
        self.assertGreater(b.place("Piano"), mp.track_levels({n: ("lead-vocal" if n == "Lead" else r) for n, r in BAND.items()}, ["Lead"])["Piano"])

    def test_the_scaling_names_itself(self):
        b = Bot()
        for n in ("Piano", "AGtr", "Bass", "Keys"):
            b.by[n].offset = 5.0
        o = b.pass_()
        self.assertTrue(any("scaled" in s for s in o.held_back))


class MixTotal(unittest.TestCase):
    def test_the_mix_never_rises_more_than_1_lu_in_one_set(self):
        b = Bot()
        before = esum([0.0] + [t.place for t in b.orders.tracks if t.managed])
        for n in ("BGV1", "BGV2"):
            b.by[n].offset = 1.2        # (a vocal lift: the band against the voices is not what limits it)
        total = before
        for _ in range(6):
            o = b.pass_()
            now = esum([0.0] + [t.place for t in o.tracks if t.managed])
            self.assertLessEqual(now - total, 1.0 + 1e-6)
            total = now

    def test_the_rest_goes_out_in_later_passes(self):
        b = Bot()
        b.by["BGV1"].offset = 1.2
        b.by["BGV2"].offset = 1.2
        want = b.place("BGV1") + 1.2
        for _ in range(8):
            b.pass_()
        self.assertAlmostEqual(b.place("BGV1"), min(want, -1.05), places=2)


class OneBigFade(unittest.TestCase):
    TWO = {"Lead": "lead-vocal", "G1": "acoustic-guitar", "G2": "acoustic-guitar", "O": "organ"}

    def test_only_one_big_move_per_bus_per_set(self):
        b = Bot(self.TWO)
        b.by["G1"].offset = -5.0
        b.by["G2"].offset = -5.0
        o = b.pass_()
        big = [t for t in o.moves if abs(t.delta) > 3.0]
        self.assertEqual(len(big), 1)
        o = b.pass_()                                   # the other one next pass (nothing fading in this model)
        self.assertEqual(len([t for t in o.moves if abs(t.delta) > 3.0]), 1)

    def test_not_while_a_big_fade_still_runs_in_the_bus(self):
        b = Bot(self.TWO)
        b.by["G1"].fading, b.by["G1"].target_db, b.by["G1"].auto_db = True, 4.0, 0.5
        b.by["G2"].offset = -5.0
        o = b.pass_()
        self.assertEqual(o.moves, [])
        self.assertTrue(any("one at a time" in s for s in o.held_back))
        b.by["G1"].fading = False
        o = b.pass_()
        self.assertEqual(len(o.moves), 1)

    def test_small_ones_may_overlap(self):
        b = Bot(self.TWO)
        b.by["G1"].offset = -2.0
        b.by["G2"].offset = -2.0
        self.assertEqual(len(b.pass_().moves), 2)

    def test_another_bus_is_not_held(self):
        b = Bot(self.TWO)
        b.by["G1"].fading, b.by["G1"].target_db, b.by["G1"].auto_db = True, 4.0, 0.5
        b.by["O"].offset = -5.0
        self.assertEqual(len(b.pass_().moves), 1)


class Masking(unittest.TestCase):
    def test_two_parts_of_one_bus_both_wanting_up_only_the_higher_priority_goes(self):
        b = Bot({"Lead": "lead-vocal", "Piano": "piano", "Organ": "organ", "Bass": "bass-guitar", "Kick": "kick"})
        # The keyboard bus is piano (priority 5) and organ (3): both asked up by 1.5.
        base_o = b.place("Organ")
        b.by["Piano"].offset = 1.5
        b.by["Organ"].offset = 1.5
        o = b.pass_()
        self.assertGreater(b.order("Piano").delta, 1.0)
        self.assertGreaterEqual(b.place("Organ"), base_o - 1.5 - 1e-6)    # it may be eased, never lifted
        self.assertLessEqual(b.place("Organ"), base_o + 1e-6)
        self.assertTrue(any("priority" in s for s in o.held_back))

    def test_the_lower_one_goes_after_the_higher_has_gone(self):
        b = Bot({"Lead": "lead-vocal", "Piano": "piano", "Organ": "organ", "Bass": "bass-guitar", "Kick": "kick"})
        b.by["Piano"].offset = 1.0
        b.by["Organ"].offset = 1.0
        first = b.pass_()
        self.assertTrue(any("priority" in s for s in first.held_back))
        for _ in range(3):
            o = b.pass_()
        self.assertFalse(any("priority" in s for s in o.held_back))    # the organ's turn came

    def test_a_part_already_over_its_place_in_its_own_range_is_not_lifted(self):
        b = Bot()
        b.by["AGtr"].offset = 2.0
        b.by["AGtr"].l8_lu = b.place("AGtr") + 4.0
        o = b.pass_()
        self.assertEqual(b.order("AGtr").delta, 0.0)
        self.assertTrue(any("own range" in s for s in o.held_back))


class YourHand(unittest.TestCase):
    """D3: the desk keeps your fader move as your offset on its base, so the bot never changes the place for it."""

    def touch(self, b, name, level=None):
        t = b.by[name]
        t.touched += 1
        if level is not None:
            t.level_lu = level

    def test_a_touch_changes_no_place_and_sends_no_fade(self):
        b = Bot()
        base = b.place("Keys")
        self.touch(b, "Keys", base - 3.0)
        o = b.pass_()
        self.assertEqual(o.adopted, ["Keys"])
        self.assertAlmostEqual(b.place("Keys"), base, places=6)      # not counted twice (B1)
        self.assertIsNone(b.order("Keys").fade_s)
        self.assertEqual(o.rebase, [])
        for _ in range(5):
            b.pass_()
            self.assertAlmostEqual(b.place("Keys"), base, places=6)

    def test_an_unchanged_counter_adopts_nothing(self):
        b = Bot()
        b.by["Keys"].touched = 0
        b.by["Keys"].level_lu = -30.0
        self.assertEqual(b.pass_().adopted, [])

    def test_the_first_sight_of_a_counter_is_not_a_touch(self):
        styles.reset()
        tracks = desk(BAND)
        tracks[3].touched, tracks[3].level_lu = 7, -20.0
        o = mb.MixBot().decide(mb.MixState(tracks))
        self.assertEqual(o.adopted, [])

    def test_the_next_real_gap_sends_rebase_once(self):
        b = Bot()
        base = b.place("Keys")
        self.touch(b, "Keys", base - 3.0)
        b.pass_()
        o = b.pass_("between")
        self.assertEqual(o.rebase, ["Keys"])
        self.assertTrue(b.order("Keys").rebase)
        req = {r["index"]: r for r in o.request_tracks()}
        self.assertTrue(req[b.order("Keys").index].get("rebase"))
        self.assertEqual([i for i, r in req.items() if r.get("rebase")], [b.order("Keys").index])
        self.assertTrue(any("gap" in s for s in o.info))
        b.bot.sent(o)                                               # the order went out: the rebase is done (P4)
        o = b.pass_("between")                                      # one-shot
        self.assertEqual(o.rebase, [])
        self.assertNotIn("rebase", {k for r in o.request_tracks() for k in r})
        self.assertAlmostEqual(b.place("Keys"), base, places=6)     # the desk eases it back itself

    def test_the_rules_do_not_carry_the_rebase_flag(self):
        b = Bot()
        self.touch(b, "Keys")
        b.pass_()
        o = b.pass_("between")
        self.assertNotIn("rebase", {k for r in o.rules() for k in r})

    def test_a_touch_in_the_next_song_is_adopted_again(self):
        b = Bot()
        base = b.place("Keys")
        self.touch(b, "Keys")
        b.pass_()
        b.pass_("between")
        b.pass_("song")
        self.touch(b, "Keys")
        o = b.pass_()
        self.assertEqual(o.adopted, ["Keys"])
        o = b.pass_("between")
        self.assertEqual(o.rebase, ["Keys"])

    def test_a_chorus_entry_is_not_a_gap_so_nothing_is_dropped(self):
        w = mb.PhaseWatch()
        b = Bot()
        self.touch(b, "Keys")
        b.pass_()
        ph = w.update(1.0, ["piano", "lead-vocal"], material_changed=True)       # drums come in: a 10 dB step
        self.assertEqual(ph.phase, "song")
        self.assertTrue(ph.settling)
        o = b.pass_(ph.phase)
        self.assertEqual(o.rebase, [])
        self.assertIn("Keys", b.bot.adopted)

    def test_a_fader_at_the_bottom_is_off_and_left_alone(self):
        b = Bot()
        b.by["Keys"].volume = -80.0
        b.by["Keys"].touched, b.by["Keys"].level_lu = 1, -50.0
        o = b.pass_()
        self.assertFalse(b.order("Keys").managed)
        b.by["Keys"].volume = float("-inf")
        self.assertFalse(b.pass_().tracks[10].managed)
        b.by["Keys"].volume = -3.0
        self.assertTrue(b.pass_().tracks[10].managed)           # back on: looked after again

    def test_an_off_track_gets_no_rebase_at_the_gap(self):
        b = Bot()
        self.touch(b, "Keys")
        b.pass_()
        b.by["Keys"].volume = -90.0
        o = b.pass_("between")
        self.assertEqual(o.rebase, [])

    def test_an_off_track_does_not_count_in_the_bus_or_the_band(self):
        b = Bot()
        b.by["Piano"].volume = -90.0
        b.pass_()
        self.assertFalse(b.order("Piano").managed)

    def test_the_lead_is_never_managed_or_adopted(self):
        b = Bot()
        b.by["Lead"].touched, b.by["Lead"].level_lu = 3, -5.0
        o = b.pass_()
        self.assertEqual(o.adopted, [])
        self.assertFalse(b.order("Lead").managed)

    def test_an_adopted_part_is_not_floored_and_says_nothing_about_its_level(self):
        b = Bot()
        base = b.place("Keys")
        self.touch(b, "Keys", base - 12.0)                          # you pulled it far down
        b.by["Keys"].range_hit = True
        o = b.pass_()
        self.assertAlmostEqual(b.place("Keys"), base, places=6)
        self.assertEqual(o.needs, [])
        self.assertEqual(o.needs_now, {})

    def test_an_adopted_part_is_not_eased_by_a_lift_in_its_bus(self):
        roles = {"Lead": "lead-vocal", "G1": "acoustic-guitar", "G2": "acoustic-guitar", "G3": "acoustic-guitar"}
        b = Bot(roles)
        base = {n: b.place(n) for n in ("G1", "G2", "G3")}
        self.touch(b, "G3")
        b.pass_()
        b.by["G1"].offset = 3.0
        b.pass_()
        self.assertLess(b.place("G2"), base["G2"] - 0.05)           # the others are eased
        self.assertAlmostEqual(b.place("G3"), base["G3"], places=6)  # yours is not


class Reports(unittest.TestCase):
    def test_a_place_out_of_reach_says_so_once(self):
        b = Bot()
        b.by["Keys"].range_hit = True
        b.by["Keys"].level_lu = b.place("Keys") - 8.0
        o = b.pass_()
        self.assertEqual(o.needs, ["Keys is much quieter than it should be"])
        self.assertEqual(b.pass_().needs, [])
        b.by["Keys"].range_hit = False
        b.pass_()
        b.by["Keys"].range_hit = True
        self.assertEqual(len(b.pass_().needs), 1)                # said again after it cleared

    def test_over_and_under_and_floor_have_their_own_keys_and_stay_while_true(self):
        b = Bot()
        base = b.place("Keys")
        b.by["Keys"].range_hit = True
        b.by["Keys"].level_lu = base + 8.0
        o = b.pass_()
        self.assertEqual(o.needs_now, {"over:Keys": "Keys is much louder than it should be"})
        for _ in range(3):
            self.assertEqual(list(b.pass_().needs_now), ["over:Keys"])     # still true: the line stays (B10)
        b.by["Keys"].level_lu = base - 8.0
        o = b.pass_()
        self.assertEqual(list(o.needs_now), ["under:Keys"])
        self.assertEqual(o.needs, ["Keys is much quieter than it should be"])    # the flip is said again

    def test_a_floored_place_keeps_its_line_after_it_is_raised(self):
        b = Bot()
        b.by["Keys"].offset = -12.0                                # a Sounds "Too loud" far down: the floor holds it
        o = b.pass_()
        self.assertIn("floor:Keys", o.needs_now)
        self.assertEqual(o.needs, ["Keys is much quieter than it should be"])
        for _ in range(4):
            self.assertIn("floor:Keys", b.pass_().needs_now)        # B10: not dropped the next pass
        self.assertEqual(b.pass_().needs, [])
        b.by["Keys"].offset = 0.0
        self.assertEqual(b.pass_().needs_now, {})

    def test_a_buried_part_at_the_range_edge_gets_a_line_too(self):
        b = Bot()
        for n in ("BGV1", "Piano"):
            b.by[n].range_hit = True
            b.by[n].level_lu = b.place(n) - 11.0
        o = b.pass_()
        self.assertEqual(set(o.needs_now), {"under:BGV1", "under:Piano"})

    def test_a_lead_with_no_other_voice_does_not_crash(self):
        # K1: the lead reports "alone" when it is the only voice; it is not in the managed set
        for roles in ({"Lead": "lead-vocal"}, {"Lead": "lead-vocal", "Piano": "piano"},
                      {"Lead": "lead-vocal", "Piano": "piano", "Bass": "bass-guitar", "Kick": "kick", "AGtr": "acoustic-guitar"}):
            b = Bot(roles)
            b.by["Lead"].alone = True
            for _ in range(3):
                b.pass_()
            self.assertFalse(b.order("Lead").managed)

    def test_a_voice_alone_holds_its_place_moves(self):
        b = Bot()
        b.by["BGV1"].alone = True
        b.by["BGV1"].offset = 2.0
        o = b.pass_()
        self.assertEqual(b.order("BGV1").delta, 0.0)

    def test_a_new_lead_works_the_places_afresh(self):
        b = Bot()
        for t in b.tracks:
            if t.name == "BGV1":
                t.lead, t.role, t.place = True, "lead-vocal", 0.0
            if t.name == "Lead":
                t.lead, t.role, t.place = False, "bgv", -3.0
        o = b.pass_()
        self.assertEqual(o.moves, [])
        self.assertTrue(b.order("BGV1").lead and not b.order("BGV1").managed)


class Phases(unittest.TestCase):
    def test_music_stopped_8_s_is_between(self):
        w = mb.PhaseWatch()
        t = 0.0
        for _ in range(20):
            t += 1.0
            p = w.update(t, ["piano", "lead-vocal"])
        self.assertEqual(p.phase, "song")
        ended = []
        for _ in range(12):
            t += 1.0
            p = w.update(t, [])
            ended.append(p.song_ended)
            if t > 20 + 7:
                pass
        self.assertEqual(p.phase, "between")
        self.assertEqual(sum(ended), 1)                        # reported once
        t += 1.0
        self.assertEqual(w.update(t, ["piano"]).phase, "song")

    def test_a_material_change_is_settling_for_20_s_and_never_between(self):
        w = mb.PhaseWatch()
        w.update(0.0, ["piano"])
        p = w.update(1.0, ["piano"], material_changed=True)
        self.assertEqual(p.phase, "song")                       # D5: not "between"
        self.assertTrue(p.settling)
        self.assertFalse(p.song_ended)
        self.assertTrue(w.update(20.0, ["piano"]).settling)
        p = w.update(22.0, ["piano"])
        self.assertEqual(p.phase, "song")
        self.assertFalse(p.settling)

    def test_speech_only_for_8_s_is_between_and_a_gap_of_a_few_seconds_is_not(self):
        w = mb.PhaseWatch()
        for t in range(0, 5):
            w.update(float(t), ["piano", "lead-vocal"])
        self.assertEqual(w.update(7.0, ["lead-vocal"]).phase, "song")
        self.assertEqual(w.update(15.0, ["lead-vocal"]).phase, "between")

    def test_only_voices_for_2_s_is_speech(self):
        w = mb.PhaseWatch()
        self.assertFalse(w.update(0.0, ["bgv"]).speech)
        self.assertFalse(w.update(1.0, ["bgv"]).speech)
        self.assertTrue(w.update(2.5, ["bgv"]).speech)
        self.assertFalse(w.update(3.0, ["bgv", "piano"]).speech)
        self.assertFalse(w.update(4.0, []).speech)


class HandsOffAndWarm(unittest.TestCase):
    """CONTRACT3 §2: AUX / presentation are hands off; no order until every playing managed part is warm."""

    def test_an_aux_fader_not_at_0_is_a_need_said_once_and_never_a_move(self):
        styles.reset()
        roles = {"Lead": "lead-vocal", "Piano": "piano", "AUX": "aux"}
        tracks = desk(roles)
        aux = next(t for t in tracks if t.name == "AUX")
        aux.hands_off, aux.volume = True, -4.0
        bot = mb.MixBot()
        o = bot.decide(mb.MixState(tracks, "song"))
        self.assertEqual(o.needs, ["AUX is not at 0 dB"])
        self.assertEqual(o.needs_now, {"hands:AUX": "AUX is not at 0 dB"})
        po = next(t for t in o.tracks if t.name == "AUX")
        self.assertTrue(po.hands_off and not po.managed)
        self.assertIn("hands_off", next(r for r in o.rules() if r["index"] == aux.index))
        self.assertEqual(bot.decide(mb.MixState(tracks, "song")).needs, [])           # said once
        aux.volume = 0.0
        self.assertEqual(bot.decide(mb.MixState(tracks, "song")).needs_now, {})        # gone when it is at 0

    def test_no_order_until_every_playing_managed_part_is_warm(self):
        styles.reset()
        tracks = desk(BAND)
        bot = mb.MixBot()
        bot.decide(mb.MixState(tracks, "song"))
        for t in tracks:
            t.warm = t.name == "Lead"
        by = {t.name: t for t in tracks}
        by["Piano"].offset = 3.0                                                       # a place change while cold
        o = bot.decide(mb.MixState(tracks, "song"))
        self.assertEqual([t.fade_s for t in o.tracks if t.fade_s is not None], [])     # nothing is ordered
        self.assertTrue(any("start-up" in i for i in o.info))
        for t in tracks:
            t.warm = True
        by["Piano"].offset = 0.0                                                       # a place change once warm
        o = bot.decide(mb.MixState(tracks, "song"))
        self.assertTrue([t for t in o.tracks if t.fade_s is not None])                 # warm: the order goes out


if __name__ == "__main__":
    unittest.main()
