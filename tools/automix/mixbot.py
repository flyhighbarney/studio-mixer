"""The mix bot: the one brain that keeps the whole mix together (design: docs/AUTO_MIX_DESIGN.md §3.0).

The desk has a small bot on every track (the Copilot engine, in C++) that carries out an order as a human fade
and guards its own track. This module is the ONE bot above them. It hears the whole mix (every track's report),
decides each track's place against the lead, and sends the orders in one set. It never waits for a fade: it
orders, and the next pass looks at the reports again.

`MixBot.decide(state)` is a pure decision (no desk, no clock, no Qt), so every rule is unit-tested:

- The lead stays on top: no place of a non-lead reaches -1 LU.
- Paired moves inside a bus: lifting a part by D may ease the others in its bus by at most D/2 each, so the bus
  total stays within 0.5 LU. The pair gets the same fade time and goes out in the same request.
- The band against the voices is checked as a whole: the set of moves is scaled down if it would push the band
  more than 0.5 LU over the style's `vocals_over_instruments`.
- The mix total never rises more than 1 LU in one set; what is left goes out in later passes.
- At most one big (over 3 dB) fade per bus at a time (counting a fade that is still running, from the reports).
- Masking by SPACE_PRIORITY: two parts of one bus both wanting up: only the higher one is lifted now.
- A part whose own range (L8) already sits over its wanted place is not lifted.
- Your hand is an instruction: the desk keeps a fader move as your offset on top of its base, so the bot does NOT
  change that part's place. It marks the part "adopted" for the song (no floor, no paired ease, no "needs you" about
  its level) and at the next real gap sends `rebase` once: the desk takes your fader as the new base and the part
  eases back to the benchmark (one song of memory). A fader pulled to the bottom is "off": left alone.
- A pair's shared fade time sits inside every member's [1 s, its cap]; a pair's eases count in "one big fade per bus".

`PhaseWatch` tells the song from the gaps and the speech: "between" is only the music stopped for 8 s; a material
change (a chorus entry) is `settling` for 20 s (no tone steps), never "between".

Standard library only. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

import mixprofile as mp
from mixprofile import VOCAL_ROLES, bus_of

VOICE_ROLES = VOCAL_ROLES + ("speech",)  # what the desk's engine treats as a voice: the pastor's mic too

LEAD_MARGIN_LU = 1.0        # a non-lead's place stays under -1 LU against the lead
# The drum kit is set once and held, as an engineer sets a kit and leaves it (the start balances it, B7). Toms first
# (rig 2026-11-27: each fill after silence read as a surge, 44 catches in 20 min, 12 dB swings at 16 dB/s); then the
# whole kit (rig run 9, 2026-11-28: riding the snare and hi-hat with the arrangement made them pump, the snare 10
# reversals of up to 6 dB in 20 min). The bass, the voices and the other instruments are still ridden.
NOT_RIDDEN = ("tom", "kick", "snare", "hihat", "overheads", "cajon")
PAIR_SHARE = 0.5            # a lift may ease each other part of its bus by at most this share of the lift
BUS_TOLERANCE_LU = 0.5      # the bus total stays within this of where it was
BAND_TOLERANCE_LU = 0.5     # the band against the voices stays this near the style's
MIX_RISE_MAX_LU = 1.0       # the whole mix never rises more than this in one set
BIG_DB = 3.0                # a fade over this is "big": one per bus at a time
OFF_DB = -60.0              # a fader at or under this is "off"
OWN_RANGE_SLACK_LU = 1.5    # a part already this far over its wanted place in its own range is not lifted
EPS = 0.05                  # a place change smaller than this is no change
NEED_KINDS = ("over", "under", "floor", "hands")   # the keys of Orders.needs_now: kind:track
HANDS_OFF_TOLERANCE_DB = 0.1    # an AUX / presentation fader this near 0 dB is at 0 dB
FLOOR_UNDER_DB = 6.0        # no order leaves a part more than this under its benchmark place (the desk enforces its own floor too)

# The same space priority the EQ planner uses (engine.SPACE_PRIORITY); copied so this module needs no numpy.
SPACE_PRIORITY = {"lead-vocal": 10, "speech": 10, "second-lead": 9, "kick": 8, "bass-guitar": 8, "cajon": 8, "snare": 7, "bgv": 6, "choir": 6,
                  "acoustic-guitar": 5, "piano": 5, "sax": 5, "electric-guitar": 4, "tom": 4, "organ": 3,
                  "keys": 3, "playback": 3, "overheads": 2, "hihat": 2}


def human_fade_seconds(delta_db: float) -> float:
    """The human fade (owner, rule O8): 1 s up to 2 dB, +0.5 s a dB to 4 dB (2 s), then +0.25 s a dB (8 dB: 3 s)."""
    d = abs(float(delta_db))
    if d <= 2.0:
        return 1.0
    if d <= 4.0:
        return 1.0 + 0.5 * (d - 2.0)
    return 2.0 + 0.25 * (d - 4.0)


def fade_cap_seconds(delta_db: float) -> float:
    """The longest fade the desk accepts for a move of this size (fade_s is taken inside [1 s, this]): 2 s up to
    4 dB, 3 s up to 8 dB, then 0.25 s a dB (= the table's time, never under 2 s)."""
    return max(2.0, human_fade_seconds(delta_db))


def pair_fade_seconds(deltas) -> float:
    """One fade time for the members of a pair: the table's time for the biggest move, cut to fit inside EVERY
    member's [1 s, cap] (a 0.85 dB ease can't be asked for 5 s)."""
    ds = [abs(float(d)) for d in deltas] or [0.0]
    return max(1.0, min(max(human_fade_seconds(d) for d in ds), min(fade_cap_seconds(d) for d in ds)))


def hands_sentence(name: str) -> str:
    """AUX and presentation audio are never moved (rule O10): when their fader is not at 0 dB it is yours to set."""
    return f"{name} is not at 0 dB"


def hands_off_needs(tracks) -> dict[str, str]:
    """The "needs you" lines for the hands-off tracks (AUX, presentation) whose fader is not at 0 dB. Pure."""
    out = {}
    for t in tracks:
        if getattr(t, "hands_off", False):
            try:
                v = float(t.volume)
            except (TypeError, ValueError):
                continue
            if math.isfinite(v) and abs(v) > HANDS_OFF_TOLERANCE_DB:
                out[f"hands:{t.name}"] = hands_sentence(t.name)
    return out


def needs_sentence(name: str, under: bool) -> str:
    """"Needs you" in plain words (no engineer's jargon): this part is far from where it should sit in the mix."""
    return f"{name} is much {'quieter' if under else 'louder'} than it should be"


def esum(levels) -> float:
    e = sum(10 ** (v / 10) for v in levels)
    return 10 * math.log10(e) if e > 0 else -120.0


def is_off(volume) -> bool:
    """A fader pulled to the bottom (-inf, none, or at/under -60 dB) means "off": the bot leaves that track alone."""
    try:
        v = float(volume)
    except (TypeError, ValueError):
        return True
    return not math.isfinite(v) or v <= OFF_DB


@dataclass
class TrackIn:
    """One track as the mix bot sees it: the desk's strip, the style's place and the track bot's report."""
    name: str
    index: int
    role: str                          # "lead-vocal" for a lead
    lead: bool = False
    volume: float = 0.0                # the operator's fader (dB)
    place: float | None = None         # the benchmark place against the lead (LU): the style, Build, a learned mix
    offset: float = 0.0                # Sounds' "Buried" / "Too loud" offset added to the place (LU)
    level_lu: float | None = None      # its heard level against the lead now (LU): tells "over" from "under" in a need
    l8_lu: float | None = None         # its level in its OWN range against the lead's, LU (None: not known)
    playing: bool = True
    # The track bot's report (GetCopilot):
    touched: int = 0
    fading: bool = False
    target_db: float | None = None
    auto_db: float = 0.0
    fade_left_s: float = 0.0
    range_hit: bool = False
    surge: bool = False
    alone: bool = False
    hands_off: bool = False            # AUX / presentation: never given a place, a gain or a move (rule O10)
    warm: bool = True                  # the track bot has heard it play 30 s since the profile began (D9) (GetCopilot `warm`)


@dataclass
class MixState:
    tracks: list[TrackIn]
    phase: str = "song"                # "song" | "between"
    vocals_over_instruments: float | None = None   # the style's; None: mixprofile's now


@dataclass
class PlaceOrder:
    name: str
    index: int
    managed: bool
    place: float
    lead: bool
    vocal: bool
    role: str = ""
    fade_s: float | None = None        # set on the tracks that move this pass
    delta: float = 0.0
    kind: str = ""                     # "own" | "pair"
    rebase: bool = False               # one-shot: the desk takes this track's fader as its new base (an adopted track at a gap)
    hands_off: bool = False            # the desk's track bot never gives it a gain, a range or a catch


@dataclass
class Orders:
    tracks: list[PlaceOrder] = field(default_factory=list)
    needs: list[str] = field(default_factory=list)      # "needs you" sentences (without the prefix)
    info: list[str] = field(default_factory=list)       # what it did or held back, for the activity list
    adopted: list[str] = field(default_factory=list)    # tracks whose place became the operator's level now
    held_back: list[str] = field(default_factory=list)  # moves deferred to a later pass, with the rule
    needs_now: dict[str, str] = field(default_factory=dict)   # every "needs you" that is true now: key (over:/under:/floor:) -> sentence
    rebase: list[str] = field(default_factory=list)     # adopted tracks the desk takes the fader of as the new base (a real gap)

    def rules(self) -> list[dict]:
        """The SetCopilot track rules (without fade_s), in desk order."""
        return [self._rule(t) for t in sorted(self.tracks, key=lambda t: t.index)]

    @staticmethod
    def _rule(t: "PlaceOrder") -> dict:
        r = {"index": t.index, "managed": t.managed, "place": round(t.place, 2), "lead": t.lead, "vocal": t.vocal}
        if t.hands_off:
            r["hands_off"] = True
        return r

    def request_tracks(self) -> list[dict]:
        """The SetCopilot `tracks`: the rules, with `fade_s` on every track that moves this pass (a pair shares it)."""
        out = []
        for t in sorted(self.tracks, key=lambda t: t.index):
            r = self._rule(t)
            if t.fade_s is not None:
                r["fade_s"] = round(t.fade_s, 2)
            if t.rebase:
                r["rebase"] = True
            out.append(r)
        return out

    @property
    def moves(self) -> list[PlaceOrder]:
        return [t for t in self.tracks if t.kind and abs(t.delta) >= EPS]

    def biggest(self) -> PlaceOrder | None:
        m = [t for t in self.moves if t.kind in ("own", "pair")]
        return max(m, key=lambda t: abs(t.delta)) if m else None


class MixBot:
    """The decisions, with one song of memory. One instance per run."""

    def __init__(self):
        self.reset()

    def reset(self) -> None:
        self.ordered: dict[str, float] = {}       # the place last ordered per track (with any paired ease)
        self.intent: dict[str, float] = {}        # what each track wanted last pass (without the ease)
        self.origin: dict[str, float] = {}        # the benchmark place at the start of the song: lifts are measured from it
        self.ease_prev: dict[str, float] = {}     # the paired ease in force last pass
        self.adopted: set[str] = set()            # tracks you moved by hand: exempt from the floor and the eases, until the next gap
        self.pending_rebase: list[str] = []       # adopted tracks whose rebase has not gone out yet (kept until `sent`)
        self.touch_seen: dict[str, int] = {}
        self.phase_prev = "song"
        self.hit_said: set[str] = set()
        self.cold_said: tuple = ()
        self.desk_key: tuple | None = None

    # ------------------------------------------------------------ the decision

    def decide(self, state: MixState) -> Orders:
        out = Orders()
        tracks = state.tracks
        by = {t.name: t for t in tracks}
        key = tuple(sorted((t.name, t.role, t.lead) for t in tracks))
        if key != self.desk_key:
            # A new desk, a new lead, a role changed: the places are worked out afresh, not moved to.
            if self.desk_key is not None:
                self._forget_places()
            self.desk_key = key
        gap = state.vocals_over_instruments if state.vocals_over_instruments is not None else \
            mp.LEVELS["vocals_over_instruments"]

        # Which tracks it looks after: not leads, not off, not without a place, not a part that only plays in bursts
        # (NOT_RIDDEN: the toms; the start's fader holds them).
        live = {t.name for t in tracks if not t.lead and not t.hands_off and t.place is not None and not is_off(t.volume)
                and t.role not in NOT_RIDDEN}
        hands = hands_off_needs(tracks)

        # One song of memory: at the next real gap (the music stopped 8 s) the desk takes your faders as the new
        # base (`rebase`, once), and your moves ease back to the benchmark.
        gap_now = state.phase == "between" and self.phase_prev == "song"
        self.phase_prev = state.phase
        if gap_now:
            if self.adopted:
                out.info.append("a gap: easing back to the benchmark (" + ", ".join(sorted(self.adopted)) + ")")
            # The rebase and the adopted set are kept until an order that carries the rebase has gone out (`sent`): a
            # pass that returns early (the start-up hold) must not lose them (fix list 5, P4).
            self.pending_rebase = sorted(set(self.pending_rebase) | {n for n in self.adopted if n in live})
            self.origin = {n: by[n].place for n in live}
        self.pending_rebase = [n for n in self.pending_rebase if n in live]
        out.rebase = list(self.pending_rebase)

        # Your hand: a changed `touched` counter. The desk already keeps the move as your offset on top of its
        # base, so the place stays; the track is only marked adopted (no floor, no paired ease, no "needs you").
        for t in tracks:
            seen = self.touch_seen.get(t.name)
            self.touch_seen[t.name] = t.touched
            if seen is None or t.touched <= seen or t.lead or t.place is None:
                continue
            self.adopted.add(t.name)
            out.adopted.append(t.name)
        for n in list(self.adopted):
            if n not in by or by[n].lead or by[n].place is None:
                self.adopted.discard(n)

        for n in live:
            self.origin.setdefault(n, by[n].place)
        for n in list(self.origin):
            if n not in live:
                self.origin.pop(n)

        # The place each wants: the style's (and Sounds' offset); the lead always on top.
        want: dict[str, float] = {}
        for n in live:
            t = by[n]
            w = t.place + t.offset
            if w > -LEAD_MARGIN_LU - 0.05:
                out.info.append(f"{n}: held under the lead ({w:+.1f} LU is not under {-LEAD_MARGIN_LU:+.0f})")
                w = -LEAD_MARGIN_LU - 0.05
            want[n] = w
        for n in list(self.ordered):
            if n not in want:
                self.ordered.pop(n, None)
                self.intent.pop(n, None)
                self.ease_prev.pop(n, None)
        for n in list(self.intent):
            if n not in want:
                self.intent.pop(n, None)
        # The start-up swing (rig, 2026-11-27: BGVs +10 dB and back): no order until every playing, managed part is
        # warm (the track bot has heard it 30 s: D9). The places are set as they stand now, never moved to.
        cold = sorted(n for n in want if by[n].playing and not by[n].warm)
        if cold:
            for n in want:
                self.intent[n] = want[n]
                self.ordered[n] = want[n]
                self.ease_prev[n] = 0.0
            if tuple(cold) != self.cold_said:
                self.cold_said = tuple(cold)
                out.info.append("start-up: no orders until " + ", ".join(cold) + " has played 30 s")
            for t in sorted(tracks, key=lambda t: t.index):
                managed = t.name in want
                place = want[t.name] if managed else (0.0 if t.lead else (t.place if t.place is not None else 0.0))
                po = PlaceOrder(t.name, t.index, managed, place, t.lead, t.role in VOICE_ROLES, t.role, hands_off=t.hands_off)
                po.rebase = t.name in out.rebase
                out.tracks.append(po)
            self._said_needs(out, hands)
            return out
        self.cold_said = ()
        # The tracks whose rebase goes out with this pass's order are no longer "adopted" for this pass's decisions (as
        # before: at a gap they ease back to the benchmark); `sent` clears them for good once the order is out.
        adopted_now = self.adopted - set(out.rebase)
        held_alone = {t.name for t in tracks if t.alone and t.name in want}

        # What waits for a later pass (the rules about one move at a time): its intent stays where it was.
        eff0 = dict(want)
        for n in want:
            if n not in self.intent:
                self.intent[n] = want[n]            # a new track: set, not moved to
        pend = {n: want[n] - self.intent[n] for n in want}
        for n in held_alone:
            eff0[n] = self.intent[n]
        # Own range (L8): a part already over its wanted place in its own range is not lifted.
        for n, d in pend.items():
            t = by[n]
            if d >= EPS and t.l8_lu is not None and t.l8_lu >= want[n] + OWN_RANGE_SLACK_LU:
                out.held_back.append(f"{n}: not lifted, already {t.l8_lu - want[n]:+.1f} LU over its place in its own range")
                eff0[n] = self.intent[n]
        buses = self._buses(want, by)
        for bus, members in buses.items():
            live_moves = [n for n in members if abs(eff0[n] - self.intent[n]) >= EPS]
            # Masking: of two parts both wanting up in one bus, only the higher priority goes now.
            lifts = sorted([n for n in live_moves if eff0[n] > self.intent[n]],
                           key=lambda n: (-SPACE_PRIORITY.get(by[n].role, 1), -(eff0[n] - self.intent[n]), n))
            for n in lifts[1:]:
                out.held_back.append(f"{n}: held, {lifts[0]} has the space in {bus or 'its bus'} (priority)")
                eff0[n] = self.intent[n]
            # One big fade per bus at a time: not while one runs, and only the biggest of this set.
            busy = self._bus_busy(members, by)
            bigs = sorted([n for n in live_moves if abs(eff0[n] - self.intent[n]) > BIG_DB],
                          key=lambda n: -abs(eff0[n] - self.intent[n]))
            for i, n in enumerate(bigs):
                if busy or i > 0:
                    out.held_back.append(f"{n}: a big move waits, one at a time in {bus or 'its bus'}")
                    eff0[n] = self.intent[n]

        # The whole set, checked together: the band against the voices, and the mix total (scaled down if it breaks).
        before_full = {n: self.ordered.get(n, self.intent[n]) for n in want}

        def solve(s: float):
            return self._solve(eff0, self.intent, by, buses, s)

        def ok(final: dict[str, float]) -> bool:
            return self._band_ok(final, by, gap, before_full) and \
                self._mix_total(final) - self._mix_total(before_full) <= MIX_RISE_MAX_LU + 1e-9

        scale = 1.0
        eff, final, ease = solve(scale)
        has_own = any(eff0[n] > self.intent[n] + EPS for n in want)
        if has_own and not ok(final):
            lo, hi = 0.0, 1.0
            for _ in range(14):
                mid = (lo + hi) / 2
                if ok(solve(mid)[1]):
                    lo = mid
                else:
                    hi = mid
            scale = lo
            eff, final, ease = solve(scale)
            out.held_back.append(f"the set was scaled to {lo:.0%}: the band against the voices / the mix total holds")

        # One big fade per bus, counting a pair's eases (W9): while the set still has two big movers in a bus (or one
        # while a big fade runs), the biggest own move waits for a later pass, and its ease with it.
        for _ in range(len(want) + 1):
            offender = None
            for bus, members in buses.items():
                moved = {n: final[n] - self.ordered[n] for n in members if n in self.ordered}
                bigm = [n for n in members if abs(moved.get(n, 0.0)) > BIG_DB]
                if len(bigm) > (0 if self._bus_busy(members, by) else 1):
                    own = [n for n in members if abs(eff0[n] - self.intent[n]) >= EPS]
                    if own:
                        offender = max(own, key=lambda n: (abs(moved.get(n, 0.0)), abs(eff0[n] - self.intent[n])))
                        out.held_back.append(f"{offender}: a big move waits, one at a time in {bus or 'its bus'}")
                        break
            if offender is None:
                break
            eff0[offender] = self.intent[offender]
            eff, final, ease = solve(scale)

        # What moves, and with which fade: a pair shares one time inside every member's [1 s, cap], and goes out in
        # one request. Every mover carries a fade, so a small ease is carried out inside the desk's dead band too.
        delta: dict[str, float] = {}
        kind: dict[str, str] = {}
        for n in want:
            if n not in self.ordered:
                continue                              # a new track is set, not moved to
            d = final[n] - self.ordered[n]
            if abs(d) < EPS:
                continue
            delta[n] = d
            ease_moved = abs(ease.get(n, 0.0) - self.ease_prev.get(n, 0.0)) >= EPS and abs(eff[n] - self.intent[n]) < EPS
            kind[n] = "pair" if ease_moved else "own"
        fade: dict[str, float | None] = {}
        for bus, members in buses.items():
            movers = [n for n in members if n in delta]
            if any(kind[n] == "pair" for n in movers):
                fade_s = pair_fade_seconds([delta[n] for n in movers])
                for n in movers:
                    fade[n] = fade_s
            else:
                for n in movers:
                    fade[n] = human_fade_seconds(delta[n])
        for n in delta:
            fade.setdefault(n, None)

        for n in want:
            self.intent[n] = eff[n]
            self.ordered[n] = final[n]
        self.ease_prev = {n: ease.get(n, 0.0) for n in want}

        for t in sorted(tracks, key=lambda t: t.index):
            n = t.name
            managed = n in want
            place = self.ordered[n] if managed else (0.0 if t.lead else (t.place if t.place is not None else 0.0))
            po = PlaceOrder(n, t.index, managed, place, t.lead, t.role in VOICE_ROLES, t.role, hands_off=t.hands_off)
            if managed and n in delta:
                po.delta, po.kind, po.fade_s = delta[n], kind[n], fade[n]
            po.rebase = n in out.rebase
            out.tracks.append(po)

        # Needs you, every pass from what is true now (each with its own key, so a line stays while it is true):
        # a place the desk can't reach inside the range (over / under), or one held 6 dB over the floor under its
        # benchmark. A part you moved by hand is yours: nothing is said about its level.
        now_needs: dict[str, str] = {}
        for t in tracks:
            n = t.name
            if n not in want or n in adopted_now:
                continue
            if t.range_hit:
                under = not (t.level_lu is not None and t.level_lu > want[n])
                now_needs[f"{'under' if under else 'over'}:{n}"] = needs_sentence(n, under)
        for n in want:
            if n in adopted_now or by[n].place is None:
                continue
            floored = final[n] <= by[n].place - FLOOR_UNDER_DB + 1e-9 and eff[n] - ease.get(n, 0.0) < final[n] - 1e-9
            if floored and f"under:{n}" not in now_needs:
                now_needs[f"floor:{n}"] = needs_sentence(n, True)
        self._said_needs(out, {**now_needs, **hands})
        return out

    def sent(self, orders: "Orders") -> None:
        """The caller says the orders went out (SetCopilot succeeded): the rebase they carried is done, and those tracks
        are no longer adopted. Until then the rebase and the adopted set are kept and offered again."""
        done = set(orders.rebase)
        if done:
            self.pending_rebase = [n for n in self.pending_rebase if n not in done]
            self.adopted -= done

    def _said_needs(self, out: "Orders", now_needs: dict[str, str]) -> None:
        """Every "needs you" that is true now is kept in `needs_now`; each is said once (in `needs`) when it begins."""
        for key, sentence in now_needs.items():
            if key not in self.hit_said:
                self.hit_said.add(key)
                out.needs.append(sentence)
        self.hit_said &= set(now_needs)
        out.needs_now = now_needs

    # ------------------------------------------------------------ pieces

    def _forget_places(self) -> None:
        self.ordered.clear()
        self.intent.clear()
        self.origin.clear()
        self.ease_prev.clear()
        self.adopted.clear()
        self.pending_rebase.clear()

    @staticmethod
    def _buses(names, by: dict[str, TrackIn]) -> dict[str, list[str]]:
        out: dict[str, list[str]] = {}
        for n in names:
            out.setdefault(bus_of(by[n].role) or "", []).append(n)
        return out

    @staticmethod
    def _bus_busy(members: list[str], by: dict[str, TrackIn]) -> bool:
        """A big fade (over BIG_DB) is still running in the bus (from the track bots' reports)."""
        return any(by[n].fading and by[n].target_db is not None and abs(by[n].target_db - by[n].auto_db) > BIG_DB
                   for n in members)

    def _solve(self, eff0: dict[str, float], intent: dict[str, float], by: dict[str, TrackIn],
               buses: dict[str, list[str]], s: float):
        """The places for a scale `s` of the pending own lifts: the paired eases and the bus totals applied.
        Returns (what each wants after the scaling, the final places, the eases)."""
        eff = dict(eff0)
        for n in eff:
            if eff0[n] > intent[n] + EPS:
                eff[n] = intent[n] + s * (eff0[n] - intent[n])
        ease: dict[str, float] = {}
        for bus, members in buses.items():
            e2, ez = self._pair_bus(eff, intent, members)
            eff.update(e2)
            ease.update(ez)
        # The floor is for the bot's own moves; a part you moved by hand is yours and is never floored.
        final = {n: (eff[n] - ease.get(n, 0.0)) if n in self.adopted else
                 max(eff[n] - ease.get(n, 0.0), by[n].place - FLOOR_UNDER_DB) for n in eff}
        return eff, final, ease

    def _pair_bus(self, eff: dict[str, float], intent: dict[str, float], members: list[str]):
        """Inside one bus: the parts that sit above their benchmark ("lifts in force") ease the others by at most
        half the lifts, so the bus total returns toward where it was; if half isn't enough to keep it within
        BUS_TOLERANCE_LU, the pending own lifts are shrunk. A part you moved by hand is never eased."""
        lifts = {n: eff[n] - self.origin[n] for n in members if eff[n] - self.origin[n] > EPS}
        others = [m for m in members if m not in lifts and m not in self.adopted]
        if not lifts or not others:
            return {}, {}
        ref = esum([self.origin[n] for n in members])

        def eases(e: dict[str, float]) -> dict[str, float]:
            lf = {n: e[n] - self.origin[n] for n in members if e[n] - self.origin[n] > EPS}
            if not lf:
                return {}
            cap = PAIR_SHARE * sum(lf.values())
            lifters = [n for n in members if n in lf]
            easers = [m for m in members if m not in lifters and m not in self.adopted]
            if not easers:
                return {}
            tot = lambda x: esum([e[n] - (x if n in easers else 0.0) for n in members])  # noqa: E731
            if tot(0.0) <= ref + 1e-9:
                return {}
            if tot(cap) > ref:
                return {m: cap for m in easers}
            lo, hi = 0.0, cap
            for _ in range(30):
                mid = (lo + hi) / 2
                if tot(mid) > ref:
                    lo = mid
                else:
                    hi = mid
            return {m: hi for m in easers}

        def total(e: dict[str, float]) -> float:
            z = eases(e)
            return esum([e[n] - z.get(n, 0.0) for n in members])

        pend_own = [n for n in lifts if eff[n] > intent[n] + EPS]
        e = {n: eff[n] for n in members}
        if total(e) - ref > BUS_TOLERANCE_LU - 1e-6 and pend_own:
            def at(f: float) -> dict[str, float]:
                e2 = dict(e)
                for n in pend_own:
                    e2[n] = intent[n] + f * (eff[n] - intent[n])
                return e2
            lo, hi = 0.0, 1.0
            for _ in range(30):
                mid = (lo + hi) / 2
                if total(at(mid)) - ref <= BUS_TOLERANCE_LU - 1e-6:
                    lo = mid
                else:
                    hi = mid
            e = at(lo)
        return e, eases(e)

    @staticmethod
    def _band_ok(places: dict[str, float], by: dict[str, TrackIn], gap: float, before: dict[str, float]) -> bool:
        """The band against the voices stays within BAND_TOLERANCE_LU of the style's (or doesn't get louder)."""
        def totals(p):
            voc = [0.0] + [v for n, v in p.items() if by[n].role in VOCAL_ROLES]
            ins = [v for n, v in p.items() if by[n].role not in VOCAL_ROLES and bus_of(by[n].role) in mp.INSTRUMENT_BUSES]
            return esum(voc), (esum(ins) if ins else -120.0)
        v1, i1 = totals(places)
        v0, i0 = totals(before)
        too_loud = (i1 - v1) > (-gap) + BAND_TOLERANCE_LU
        return not too_loud or (i1 - v1) <= (i0 - v0) + 1e-9

    @staticmethod
    def _mix_total(places: dict[str, float]) -> float:
        return esum([0.0] + list(places.values()))


# ---------------------------------------------------------------- where the service is: song, gap, speech

@dataclass
class Phase:
    phase: str = "song"
    speech: bool = False
    song_ended: bool = False
    settling: bool = False         # the material changed in the last 20 s (a chorus entry): no tone steps, but still the song


class PhaseWatch:
    """The phase from what plays: "between" ONLY while the music has stopped 8 s (silence or speech only). A material
    change (a chorus entry, a 10 dB step) is `settling` for 20 s: it blocks tone steps, but it is the same song, so
    your moves are kept. `speech` while only voices play (preaching, announcements): no tone steps on instruments."""

    STOPPED_S = 8.0
    AFTER_CHANGE_S = 20.0
    SPEECH_S = 2.0

    def __init__(self):
        self.stopped_since: float | None = None
        self.change_until = -math.inf
        self.speech_since: float | None = None
        self.phase = "song"

    def update(self, now: float, playing_roles: list[str], material_changed: bool = False) -> Phase:
        voices = VOCAL_ROLES + ("speech",)
        music = any(r not in voices for r in playing_roles)
        if material_changed:
            self.change_until = now + self.AFTER_CHANGE_S
        if music:
            self.stopped_since = None
        elif self.stopped_since is None:
            self.stopped_since = now
        stopped = self.stopped_since is not None and now - self.stopped_since >= self.STOPPED_S
        voices_only = bool(playing_roles) and not music
        if voices_only:
            if self.speech_since is None:
                self.speech_since = now
        else:
            self.speech_since = None
        speech = self.speech_since is not None and now - self.speech_since >= self.SPEECH_S
        new = "between" if stopped else "song"
        ended = new == "between" and self.phase == "song"
        self.phase = new
        return Phase(new, speech, ended, now < self.change_until)


def decide(state: MixState, bot: MixBot | None = None) -> Orders:
    """One decision. Pass the same `bot` each pass so it keeps its memory (a fresh one is a first pass)."""
    return (bot or MixBot()).decide(state)
