"""A fake Sound Desk for the tests (no OBS): the requests the Auto Mix tools send, answered from a small model.

It holds tracks with a rack and a recording each, records them to WAV files when asked (CaptureTracks, with the
rack applied for the post tap), keeps runs and leases (BeginRun / Heartbeat / ApplyPlan / EndRun / Undo), and
applies a plan's items to its model so the tests can read the result. Everything is recorded in `calls`.

Test infrastructure only. Needs numpy. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import copy
import tempfile
import threading
from pathlib import Path

import numpy as np

import rackmodel as rm
import simulate as sim
from obsws import ObsError

RATE = 48000


class FakeClock:
    """A clock the tests move: sleep() advances it."""

    def __init__(self):
        self.t = 1000.0

    def sleep(self, s: float) -> None:
        self.t += max(0.0, s)

    def __call__(self) -> float:
        return self.t


def synth_voice(notes, secs_each: float = 4.0, resonance: float | None = None, res_db: float = -14.0, seed: int = 0,
                level: float = 0.3, harmonics: int = 12) -> np.ndarray:
    """A sung line: each note's harmonics with a slow swell, plus an optional fixed tone (a resonance)."""
    rng = np.random.default_rng(seed)
    out = []
    for f in notes:
        t = np.arange(int(secs_each * RATE)) / RATE
        y = sum(np.sin(2 * np.pi * f * k * t + rng.uniform(0, 6)) / k for k in range(1, harmonics + 1) if f * k < 7000)
        out.append(y * (0.7 + 0.3 * np.sin(2 * np.pi * 0.7 * t)))
    x = np.concatenate(out)
    x = x / np.abs(x).max() * level
    if resonance:
        t = np.arange(x.size) / RATE
        x = x + level * 10 ** (res_db / 20) * np.sin(2 * np.pi * resonance * t) * (np.abs(x) > 0.02 * level / 0.3)
    return x + rng.normal(0, 0.0005, x.size)


def eq_params(bands: list[tuple], output: float = 0.0) -> dict:
    """EQ Eight params from (type id, freq, gain, q) bands."""
    p = {"mode": 0.0, "scale": 100.0, "output": output}
    for n in range(1, 9):
        if n <= len(bands):
            t, f, g, q = bands[n - 1]
            p.update({f"a{n}_type": float(t), f"a{n}_freq": float(f), f"a{n}_gain": float(g), f"a{n}_q": float(q), f"a{n}_on": 1.0})
        else:
            p.update({f"a{n}_type": 3.0, f"a{n}_freq": 1000.0, f"a{n}_gain": 0.0, f"a{n}_q": 1.0, f"a{n}_on": 0.0})
    return p


def compressor(threshold: float = -20.0, ratio: float = 3.0, output: float = 0.0, makeup: float = 0.0) -> dict:
    return {"model": 0.0, "threshold": threshold, "ratio": ratio, "attack": 10.0, "release": 120.0, "knee": 6.0,
            "makeup": makeup, "output": output, "dry_wet": 100.0, "lookahead": 0.0, "character": 0.0}


BLOCK_S = 1024 / 48000.0          # the desk's audio block (21.3 ms)


def engine_fade_seconds(delta_db: float) -> float:
    """The engine's human fade (rule O8), written here on its own so the tests check the runner against the
    desk's table and not against the runner's copy: 1 s to 2 dB, 2 s at 4 dB, 3 s at 8 dB, 0.25 s a dB past that."""
    d = abs(delta_db)
    if d <= 2.0:
        return 1.0
    if d <= 4.0:
        return 1.0 + 0.5 * (d - 2.0)
    return 2.0 + 0.25 * (d - 4.0)


def engine_fade_cap(delta_db: float) -> float:
    """The longest `fade_s` the engine accepts for a move of this size (D4): 2 s up to 4 dB, 3 s up to 8 dB, then
    0.25 s a dB. (It is accepted inside [1 s, this].)"""
    return max(2.0, engine_fade_seconds(delta_db))


def _finite(x) -> bool:
    return isinstance(x, (int, float)) and not isinstance(x, bool) and np.isfinite(x)


class _TrackBot:
    """One track's state in the modelled Copilot engine."""

    def __init__(self):
        self.auto = 0.0
        self.vel = 0.0
        self.fade: dict | None = None
        self.start = 0.0                    # the automatic gain when the profile was entered: the range's centre
        self.base = 0.0                     # the track's fader when the Copilot started: the engine aims with it (D3)
        self.base_set = False
        self.touched = 0
        self.hold_until = -1.0
        self.slow_pow: float | None = None
        self.slow: float | None = None
        self.win: list[float] = []          # the last 400 ms of block powers (the momentary level, D2c)
        self.mom: float | None = None       # the track's momentary level (400 ms) now
        self.loud: dict[int, float] = {}    # its loudest momentary level per second of PLAYING time (60 s kept, D2c)
        self.play_s = 0.0                   # seconds it has been playing (the loud table's clock; held while silent)
        self.loud_ref: float | None = None  # the track's own recent loud level: the surge test's yardstick
        self.cool = 0.0                     # after a possible surge: nothing joins the loud table until this runs out
        self.pend: list = []                # (momentary level, power) pairs waiting SURGE_LAG_S to join the loud table
        self.over_s = 0.0                   # how long the surge test has held without a break (150 ms before a catch)
        self.last_catch = -1e9              # when it was last caught (once per 20 s unless 12 dB over)
        self.lvl: float | None = None
        self.playing = False
        self.range_hit = False
        self.alone_t = 0.0                  # how long it has been the only voice
        self.quiet_s = 0.0                  # how long no voice has played (the hangover, E7)
        self.alone = False
        self.candidate = False              # the only voice, but not for alone_s yet: no riding
        self.surge = False
        self.surge_new = False
        self.assist_place: float | None = None   # assist: its level against the lead when assist started (D2b)
        self.surge_age = 0.0
        self.surge_quiet = 0.0
        self.surge_from = 0.0
        self.boost: tuple[float, float, float] | None = None   # (from, to, dB): a test's shout on top of the input
        self.asked: float | None = None     # fade_s of the order that carries it: one-shot (D4)
        self.fader = 0.0                    # the fader as the engine read it this block
        self.warm_s = 0.0                   # seconds it has played since the profile began (warm at WARM_S)
        self.peaks: list[float] = []        # its per-block sample peaks (dB, after its rack, BEFORE its gain and fader), the last PEAK_WINDOW_S
        self.peak_avg = -120.0              # their mean + fader + gain while it plays: the strip's peak-meter average
        self.gap_s = 0.0                    # how long it has been silent (the peak ring is kept through gaps under 3 s)
        self.too_loud = False               # the too-loud rule (L10) is holding it down now
        self.normal_db = 0.0                # the gain the normal rules last aimed at (before the too-loud cap)
        self.loud_range = False             # the too-loud target is outside the range
        self.loud_goal: float | None = None
        self.fader0 = 0.0                   # its fader when the profile began (the rule's "intended" is measured from it)
        self.touched0 = 0
        self.ref_level: float | None = None  # assist: the set-level reference R (dB, slow level + fader: NO gain), taken when warm


class FakeEngine:
    """The desk's Copilot engine as the contract and fix list 2 (D1-D7) describe it (a model, not the C++):

    - profiles engineer / assist; the phase's dead band and slow average; the range around the start;
    - the fader base (D3): the engine aims with the fader taken when the Copilot started, so a hand move after it is the
      operator's offset on top and stays; `rebase` (one-shot per track) takes the fader as the new base;
    - the lead as the reference with its fader (D1): lead off (fader 10 dB under its base, or at the bottom) = hold;
    - the surge guard (D2c) in both profiles: a SUSTAINED jump of the 400 ms momentary level above the track's OWN recent
      loud level (its highest momentary level in the last 60 s of playing, held while it is silent) by more than 6 dB,
      and, with a lead heard, more than 6 dB over its place against the lead (the lead's momentary level before its
      fader); the test must hold 150 ms; one catch per 20 s unless 12 dB over. A lowered place is only ever a human
      fade; the shout stays out of the slow average; held 2 s after it, then the human fade;
    - `fade_s` one-shot inside [1 s, cap] that bypasses the dead band (D4); frozen holds the place riding only (D7);
    - a voice alone: no riding down while it is a candidate, a 4 s hangover over phrase gaps (E7);
    - non-finite input is skipped, a non-finite place is ignored (E9);
    - hands off (AUX, presentation): never a gain, a range or a catch, gain held at 0 (O10);
    - warm (D9: 30 s of playing since the profile began): until then no place riding and no set-level hold, only safety
      (the surge guard, hands off, the too-loud rule and a lone speaker: D10, a lone voice is safety, not riding);
    - the set-level hold (assist, O11, D8): a managed, not lead, not hands-off track stays within 2 dB of its reference
      level R = its slow level plus its fader, WITHOUT the automatic gain (so a too-loud cut that is on when R is taken
      never becomes the set level). R is taken when the track is warm and listening, again when its fader is touched,
      on `rebase` and when the phase becomes "between" (a new song starts a new set level). The output (natural level
      plus the gain it has) is held inside +-2 dB of R and brought back to within 1 dB, with the human fade;
    - too loud by mistake (L10): a track that is not a voice, not the lead and not hands off, whose peak-meter average
      (the mean of its per-block peaks over 3 s of playing, with the gain and the fader as they are NOW) is over -6 dBFS
      is eased to the gain that puts the average at -6.5 inside its range, and let go when the average the normal rules
      would give (the gain they last aimed at, not the eased one) is under -7; a fader the operator raised since the
      profile began is intended and left alone (D11: the operator's hand only: a preset, a recall, a Build or an
      ApplyPlan never counts as a touch);
    Stepped in audio blocks by FakeDesk.advance(). Everything it does is traced."""

    HANGOVER_S = 4.0
    SURGE_DB = 6.0
    SURGE_HOLD_S = 2.0
    SURGE_MOM_S = 0.4              # the momentary window
    SURGE_CONFIRM_S = 0.15         # the test must hold this long before the catch
    SURGE_AGAIN_S = 20.0           # a track is caught at most once in this time ...
    SURGE_BIG_DB = 12.0            # ... unless it is this far over
    SURGE_LAG_S = 0.8              # a level joins the loud reference after this long without a surge test running
    SURGE_REF_S = 60.0             # how much of its playing the loud reference remembers
    SURGE_FREEZE_S = 8.0
    LEAD_OFF_BELOW_BASE_DB = 10.0
    OFF_DB = -60.0
    WARM_S = 30.0                  # D9: a track is warm after it has played this long since the profile began (the balance average's time constant)
    PEAK_WINDOW_S = 3.0            # the peak-meter average's window
    LOUD_DB = -6.0                 # L10: an instrument over this on the peak meter is a mistake ...
    LOUD_BACK_DB = -7.0            # ... it comes back by the normal rules under this
    LOUD_EXTRA_DB = 0.5            # eased to (-6.0 - 0.5): the average the rule aims at
    HOLD_DB = 2.0                  # O11: assist keeps a track within this of its reference ...
    HOLD_BACK_DB = 1.0             # ... and brings it back to within this

    def __init__(self, desk):
        self.desk = desk
        self.on = False
        self.profile = "engineer"
        self.profile_set = False
        self.phase = "song"
        self.alone_s = 2.0
        self.rules: dict[int, dict] = {}
        self.bots: dict[int, _TrackBot] = {}
        self.t = 0.0
        self.ref: float | None = None
        self.lead_off = False
        self.lead_pre: float | None = None     # the lead(s) BEFORE their fader: a fast level, held by the slow one (D2b)
        self.lead_mom: float | None = None     # the lead(s) BEFORE their fader, 400 ms momentary, now (D2c)
        self.trace: dict[int, list[float]] = {}
        self.fades: list[dict] = []           # every fade started: track, t0, T, x0, x1, v0, bent, asked (fade_s), catch
        self.surges: list[dict] = []
        self.requests: list[dict] = []        # the SetCopilot requests, with the time they arrived
        self.pending_fade: dict[int, float | None] = {}

    def bot(self, i: int) -> _TrackBot:
        return self.bots.setdefault(i, _TrackBot())

    # ---- requests
    def set(self, data: dict) -> None:
        self.requests.append({"t": self.t, **data})
        if "on" in data:
            was = self.on
            self.on = bool(data["on"])
            if not self.on or not was:
                for b in self.bots.values():
                    b.base_set = False                # each start takes the faders again
                    self._profile_began(b)
        if "alone_s" in data and _finite(data["alone_s"]):
            self.alone_s = float(data["alone_s"])
        if "phase" in data:
            was_phase = self.phase
            self.phase = data["phase"] if data["phase"] in ("song", "between") else "song"
            if self.phase == "between" and was_phase != "between":
                for b in self.bots.values():
                    b.ref_level = None                    # D8: a new song starts a new set level
        prof = data.get("profile")
        if prof is None and not self.profile_set and "tracks" in data:
            prof = "engineer"                     # an old caller: the engineer, as before
        if prof is not None:
            prof = prof if prof in ("engineer", "assist") else "engineer"
            if prof != self.profile or not self.profile_set:
                for i in range(len(self.desk.tracks)):
                    self.bot(i).start = self.bot(i).auto     # the range is centred where the profile was entered
                    self.bot(i).assist_place = None
                    self._profile_began(self.bot(i))
            self.profile, self.profile_set = prof, True
        for r in data.get("tracks") or []:
            r = dict(r)
            i = int(r["index"])
            asked = r.pop("fade_s", None)
            self.bot(i).asked = float(asked) if _finite(asked) and asked > 0 else None   # for this order only (D4)
            if r.pop("rebase", False) and i < len(self.desk.tracks):
                self.bot(i).base = self.desk.tracks[i]["volume"]       # D3: the fader now is the base
                self.bot(i).base_set = True
                self.bot(i).ref_level = None                            # O11, D8: the set level is taken again
            if "place" in r and not _finite(r["place"]):
                r.pop("place")                                          # E9: a non-finite place is ignored
            if r.get("hands_off"):
                r["managed"], r["lead"] = False, False                  # O10: never a gain, a range or a catch
            self.rules[i] = {**self.rules.get(i, {}), **r}

    def _profile_began(self, b: "_TrackBot") -> None:
        """The profile (re)starts: warm-up, the peak window, the intended-loud yardstick and the set level begin again."""
        b.warm_s, b.peaks, b.peak_avg = 0.0, [], -120.0
        b.too_loud, b.loud_goal, b.ref_level = False, None, None
        b.touched0 = b.touched
        b.gap_s, b.normal_db, b.loud_range = 0.0, 0.0, False
        b.fader0 = self.desk.tracks[self.bots_index(b)]["volume"] if self.bots_index(b) is not None else 0.0

    def bots_index(self, b: "_TrackBot") -> int | None:
        for i, x in self.bots.items():
            if x is b and i < len(self.desk.tracks):
                return i
        return None

    def touch(self, i: int) -> None:
        b = self.bot(i)
        b.touched += 1
        b.ref_level = None                     # D8: what the operator leaves is the new set level
        b.hold_until = self.t + 2.0
        b.fade = None                          # steps aside: the gain stays where it is
        b.vel = 0.0

    def inject_surge(self, name: str, db: float = 12.0, secs: float = 3.0) -> None:
        """A shout on this track: `db` louder at its input for `secs` from now."""
        i = next(k for k, t in enumerate(self.desk.tracks) if t["name"] == name)
        self.bot(i).boost = (self.t, self.t + secs, db)

    # ---- one audio block
    def step(self, dt: float = BLOCK_S) -> None:
        d = self.desk
        t = self.t
        n = len(d.tracks)
        slow_s = 30.0 if self.phase == "song" else 10.0
        order = sorted(range(n), key=lambda k: not self.rules.get(k, {}).get("lead"))     # the lead is measured first
        lead_fast: list[float] = []
        lead_moms: list[float] = []
        self.lead_mom = None
        for i in order:
            b = self.bot(i)
            b.fader = d.tracks[i]["volume"]
            if self.on and not b.base_set:
                b.base, b.base_set = b.fader, True
            lvl = d.level_of(d.tracks[i]["name"], t)
            if lvl is not None and b.boost and b.boost[0] <= t < b.boost[1]:
                lvl += b.boost[2]
            if lvl is not None and not _finite(lvl):
                continue                                          # E9: a bad block is skipped, never latched
            b.playing = lvl is not None and lvl > -50.0
            b.lvl = lvl if b.playing else None
            if self.on and b.playing:
                b.warm_s += dt
            if b.playing:
                # The per-block sample peak after the track's rack (before its gain and fader), 3 s of it; the meter's
                # average adds the gain and the fader as they are now (the engine does the same).
                b.gap_s = 0.0
                b.peaks.append(lvl + d.crest_of(d.tracks[i]["name"]))
                del b.peaks[:-max(1, int(round(self.PEAK_WINDOW_S / dt)))]
                b.peak_avg = self._peak_u(i) + b.auto
            else:
                b.gap_s += dt
                b.peak_avg = -120.0
                if b.gap_s >= self.PEAK_WINDOW_S:
                    b.peaks.clear()                           # E5: a silent track is never too loud; its old peaks do not wait
                    b.too_loud, b.loud_goal = False, None
            if self.rules.get(i, {}).get("lead") and b.playing:
                lead_fast.append(lvl)
                lp = [x for x in lead_fast]
                lp_slow = [self.bot(k).slow for k in range(n) if self.rules.get(k, {}).get("lead") and self.bot(k).slow is not None]
                self.lead_pre = float(10 * np.log10(sum(10 ** (x / 10) for x in lp))) if lp else self.lead_pre
                if lp_slow:
                    self.lead_pre = max(self.lead_pre, float(10 * np.log10(sum(10 ** (x / 10) for x in lp_slow))))
            if b.playing:
                pw = 10 ** (lvl / 10)
                b.win.append(pw)
                keep = max(1, int(round(self.SURGE_MOM_S / dt)))
                del b.win[:-keep]
                b.mom = float(10 * np.log10(sum(b.win) / len(b.win)))
                b.play_s += dt
                r_ = self.rules.get(i, {})
                if r_.get("lead"):
                    lead_moms.append(10 ** (b.mom / 10))
                    self.lead_mom = float(10 * np.log10(sum(lead_moms)))
                ex = self._excess(i, b.mom)
                # It must still be loud NOW, not only in the 400 ms window: the window of a 60 ms drum hit stays high
                # for 400 ms, but the hit itself is gone after 3 blocks, which breaks the 150 ms hold.
                ex = min(ex, self._excess(i, lvl))
                if b.loud_ref is not None and r_.get("managed") and not r_.get("lead") and not r_.get("hands_off") and ex > 0.05:
                    b.over_s += dt
                    if not b.surge and b.over_s >= self.SURGE_CONFIRM_S - 1e-9 and (
                            t - b.last_catch >= self.SURGE_AGAIN_S or ex + self.SURGE_DB >= self.SURGE_BIG_DB):
                        b.surge_age, b.surge_new = 0.0, True
                        b.surge = True
                        b.last_catch = t
                    if b.surge:
                        b.surge_quiet = 0.0
                else:
                    b.over_s = 0.0
                if b.surge or b.over_s > 0.0:
                    b.pend.clear()                                # a possible surge (and the ramp into it) never counts
                    b.cool = self.SURGE_MOM_S + 0.1               # nor does the tail of it, while the window empties
                elif b.cool > 0.0:
                    b.cool -= dt
                    b.pend.clear()
                else:
                    # The loud reference: the highest momentary level per second of playing, the last 60 s of it. A
                    # level counts only after SURGE_LAG_S of staying clean, so the ramp of a jump cannot excuse it.
                    b.pend.append((b.mom, pw))
                    if len(b.pend) > int(round(self.SURGE_LAG_S / dt)):
                        v, pw0 = b.pend.pop(0)
                        # W4: the shout stays out of the slow average too (it joins with the same delay).
                        a = min(1.0, dt / slow_s)
                        b.slow_pow = pw0 if b.slow_pow is None else (1 - a) * b.slow_pow + a * pw0
                        b.slow = float(10 * np.log10(b.slow_pow))
                        sec = int(b.play_s)
                        b.loud[sec] = max(b.loud.get(sec, -200.0), v)
                        for k in [k for k in b.loud if k < sec - self.SURGE_REF_S]:
                            del b.loud[k]
                        b.loud_ref = max(b.loud.values())
            else:
                b.win.clear()
                b.mom = None
                b.over_s = 0.0
        lp = [(self.bot(i).lvl if self.bot(i).playing else self.bot(i).slow) for i in range(n)
              if self.rules.get(i, {}).get("lead") and self.bot(i).slow is not None]
        lp_slow = [self.bot(i).slow for i in range(n) if self.rules.get(i, {}).get("lead") and self.bot(i).slow is not None]
        if lp:
            fast = float(10 * np.log10(sum(10 ** (x / 10) for x in lp)))
            slow = float(10 * np.log10(sum(10 ** (x / 10) for x in lp_slow)))
            self.lead_pre = max(fast, slow)
        # The lead as the reference, through its fader (D1): a lead 10 dB under its base, or at the bottom, is off.
        heard, off = [], 0
        for i in range(n):
            if not self.rules.get(i, {}).get("lead") or self.bot(i).slow is None:
                continue
            b = self.bot(i)
            if b.fader <= self.OFF_DB or (b.base_set and b.fader - b.base <= -self.LEAD_OFF_BELOW_BASE_DB):
                off += 1
                continue
            heard.append(b.slow + b.fader)
        self.lead_off = bool(off) and not heard
        if heard:
            self.ref = float(10 * np.log10(sum(10 ** (h / 10) for h in heard)))
        elif self.lead_off:
            self.ref = None                                        # nothing follows, every gain holds
        # A voice alone (the lead never is): the only voice for alone_s; it stays alone over phrase gaps (E7).
        vocal_on = [i for i in range(n) if self.bot(i).playing and self.rules.get(i, {}).get("vocal")]
        for i in range(n):
            b, r = self.bot(i), self.rules.get(i, {})
            if r.get("lead"):
                b.alone, b.candidate, b.alone_t, b.quiet_s = False, False, 0.0, 0.0
                continue
            others = [k for k in vocal_on if k != i]
            if b.playing and r.get("vocal") and not others:
                b.alone_t += dt
                b.quiet_s = 0.0
            elif others:
                b.alone_t, b.quiet_s, b.alone = 0.0, 0.0, False
            else:
                b.quiet_s += dt
                if b.quiet_s >= self.HANGOVER_S:
                    b.alone_t, b.alone = 0.0, False
            if b.alone_t >= self.alone_s:
                b.alone = True
            b.candidate = b.alone_t > 0.0 and not b.alone and bool(r.get("vocal"))
        for i in range(n):
            if self.on:
                self._update_loud(i)
                self._ride(i, dt)
            elif self.bot(i).fade:
                self._advance(i, dt)
            self.trace.setdefault(i, []).append(self.bot(i).auto)
        self.t += dt

    def _excess(self, i: int, lvl: float) -> float:
        """How far over the surge limit a level is (D2b): over its own last 10 s by more than 6 dB AND, with a lead heard,
        over its place against the lead (the lead before its fader, so the lead's fader never causes a catch) by more than
        6 dB. Assist: the place is its level against the lead when assist started. The smaller of the two counts."""
        b, r = self.bot(i), self.rules.get(i, {})
        ex = lvl - (b.loud_ref if b.loud_ref is not None else lvl) - self.SURGE_DB
        if self.lead_mom is not None and b.slow is not None:
            if self.profile == "assist":
                if b.assist_place is None:
                    b.assist_place = b.slow + b.base + b.auto - (self.lead_pre if self.lead_pre is not None else self.lead_mom)
                place = b.assist_place
            else:
                place = 0.0 if b.alone else float(r.get("place", 0.0))
            ex = min(ex, lvl + b.base - (self.lead_mom + place) - self.SURGE_DB)
        return ex

    def _warm(self, i: int) -> bool:
        return self.bot(i).warm_s >= self.WARM_S

    def _intended(self, i: int) -> bool:
        """The operator raised this track's fader since the profile began (its counter changed AND it is higher now)."""
        b = self.bot(i)
        return b.touched > b.touched0 and self.desk.tracks[i]["volume"] > b.fader0 + 0.05

    def _peak_u(self, i: int) -> float:
        """The peak-meter average with the gain at 0: the mean of the per-block peaks plus the fader as it is now."""
        b = self.bot(i)
        return (sum(b.peaks) / len(b.peaks) if b.peaks else -120.0) + self.desk.tracks[i]["volume"]

    def _range_of(self, i: int) -> tuple[float, float]:
        """The gain range around where the profile was entered: vocal +-10, others +-4, inside [-24, +12]."""
        b = self.bot(i)
        span = 10.0 if self.rules.get(i, {}).get("vocal") else 4.0
        return max(b.start - span, -24.0), min(b.start + span, 12.0)

    def _update_loud(self, i: int) -> None:
        """L10: the too-loud rule, on the peak-meter average. Only a managed instrument (not a voice, not the lead, not
        hands off) that is not intended. It engages when the average (3 s of playing, the gain as it is now) is over
        -6, aims at the gain that puts the average at -6.5 inside the range, and lets go when the average the normal
        rules would give (u + the gain they last aimed at) is under -7."""
        b, r = self.bot(i), self.rules.get(i, {})
        eligible = bool(r.get("managed")) and not r.get("vocal") and not r.get("lead") and not r.get("hands_off")
        if not eligible or self._intended(i) or not b.peaks:
            b.too_loud, b.loud_goal = False, None
            return
        u = self._peak_u(i)
        if not b.too_loud:
            if b.playing and len(b.peaks) >= int(round(self.PEAK_WINDOW_S / BLOCK_S)) and u + b.auto > self.LOUD_DB:
                b.too_loud = True
                b.normal_db = b.fade["x1"] if b.fade else b.auto
        elif u + b.normal_db < self.LOUD_BACK_DB:
            b.too_loud, b.loud_goal = False, None
        if b.too_loud:
            raw = self.LOUD_DB - self.LOUD_EXTRA_DB - u
            lo, hi = self._range_of(i)
            b.loud_goal = max(lo, min(max(lo, hi), raw))
            b.loud_range = raw < lo - 0.05
        else:
            b.loud_range = False

    def _goal(self, i: int) -> tuple[float | None, bool]:
        """Where this track's gain should be going: (dB or None to hold, whether it is the riding of a place)."""
        d, b, r = self.desk, self.bot(i), self.rules.get(i)
        if r is None:
            return None, False
        if r.get("hands_off"):
            return 0.0, False                                    # O10: held at 0
        goal, riding = self._normal_goal(i, d, b, r)
        if goal is not None:
            b.normal_db = goal                                   # what the normal rules aim at (the too-loud release looks at it)
        if b.too_loud and b.loud_goal is not None:               # L10: a safety act, warm or not
            cur = goal if goal is not None else b.auto
            return min(cur, b.loud_goal), False
        return goal, riding

    def _normal_goal(self, i: int, d, b, r) -> tuple[float | None, bool]:
        rng = 10.0 if r.get("vocal") else 4.0
        if self.profile == "assist":
            if b.alone and r.get("managed") and self.ref is not None and b.slow is not None:
                g = max(0.0, min(12.0, self.ref - b.slow - b.base))
                return (g if g >= 1.5 else 0.0), False
            if r.get("managed") and not r.get("lead") and self._warm(i) and b.slow is not None:
                # The set-level hold (O11, D8), as the engine does it. R excludes the gain: a too-loud cut that is on when R is
                # taken never becomes the set level. While the too-loud rule holds the track down, the hold goes by the gain
                # the normal rules last aimed at (the cut is not its gain), so the release sees what the track would be.
                g_end = b.normal_db if b.too_loud else (b.fade["x1"] if b.fade else b.auto)
                u0 = b.slow + d.tracks[i]["volume"]                 # the level with the gain at 0
                listening = b.playing and b.lvl is not None and b.lvl >= b.slow - 10.0
                if b.ref_level is None and listening:
                    b.ref_level = u0
                if b.ref_level is not None:
                    aw = g_end                                      # held: not playing, or inside the band
                    if listening:
                        d_end, e0 = u0 + g_end - b.ref_level, u0 - b.ref_level
                        if abs(d_end) > self.HOLD_DB:
                            back = b.ref_level + (self.HOLD_BACK_DB if d_end > 0 else -self.HOLD_BACK_DB) - u0
                            lo, hi = self._range_of(i)
                            aw = max(min(lo, 0.0), min(max(hi, 0.0), back))
                        elif g_end != 0.0 and abs(e0) <= self.HOLD_BACK_DB:
                            aw = 0.0                                # back near its level: the gain is given back
                    return aw, False
            return 0.0, False
        if not r.get("managed") or r.get("lead") or not b.playing or b.slow is None or self.ref is None:
            return None, False
        if not self._warm(i) and not b.alone:
            return None, False                       # no place riding before the track is warm (a lone speaker is lifted at once)
        if b.candidate:
            return None, False                       # E7: a lone voice that is not yet "alone": no riding down
        if d.frozen and not b.alone:
            return None, False                       # D7: a tone step listening holds the place riding only
        g = self.ref + (0.0 if b.alone else float(r.get("place", 0.0))) - b.slow - b.base   # D3: with the base
        c = max(b.start - rng, min(b.start + rng, g))
        start_db = 1.5 if self.phase == "song" else 1.0
        b.range_hit = abs(g - c) > start_db
        return c, True

    def _ride(self, i: int, dt: float) -> None:
        b, r = self.bot(i), self.rules.get(i, {})
        t = self.t
        if not b.playing:
            b.range_hit = False
        if b.surge:
            b.surge_age += dt
            excess = self._excess(i, b.mom) if (b.playing and b.loud_ref is not None and b.mom is not None) else -99.0
            if b.surge_new:
                b.surge_new, b.surge_from = False, b.auto
                self.surges.append({"track": i, "t0": t, "from": b.auto})
            if excess > 0.05:
                # The one fast move: pulled to the gain that puts the shout on its limit (only ever deeper), in 0.2 s.
                to = max(-24.0, b.surge_from - excess)
                if to < (b.fade["x1"] if b.fade else b.auto) - 0.3:
                    self._start_fade(i, to, b.fade is not None, None, catch=True)
            if not b.playing or excess < -1.5:
                b.surge_quiet += dt
            else:
                b.surge_quiet = 0.0
            if b.surge_quiet >= self.SURGE_HOLD_S:
                b.surge = False                                  # 2 s after the shout: let go with the human fade
            else:
                # Held while the shout lasts; only the engineer's lower place is still followed (as a human fade).
                if self.profile == "engineer" and not (b.fade and b.fade.get("catch")) and t >= b.hold_until:
                    goal, _ = self._goal(i)
                    ref_pos = b.fade["x1"] if b.fade else b.auto
                    if goal is not None and goal < ref_pos - (1.5 if self.phase == "song" else 1.0):
                        self._start_fade(i, goal, b.fade is not None, None)
                if b.fade:
                    self._advance(i, dt)
                return
        if t < b.hold_until:
            return
        goal, riding = self._goal(i)
        if goal is not None:
            asked = b.asked
            dead = (1.5 if self.phase == "song" else 1.0) if riding else 0.05
            ref_pos = b.fade["x1"] if b.fade else b.auto
            if asked:
                need = abs(goal - ref_pos) > 0.01            # D4: an order that carries fade_s is carried out in the dead band too
            else:
                need = abs(goal - ref_pos) > dead
            if need:
                self._start_fade(i, goal, b.fade is not None, asked)
            b.asked = None                                   # one-shot (B8): used for the order that carries it, then cleared
        if b.fade:
            self._advance(i, dt)

    def _start_fade(self, i: int, goal: float, bent: bool, asked: float | None = None, catch: bool = False) -> None:
        b = self.bot(i)
        if catch:
            T = 0.2
        else:
            T = engine_fade_seconds(goal - b.auto)       # the table's time for that size
            if asked:
                T = min(max(1.0, float(asked)), engine_fade_cap(goal - b.auto))   # D4: fade_s inside [1 s, cap]
        b.fade = {"t0": self.t, "T": T, "x0": b.auto, "v0": b.vel, "x1": goal, "catch": catch}
        self.fades.append({"track": i, "t0": self.t, "T": T, "x0": b.auto, "x1": goal, "v0": b.vel, "bent": bent,
                           "asked": asked, "t1": None, "catch": catch})

    def _advance(self, i: int, dt: float) -> None:
        b = self.bot(i)
        f = b.fade
        u = self.t + dt - f["t0"]
        if u >= f["T"]:
            b.auto, b.vel, b.fade = f["x1"], 0.0, None
            for e in reversed(self.fades):
                if e["track"] == i and e["t1"] is None and e["t0"] == f["t0"]:
                    e["t1"] = self.t + dt
                    break
            return
        tau = u / f["T"]
        h00, h10, h01 = 2 * tau ** 3 - 3 * tau ** 2 + 1, tau ** 3 - 2 * tau ** 2 + tau, -2 * tau ** 3 + 3 * tau ** 2
        b.auto = h00 * f["x0"] + h10 * f["T"] * f["v0"] + h01 * f["x1"]
        b.vel = ((6 * tau ** 2 - 6 * tau) * f["x0"] + (3 * tau ** 2 - 4 * tau + 1) * f["T"] * f["v0"]
                 + (-6 * tau ** 2 + 6 * tau) * f["x1"]) / f["T"]

    # ---- the report
    def report(self) -> dict:
        tracks = []
        for i, st in enumerate(self.desk.tracks):
            b, r = self.bot(i), self.rules.get(i, {})
            fl = max(0.0, b.fade["t0"] + b.fade["T"] - self.t) if b.fade else 0.0
            slow = b.slow if b.slow is not None else -120.0
            tracks.append({"index": i, "name": st["name"], "managed": bool(r.get("managed")), "lead": bool(r.get("lead")),
                           "place": float(r.get("place", 0.0)), "auto_db": b.auto, "level": slow,
                           "playing": b.playing, "target_db": b.fade["x1"] if b.fade else b.auto, "fading": b.fade is not None,
                           "fade_left_s": fl, "slow_db": slow, "touched": b.touched, "fader_db": st["volume"],
                           "range_hit": b.range_hit or (b.too_loud and b.loud_range), "surge": b.surge, "alone": b.alone,
                           "warm": self._warm(i), "peak_avg_db": b.peak_avg if b.playing else -120.0, "too_loud": b.too_loud,
                           "loud_intended": bool(not r.get("vocal") and self._intended(i)),
                           "hands_off": bool(r.get("hands_off")),
                           "ref_db": (b.ref_level if self.profile == "assist" and b.ref_level is not None else None)})
        return {"ok": True, "on": self.on, "frozen": self.desk.frozen, "profile": self.profile, "phase": self.phase,
                "lead_off": self.lead_off, "structure_rev": self.desk.structure_rev, "tracks": tracks}


class FakeDesk:
    def __init__(self, tracks: dict[str, dict], live: bool = True, rate: int = RATE, poll_s: float = 5.0,
                 returns: list[dict] | None = None):
        self.lock = threading.RLock()
        self.rate = rate
        self.live = live
        self.poll_s = poll_s
        self.tracks = []
        for i, (name, t) in enumerate(tracks.items()):
            self.tracks.append({"id": t.get("id", f"t{i}"), "name": name, "role": t.get("role", ""), "volume": t.get("volume", 0.0),
                                "pan": t.get("pan", 0.0), "singer": t.get("singer", ""), "sends": t.get("sends", []),
                                "devices": copy.deepcopy(t.get("devices", [])), "audio": t.get("audio")})
        self.returns = returns or []
        self.outs = [{"id": "master", "name": "Master", "devices": []}]
        self.calls: list[tuple[str, dict]] = []
        self.token = 0
        self.run: dict | None = None
        self.journal: list[list[tuple]] = []
        self.revoke_next = False
        self.capture: dict = {"state": "idle"}
        self.copilot_on = False
        self.frozen = False
        self.peak_after_apply: float | None = None   # a post-peak the analysis reports once a plan is applied
        self.applied = False
        self.meter: dict[tuple[str, int], float] = {}  # (track name, device) -> distortion_db
        self.out_signal = None                        # what the outs record (a test tone with glitches), for glitch tests
        self.fail_apply: str | None = None
        # The new protocol (live-safe plan): who wrote what, and what the desk says about it.
        self.require_confirm = False                  # BeginRun of a build while live needs the owner's yes
        self.confirmed = False
        self.operator_writes: list[tuple[str, dict]] = []   # untokened writes without origin: "the operator"
        self.copilot_writes: list[tuple[str, dict]] = []    # writes marked origin:"copilot"
        self.token_writes: list[tuple[str, dict]] = []      # tokened writes
        self.pending_on_end = 0                       # EndRun's {pending: N}: staged items still landing
        self.hb_errors: list[Exception] = []          # raised by the next heartbeats, one each
        self.revoked_by_operator = False
        self.ending: int | None = None                # a token whose EndRun left pending items
        self.engine = FakeEngine(self)                # the modelled Copilot engine (SetCopilot / GetCopilot)
        self.signal: dict = {}                        # track name -> LUFS, or f(t) -> LUFS / None (silent): a played service
        self.crest: dict[str, float] = {}             # track name -> peak over level (dB); CREST_DB when not named
        self.structure_rev = 1                        # Console::structureRevision: bumped by a track or role change
        self.moves: list[dict] = []                   # every ApplyPlan item as it landed: what, strip, old, new, ramp, start
        self.fail_structure_after: int | None = None  # a tokened structure write raises once this many have worked
        self.structure_writes = 0
        self.with_spectra = False                     # the analysis carries a flat long spectrum for the tracks that play

    # ------------------------------------------------------------ helpers

    CREST_DB = 8.0

    def crest_of(self, name: str) -> float:
        return float(self.crest.get(name, self.CREST_DB))

    def bump_structure(self) -> None:
        self.structure_rev += 1

    def track(self, name: str) -> dict:
        return next(t for t in self.tracks if t["name"] == name)

    def desk_json(self) -> dict:
        tracks = []
        for t in self.tracks:
            devs = []
            for i, d in enumerate(t["devices"]):
                d2 = {"type": d["type"], "on": d.get("on", True), "params": dict(d.get("params", {}))}
                if (t["name"], i) in self.meter:
                    d2["distortion_db"] = self.meter[(t["name"], i)]
                devs.append(d2)
            tracks.append({"id": t["id"], "name": t["name"], "role": t["role"], "volume": t["volume"], "pan": t["pan"],
                           "singer": t["singer"], "sends": list(t["sends"]), "devices": devs, "muted": bool(t.get("muted", False))})
        return {"tracks": tracks, "returns": copy.deepcopy(self.returns), "outs": copy.deepcopy(self.outs), "live": self.live,
                "structureRevision": self.structure_rev}

    def set_value(self, item: dict) -> tuple:
        t = next((x for x in self.tracks if item["strip"] in (x["id"], x["name"])), None)
        if t is None:
            raise ObsError(f"ApplyPlan: no strip {item['strip']}")
        what = item["what"]
        if what == "param":
            d = t["devices"][item["device"]]
            old = d["params"].get(item["param"])
            d["params"][item["param"]] = item["value"]
            return ("param", t["name"], item["device"], item["param"], old)
        if what == "volume":
            old = t["volume"]
            t["volume"] = item["value"]
            return ("volume", t["name"], old)
        if what == "pan":
            old = t["pan"]
            t["pan"] = item["value"]
            return ("pan", t["name"], old)
        if what == "send":
            old = next((s["db"] for s in t["sends"] if s["index"] == item["send"]), -100.0)
            t["sends"] = [s for s in t["sends"] if s["index"] != item["send"]] + [{"index": item["send"], "db": item["value"]}]
            return ("send", t["name"], item["send"], old)
        if what == "on":
            d = t["devices"][item["device"]]
            old = d.get("on", True)
            d["on"] = bool(item["value"])
            return ("on", t["name"], item["device"], old)
        raise ObsError(f"ApplyPlan: bad item {what}")

    def journal_add(self, data: dict, entry: tuple) -> None:
        """A tokened write is journaled with the run, so one Undo puts it back (the desk does the same)."""
        if data.get("token") is not None and self.journal:
            self.journal[-1].append(entry)

    def revert(self, e: tuple) -> None:
        if e[0] == "adddev":
            e[1]["devices"].pop(e[2])
            return
        if e[0] == "rmdev":
            e[1]["devices"].insert(e[2], e[3])
            return
        if e[0] == "mvdev":
            devs = e[1]["devices"]
            devs.insert(e[2], devs.pop(e[3]))
            return
        if e[0] == "setparams":
            for k, v in e[3].items():
                if v is None:
                    e[1]["devices"][e[2]]["params"].pop(k, None)
                else:
                    e[1]["devices"][e[2]]["params"][k] = v
            return
        if e[0] == "strip":
            e[1][e[2]] = e[3]
            return
        if e[0] == "addret":
            self.returns.pop(e[1])
            return
        t = next(x for x in self.tracks if x["name"] == e[1])
        if e[0] == "param":
            if e[4] is None:
                t["devices"][e[2]]["params"].pop(e[3], None)
            else:
                t["devices"][e[2]]["params"][e[3]] = e[4]
        elif e[0] == "volume":
            t["volume"] = e[2]
        elif e[0] == "pan":
            t["pan"] = e[2]
        elif e[0] == "send":
            t["sends"] = [s for s in t["sends"] if s["index"] != e[2]] + [{"index": e[2], "db": e[3]}]
        elif e[0] == "on":
            t["devices"][e[2]]["on"] = e[3]

    def write_captures(self) -> None:
        folder = Path(self.capture["folder"])
        folder.mkdir(parents=True, exist_ok=True)
        files = []
        n = int(self.capture["seconds"] * self.rate)
        for t in self.tracks:
            x = t["audio"]
            if x is None:
                x = np.zeros(n)
            x = rm.as2d(x)
            reps = int(np.ceil(n / x.shape[1]))
            x = np.tile(x, (1, reps))[:, :n]
            if self.capture["tap"] == "post":
                x, _ = rm.render_rack(x, self.rate, t["devices"])
            if x.shape[0] == 1:
                x = np.vstack([x[0], x[0]])
            p = folder / f"{t['name']}.wav"
            sim.write_wav(p, x[:2], self.rate)
            files.append({"id": t["id"], "name": t["name"], "role": t["role"], "path": str(p)})
        if self.capture.get("outs"):
            for o in self.outs:
                sig = self.out_signal(self) if callable(self.out_signal) else self.out_signal
                if sig is None:
                    sig = 0.3 * np.sin(2 * np.pi * 440 * np.arange(n) / self.rate)
                sig = rm.as2d(sig)[:, :n]
                if sig.shape[0] == 1:
                    sig = np.vstack([sig[0], sig[0]])
                p = folder / f"out-{o['name']}.wav"
                sim.write_wav(p, sig[:2], self.rate)
                files.append({"id": o["id"], "name": o["name"], "role": "", "path": str(p), "out": True})
        self.capture["files"] = files

    def level_of(self, name: str, t: float):
        """The input level (LUFS) a track plays at time t, or None when silent. Without a script: the old constant."""
        if not self.signal:
            return -20.0
        v = self.signal.get(name)
        v = v(t) if callable(v) else v
        return None if v is None else float(v)

    def now(self) -> float:
        return self.engine.t

    def advance(self, seconds: float) -> None:
        """Plays `seconds` of the service: the engine runs in whole audio blocks (21 ms); a part of a block is kept
        for the next call, so every traced step is exactly one block."""
        self._owed = getattr(self, "_owed", 0.0) + seconds
        while self._owed >= BLOCK_S - 1e-12:
            self.engine.step(BLOCK_S)
            self._owed -= BLOCK_S

    def operator_fader(self, name: str, db: float) -> None:
        """The operator moves a fader by hand."""
        with self.lock:
            self.track(name)["volume"] = db
            self.engine.touch(next(k for k, t in enumerate(self.tracks) if t["name"] == name))

    # ------------------------------------------------------------ the requests

    def mixer(self, kind: str, data: dict | None = None) -> dict:
        data = data or {}
        with self.lock:
            self.calls.append((kind, data))
            return getattr(self, "r_" + kind, self.r_default)(data)

    def r_default(self, data):
        return {"ok": True}

    def r_GetDesk(self, data):
        return {"ok": True, "running": True, "desk": self.desk_json()}

    def r_GetAnalysis(self, data):
        if self.signal:
            return self.analysis_played()
        out = []
        for t in self.tracks:
            pk = -12.0
            if self.applied and self.peak_after_apply is not None:
                pk = self.peak_after_apply
            out.append({"id": t["id"], "name": t["name"], "role": t["role"], "momentary_lufs": -20.0, "short_lufs": -20.0,
                        "post_peak_db": pk, "peak_db": pk, "long": self.flat_long(True), "long_seconds": 30.0, "active": True})
        return {"ok": True, "tracks": out, "outs": [{"short_lufs": -14.0}], "bands": self.bands_json()}

    def bands_json(self) -> list:
        return [{"hz": float(c)} for c in sim.CENTRES] if self.with_spectra else []

    def flat_long(self, playing: bool) -> list:
        return [{"db": -50.0} for _ in sim.CENTRES] if (self.with_spectra and playing) else []

    def analysis_played(self) -> dict:
        """The Analyzer for a played service (self.signal): each track's level at its input, before the fader."""
        out, heard = [], []
        for i, t in enumerate(self.tracks):
            lvl = self.level_of(t["name"], self.engine.t)
            pk = -12.0 if lvl is not None else -120.0
            v = lvl if lvl is not None else -70.0
            # (a real meter's 400 ms reading peaks over the short-term one: +10 here, so a steady track counts as playing)
            if lvl is not None:
                pk = lvl + self.crest_of(t["name"]) + t["volume"] + self.engine.bot(i).auto
            out.append({"id": t["id"], "name": t["name"], "role": t["role"], "momentary_lufs": v + (10.0 if lvl is not None else 0.0),
                        "short_lufs": v,
                        "post_short_lufs": v, "post_peak_db": pk, "peak_db": pk, "long": self.flat_long(lvl is not None),
                        "long_seconds": 30.0, "active": lvl is not None})
            if lvl is not None:
                heard.append(lvl + t["volume"] + self.engine.bot(i).auto)
        mix = float(10 * np.log10(sum(10 ** (h / 10) for h in heard))) if heard else -120.0
        return {"ok": True, "tracks": out, "outs": [{"short_lufs": mix, "peak_db": mix + 8.0 if heard else -120.0}],
                "bands": self.bands_json()}

    def r_CaptureTracks(self, data):
        sec = data.get("seconds")
        if sec:
            self.capture = {"state": "recording", "seconds": float(sec), "recorded": 0.0, "folder": data["folder"],
                            "tap": data.get("tap", "post"), "outs": bool(data.get("outs")), "files": []}
        elif self.capture.get("state") == "recording":
            self.capture["recorded"] = min(self.capture["seconds"], self.capture["recorded"] + self.poll_s)
            if self.capture["recorded"] >= self.capture["seconds"]:
                self.write_captures()
                self.capture["state"] = "done"
        return {"ok": True, "state": self.capture.get("state", "idle"), "seconds": self.capture.get("seconds", 0),
                "recorded": self.capture.get("recorded", 0.0), "files": self.capture.get("files", [])}

    def r_BeginRun(self, data):
        if self.run is not None:
            raise ObsError("BeginRun: a run is going already")
        if self.require_confirm and self.live and data.get("kind") == "build" and not self.confirmed:
            raise ObsError("BeginRun: the owner has not confirmed a build while live")
        self.token += 1
        # The live-build confirmation is consumed here and bound to this token for the whole run.
        self.run = {"token": self.token, "client": data.get("client"), "kind": data.get("kind"), "beats": 0,
                    "confirmed": self.confirmed}
        self.confirmed = False
        self.journal.append([])
        return {"ok": True, "token": self.token}

    def r_Heartbeat(self, data):
        if self.hb_errors:
            raise self.hb_errors.pop(0)
        if data.get("token") == self.ending:
            return {"ok": True, "valid": True}      # EndRun left items pending: the lease lives until they land
        if self.revoke_next or self.run is None or self.run["token"] != data.get("token"):
            raise ObsError("Heartbeat: the run was revoked")
        self.run["beats"] += 1
        return {"ok": True}

    def r_EndRun(self, data):
        if self.run is not None and self.run["token"] == data.get("token"):
            self.ending = data.get("token") if self.pending_on_end else None
            self.run = None
        return {"ok": True, "pending": self.pending_on_end}

    def r_ApplyPlan(self, data):
        if self.fail_apply:
            raise ObsError("ApplyPlan: " + self.fail_apply)
        if self.run is None or self.run["token"] != data.get("token"):
            raise ObsError("ApplyPlan: no such run")
        entries = []
        for it in data["items"]:
            e = self.set_value(it)
            entries.append(e)
            self.moves.append({"what": it["what"], "strip": it["strip"], "device": it.get("device"), "param": it.get("param"),
                               "old": e[-1], "new": it["value"], "ramp": it.get("ramp", 0.0), "start": it.get("start", 0.0),
                               "t": self.engine.t, "label": data.get("label", "")})
        self.journal[-1].extend(entries)
        self.applied = True
        return {"ok": True, "skipped": []}

    def undo_rows(self) -> list[tuple[int, list]]:
        """The desk's Undo list, newest first: (entry id, its journal). A run's entry exists only once it has committed
        a write (automation.cpp opens it at the first batch), so a run that wrote nothing has none."""
        return [(k + 1, e) for k, e in reversed(list(enumerate(self.journal))) if e]

    def r_GetUndo(self, data):
        rows = [{"index": i, "id": k, "label": "Auto Mix", "client": "autopilot", "items": len(e)}
                for i, (k, e) in enumerate(self.undo_rows())]
        return {"ok": True, "undo": rows, "busy": self.run is not None}

    def r_Undo(self, data):
        """{"index" (optional, 0 = the newest entry)}: like the desk, a missing index is the newest entry, which is an
        EARLIER run's when the current one has committed nothing yet."""
        rows = self.undo_rows()
        index = int(data.get("index", 0) or 0)
        if index < 0 or index >= len(rows):
            raise ObsError("Undo: nothing to undo")
        entries = rows[index][1]
        for e in reversed(entries):
            self.revert(e)
        entries.clear()
        self.applied = False
        return {"ok": True, "skipped": []}

    def r_SetCopilot(self, data):
        if "on" in data:
            self.copilot_on = bool(data["on"])
        if "frozen" in data:
            self.frozen = bool(data["frozen"])
        self.engine.set(data)
        return {"ok": True, "on": self.copilot_on, "profile": self.engine.profile, "phase": self.engine.phase}

    def r_GetCopilot(self, data):
        rep = self.engine.report()
        rep["on"] = self.copilot_on
        return rep

    # ---- writes: tokened (a run), origin "copilot" (a machine outside a plan) or untokened (the operator)

    def strip_of(self, ref) -> dict:
        if isinstance(ref, dict):
            kind, index = ref.get("kind", "track"), ref.get("index", 0)
            lst = {"track": self.tracks, "return": self.returns, "out": self.outs}[kind]
            return lst[index]
        t = next((x for x in self.tracks if ref in (x["id"], x["name"])), None)
        if t is None:
            raise ObsError(f"no strip {ref}")
        return t

    def note_write(self, kind: str, data: dict) -> None:
        """Classifies a write like the desk does: a run's token, the Copilot's origin, or the operator (who revokes)."""
        if data.get("token") is not None:
            if self.run is None or self.run["token"] != data["token"]:
                raise ObsError(f"{kind}: no such run")
            if kind in ("AddDevice", "RemoveDevice", "MoveDevice", "AddReturn", "SetParams"):
                self.structure_writes += 1
                if self.fail_structure_after is not None and self.structure_writes > self.fail_structure_after:
                    raise ObsError(f"{kind}: forced failure")
            self.token_writes.append((kind, data))
        elif data.get("origin") == "copilot":
            if kind in ("AddDevice", "RemoveDevice", "MoveDevice", "AddReturn") and (self.live or self.run is not None):
                raise ObsError(f"{kind}: not while live or while a run holds the lease")
            self.copilot_writes.append((kind, data))
        else:
            self.operator_writes.append((kind, data))
            if self.run is not None and kind in ("AddDevice", "RemoveDevice", "MoveDevice"):
                self.run = None                      # an operator rack edit revokes the lease
                self.revoked_by_operator = True

    def r_AddDevice(self, data):
        self.note_write("AddDevice", data)
        s = self.strip_of(data["strip"])
        if data.get("origin") == "copilot" and self.live:
            raise ObsError("AddDevice: not while live")
        at = data.get("position", -1)
        devs = s.setdefault("devices", [])
        d = {"type": data["type"], "on": bool(data.get("on", True)), "params": dict(data.get("params") or {})}
        at = len(devs) if at is None or at < 0 or at > len(devs) else at
        devs.insert(at, d)
        self.journal_add(data, ("adddev", s, at))
        return {"ok": True, "device": at}

    def r_RemoveDevice(self, data):
        self.note_write("RemoveDevice", data)
        s = self.strip_of(data["strip"])
        gone = s["devices"].pop(data["device"])
        self.journal_add(data, ("rmdev", s, data["device"], gone))
        return {"ok": True}

    def r_MoveDevice(self, data):
        self.note_write("MoveDevice", data)
        s = self.strip_of(data["strip"])
        devs = s["devices"]
        devs.insert(data["to"], devs.pop(data["from"]))
        self.journal_add(data, ("mvdev", s, data["from"], data["to"]))
        return {"ok": True}

    def r_AddReturn(self, data):
        self.note_write("AddReturn", data)
        self.returns.append({"name": data.get("name", "Return"), "role": data.get("role", ""), "devices": []})
        self.journal_add(data, ("addret", len(self.returns) - 1))
        return {"ok": True, "return": len(self.returns) - 1}

    def r_SetParams(self, data):
        self.note_write("SetParams", data)
        s = self.strip_of(data["strip"])
        d = s["devices"][data["device"]]
        was = {k: d["params"].get(k) for k in (data.get("values") or {})}
        if "on" in data:
            d["on"] = bool(data["on"])
        for k, v in (data.get("values") or {}).items():
            d["params"][k] = v
        self.journal_add(data, ("setparams", s, data["device"], was))
        return {"ok": True}

    def r_SetStrip(self, data):
        self.note_write("SetStrip", data)
        s = self.strip_of(data["strip"])
        for key in ("volume", "pan"):
            if key in data:
                self.journal_add(data, ("strip", s, key, s.get(key)))
        if "volume" in data:
            if data.get("token") is None and data.get("origin") != "copilot" and isinstance(data["strip"], dict) \
                    and data["strip"].get("kind", "track") == "track":
                self.engine.touch(data["strip"].get("index", 0))      # the operator's hand: the engine counts it
            s["volume"] = data["volume"]
        if "pan" in data:
            s["pan"] = data["pan"]
        if "role" in data and s.get("role") != data["role"]:
            s["role"] = data["role"]
            self.bump_structure()                    # D12: Console::setRole bumps the structure revision
        for sd in data.get("sends") or []:
            s["sends"] = [x for x in s.get("sends", []) if x["index"] != sd["index"]] + [dict(sd)]
        return {"ok": True}

    def r_SetParam(self, data):
        self.note_write("SetParam", data)
        d = self.strip_of(data["strip"])["devices"][data["device"]]
        if "on" in data:
            d["on"] = bool(data["on"])
        if "id" in data:
            d["params"][data["id"]] = data["value"]
        return {"ok": True}
