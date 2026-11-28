"""When the Copilot fixes the effects by itself (plan §3.0), and "Tweak live now".

- A problem must hold across 30 s of LOUD playing (rule G4) before it starts a fix.
- Each track at most once every 5 minutes (any attempt counts, even one that found nothing), with hysteresis: a
  problem that comes back after a fix must be 1.5 dB worse than the bar to start again, and one flickering away
  for a few seconds doesn't reset the count.
- Never during the first 20 s after the material changes (a new song, the music stopping, preaching starting).
- A track whose last two fixes didn't hold (a fix was rolled back, or the same problem came back after one) is
  given up and the list says so.
- Nudge mode (the Autopilot, plan §3.4): the same rules with a track allowed one step every 60 s instead of 5
  minutes, and between songs one extra step per track (a larger one) however recent the last was; a track that
  gives up says "Needs you: X keeps drifting".
- A track whose last two plans found nothing clearly better rests for 10 minutes: it is not listened for again and
  not planned (fix list 3, wasted listens). One listen still serves every track that is due.
- "Tweak live now" (`force`) runs the same fix at once on every track, ignoring the 30 s and the 5 minutes, but
  never two fixes at the same time.

The scheduler only decides; copilot.py runs the fix. The clock is passed in, so it is tested without waiting.

Standard library only. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

HOLD_LOUD_S = 30.0
COOLDOWN_S = 300.0
NUDGE_COOLDOWN_S = 60.0    # the Autopilot's small steps: one per track a minute in a song
QUIET_AFTER_CHANGE_S = 20.0
FLICKER_S = 15.0           # a problem absent this long (while loud) starts the count again
REARM_EXTRA_DB = 1.5       # hysteresis: after a fix, the same problem needs this much over its bar
GIVE_UP_AFTER = 2          # fixes that didn't hold
NOTHING_AFTER = 2          # plans in a row that found nothing clearly better: the track then rests
REST_S = 600.0             # ... for this long (10 min): not listened for, not planned (a wasted listen costs 30 s of the band)
EQ_FULL_REST_S = 120.0     # a track that has something to fix but a full EQ: it rests 2 min and says so once ("Needs you")
# The bars scan_problems uses to report a problem at all (livefix.scan_problems), for the re-arm margin.
START_DB = {"tone": 3.0, "box": 5.0, "ess": 6.0, "mask": 2.0, "sat": 3.0}


@dataclass
class TrackObs:
    name: str
    loud: bool                                   # playing, and near its loud part
    problems: list[tuple[str, float]] = field(default_factory=list)


@dataclass
class Trigger:
    track: str
    name: str
    kinds: list[str]
    between: bool = False                        # the step may be the larger between-songs one


@dataclass
class _Track:
    name: str = ""
    held: dict[str, float] = field(default_factory=dict)      # kind -> loud seconds the problem has held
    absent: dict[str, float] = field(default_factory=dict)
    cooldown_until: float = -math.inf
    fixed: dict[str, int] = field(default_factory=dict)        # kind -> fixes made
    not_held: int = 0
    given_up: bool = False
    between_used: bool = False
    nothing: int = 0                                           # plans in a row that found nothing clearly better
    rest_until: float = -math.inf
    eq_full: bool = False                                      # its last plan had something to do but all 8 EQ bands are in use
    eq_full_said: bool = False


class FixScheduler:
    def __init__(self, hold_s: float = HOLD_LOUD_S, cooldown_s: float | None = None, quiet_s: float = QUIET_AFTER_CHANGE_S,
                 nudge: bool = False):
        self.nudge = nudge
        if cooldown_s is None:
            cooldown_s = NUDGE_COOLDOWN_S if nudge else COOLDOWN_S
        self.hold_s, self.cooldown_s, self.quiet_s = hold_s, cooldown_s, quiet_s
        self.between = False
        self.tracks: dict[str, _Track] = {}
        self.quiet_until = -math.inf
        self.busy = False
        self.enabled = True
        self.last = None
        self.messages: list[str] = []
        self.eq_full: dict[str, str] = {}          # track id -> name of the tracks whose EQ is full now (a "Needs you" that stays while true)

    # ------------------------------------------------------------ the world

    def material_changed(self, now: float) -> None:
        """A new song, the music stopping, preaching starting: counts start again, nothing for 20 s."""
        self.quiet_until = now + self.quiet_s
        for t in self.tracks.values():
            t.held.clear()
            t.absent.clear()

    def set_between(self, on: bool) -> None:
        """Between songs (music stopped, or just changed): each track may take one larger step, whatever the cooldown.
        When the song starts again the allowance is given back."""
        if self.between and not on:
            for t in self.tracks.values():
                t.between_used = False
        self.between = bool(on)

    def update(self, now: float, obs: dict[str, TrackObs]) -> None:
        dt = 0.0 if self.last is None else max(0.0, min(5.0, now - self.last))
        self.last = now
        for tid, o in obs.items():
            t = self.tracks.setdefault(tid, _Track(o.name))
            t.name = o.name
            if not o.loud:
                continue          # waiting: neither the count nor the reset moves in a quiet part
            sev = dict(o.problems)
            present = {k for k in sev if sev[k] >= START_DB.get(k, 0.0) + (REARM_EXTRA_DB if t.fixed.get(k) else 0.0)}
            for kind in present:
                t.held[kind] = t.held.get(kind, 0.0) + dt
                t.absent[kind] = 0.0
            for kind in list(t.held):
                if kind not in present:
                    t.absent[kind] = t.absent.get(kind, 0.0) + dt
                    if t.absent[kind] >= FLICKER_S:
                        t.held.pop(kind, None)
                        t.absent.pop(kind, None)

    # ------------------------------------------------------------ deciding

    def due(self, now: float) -> list[Trigger]:
        """The tracks whose problems held long enough, outside every pause. Empty while busy, off or quiet."""
        if not self.enabled or self.busy or now < self.quiet_until:
            return []
        out = []
        for tid, t in self.tracks.items():
            if t.given_up or now < t.rest_until:
                continue
            extra = self.nudge and self.between and not t.between_used
            if now < t.cooldown_until and not extra:
                continue
            kinds = [k for k, s in t.held.items() if s >= self.hold_s]
            if kinds:
                out.append(Trigger(tid, t.name, sorted(kinds), between=bool(self.nudge and self.between)))
        return out

    def force(self, now: float) -> list[Trigger] | None:
        """"Tweak live now": every known track, at once. None while a fix is running."""
        if self.busy:
            return None
        return [Trigger(tid, t.name, sorted(t.held)) for tid, t in self.tracks.items() if not t.given_up]

    def started(self, now: float, triggers: list[Trigger]) -> None:
        self.busy = True
        for tr in triggers:
            t = self.tracks.setdefault(tr.track, _Track(tr.name))
            t.cooldown_until = now + self.cooldown_s       # any attempt counts
            if self.nudge and self.between:
                t.between_used = True
            for kind in tr.kinds:
                if t.fixed.get(kind):
                    self._not_held(t, f"the {kind} problem came back after a fix")

    def finished(self, now: float, outcomes: dict[str, str], kinds: dict[str, list[str]] | None = None) -> None:
        """outcomes: track id -> "applied" | "none" | "rolled-back" (a track not listed was not touched)."""
        self.busy = False
        for tid, what in outcomes.items():
            t = self.tracks.get(tid)
            if not t:
                continue
            for k in list(t.held):
                t.held.pop(k, None)
            t.absent.clear()
            if what == "eq-full":
                # Something to fix, but nowhere to put it: not 10 minutes of silence. It rests 2 min and says it once.
                t.nothing = 0
                t.rest_until = now + EQ_FULL_REST_S
                t.eq_full = True
                self.eq_full[tid] = t.name
                if not t.eq_full_said:
                    t.eq_full_said = True
                    self.messages.append(f"Needs you: {t.name or 'a track'}: EQ is full")
                continue
            if t.eq_full:                          # a plan that is not "EQ full" any more clears the note
                t.eq_full = t.eq_full_said = False
                self.eq_full.pop(tid, None)
            if what == "none":
                t.nothing += 1
                if t.nothing >= NOTHING_AFTER:
                    t.rest_until = now + REST_S
                    t.nothing = 0
            else:
                t.nothing = 0
            if what == "applied":
                for kind in (kinds or {}).get(tid, ["tone"]):
                    t.fixed[kind] = t.fixed.get(kind, 0) + 1
            elif what == "rolled-back":
                self._not_held(t, "a fix was rolled back")

    def _not_held(self, t: _Track, why: str) -> None:
        t.not_held += 1
        if t.not_held >= GIVE_UP_AFTER and not t.given_up:
            t.given_up = True
            if self.nudge:
                self.messages.append(f"Needs you: {t.name or 'a track'} keeps drifting ({why})")
            else:
                self.messages.append(f"Copilot: stopped trying {t.name or 'a track'}: two fixes didn't hold ({why})")

    def take_messages(self) -> list[str]:
        out, self.messages = self.messages, []
        return out


class MaterialWatch:
    """Notices that the material changed (a new song, the music stopping or starting, preaching): the master's
    level stepping 10 dB or more, the band going silent or starting, or the BAND (the instruments, not the voices)
    changing for good.

    A phrase, a chorus coming in, a verse with the singers resting and a loop point are NOT a change. The rig
    (2026-11-27, Easter stems looping) showed why this matters: the old test compared the instant set of playing
    parts 12-18 s apart, and the voices come and go with every phrase, so it fired about every 13 s and the tone
    layer never ran. Now a part counts as "in the band" when it was playing for a good share of a whole window
    (10 s now against 15-35 s ago), and the voices are left out of that comparison."""

    SILENT_LUFS = -55.0
    SILENT_S = 3.0
    STEP_DB = 10.0
    SET_CHANGE = 0.6            # at least 60% of the band's parts must be new or gone
    PRESENT = 0.25              # a part is "in" when it played in at least this share of the window
    NOW_S = 10.0                # the window for now
    OLD_FROM_S, OLD_TO_S = 15.0, 35.0
    KEEP_S = 40.0

    def __init__(self):
        self.hist: list[tuple[float, float, frozenset, frozenset]] = []
        self.silent_since: float | None = None
        self.was_silent = True
        self.played = False

    @classmethod
    def _present(cls, samples: list) -> frozenset:
        counts: dict = {}
        for h in samples:
            for k in h[3]:
                counts[k] = counts.get(k, 0) + 1
        return frozenset(k for k, c in counts.items() if c / len(samples) >= cls.PRESENT)

    def update(self, now: float, level_lufs: float, playing, band=None) -> bool:
        """`playing` is every part playing now; `band` is the instruments among them (default: all of them)."""
        playing = frozenset(playing)
        band = playing if band is None else frozenset(band)
        self.hist = [h for h in self.hist if now - h[0] <= self.KEEP_S]
        silent = level_lufs < self.SILENT_LUFS
        changed = False
        if silent:
            if self.silent_since is None:
                self.silent_since = now
            if not self.was_silent and now - self.silent_since >= self.SILENT_S:
                self.was_silent = True
                changed = True
        else:
            self.silent_since = None
            if self.was_silent:
                self.was_silent = False
                changed = self.played
            self.played = True
            self.hist.append((now, level_lufs, playing, band))
            recent = [h for h in self.hist if now - h[0] <= 5.0]
            before = [h for h in self.hist if 10.0 <= now - h[0] <= 20.0]
            if recent and len(before) >= 4 and len(recent) >= 4:
                med = lambda xs: sorted(xs)[len(xs) // 2]  # noqa: E731
                if abs(med([h[1] for h in recent]) - med([h[1] for h in before])) >= self.STEP_DB:
                    changed = True
            now_s = [h for h in self.hist if now - h[0] <= self.NOW_S]
            old_s = [h for h in self.hist if self.OLD_FROM_S <= now - h[0] <= self.OLD_TO_S]
            # Both windows must be mostly filled, or a start-up gap would read as a new band.
            if len(now_s) >= 4 and len(old_s) >= 6 and now_s[0][0] - now <= -0.6 * self.NOW_S                     and now - old_s[0][0] >= 0.6 * self.OLD_TO_S:
                a, b = self._present(now_s), self._present(old_s)
                if len(a | b) >= 2 and len(a ^ b) / len(a | b) >= self.SET_CHANGE:
                    changed = True
        if changed:
            self.hist.clear()
        return changed
