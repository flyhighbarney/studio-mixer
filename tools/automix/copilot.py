"""Auto Mix co-pilot for the Sound Desk, live.

Runs beside OBS, reads the Analyzer twice a second, and keeps the desk on the
owner's rules (mixprofile.py) while the operator stays in charge:

- Leads: a track whose role is Lead vocal leads (you choose it: right-click
  the strip, Role). With none set, the loudest singer leads (two within
  1.5 dB lead together), held for 4 s before it changes.
- Levels: the backing vocals together and the band together each sit 5 under
  the lead; inside the band, drums and bass first, then keys, then guitars.
  The lead's own fader is never moved: everything follows it.
- Your hand wins: pull a fader down and that level becomes Auto's ceiling for
  that track; push it back up past where Auto wanted it and the ceiling goes.
- A speaker on any mic: when one mic is the only voice for 2 s, it is brought
  up to the lead's level while that lasts.
- Stream master: a limiter at the end of the Master with its ceiling at
  -3 dBFS. Its gain is ridden by MasterRide (plan C7): it reads the loud part of a 30 s window, moves at most
  0.1 dB a second, never up in a quiet section, stays within 3 dB of where it was set, and holds still while a
  live fix listens. The limiter is added only when the desk isn't live (the desk builds it with the desk).
- Commands on stdin (the desk writes them, one per line; the runner keeps its state across them): `tweak-now`,
  `style <name>`, `targets <path>`, `targets -` (back to the style's own).
- Live fix (plan §3.0): with --live-fix, a problem that holds across 30 s of loud playing starts the live fix
  (livefix.py): each track at most once in 5 minutes, never in the first 20 s after the material changes, a track
  given up after two fixes that didn't hold. The chip prints as @progress lines.
- Never: a fader moves at most 1.5 dB a second; a track that isn't playing
  is held, never pushed up.

Two roles (design: docs/AUTO_MIX_DESIGN.md), the same team of a mix bot and a bot on every track:
- `--role autopilot` (the default): the sound engineer. The mix bot (mixbot.py) decides every track's place against
  the lead as a whole mix (the lead on top, paired moves in a bus, the band against the voices, the mix not jumping,
  one big fade per bus, masking by priority, your fader moves kept for the song) and sends the orders in one
  SetCopilot; the desk's track bots carry them out as human fades. The tone layer nudges EQ and compressors in small
  steps (--live-fix), the master ride holds the stream loudness.
- `--role assist`: the assistant. The desk's track bots only catch a sudden jump and lift a voice that is alone, and give it back to your
  fader; this tool only says what needs you (the lead buried, a muted mic that plays) and keeps the master limiter.

  python copilot.py                 suggest only: shows what it would do
  python copilot.py --apply         ...and does it (Ctrl+C stops it)
  python copilot.py --role assist --apply

Standard library only. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import queue
import sys
import threading
import time
import traceback
from collections import deque
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from mixprofile import (GROUP_LEVELS, HANDS_OFF_ROLES, LEVELS, PERCEIVED_BANDS, SECOND_LEAD, STREAM,  # noqa: E402
                        VOCAL_ROLES, decide_pans, track_levels)
from obsws import Obs, ObsError  # noqa: E402
import fixsched  # noqa: E402
import mixbot  # noqa: E402
import runs  # noqa: E402
import singers  # noqa: E402

# Every write the Copilot makes outside a plan says who it is: the desk then does not take it for the operator's
# hand (it would revoke a run and stop the glides) and does not count it as a rack edit (plan I2, B5).
ORIGIN = {"origin": "copilot"}
MAX_FAILED_PASSES = 3   # a pass that raises is a failed line and the runner keeps going; this many in a row stop it

SLEW_DB_PER_S = 1.5
TOUCH_DB = 0.6        # a fader this far from what Auto set was moved by hand
SOLO_S = 2.0          # alone this long: a speaker (or a solo)
LEAD_WAIT_S = 20.0    # voices heard this long without the labelled lead: the loudest stands in
LEAD_HOLD_S = 4.0     # an automatic lead change must hold this long
FLOOR_S = 30.0        # how far back a mic's own floor (its quiet 20 %) looks
# Levels are followed slowly (2026-11-26): the last 3 s rode every phrase, the faders hunted 3-7 dB and the
# mix pumped. Each track's level (and the lead's) is a 10 s average of its short-term loudness while it
# plays, and a fader moves only when it is more than DEADBAND_DB from where it should be.
LEVEL_S = 10.0
DEADBAND_DB = 1.0
# The assistant's "needs you" checks (plan §4): the lead 10 dB under the band for 20 s, a muted track that plays for 5 s.
BURIED_DB = 10.0
BURIED_S = 20.0
MUTED_S = 5.0
CHIP_HOLD_S = 5.0     # a move or a catch stays on the chip this long after it was ordered
# Speed (owner, 2026-11-27): a pass polls only GetCopilot (1 ms, 2.7 KB). The desk and the Analyzer (10 ms each, 37 KB
# and 33 KB) are read every REFRESH_S, or at once when the structure changed, a fader was touched, or a fix just ended.
REFRESH_S = 2.5
NEEDS_KINDS = mixbot.NEED_KINDS + ("loud",)   # the keys of self.needs the engine's reports decide (over:/under:/floor:/hands:/loud:)


def fin(x, default: float = -120.0) -> float:
    """A level from a report, or `default` when it is missing, not a number, NaN or infinite (a bad reading is
    ignored, never taken for "very loud": K7)."""
    try:
        v = float(x)
    except (TypeError, ValueError):
        return default
    return v if math.isfinite(v) else default


def energy_sum(levels: list[float]) -> float:
    e = sum(10 ** (v / 10) for v in levels if v > -100)
    return 10 * math.log10(e) if e > 0 else -120.0


class MasterRide:
    """The stream master's slow ride (plan C7), toward -14 LUFS on the LOUD part of a long window.

    - It reads the loudest quarter of at least WINDOW_S of playing readings (rule G4), never the last few seconds.
    - It moves at most SLEW_DB_PER_S, never up while the section is quiet (the reading is QUIET_BELOW_DB under
      the loud part), and stays within SPAN_DB of where it was set (a gain you set by hand is the new origin).
    - It holds still (`frozen`) while a live fix listens and checks (plan §3.1 step 1).
    The clock is passed in, so it is tested without waiting."""

    SLEW_DB_PER_S = 0.1
    WINDOW_S = 30.0
    # The loud part is judged over up to KEEP_S of playing (2026-11-28 rig run 11: over 90 s a verse window and a chorus
    # window gave different answers and the stream gain swung +2 to +8 dB with the arrangement). Readings are stored
    # BEFORE the gain (short - gain), so the window measures the music, not the ride's own moves (a feedback loop with
    # lag made it hunt); within DEADBAND_LU of the aim it holds, as an engineer sets the stream level and leaves it.
    KEEP_S = 240.0
    DEADBAND_LU = 1.0
    SPAN_DB = 3.0
    QUIET_BELOW_DB = 6.0
    PLAYING_LUFS = -60.0
    MIN_STEP_DB = 0.1

    def __init__(self, aim: float | None = None):
        self.aim = STREAM["lufs"] if aim is None else aim
        self.readings: deque[tuple[float, float]] = deque()
        self.origin: float | None = None
        self.last_set: float | None = None
        self.sent_from: float | None = None   # the gain before our last send (a write that did not land leaves it there)
        self.last_send: float | None = None
        self.frozen = False

    def loud_part(self, now: float) -> float | None:
        """The power average of the loudest quarter of the readings, once they span WINDOW_S; else None."""
        while self.readings and now - self.readings[0][0] > self.KEEP_S:
            self.readings.popleft()
        if len(self.readings) < 8 or now - self.readings[0][0] < self.WINDOW_S:
            return None
        vals = sorted(v for _, v in self.readings)
        top = vals[int(len(vals) * 0.75):] or vals[-1:]
        return energy_sum([v for v in top]) - 10 * math.log10(len(top))

    def step(self, now: float, short_lufs: float, gain: float) -> float | None:
        """The new limiter gain, or None to hold."""
        if short_lufs > self.PLAYING_LUFS:
            self.readings.append((now, short_lufs - gain))      # the music before the ride's gain
        if (self.last_set is not None and abs(gain - self.last_set) > 0.3
                and (self.sent_from is None or abs(gain - self.sent_from) > 0.05)):
            # Your hand: where it is now is where it was set. Not when the gain is still where it was before our own
            # send (2026-11-28 rig run 11: writes refused while a live fix held the desk read as "your hand", re-centred
            # the span each time, and the stream gain walked from +2 to +8 dB).
            self.origin = gain
        elif self.last_set is not None and self.sent_from is not None and abs(gain - self.sent_from) <= 0.05:
            self.last_set = gain             # our write did not land: carry on from where it is
        if self.origin is None:
            self.origin = gain
        if self.last_send is None:
            self.last_send = now
        if self.frozen:
            self.last_send = now             # no catching up afterwards
            return None
        loud = self.loud_part(now)
        if loud is None:
            self.last_send = now
            return None
        want = max(self.origin - self.SPAN_DB, min(self.origin + self.SPAN_DB, self.aim - loud))
        if short_lufs - gain < loud - self.QUIET_BELOW_DB:
            want = min(want, gain)           # never up in a quiet section
        if abs(want - gain) < self.DEADBAND_LU and abs(self.aim - (loud + gain)) < self.DEADBAND_LU:
            self.last_send = now             # close enough: held (no catching up later)
            return None
        room = self.SLEW_DB_PER_S * (now - self.last_send)
        step = max(-room, min(room, want - gain))
        if abs(step) < self.MIN_STEP_DB:
            return None
        self.last_send = now
        self.sent_from = gain
        self.last_set = round(gain + step, 2)
        return self.last_set


class Track:
    def __init__(self, tid: str):
        self.id = tid
        self.history: deque[float] = deque()
        self.set_db: float | None = None   # the fader Auto last set (or adopted)
        self.cap_lu: float | None = None   # your ceiling, against the lead
        self.alone_s = 0.0
        self.level: float | None = None     # slow average of its loudness while playing (LU)
        self.moving = False                 # on its way to a new level

    def follow(self, short: float, playing: bool, interval: float) -> float:
        """The slow level: a LEVEL_S average while playing, held while not."""
        if playing and math.isfinite(short) and short > -100:
            if self.level is None:
                self.level = short
            else:
                # Averaged in power, so a loud phrase counts as loud.
                a = min(1.0, interval / LEVEL_S)
                self.level = 10 * math.log10((1 - a) * 10 ** (self.level / 10) + a * 10 ** (short / 10))
        return self.level if self.level is not None else short

    def floor(self) -> float:
        h = sorted(self.history)
        return h[int(len(h) * 0.2)] if h else -120.0

    def playing(self, momentary: float) -> bool:
        # Its floor counts as -35 LUFS at most: a steady sound (a pad held, a
        # test tone) is still playing; mic bleed sits lower than that.
        return math.isfinite(momentary) and momentary > -50 and momentary > min(self.floor(), -35.0) + 10


LOG_REPEAT_S = 60.0          # the same log line is printed at most once a minute


class CoPilot:
    def __init__(self, obs: Obs, apply: bool, interval: float, role: str = "autopilot"):
        if role not in ("autopilot", "assist"):
            raise ValueError(f"role {role!r}: autopilot or assist")
        self.obs, self.apply, self.interval = obs, apply, interval
        self.role = role
        self.tracks: dict[str, Track] = {}
        self.auto_leads: list[str] = []
        self.lead_heard, self.lead_waited, self.waiting = False, 0.0, False
        self.stand_in: str | None = None
        self.lead_candidate: tuple[list[str], float] | None = None
        self.seconds_said: list[str] = []   # the second leads last named in the log
        self.ref: float | None = None
        self.master_ready = False
        self.master_at: int | None = None  # the limiter this run added (if the desk is slow to show it)
        self.said_no_limiter = False
        self.clock = time.monotonic
        self.ride = MasterRide()
        self.frozen = False                # a live fix is listening: no riding
        self.autofix = False               # plan §3.0: the live fix starts by itself (--live-fix)
        self.targets: dict = {}
        self.sched = fixsched.FixScheduler()
        self.material = fixsched.MaterialWatch()
        self.bot = mixbot.MixBot()                 # the mix bot (the Autopilot's brain), with its one song of memory
        self.phase_watch = mixbot.PhaseWatch()
        self.phase = mixbot.Phase()
        self.sent_phase: str | None = None
        self.nudge = None                          # the tone layer's limits (livefix.Nudge), made with numpy at hand
        self.needs: dict[str, str] = {}            # what needs you now: key -> sentence, until it is gone
        self.transient: tuple[str, str, float] | None = None   # (text, state, until): a move or a catch just made
        self.surge_said: set[str] = set()
        self.buried_s = 0.0
        self.muted_s: dict[str, float] = {}
        self._changed_now = False
        self.fix_thread: threading.Thread | None = None
        self.fix_started: list = []
        self.tweak_requested = False
        self.chip: tuple[str, str] | None = None
        self.fix_log: list[str] = []       # the activity list: what the Copilot changed, newest last
        self.commands: queue.SimpleQueue = queue.SimpleQueue()   # lines from the desk (stdin), applied between passes
        self.pans_done = False
        self._seen: tuple | None = None            # the last (GetDesk, GetAnalysis), kept between refreshes
        self._fetched_at = -1e9
        self._rev_seen: object = None              # structure_rev at the last refresh
        self._touched_seen: tuple = ()
        self.fix_ended = False                     # a live fix just ended: read the desk again at once
        self._rep: dict = {}                       # this pass's GetCopilot
        self._probs_at = None                      # when scan_problems last ran (on a refresh, not every pass)
        self._probs: dict = {}
        self.refreshes = 0
        self.loud_said: set[str] = set()           # tracks whose "eased (too loud)" was said, until they let go
        self.loud_need_said: set[str] = set()
        # The plug-in's real-time engine (SetCopilot, studio-mixer 2026-11-27): it holds the levels every audio
        # block (under 50 ms). This tool then only sends the rules (each track's place, the leads, the vocal
        # mics) and keeps the stream master; with an older plug-in it moves the faders itself, as before.
        self.engine = False
        self.sent: list | None = None
        self.built: dict = {}  # track name -> LU against the lead (automix.py --mode build --places-out)
        self.places_file: Path | None = None  # Build's places, checked against this desk and style
        self.places_seen: float | None = None  # the file's time when last read
        self.offsets_file: Path | None = None  # Sounds' Buried / Too loud offsets (singers.place_offsets); None: the default
        self.offsets_seen: tuple | None = None  # (mtime, size) when last read
        self.offsets: dict[str, float] = {}    # track name -> dB added to its place
        self.style = "church-acoustic"
        self.learned: dict = {}  # role -> learned target (its level_lu: the part's place against the lead)
        try:
            self.engine = "tracks" in obs.mixer("GetCopilot")
        except ObsError:
            self.engine = False
        # The Autopilot's tone layer works in small steps (plan §3.4) with a plug-in that has the track bots; an older
        # plug-in keeps the old live fix (one bigger fix per track in 5 minutes).
        self.nudge_mode = self.engine and role == "autopilot"
        if self.nudge_mode:
            self.sched = fixsched.FixScheduler(nudge=True)

    # ------------------------------------------------------------ helpers

    def set_volume(self, index: int, db: float) -> None:
        if self.apply:
            self.obs.mixer("SetStrip", {"strip": {"kind": "track", "index": index}, "volume": round(db, 2), **ORIGIN})

    def ensure_master_limiter(self, desk: dict, out: dict | None) -> None:
        """A limiter at the end of the Master, ceiling -3 dBFS; its gain is MasterRide's (plan C7). The limiter is
        added only while the desk isn't live: mid-service the desk's own build of it is the one that counts (S9)."""
        if not desk.get("outs"):
            return
        devices = desk["outs"][0].get("devices", [])
        at = len(devices) - 1 if devices and devices[-1].get("type") == "limiter" else self.master_at
        strip = {"kind": "out", "index": 0}
        if at is None:
            if desk.get("live"):
                if not self.said_no_limiter:
                    print("  master: no limiter and the desk is live: not adding one mid-service (the desk builds it)")
                    self.said_no_limiter = True
                return
            if not self.apply:
                print("  master: would add a limiter (ceiling -3 dBFS) at the end of the Master")
                return
            try:
                at = self.obs.mixer("AddDevice", {"strip": strip, "type": "limiter", **ORIGIN})["device"]
            except ObsError as e:  # the desk went live, or a run holds it: it is not ours to add now
                if not self.said_no_limiter:
                    print(f"  master: the desk would not take a limiter now ({e}); not adding one")
                    self.said_no_limiter = True
                return
            self.master_at = at
            print("  master: added a limiter at the end of the Master")
        if self.apply and not self.master_ready:
            for pid, v in (("ceiling", STREAM["ceiling_db"]), ("max_output", STREAM["ceiling_db"])):
                self.obs.mixer("SetParam", {"strip": strip, "device": at, "id": pid, "value": v, **ORIGIN})
            self.master_ready = True
        short = out.get("short_lufs", -120) if out else -120.0
        gain = float(devices[at]["params"].get("gain", 0.0)) if at < len(devices) else 0.0
        new = self.ride.step(self.clock(), short, gain)
        if new is not None:
            new = max(-12.0, min(12.0, new))
            if self.apply:
                self.obs.mixer("SetParam", {"strip": strip, "device": at, "id": "gain", "value": new, **ORIGIN})
                if at < len(devices) and isinstance(devices[at].get("params"), dict):
                    devices[at]["params"]["gain"] = new      # the cached desk now says what we set (until the next read)
            print(f"  master: {short:.1f} LUFS -> limiter gain {new:+.1f} dB (aim {STREAM['lufs']:.0f}, "
                  f"{0.1:g} dB/s at most)")

    # ------------------------------------------------------------ one pass

    def follow_build(self, tracks: list[dict], log: list[str]) -> None:
        """Autopilot Build's places, read again whenever Build writes them: used only when they were built
        on this desk (the same tracks and roles) and in this style, so an old song's mix never comes back."""
        f = self.places_file
        if f is None:
            return
        try:
            when = f.stat().st_mtime
        except OSError:
            if self.built:
                self.built = {}
                log.append("Build's places are gone (a new Full mix): holding the style's places")
            self.places_seen = None
            return
        if when == self.places_seen:
            return
        self.places_seen = when
        try:
            data = json.loads(f.read_text(encoding="utf-8-sig"))
        except (OSError, ValueError):
            return
        desk = [[t["name"], t.get("role", "")] for t in tracks]
        if data.get("desk") is not None and data["desk"] != desk:
            self.built = {}
            log.append(f"Build's places ignored: built on another desk ({data.get('made', '?')}); "
                       "holding the style's places")
        elif data.get("style") and data["style"] != self.style:
            self.built = {}
            log.append(f"Build's places ignored: built for {data['style']}, the style is now {self.style}")
        else:
            self.built = data.get("places", {})
            log.append(f"holding Autopilot Build's mix ({data.get('made', '?')}, {len(self.built)} tracks)")

    def lead_or_stand_in(self, chosen: list[str], info: list, log: list[str]) -> list[str]:
        """The labelled lead. Until it is first heard (its mic is off, or the service opens with someone speaking), the
        loudest other voice stands in after LEAD_WAIT_S of being heard, so the desk isn't left alone."""
        if self.lead_heard or any(on for _, s, _, _, on in info if s["name"] in chosen):
            if self.stand_in:
                log.append("the lead sings: back to " + ", ".join(chosen))
            self.lead_heard, self.stand_in = True, None
            return chosen
        if self.stand_in and not any(s["name"] == self.stand_in for _, s, _, _, _ in info):
            self.stand_in, self.lead_waited = None, 0.0   # renamed or removed
        voices = {s["name"]: short for _, s, _, short, on in info if on and s.get("role") in mixbot.VOICE_ROLES}
        if voices and not self.stand_in:
            self.lead_waited += self.interval
            if self.lead_waited >= LEAD_WAIT_S:
                self.stand_in = max(voices, key=voices.get)
                log.append(f"the lead has not been heard: {self.stand_in} is the reference until it is")
        return [self.stand_in] if self.stand_in else chosen

    def follow_offsets(self, log: list[str]) -> None:
        """Sounds' "Buried" / "Too loud" offsets (singers.place_offsets), read again whenever the file changes."""
        f = self.offsets_file or singers.place_offsets_path()
        try:
            st = f.stat()
            seen = (st.st_mtime, st.st_size)
        except OSError:
            seen = None
        if seen == self.offsets_seen:
            return
        self.offsets_seen = seen
        self.offsets = singers.place_offsets(f) if seen else {}
        if self.offsets:
            log.append("places nudged by Sounds: " + ", ".join(f"{n} {v:+.1f}" for n, v in sorted(self.offsets.items())))

    def step(self) -> list[str]:
        log = self.drain_commands()
        log += self._step()
        if self.role == "autopilot" and (self.autofix or self.tweak_requested):
            log += self.live_fix_tick()
        elif self.fix_thread is None or not self.fix_thread.is_alive():
            self.settle_chip()  # the chip always says what the Copilot is doing, live fix or not
        return log

    def _refresh_due(self, now: float, rep: dict) -> bool:
        """Whether the desk and the Analyzer are read this pass (speed budget 1). Always without the engine's reports."""
        if self._seen is None or not self.engine or not rep.get("tracks"):
            return True
        if now - self._fetched_at >= REFRESH_S - 1e-9 or self.fix_ended:
            return True
        if len(rep["tracks"]) != len(self._seen[0].get("tracks", [])):
            return True
        rev = rep.get("structure_rev")
        if rev is not None and rev != self._rev_seen:
            return True
        return tuple(int(fin(r.get("touched"), 0.0)) for r in rep["tracks"] if isinstance(r, dict)) != self._touched_seen

    def _step(self) -> list[str]:
        rep: dict = {}
        if self.engine:
            try:
                rep = self.obs.mixer("GetCopilot")
            except ObsError:
                rep = {}
            if not isinstance(rep, dict):
                rep = {}
        self._rep = rep
        now = self.clock()
        if self._refresh_due(now, rep):
            desk = self.obs.mixer("GetDesk").get("desk") or {}
            an = self.obs.mixer("GetAnalysis")
            self._seen = (desk, an)
            self._fetched_at, self.fix_ended = now, False
            self._rev_seen = rep.get("structure_rev")
            self._touched_seen = tuple(int(fin(r.get("touched"), 0.0)) for r in rep.get("tracks", []) if isinstance(r, dict))
            self.refreshes += 1
        else:
            desk, an = self._seen
        now_tracks = desk.get("tracks", [])
        meas = {t["id"]: t for t in an.get("tracks", [])}
        log: list[str] = []
        self.follow_build(now_tracks, log)
        self.follow_offsets(log)
        roles: dict[str, str] = {}
        info = []
        reported = {r.get("index"): r for r in rep.get("tracks", []) if isinstance(r, dict)}
        for i, s in enumerate(now_tracks):
            tr = self.tracks.setdefault(s["id"], Track(s["id"]))
            m = meas.get(s["id"], {})
            mom = fin(m.get("momentary_lufs"))
            tr.history.append(mom)
            while len(tr.history) > FLOOR_S / self.interval:
                tr.history.popleft()
            roles[s["name"]] = s.get("role", "")
            # The level after the rack (what the effects made of it: compression, saturation, EQ), from a
            # plug-in build that reports it; else the input's (older builds).
            on = tr.playing(mom)
            # The engine's own "playing" (not re-derived from the analysis), but only while the engine is on: switched
            # off (as a start-up run leaves it) it reports every track silent, and the runner would wait for the lead
            # forever without ever switching it on (rig run 2026-11-27, "waiting for the lead to sing").
            if rep.get("on") and isinstance(reported.get(i, {}).get("playing"), bool):
                on = reported[i]["playing"]
            short = fin(m.get("post_short_lufs", m.get("short_lufs")))
            info.append((i, s, tr, tr.follow(short, on, self.interval), on))
        self._info = info
        self._watch_phase(an, info)

        # Who leads: your choice (Role: Lead vocal), else the loudest singer.
        # A track labelled Second lead (owner, 2026-11-27; obsws reports it as a lead with `second_lead`) is placed
        # just under the main lead, centred; it never becomes the reference.
        seconds = [s["name"] for _, s, _, _, _ in info if s.get("role") == "lead-vocal" and s.get("second_lead")]
        chosen = [s["name"] for _, s, _, _, _ in info if s.get("role") == "lead-vocal" and not s.get("second_lead")]
        if seconds and self.seconds_said != seconds:
            self.seconds_said = list(seconds)
            log.append(f"second lead: {', '.join(seconds)}, centred just under "
                       f"{', '.join(chosen) if chosen else 'the lead'}")
        if chosen:
            leads = self.lead_or_stand_in(chosen, info, log)
        else:
            sung = VOCAL_ROLES if any(s.get("role") in VOCAL_ROLES for _, s, _, _, _ in info) else mixbot.VOICE_ROLES
            singing = {s["name"]: short for _, s, _, short, on in info if on and s.get("role") in sung}
            if singing:
                top = max(singing.values())
                cand = sorted(n for n, v in singing.items() if v >= top - 1.5)
                if cand != self.auto_leads:
                    held = self.lead_candidate[1] + self.interval if self.lead_candidate and                         self.lead_candidate[0] == cand else 0.0
                    self.lead_candidate = (cand, held)
                    if held >= LEAD_HOLD_S:
                        self.auto_leads = cand
                        log.append(f"lead now: {', '.join(cand)} (loudest singing)")
            leads = self.auto_leads
        role_of = {s["name"]: ("lead-vocal" if s["name"] in leads else SECOND_LEAD if s["name"] in seconds else
                               ("bgv" if s.get("role") in VOCAL_ROLES else s.get("role", ""))) for _, s, _, _, _ in info}

        # Pans once, from the instrument count (yours are kept afterwards).
        # (With the plug-in's track bots nothing but the levels is ever touched: pans belong to the start, plan §3.2.)
        if not self.pans_done and leads and not self.engine and self.role == "autopilot":
            for name, pan in decide_pans(role_of, leads).items():
                idx = next(i for i, s, _, _, _ in info if s["name"] == name)
                if self.apply:
                    self.obs.mixer("SetStrip", {"strip": {"kind": "track", "index": idx}, "pan": pan, **ORIGIN})
            log.append("pans set from the instrument count")
            self.pans_done = True

        # The reference: the leads' level (input + their own fader) while singing.
        lead_rows = [(short, fin(s.get("volume", 0.0), 0.0)) for _, s, _, short, on in info if s["name"] in leads and on]
        if lead_rows:
            self.ref = energy_sum([sh + vol for sh, vol in lead_rows])
        self.waiting = self.ref is None
        if self.ref is None:
            return log + ["waiting for the lead to sing"]

        # Each track's place (LU against the lead) from the bus rules: the BGV
        # bus under the lead, the vocal bus over the instrument bus, drums and
        # bass over the other instrument buses (mixprofile.track_levels).
        place = {n: None for n in role_of}
        place.update(track_levels(role_of, leads))
        # A learned mix's levels win where there is one for the part's role (it was heard that way).
        for n, r in role_of.items():
            lt = self.learned.get(r)
            if lt and lt.get("level_lu") is not None and n not in leads:
                place[n] = lt["level_lu"]
        # Autopilot Build's places win: that is the mix it built, one part at a time.
        for n, lu in self.built.items():
            if n in place and n not in leads:
                place[n] = lu

        # "Buried" / "Too loud" (Sounds...): that track's place moves by its offset, never past the request limit.
        base = dict(place)
        offset: dict[str, float] = {}
        for n, off in self.offsets.items():
            if n in place and place[n] is not None and n not in leads:
                lim = singers.PLACE_LIMIT_DB
                offset[n] = max(-lim, min(lim, off))
                place[n] = place[n] + offset[n]

        if self.engine:
            log += self._engine_pass(desk, an, info, leads, role_of, base, offset, place)
            outs = an.get("outs", [])
            self.ensure_master_limiter(desk, outs[0] if outs else None)
            return log

        if self.role == "assist":
            outs = an.get("outs", [])               # an older plug-in has no assistant to guard: the master only
            self.ensure_master_limiter(desk, outs[0] if outs else None)
            return log

        # A voice alone for 2 s (a speaker on any mic): the lead's level.
        vocal_on = [s["name"] for _, s, _, _, on in info if on and role_of[s["name"]] in VOCAL_ROLES]
        for _, s, tr, _, on in info:
            tr.alone_s = tr.alone_s + self.interval if (on and vocal_on == [s["name"]]) else 0.0

        for i, s, tr, short, on in info:
            name, cur = s["name"], s.get("volume", 0.0)
            if self.frozen:
                tr.set_db = cur       # a live fix is listening: no riding, and nothing counts as your hand
                continue
            if name in leads or place.get(name) is None:
                tr.set_db = cur
                continue
            # Your hand: a fader moved since Auto set it.
            if tr.set_db is not None and abs(cur - tr.set_db) > TOUCH_DB:
                wanted = self.ref + place[name] - short if on else cur
                if cur < wanted:
                    tr.cap_lu = short + cur - self.ref
                    log.append(f"{name}: your limit {tr.cap_lu:+.1f} LU (Auto stays under it)")
                elif tr.cap_lu is not None:
                    tr.cap_lu = None
                    log.append(f"{name}: your limit lifted")
                tr.set_db = cur
            if tr.set_db is None:
                tr.set_db = cur
            if not on:
                continue  # not playing: held, never pushed up
            lu = 0.0 if tr.alone_s >= SOLO_S else place[name]
            if tr.cap_lu is not None:
                lu = min(lu, tr.cap_lu)
            target = max(-60.0, min(6.0, self.ref + lu - short))  # the desk's faders end at +6 dB
            # Start only when more than DEADBAND_DB off; once moving, go all the way (within 0.2 dB).
            err = abs(target - cur)
            if err <= (0.2 if tr.moving else DEADBAND_DB):
                tr.moving = False
                continue  # close enough: no riding
            tr.moving = True
            step = max(-SLEW_DB_PER_S * self.interval, min(SLEW_DB_PER_S * self.interval, target - cur))
            if abs(step) >= 0.1:
                self.set_volume(i, cur + step)
                tr.set_db = cur + step if self.apply else tr.set_db
                log.append(f"{name}: {cur:+.1f} -> {cur + step:+.1f} dB (aim {target:+.1f}"
                           + (", speaker" if tr.alone_s >= SOLO_S else "")
                           + (f", your limit {tr.cap_lu:+.1f} LU" if tr.cap_lu is not None else "") + ")")

        outs = an.get("outs", [])
        self.ensure_master_limiter(desk, outs[0] if outs else None)
        return log

    # ------------------------------------------------------------ the engine's pass: the mix bot and the track bots

    @property
    def who(self) -> str:
        return "Autopilot" if self.role == "autopilot" else "Copilot"

    def _watch_phase(self, an: dict, info: list) -> None:
        """The material watch and the phase (song / between, speech), every pass, whatever the role."""
        now = self.clock()
        outs = an.get("outs", [])
        level = outs[0].get("short_lufs", -120.0) if outs else max([sh for _, _, _, sh, _ in info], default=-120.0)
        playing = {s["id"] for _, s, _, _, on in info if on}
        band = {s["id"] for _, s, _, _, on in info if on and s.get("role", "") not in VOCAL_ROLES}
        self._changed_now = self.material.update(now, level, playing, band)
        roles = [s.get("role", "") for _, s, _, _, on in info if on]
        self.phase = self.phase_watch.update(now, roles, self._changed_now)

    @staticmethod
    def own_range_db(role: str, track: dict, centres: list) -> float | None:
        """A part's level in its OWN range (rule L8), from the Analyzer's long spectrum; None when it isn't known."""
        bands = PERCEIVED_BANDS.get(role)
        lv = [b["db"] if isinstance(b, dict) else float(b) for b in track.get("long", [])]
        if not bands or not centres or len(lv) != len(centres) or max(lv, default=-120.0) <= -100.0:
            return None
        sel = [lv[i] for i, f in enumerate(centres) if any(lo <= f <= hi for lo, hi in bands)]
        return mixbot.esum(sel) if sel else None

    def _engine_pass(self, desk: dict, an: dict, info: list, leads: list[str], role_of: dict, base: dict, offset: dict,
                     place: dict) -> list[str]:
        """With the plug-in's engine: read the track bots' reports, let the mix bot decide (Autopilot), send ONE
        SetCopilot with the orders. The fades run in the desk; nothing here waits for one."""
        log: list[str] = []
        prof = "engineer" if self.role == "autopilot" else "assist"
        rep = self._rep
        reports = {r.get("index"): r for r in rep.get("tracks", []) if isinstance(r, dict)}
        # Switched off from outside (an Autopilot run, the desk), or in the other profile: send the rules again.
        if self.apply and self.sent is not None and (not rep.get("on", True) or rep.get("profile") not in (None, prof)):
            self.sent = None
            log.append("engine was off: back on")

        centres = [b["hz"] if isinstance(b, dict) else float(b) for b in an.get("bands", [])]
        meas = {t["id"]: t for t in an.get("tracks", [])}
        lead_l8, lead_rows = [], []
        for i, s, tr, short, on in info:
            r = reports.get(i, {})
            if s["name"] in leads and on:
                l8 = self.own_range_db(role_of[s["name"]], meas.get(s["id"], {}), centres)
                if l8 is not None:
                    lead_l8.append(l8 + fin(s.get("volume", 0.0), 0.0) + fin(r.get("auto_db"), 0.0))
        lead_l8_db = mixbot.esum(lead_l8) if lead_l8 else None
        tin = []
        for i, s, tr, short, on in info:
            n, r = s["name"], reports.get(i, {})
            slow = r.get("slow_db")
            slow = tr.level if not math.isfinite(fin(slow, math.nan)) or slow <= -100.0 else slow
            # The fader the track bot read together with its `touched` counter (one snapshot, B9); the desk's own
            # reading only when an older plug-in doesn't report it.
            vol = r.get("fader_db")
            vol = s.get("volume", 0.0) if vol is None or isinstance(vol, bool) or not isinstance(vol, (int, float)) \
                or math.isnan(vol) else float(vol)
            auto = fin(r.get("auto_db"), 0.0)
            vol_f = fin(vol, -120.0)
            level_lu = (slow + vol_f + auto - self.ref) if slow is not None and self.ref is not None and \
                math.isfinite(slow) and vol_f > -100.0 else None
            l8_lu = None
            if lead_l8_db is not None and n not in leads and vol_f > -100.0:
                l8 = self.own_range_db(role_of[n], meas.get(s["id"], {}), centres)
                if l8 is not None:
                    l8_lu = l8 + vol_f + auto - lead_l8_db
            tin.append(mixbot.TrackIn(n, i, role_of[n], n in leads, vol, base.get(n), offset.get(n, 0.0), level_lu, l8_lu, bool(on),
                                      int(fin(r.get("touched"), 0.0)), bool(r.get("fading", False)), r.get("target_db"), auto,
                                      fin(r.get("fade_left_s"), 0.0), bool(r.get("range_hit", False)),
                                      bool(r.get("surge", False)), bool(r.get("alone", False)),
                                      hands_off=bool(r.get("hands_off")) or role_of[n] in HANDS_OFF_ROLES,
                                      warm=bool(r.get("warm", True))))
        now = self.clock()
        if self.role == "autopilot":
            orders = self.bot.decide(mixbot.MixState(tin, self.phase.phase))
            for line in orders.info + orders.held_back:
                log.append(line)
        else:
            orders = mixbot.Orders([mixbot.PlaceOrder(t.name, t.index, t.place is not None and not t.lead and not t.hands_off,
                                                      (place.get(t.name) or 0.0), t.lead, t.role in mixbot.VOICE_ROLES, t.role,
                                                      hands_off=t.hands_off)
                                    for t in tin])
            # O10: AUX and presentation audio at 0 dB are never moved; one that is not at 0 dB is yours to set.
            self.bot._said_needs(orders, mixbot.hands_off_needs(tin))
            self.assist_checks(tin, now, {t.name: (short + fin(t.volume, -120.0) + t.auto_db)
                                          for (_, _, _, short, _), t in zip(info, tin)})
        rules = orders.rules()
        if self.apply and (rules != self.sent or orders.rebase):
            # (A rebase goes out in the same request, once: the desk takes those faders as their new base.)
            self.obs.mixer("SetCopilot", {"on": True, "alone_s": SOLO_S, "profile": prof, "phase": self.phase.phase,
                                          "tracks": orders.request_tracks()})
            carried = [t.name for t in orders.tracks if t.rebase]
            if carried:
                # Logged only when the request carried it, and only now (after the send) is the rebase done for the bot.
                log.append("engine: your faders taken as the new base (" + ", ".join(carried) + ")")
            self.bot.sent(orders)
            if rules != self.sent:
                log.append("engine: rules sent (" + ", ".join(
                    f"{r_['place']:+.1f}" if r_["managed"] else ("lead" if r_["lead"] else "-") for r_ in rules) + ")")
            self.sent, self.sent_phase = rules, self.phase.phase
        elif self.apply and self.sent is not None and self.phase.phase != self.sent_phase:
            self.obs.mixer("SetCopilot", {"profile": prof, "phase": self.phase.phase})
            self.sent_phase = self.phase.phase
        # What the chip and the activity list say.
        for t in tin:
            if t.surge and t.name not in self.surge_said:
                self.surge_said.add(t.name)
                self.say_now(f"{self.who}: caught a sudden jump on {t.name}")
            elif not t.surge:
                self.surge_said.discard(t.name)
        # Too loud by mistake (L10, the engine's rule): said once when it starts; "needs you" when the range is used up.
        loud_needs: dict[str, str] = {}
        for t in tin:
            r = reports.get(t.index, {})
            if r.get("too_loud") and not r.get("loud_intended"):
                if t.name not in self.loud_said:
                    self.loud_said.add(t.name)
                    self.fix_log.append(f"{time.strftime('%H:%M:%S')} eased {t.name} (too loud: peak average "
                                        f"{fin(r.get('peak_avg_db'), 0.0):.1f} dB)")
                    self.say_now(f"{self.who}: eased {t.name} (too loud)")
                if r.get("range_hit"):
                    loud_needs[f"loud:{t.name}"] = f"{t.name} is too loud and can't be eased any further"
            else:
                self.loud_said.discard(t.name)
        # What needs you stays while it is true (each kind has its own key: over / under / floor / hands / loud), and goes when it is not.
        now_needs = {**orders.needs_now, **loud_needs}
        for key in [k for k in self.needs if k.split(":")[0] in NEEDS_KINDS]:
            if key not in now_needs:
                del self.needs[key]
        self.needs.update(now_needs)
        for key, sentence in loud_needs.items():
            if key not in self.loud_need_said:
                self.loud_need_said.add(key)
                orders.needs.append(sentence)
        self.loud_need_said &= set(loud_needs)
        for sentence in orders.needs:
            self.fix_log.append(f"{time.strftime('%H:%M:%S')} Needs you: {sentence}")
        if orders.adopted and self.apply:
            for name in orders.adopted:
                self.fix_log.append(f"{time.strftime('%H:%M:%S')} keeping your {name} level")
            self.say_now(f"Autopilot: keeping your {orders.adopted[0]} level")
        else:
            big = orders.biggest()
            if big is not None and self.apply and big.fade_s is not None:
                self.say_now(f"Autopilot: {big.name} {'up' if big.delta > 0 else 'down'} {abs(round(big.delta, 1)):g} dB "
                             f"(fading {round(big.fade_s, 2):g} s)", hold=max(CHIP_HOLD_S, big.fade_s + 2.0))
                self.fix_log.append(f"{time.strftime('%H:%M:%S')} {big.name} {big.delta:+.1f} dB over {big.fade_s:g} s")
        return log

    def assist_checks(self, tin: list, now: float, heard: dict[str, float]) -> None:
        """The assistant never fixes these: it says them (state "needs"), for you to decide.
        `heard`: each track's level at the output now (its short-term level plus fader and gain)."""
        lead = [heard[t.name] for t in tin if t.lead and t.playing]
        band = [heard[t.name] for t in tin if not t.lead and t.role not in VOCAL_ROLES and t.playing]
        if lead and band and mixbot.esum(lead) < mixbot.esum(band) - BURIED_DB:
            self.buried_s += self.interval
        else:
            self.buried_s = 0.0
            self.needs.pop("buried", None)
        if self.buried_s >= BURIED_S and "buried" not in self.needs:
            self.needs["buried"] = "the lead is buried under the band"
            self.fix_log.append(f"{time.strftime('%H:%M:%S')} Needs you: the lead is buried under the band")
        desk_tracks = {s["name"]: s for _, s, _, _, _ in self._info}
        for t in tin:
            s = desk_tracks.get(t.name, {})
            muted = bool(s.get("muted") or s.get("mute"))
            key = f"muted:{t.name}"
            if muted and t.playing:
                self.muted_s[t.name] = self.muted_s.get(t.name, 0.0) + self.interval
                if self.muted_s[t.name] >= MUTED_S and key not in self.needs:
                    self.needs[key] = f"{t.name} is muted but someone is playing"
                    self.fix_log.append(f"{time.strftime('%H:%M:%S')} Needs you: {self.needs[key]}")
            else:
                self.muted_s.pop(t.name, None)
                self.needs.pop(key, None)

    # ------------------------------------------------------------ the chip

    def say_now(self, text: str, state: str = "done", hold: float = CHIP_HOLD_S) -> None:
        """A move or a catch just made: it stays on the chip for a few seconds, then the base line comes back."""
        self.transient = (text, state, self.clock() + hold)
        self.settle_chip()

    def settle_chip(self) -> None:
        """The chip says the most important thing now: what needs you, then a move just made, then the base line."""
        now = self.clock()
        if self.needs:
            more = len(self.needs) - 1
            self.set_chip("Needs you: " + next(iter(self.needs.values())) + (f" (and {more} more)" if more else ""), "needs")
        elif self.transient is not None and now < self.transient[2]:
            self.set_chip(self.transient[0], self.transient[1])
        else:
            self.transient = None
            self.set_chip(self.idle_chip())

    # ------------------------------------------------------------ the live fix (plan §3.0)

    def set_chip(self, text: str, state: str = "done") -> None:
        """The Copilot's chip: always says what it is doing; printed as an @progress line when it changes."""
        if self.chip != (text, state):
            self.chip = (text, state)
            runs.progress("copilot", text, None, state, False)

    def idle_chip(self) -> str:
        if self.role == "assist":
            if self.waiting:
                return "Copilot: waiting for the lead vocal"
            return "Copilot: holding your levels" if self.apply else "Copilot: suggest only"
        if self.waiting:
            return "Autopilot: waiting for the lead vocal"
        return "Autopilot: holding the mix" if self.apply else "Autopilot: suggest only"

    # ------------------------------------------------------------ commands from the desk (stdin)

    def submit(self, line: str) -> None:
        """One line from the desk (any thread): applied before the next pass, so the runner is never restarted for
        a small thing and keeps what it learned (adopted tracks, the tone snapshot and drift budgets, give-ups)."""
        self.commands.put(line)

    def drain_commands(self) -> list[str]:
        log: list[str] = []
        while True:
            try:
                line = self.commands.get_nowait()
            except queue.Empty:
                return log
            log.append(self.apply_command(line))

    def apply_command(self, line: str) -> str:
        """`tweak-now` | `style <name>` | `targets <path>` | `targets -`. Returns a line for the log; never raises."""
        import styles
        cmd, _, arg = line.strip().partition(" ")
        arg = arg.strip()
        try:
            if cmd == "tweak-now":
                if self.role != "autopilot":
                    return "command tweak-now ignored: only the Autopilot touches effects"
                self.request_tweak()
                return "command: fix the tone now"
            if cmd == "style":
                if arg not in styles.names():
                    return f"command style ignored: no style {arg!r}"
                styles.apply(arg)
                self.style = arg
                self.learned = self.read_targets(styles.targets_file(arg, None))
                self.targets = self.learned
                self.places_seen = None              # Build's places are checked again against the new style
                return f"command: style {arg}"
            if cmd == "targets":
                path = None if arg in ("", "-") else arg
                self.learned = self.read_targets(styles.targets_file(self.style, path))
                self.targets = self.learned
                return "command: targets " + (path or "back to the style's own")
        except Exception as e:  # a bad command is a line in the log, never the end of the runner
            return f"command {line.strip()!r} failed: {e}"
        return f"command ignored: {line.strip()!r}"

    @staticmethod
    def read_targets(path: str | None) -> dict:
        if not path:
            return {}
        data = json.loads(Path(path).read_text(encoding="utf-8-sig"))
        if not isinstance(data, dict):
            raise ValueError("the targets file is not a JSON object")
        return data.get("targets", {})

    def pass_failed(self, e: BaseException, in_a_row: int, final: bool) -> None:
        """A pass raised: a failed @progress line (the chip then says so), the reason on stderr; the runner keeps
        going until it has failed MAX_FAILED_PASSES times in a row."""
        print("".join(traceback.format_exception(type(e), e, e.__traceback__)), file=sys.stderr, flush=True)
        self.chip = None                      # the next good pass says its line again
        text = f"{self.who} hit a problem ({type(e).__name__}: {e})" + ("" if final else "; still running")
        runs.progress("copilot", text, None, "failed", False)

    def hold(self, on: bool) -> None:
        """A live fix is listening or checking: the level riding and the master ride hold still."""
        self.frozen = on
        self.ride.frozen = on

    def request_tweak(self) -> None:
        """"Tweak live now": the live fix at once, on every track (the scheduler's pauses don't apply)."""
        self.tweak_requested = True

    def live_fix_tick(self) -> list[str]:
        log: list[str] = []
        now = self.clock()
        try:
            import livefix
        except ImportError as e:
            self.autofix = self.tweak_requested = False
            # Says the role it runs as, and what is lost, in words a volunteer can act on (U5).
            text = f"{self.who} is not keeping the tone: the add-on libraries are missing"
            self.fix_log.append(f"{time.strftime('%H:%M:%S')} Needs you: {text}")
            self.say_now("Needs you: " + text, "needs", hold=30.0)
            return [f"live fix off: {e}"]
        desk, an = self._seen
        info = self._info
        outs = an.get("outs", [])
        level = outs[0].get("short_lufs", -120.0) if outs else max([sh for _, _, _, sh, _ in info], default=-120.0)
        if self._changed_now:
            self.sched.material_changed(now)
            log.append("the material changed: no fix for 20 s")
        speech = self.nudge_mode and self.phase.speech
        instrument = {s["id"] for _, s, _, _, _ in info if s.get("role", "") not in VOCAL_ROLES}
        if self.nudge_mode:
            if self.nudge is None:
                self.nudge = livefix.Nudge(self.clock)
            self.sched.set_between(self.phase.phase == "between")
        fresh = self._probs_at != self._fetched_at          # the desk was read since the last scan (not every pass)
        if self.nudge_mode and fresh and (self.fix_thread is None or not self.fix_thread.is_alive()):
            self.nudge.observe(desk, now)               # the operator's hand on an effect is noticed here (left 10 min)
        if fresh:
            self._probs = livefix.scan_problems(desk, an, self.targets) if self.autofix else {}
            self._probs_at = self._fetched_at
        probs = self._probs
        # Preaching or announcements: no tone steps on instruments (plan §3.5); a voice may still be nudged.
        obs = {s["id"]: fixsched.TrackObs(s["name"], bool(on and tr.level is not None and short >= tr.level - 2.0)
                                          and not (speech and s["id"] in instrument),
                                          [] if speech and s["id"] in instrument else probs.get(s["id"], []))
               for _, s, tr, short, on in info}
        self.sched.update(now, obs)
        # A full EQ needs you while it is true (the scheduler says it once; the chip keeps it until a fix is made there).
        for key in [k for k in self.needs if k.startswith("eqfull:")]:
            if key[len("eqfull:"):] not in self.sched.eq_full:
                del self.needs[key]
        for tid, name in list(self.sched.eq_full.items()):
            self.needs[f"eqfull:{tid}"] = f"{name}: EQ is full"
        for m in self.sched.take_messages():
            self.fix_log.append(m)
            log.append(m)
            if m.startswith("Needs you"):
                self.say_now(m, "needs", hold=30.0)
            else:
                runs.progress("copilot", m, None, "done")
        if self.fix_thread is not None and self.fix_thread.is_alive():
            return log
        self.fix_thread = None
        trig = None
        if self.tweak_requested:
            trig = self.sched.force(now)
            if trig is not None:
                self.tweak_requested = False
        elif self.autofix and self.apply:
            trig = self.sched.due(now) or None
        if trig and speech:
            trig = [t for t in trig if t.track not in instrument] or None
        if trig and self.nudge_mode and all(t.between for t in trig) and level < fixsched.MaterialWatch.SILENT_LUFS:
            trig = None                              # a between-songs step needs something to listen to
        if trig:
            self.sched.started(now, trig)
            what = ", ".join(sorted({k for t in trig for k in t.kinds})) or "now"
            if self.nudge is not None:
                self.nudge.between = any(t.between for t in trig)
            self.set_chip(f"{self.who}: adjusting {', '.join(t.name for t in trig)} ({what})", "working")
            log.append("live fix: " + ", ".join(f"{t.name} ({'/'.join(t.kinds) or 'now'})" for t in trig))
            self.fix_thread = threading.Thread(target=self._fix_worker, args=(trig, bool(self.tweak_requested)), daemon=True,
                                               name="live-fix")
            self.fix_thread.start()
        else:
            self.settle_chip()
        return log

    def _fix_worker(self, trig: list, forced: bool) -> None:
        import livefix
        names = [t.name for t in trig if t.kinds] or None
        fixer = livefix.LiveFix(self.obs, client="copilot", kind="copilot-fix", targets=self.targets, hold=self.hold,
                                nudge=self.nudge if self.nudge_mode else None, who=self.who)
        ids = {t.name: t.track for t in trig}
        try:
            res = fixer.run(names, "Tweak live now" if forced else "")
        except Exception as e:  # a worker never takes the Copilot down
            self.sched.finished(self.clock(), {t.track: "none" for t in trig})
            self.fix_log.append(f"live fix stopped: {e}")
            self.hold(False)
            self.fix_ended = True
            return
        outcomes, kinds = {}, {}
        changed = set(res.plan.changes) if res.plan else set()
        eq_full = set(res.plan.eq_full) if res.plan else set()
        for t in trig:
            if t.name in changed:
                outcomes[t.track] = "rolled-back" if res.rolled_back else "applied"
                kinds[t.track] = sorted({v.kind for v in res.plan.verdicts if v.track == t.name and v.win})
            elif t.name in eq_full:
                outcomes[t.track] = "eq-full"            # something to fix, EQ full: rests 2 min, "Needs you" once
            else:
                outcomes[t.track] = "none"
        self.sched.finished(self.clock(), outcomes, kinds)
        self.fix_ended = True                       # the racks may have changed: the next pass reads the desk again
        stamp = time.strftime("%H:%M:%S")
        self.fix_log.append(f"{stamp} {res.text}")
        self.settle_chip()


def run_loop(pilot: CoPilot, interval: float, cycles: int = 0, sleep=time.sleep) -> int:
    """The passes. A pass that raises (anything but a lost desk or Ctrl+C) is a failed line and the next pass runs;
    MAX_FAILED_PASSES in a row stop it. Returns the exit code."""
    n = failed = 0
    said: dict[str, float] = {}
    while True:
        try:
            lines = pilot.step()
            failed = 0
        except (KeyboardInterrupt, ObsError):
            raise
        except Exception as e:
            failed += 1
            lines = []
            pilot.pass_failed(e, failed, failed >= MAX_FAILED_PASSES)
            if failed >= MAX_FAILED_PASSES:
                return 1
        now = getattr(pilot, "clock", time.monotonic)()
        for line in lines:
            # The same line is never printed twice inside LOG_REPEAT_S (a state that stays true says it once).
            if now - said.get(line, -1e9) >= LOG_REPEAT_S:
                said[line] = now
                print("  " + line, flush=True)
        if len(said) > 500:
            said = {k: v for k, v in said.items() if now - v < LOG_REPEAT_S}
        n += 1
        if cycles and n >= cycles:
            return 0
        sleep(interval)


def start_command_reader(pilot: CoPilot, stream=None) -> threading.Thread | None:
    """A daemon thread that reads the desk's one-line commands from stdin and hands them to the pilot (D6)."""
    stream = sys.stdin if stream is None else stream
    if stream is None:
        return None

    def read() -> None:
        # A raw os.read on the pipe, not the text wrapper: the wrapper's lock stays held while this thread waits,
        # and on Windows a main thread importing numpy at that moment froze for good (rig, 2026-11-27: the
        # Autopilot started by the desk never moved a fader). A test stream (not a real file) is read by lines.
        try:
            fd = stream.fileno()
        except (AttributeError, OSError, ValueError):
            fd = None
        try:
            if fd is None:
                for line in stream:
                    if line.strip():
                        pilot.submit(line)
                return
            pending = b""
            while True:
                chunk = os.read(fd, 4096)
                if not chunk:
                    return
                pending += chunk
                while b"\n" in pending:
                    line, pending = pending.split(b"\n", 1)
                    text = line.decode("utf-8", "replace").strip()
                    if text:
                        pilot.submit(text)
        except (OSError, ValueError):
            pass

    t = threading.Thread(target=read, daemon=True, name="commands")
    t.start()
    return t


def main(argv: list[str]) -> int:
    p = runs.CliParser(description="Auto Mix co-pilot for the Sound Desk.", kind="copilot")
    p.add_argument("--host", default="localhost")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    p.add_argument("--role", choices=("autopilot", "assist"), default="autopilot",
                   help="autopilot: the engineer that keeps the mix on the sound you chose (default); assist: only catches what "
                        "you can't get to in time and says what needs you")
    p.add_argument("--apply", action="store_true", help="move the faders (without it, only show what it would do)")
    import styles
    p.add_argument("--style", default="church-acoustic", choices=styles.names(), help="the mix style's levels (styles.py)")
    p.add_argument("--targets", help="learned targets: each part goes to its learned level against the lead")
    p.add_argument("--places", help="Autopilot Build's places (its --places-out): each track where it was built")
    p.add_argument("--live-fix", action="store_true",
                   help="the live fix starts by itself when a problem holds 30 s of loud playing (needs --apply, numpy, scipy)")
    p.add_argument("--tweak-now", action="store_true", help="run the live fix at once, then keep going")
    p.add_argument("--interval", type=runs.positive_float, default=0.5, help="seconds between passes (more than 0)")
    p.add_argument("--cycles", type=int, default=0, help="stop after this many passes (0: until Ctrl+C)")
    args = p.parse_args(argv)
    if args.cycles < 0:
        p.error("--cycles can't be negative")
    # The files the user named are read before anything starts: a missing one is a failed line, not a traceback.
    args.targets = styles.targets_file(args.style, args.targets)  # the style's own tone, unless one was named
    learned = runs.read_json_file(args.targets, "copilot").get("targets", {}) if args.targets else {}
    styles.apply(args.style)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    try:
        obs = Obs(args.host, args.port, args.password)
    except (OSError, ObsError) as e:
        runs.progress("copilot", f"Can't reach OBS at {args.host}:{args.port}: {e}", None, "failed")
        print(f"Can't reach OBS at {args.host}:{args.port}: {e}", file=sys.stderr)
        return 2
    pilot = CoPilot(obs, args.apply, args.interval, role=args.role)
    pilot.learned = learned
    pilot.style = args.style
    pilot.autofix = args.live_fix and args.role == "autopilot"      # the assistant never touches an effect
    pilot.targets = pilot.learned
    if args.tweak_now and args.role == "autopilot":
        pilot.request_tweak()
    if args.places:
        pilot.places_file = Path(args.places)  # read (and checked) on each pass: follow_build
    print(f"Auto Mix {pilot.who.lower()} " + ("(applying)" if args.apply else "(suggest only: nothing moves; --apply to move)"))
    # Everything the loop imports lazily (numpy, scipy and the tools that use them) is loaded BEFORE the reader thread
    # starts, so no import ever runs beside a thread blocked on stdin.
    for name in ("numpy", "scipy.signal", "scipy.io", "livefix", "detectors", "engine", "sounds"):
        try:
            __import__(name)
        except Exception:
            pass
    start_command_reader(pilot)
    code = 0
    try:
        code = run_loop(pilot, args.interval, args.cycles)
    except KeyboardInterrupt:
        print("stopped")
    except ObsError as e:
        print(f"Stopped: {e}", file=sys.stderr)
        return 1
    finally:
        if pilot.engine and args.apply:
            try:  # the engine's gains fold into the faders: the mix stays as it is
                obs.mixer("SetCopilot", {"on": False, "profile": "engineer" if args.role == "autopilot" else "assist",
                                         "phase": pilot.phase.phase})
            except (OSError, ObsError):
                pass
        obs.close()
    return code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
