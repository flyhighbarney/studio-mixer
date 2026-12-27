"""The Autopilot's start-up order (rule G7) and the single-track preset: `automix.py --mode start` and `--mode preset`.

`--mode start --apply [--learn 20]` (never while OBS is live; the Autopilot's start on a desk with no racks). One run
(BeginRun first, one Undo entry), every move a human fade (rule O8), progress lines of kind "build":

  2. Safe levels at once: AUX and presentation faders to 0 dB; kick, snare, cajon, tom, overheads, hi-hat and bass to
     -6 dB; every other labelled track to -6 + (its place - the loudest drums/bass place), inside [-30, 0] dB
     (presets.start_faders). The drums and bass are at -6 before anything else rises. This is the VOLUME. It is done
     FIRST (fix list 5, P3), so that no new rack ever plays at a 0 dB fader.
  1. Presets: every labelled track (not hands off) with an EMPTY rack gets its role's starting rack at once
     (presets.py), after the safe levels. Racks that already have devices are never replaced. Unlabelled tracks are
     skipped and counted: "Needs you: label N tracks".
  3. Listen --learn seconds on the input.
  4. Gain stage every track to the zero level (rules G1, G3-G5, unchanged: the existing planner and level_match).
     The new racks get their measured chain (their Gain ramps in); a rack that was already there only has its Gain set.
  5. All faders up together, slowly: one common lift in 0.5 dB fades (1 s each) until the master's short-term loudness
     is within 0.5 LU of the stream loudness, or a fader would pass +3 dB, or the master peak would pass the ceiling;
     never more than 12 dB. The master is read at EVERY step; the lift only goes up while there is sound (a silent or
     unreadable master waits, 60 s at most: then the faders stay where step 4 left them and the line says so).
  6. The master takes the rest (the existing master chain: EQ, glue compressor, limiter at the -3 dB ceiling).

`--mode preset --track NAME --apply [--replace]` gives one track its role's starting rack and its G7 fader (an AUX or
presentation track only gets its fader to 0 dB). Not while OBS is live ("label only: no effects change while OBS is
live"). A track that already has effects is refused ("this track already has effects: use Replace") unless --replace:
then the run removes the old devices and adds the new ones (tokened, one run), so ONE Undo puts the old effects back,
and if anything fails the run is rolled back with Undo: the old effects are never lost.

Whatever goes wrong (any exception, OBS going live, the run revoked), the run's OWN Undo entry is undone (found by its id,
never "the newest": that may be an earlier run's) and a failed line is printed; exit code 1.

Needs numpy and scipy (the measured chains). Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import sys
import time
from typing import Callable

import livechain
import mixbot
import mixprofile as mp
import presets
import runs
from obsws import ObsError

LIFT_STEP_DB = 0.5          # step 5: one common lift, raised this much per fade
LIFT_MAX_DB = 12.0
FADER_MAX_DB = 3.0          # no fader goes above this in the start
LOUDNESS_TOLERANCE_LU = 0.5
SETTLE_S = 0.5              # after a lift step's fade, before the meter is read
SILENCE_LUFS = -60.0        # a master reading at or under this (or not a number) is "no sound": the lift waits
HEARD_LUFS, HEARD_READS = -55.0, 6   # a track was heard in the listen: this many readings (0.25 s each) over this level
SOUND_WAIT_S = 60.0         # the lift gives up after this long without sound
SAY_EVERY_S = 10.0          # "listening" is said at most this often


PAN_FADE_S = 1.0            # a pan moves over this long (a human hand, not a jump)
BALANCE_LISTEN_S = 10.0     # step 4b: how long the parts are measured after gain staging
BALANCE_ANCHORS = ("kick", "cajon", "bass-guitar")   # step 4b keeps these at their G7 fader: the rest is set around them
BALANCE_PLAYING_LUFS = -60.0
LIFT_LISTEN_S = 8.0         # step 5: the master's loud part is measured this long before the lift (its target)
ANCHOR_PEAK_DB: float | None = -6.0   # rule H2: kick and bass together peak here (dBFS); None: the old fader lift
# A part that plays reads near the zero level (-20 LUFS) after gain staging: under PLAYED_LUFS, or more than RAISE_MOST_DB
# too quiet for its place, it isn't playing (the pastor's open mic while the band rehearses). It then keeps its fader and
# moves nobody else's (rehearsal 2026-12-27: such a mic wanted +38 dB, so the whole band came down 32 dB).
PLAYED_LUFS, RAISE_MOST_DB = -42.0, 12.0
REST_UNDER_DB = 10.0
STAGED_UNDER_DB = 2.0        # the 3 s reading of a loud part sits about this much under its 400 ms one
HELD_RAISE_MOST_DB = 3.0    # step 4b raises a held part (mixbot.NOT_RIDDEN) at most this much; lowering is free
# A part that only plays in bursts (toms), balanced against the kick: this much lower than the loudness places say. The
# owner pulled the toms down by hand 11-14 dB (rig run 13) and again 11-13 dB once they were gain staged by their hits
# (run 14, 2026-11-28): fills are short and loud, so a place by loudness puts their hits far over the kit.
BURST_UNDER_DB = 12.0


MASTER_GAIN_RANGE_DB = (-6.0, 15.0)   # step 6: the master limiter's gain the start may set
MASTER_HEARD_LUFS = -35.0              # a master under this is not the band
MASTER_GAIN_STEP_DB = 1.0              # ... in steps this big, MASTER_GAIN_STEP_S apart (no jump on the stream)
MASTER_GAIN_STEP_S = 0.5


def master_gain_to_aim(obs, run, aim: float, am) -> float | None:
    """Step 6 when the kick and bass set the faders (H2): the master's loud part over LIFT_LISTEN_S, and the master
    limiter's gain moved so the loud part sits at the aim (the ceiling stays the limiter's). The gain's change, or None
    when the master never played or ends in no limiter. The Copilot's ride then holds it (M5)."""
    desk = obs.mixer("GetDesk")["desk"]
    devs = ((desk.get("outs") or [{}])[0]).get("devices") or []
    if not devs or devs[-1].get("type") != "limiter":
        return None
    at = len(devs) - 1
    gain = float((devs[-1].get("params") or {}).get("gain", 0.0))
    loud = master_loud(obs, run, LIFT_LISTEN_S)
    if loud is None or loud < MASTER_HEARD_LUFS:      # the band has stopped: never turned up for its noise
        return None
    lo, hi = MASTER_GAIN_RANGE_DB
    target = max(lo, min(hi, gain + (aim - loud)))
    print(f"  the master's loud part: {loud:.1f} LUFS: its limiter gain {gain:+.1f} -> {target:+.1f} dB")
    strip = {"kind": "out", "index": 0}
    g = gain
    while abs(target - g) > 0.05:
        g = g + max(-MASTER_GAIN_STEP_DB, min(MASTER_GAIN_STEP_DB, target - g))
        _guard(obs, run)
        am.set_params(obs, strip, at, {"gain": round(g, 2)}, run)
        if not run.wait(MASTER_GAIN_STEP_S):
            run.check()
    return target - gain


def master_has_limiter(desk: dict) -> bool:
    """The Master ends in a Limiter (switched on): it holds the stream ceiling itself."""
    devs = ((desk.get("outs") or [{}])[0]).get("devices") or []
    return bool(devs) and devs[-1].get("type") == "limiter" and devs[-1].get("on", True) is not False


def master_loud(obs, run, seconds: float) -> float | None:
    """The master's loud part (power mean of the loudest quarter of its short-term readings) over `seconds`, or None
    when it never played."""
    vals: list[float] = []
    for _ in range(max(1, int(seconds / 0.5))):
        short, _peak = _master(obs)
        if short is not None:
            vals.append(short)
        if not run.wait(0.5):
            run.check()
    if len(vals) < 4:
        return None
    top = sorted(vals)[int(len(vals) * 0.75):] or vals[-1:]
    return 10 * math.log10(sum(10 ** (v / 10) for v in top) / len(top))


def listen_levels(obs, run, desk: dict, seconds: float, sleep: Callable, clock: Callable,
                  peaks: dict[str, float] | None = None) -> dict[str, float]:
    """Each track's level after its rack (the Analyzer's post_short_lufs, 3 s, K-weighted: what the track bots ride)
    over `seconds`, as the power mean of its loudest quarter of playing readings (rule G4: the loud part).
    {track name: LUFS}; a track that never played is left out."""
    name_of = {s.get("id"): s["name"] for s in desk.get("tracks", [])}
    seen: dict[str, list[float]] = {}
    pk: dict[str, list[float]] = {}
    t0 = clock()
    while clock() - t0 < seconds:
        for t in obs.mixer("GetAnalysis").get("tracks", []):
            v = t.get("post_short_lufs", t.get("short_lufs"))
            n = name_of.get(t.get("id"))
            if n and isinstance(v, (int, float)) and math.isfinite(v) and v > BALANCE_PLAYING_LUFS:
                seen.setdefault(n, []).append(float(v))
                p = t.get("post_peak_db", t.get("peak_db"))
                if isinstance(p, (int, float)) and math.isfinite(p) and p > -100:
                    pk.setdefault(n, []).append(float(p))
        if not run.wait(0.5):
            run.check()
    out = {}
    for n, vals in seen.items():
        if len(vals) >= 4:
            top = sorted(vals)[int(len(vals) * 0.75):] or vals[-1:]
            out[n] = 10 * math.log10(sum(10 ** (v / 10) for v in top) / len(top))
    if peaks is not None:
        peaks.clear()
        for n, vals in pk.items():
            if len(vals) >= 4:
                vals = sorted(vals)
                peaks[n] = vals[max(0, int(round(len(vals) * 0.95)) - 1)]   # the loud hits (95th percentile)
    return out


def fill_rests(tracks: list[dict], loud: dict[str, float], peaks: dict[str, float], staged: dict[str, float],
               staged_peaks: dict[str, float] | None = None) -> list[str]:
    """A part that rests while the balance is measured (the lead between songs) reads as its mic's bleed. One that reads
    REST_UNDER_DB under the level its Gain was set for (`staged`, from the listen before) counts at that level (and peak)
    instead; toms (short fills) and an anchor whose peak isn't known are left out. Changes loud and peaks; returns the
    parts' names."""
    rested = []
    for s in tracks:
        n = s["name"]
        if n not in staged or loud.get(n, -120.0) >= staged[n] - REST_UNDER_DB:
            continue
        rested.append(n)
        peaks.pop(n, None)
        loud.pop(n, None)
        peak = (staged_peaks or {}).get(n)
        if s.get("role") == "tom" or (s.get("role") in BALANCE_ANCHORS and peak is None):
            continue
        loud[n] = staged[n]
        if peak is not None:
            peaks[n] = peak
    return rested


def balance_targets(tracks: list[dict], loud: dict[str, float], learned: dict | None = None,
                    peaks: dict[str, float] | None = None, room: frozenset | set = frozenset()) -> tuple[dict[str, float], list[str]]:
    """Step 4b's faders: {name: dB} so that every measured part sits at its place against the lead (the same places the
    runner sends: mixprofile.track_levels with a second lead as SECOND_LEAD, a learned mix's level_lu first), around the
    anchors (BALANCE_ANCHORS) kept where they are. Toms (never ridden) and hands-off tracks are left alone. If a fader
    would pass FADER_MAX_DB, every fader (the anchors too) comes down by the excess, so the balance holds. `room`: open
    mics that may only have heard the room: they keep their fader and never move the others. Pure."""
    notes: list[str] = []
    loud = {n: v for n, v in loud.items() if v > PLAYED_LUFS}
    role_of = {}
    for s in tracks:
        r = s.get("role", "")
        if not r or presets.hands_off(r):
            continue
        role_of[s["name"]] = mp.SECOND_LEAD if s.get("second_lead") else r
    leads = [n for n, r in role_of.items() if r in ("lead-vocal", "speech")]
    singers = [n for n in leads if role_of[n] == "lead-vocal"]
    if not leads or not any(n in loud for n in singers or leads):
        return {}, ["balance: the lead did not sing while measuring; the faders stay as they are"]
    place = mp.track_levels(role_of, leads)
    for n, r in role_of.items():
        lt = (learned or {}).get(r) or {}
        if lt.get("level_lu") is not None and n not in leads:
            place[n] = float(lt["level_lu"])
    fader = {s["name"]: float(s.get("volume", 0.0)) for s in tracks}
    fader_now = dict(fader)
    anchors = [n for n, r in role_of.items() if r in BALANCE_ANCHORS and n in loud and n in fader and n in place]
    # Rule H2 (owner, 2026-11-28: the -6 dB is the PEAK the kick and bass reach, not their fader): together they peak at
    # ANCHOR_PEAK_DB after gain staging and their faders (their peaks summed, as when they hit at once). Both move by one
    # amount; everything else is set around them by its place.
    anchor_move = 0.0
    hit = [peaks[a] + fader[a] for a in anchors if peaks and a in peaks] if ANCHOR_PEAK_DB is not None else []
    if hit:
        together = 20 * math.log10(sum(10 ** (p / 20) for p in hit))
        anchor_move = ANCHOR_PEAK_DB - together
        notes.append(f"balance: kick and bass peak together at {together:.1f} dBFS, set to {ANCHOR_PEAK_DB:g} dBFS "
                     f"(their faders {anchor_move:+.1f} dB)")
        for a in anchors:
            fader[a] = fader[a] + anchor_move
    level = {n: loud[n] + fader[n] for n in loud if n in fader}
    if anchors:
        ref = sum(level[a] - place[a] for a in anchors) / len(anchors)
    else:
        sung = [n for n in singers or leads if n in level]
        ref = 10 * math.log10(sum(10 ** (level[n] / 10) for n in sung))
    want: dict[str, float] = {}
    idle = [n for n, r in role_of.items() if n in place and n not in loud and n in fader and r not in mixbot.NOT_RIDDEN]
    for n, r in role_of.items():
        if n not in place or n in anchors:
            continue
        if n in loud:
            want[n] = place[n] + ref - loud[n]
            was = fader_now[n] + anchor_move      # where its fader goes with the kick and bass
            if r in mixbot.NOT_RIDDEN and want[n] > was + HELD_RAISE_MOST_DB:
                # A held part (the kit) that read quiet while measuring (rig run 10: the snare in a soft passage read
                # 9 dB low) is never pushed far up: nothing would bring it back down when the band comes in.
                notes.append(f"balance: {n} held to +{HELD_RAISE_MOST_DB:g} dB (it read {want[n] - was:+.1f} dB low "
                             f"while measuring; a held part is never pushed far up)")
                want[n] = was + HELD_RAISE_MOST_DB
            elif n in singers:
                want[n] = min(want[n], was + RAISE_MOST_DB)
            elif want[n] > was + RAISE_MOST_DB or n in room:
                del want[n]
                idle.append(n)
        elif r in mixbot.NOT_RIDDEN and anchors:
            # A part that only plays in bursts (toms) and was silent while measuring: balanced once against the kick
            # (both gain staged to the same zero level), never ridden afterwards (rig run 9: lifted to +3 dB unbalanced).
            a = next((x for x in anchors if role_of[x] in ("kick", "cajon")), anchors[0])
            want[n] = fader[a] + place[n] - place[a] - BURST_UNDER_DB
    if anchor_move:
        for a in anchors:
            want[a] = fader[a]
    lo = presets.FADER_RANGE_DB[0]
    top = max(want.values(), default=-120.0)
    if top > FADER_MAX_DB:
        shift = top - FADER_MAX_DB
        want = {n: v - shift for n, v in want.items()}
        for a in anchors:
            want[a] = fader[a] - shift
        notes.append(f"balance: every fader {shift:.1f} dB lower so none passes +{FADER_MAX_DB:g} dB (the balance holds"
                     + (f"; the kick and bass peak at {ANCHOR_PEAK_DB - shift:.1f} dBFS)" if anchor_move else ")"))
    # Not heard: beside the others, it moves by what they all moved.
    all_moved = anchor_move - (top - FADER_MAX_DB if top > FADER_MAX_DB else 0.0)
    want.update({n: min(fader_now[n], fader_now[n] + all_moved) for n in idle if all_moved < 0})
    if idle:
        notes.append("balance: " + ", ".join(sorted(idle)) + " not heard: not balanced")
    want = {n: round(max(lo, min(FADER_MAX_DB, v)), 2) for n, v in want.items()}
    moved = sorted(((n, want[n] - fader_now[n]) for n in want if abs(want[n] - fader_now[n]) >= 0.5), key=lambda x: -abs(x[1]))
    if moved:
        notes.append("balance: " + ", ".join(f"{n} {d:+.1f} dB" for n, d in moved))
    return want, notes


def wav_channels(path: str) -> int:
    """A WAV file's channel count (0 when it is not a readable WAV): a stem's input."""
    try:
        with open(path, "rb") as f:
            head = f.read(4096)
    except OSError:
        return 0
    at = head.find(b"fmt ")
    if head[:4] != b"RIFF" or at < 0 or at + 12 > len(head):
        return 0
    return int.from_bytes(head[at + 10:at + 12], "little")


def fader_roles(tracks: list[dict]) -> dict[str, str]:
    """{name: role} for the start-up faders: a second lead (obsws's `second_lead`) as mixprofile.SECOND_LEAD, so it
    starts just under the lead (rule L11)."""
    return {s["name"]: (mp.SECOND_LEAD if s.get("second_lead") else s.get("role", "")) for s in tracks}


def stereo_tracks(desk: dict) -> set[str]:
    """Tracks that carry their own left and right: two input channels, or a stem whose WAV has two."""
    out = set()
    for s in desk.get("tracks", []):
        inp = s.get("input") or {}
        ch = int(inp.get("channels") or 0)
        dev = str(inp.get("device") or "")
        if ch == 0 and dev.lower().endswith((".wav", ".wave")):
            ch = wav_channels(dev)
        if ch >= 2:
            out.add(s["name"])
    return out


def pan_items(desk: dict) -> list[dict]:
    """The start's pans as plan items: every labelled track (not hands off) still at the centre gets its place."""
    tracks = [s for s in desk.get("tracks", []) if s.get("role") and not presets.hands_off(s["role"])]
    roles = {s["name"]: s["role"] for s in tracks}
    leads = [n for n, r in roles.items() if r == "lead-vocal"]
    pans = mp.decide_pans(roles, leads, stereo_tracks(desk))
    items = []
    for s in tracks:
        want = float(pans.get(s["name"], 0.0))
        if abs(float(s.get("pan", 0.0))) < 1e-6 and abs(want) >= 0.01:
            items.append(runs.item(s.get("id") or s["name"], "pan", want, ramp=PAN_FADE_S))
    return items


def fade_for(delta_db: float) -> float:
    """The human fade of a move (rule O8): at least 1 s, 2 s up to 4 dB, 3 s up to 8 dB, then 0.25 s a dB."""
    return max(1.0, mixbot.human_fade_seconds(delta_db))


def fail(text: str) -> int:
    runs.progress("build", text, None, "failed")
    print(text, file=sys.stderr, flush=True)
    return 1


def _desk(obs) -> dict:
    return obs.mixer("GetDesk").get("desk") or {}


def _guard(obs, run) -> dict:
    """Before every step and every move: the run must be alive and OBS must not be live. Returns the desk it read."""
    run.check()
    desk = _desk(obs)
    if desk.get("live"):
        raise runs.RunError("OBS went live")
    return desk


def _undone_text(result: str) -> str:
    return {"undone": " (what it had set is undone)", "nothing": " (nothing had been changed)"}.get(
        result, " (the desk could not say what to undo: look at Undo in the list)")


def _master(obs) -> tuple[float | None, float | None]:
    """The master's short-term loudness and peak, None when it is not a number or is silence (-120)."""
    out = (obs.mixer("GetAnalysis").get("outs") or [{}])[0]
    short, peak = out.get("short_lufs"), out.get("peak_db")
    short = float(short) if isinstance(short, (int, float)) and not isinstance(short, bool) and math.isfinite(short) else None
    peak = float(peak) if isinstance(peak, (int, float)) and not isinstance(peak, bool) and math.isfinite(peak) else None
    if short is not None and short <= SILENCE_LUFS:
        short = None
    return short, peak


def fader_items(desk: dict, targets: dict[str, float], *, down_first: bool = True) -> tuple[list[dict], float]:
    """PlanItems moving the faders to `targets` ({name: dB}) with human fades, and the time they take. The drums and
    bass (and every fader going down, and AUX / presentation) start at once; the others that RISE start after them."""
    by = {s["name"]: s for s in desk.get("tracks", [])}
    first, later = [], []
    for name, to in targets.items():
        s = by.get(name)
        if s is None:
            continue
        cur = float(s.get("volume", 0.0))
        if abs(to - cur) < 0.05:
            continue
        role = s.get("role", "")
        group = first if (role in presets.START_DRUM_BASS_ROLES or presets.hands_off(role) or to < cur or not down_first) else later
        group.append((s, cur, to))
    items, t_first = [], 0.0
    for s, cur, to in first:
        f = fade_for(to - cur)
        t_first = max(t_first, f)
        items.append(runs.item(s.get("id") or s["name"], "volume", to, ramp=f, start=0.0))
    t_all = t_first
    for s, cur, to in later:
        f = fade_for(to - cur)
        items.append(runs.item(s.get("id") or s["name"], "volume", to, ramp=f, start=t_first + 0.5))
        t_all = max(t_all, t_first + 0.5 + f)
    return items, t_all


def listen_input(obs, run, seconds: float, sleep: Callable, clock: Callable) -> dict:
    """Step 3: the Analyzer for `seconds`, the way automix.listen does, with a clock the tests can move. Returns the last
    analysis with each track's 400 ms loudness history (`momentary_history`)."""
    obs.mixer("GetAnalysis", {"reset": True})
    t0 = clock()
    end = t0 + seconds
    history: dict[str, list[float]] = {}
    said = -1e9
    analysis: dict = {}
    while clock() < end:
        sleep(0.25)
        run.check()
        analysis = obs.mixer("GetAnalysis")
        for t in analysis.get("tracks", []):
            history.setdefault(t.get("id"), []).append(t.get("momentary_lufs", -120.0))
        if clock() - said >= SAY_EVERY_S:
            said = clock()
            run.progress(f"Start: listening to the band ({max(0.0, end - clock()):.0f} s left)",
                         0.25 + 0.25 * min(1.0, (clock() - t0) / seconds), "listening")
    analysis = obs.mixer("GetAnalysis")
    analysis["momentary_history"] = history
    return analysis


def not_heard(desk: dict, analysis: dict) -> str | None:
    """Why the listen is no use for a set-up (None: it is): nobody played, or the labelled lead never sang. Setting up on
    silence would report "Done" with nothing measured, and the desk would never offer the set-up again."""
    heard = {tid: sum(isinstance(v, (int, float)) and v > HEARD_LUFS for v in h) >= HEARD_READS
             for tid, h in (analysis.get("momentary_history") or {}).items()}
    labelled = [s for s in desk.get("tracks", []) if s.get("role") and not presets.hands_off(s["role"])]
    if labelled and not any(heard.get(s.get("id")) for s in labelled):
        return "nobody was heard: play and sing, then press Autopilot again"
    leads = [s for s in labelled if s["role"] == "lead-vocal" and not s.get("second_lead")]
    if leads and not any(heard.get(s.get("id")) for s in leads):
        return f"{leads[0]['name']} (the lead vocal) was not heard: sing with the band, then press Autopilot again"
    return None


def start(obs, args, rules: dict, targets_file: dict | None, am, *, sleep: Callable = time.sleep,
          clock: Callable = time.monotonic) -> int:
    """The G7 start-up order. `am` is the automix module (apply_chains, plan_chains, level_match, master_chain)."""
    import styles
    from engine import make_plans
    desk = _desk(obs)
    if desk.get("live"):
        return fail("Start: not while OBS is live (effects and levels would jump on air). Take over with the Autopilot instead.")
    tracks = desk.get("tracks", [])
    roles = {s["name"]: s.get("role", "") for s in tracks}
    labelled = [s for s in tracks if s.get("role") and not presets.hands_off(s["role"])]
    unlabelled = [s["name"] for s in tracks if not s.get("role")]
    if not labelled:
        return fail("Start: no track has a label yet (click a strip's icon to say what it is)")
    style = getattr(args, "style", None)
    targets = (targets_file or {}).get("targets") if targets_file else None
    levels = presets.start_faders(fader_roles(tracks))
    if not args.apply:
        print("Only a plan: nothing changed. Add --apply to start.")
        for s in labelled:
            print(f"  {s['name']} [{s['role']}]: " + ("starting rack" if not s.get("devices") else "rack kept") +
                  f", fader {levels.get(s['name'], float(s.get('volume', 0.0))):+.1f} dB")
        if unlabelled:
            print(f"  Needs you: label {len(unlabelled)} tracks")
        return 0
    try:
        run = runs.Run(obs, "autopilot", "build", sleep=sleep, clock=clock).begin()
    except runs.RunError as e:
        return fail(f"Start didn't begin: {e}")
    # The Undo list as the run found it (a run's own entry only exists after its first committed write): its own entry is
    # the one that is new, if the run fails.
    before = runs.undo_ids(obs)
    was_on = None
    try:
        was_on = bool(obs.mixer("GetCopilot").get("on", True))
    except ObsError:
        pass
    try:
        obs.mixer("SetCopilot", {"on": False})        # its gains fold into the faders; the start sets them anew
    except ObsError:
        pass
    summary: dict = {"racks": 0, "lift": 0.0, "master": None, "notes": []}
    try:
        _start_steps(obs, run, args, rules, targets_file, targets, am, desk, levels, labelled, unlabelled, style, styles,
                     make_plans, summary, sleep, clock)
        return 0
    except Exception as e:                     # anything: a half-built desk is never left (P2)
        try:
            result = runs.undo_own(obs, before)
        except Exception as e2:
            result = "unknown"
            print(f"  Undo failed: {e2}", file=sys.stderr, flush=True)
        return fail(f"Start stopped: {e}{_undone_text(result)}")
    finally:
        if was_on is not False:
            try:
                obs.mixer("SetCopilot", {"on": True})
            except ObsError:
                pass
        run.end()


def _start_steps(obs, run, args, rules, targets_file, targets, am, desk, levels, labelled, unlabelled, style, styles,
                 make_plans, summary, sleep, clock) -> None:
    # 2. Safe levels at once (first, so that no new rack plays at a 0 dB fader): the drums and the bass at -6 dB, then the rest.
    run.progress("Start: safe levels", 0.05, "working")
    fresh = _guard(obs, run)
    items, took = fader_items(fresh, levels)
    if items:
        got = run.apply_plan(items, "Start: safe levels", live=False, desk=fresh)
        for sk in got["skipped"]:
            print(f"  the desk skipped: {sk}")
        if not run.wait(took + 0.5):
            run.check()
    # 1. Presets: an empty rack gets the role's starting rack; a rack with devices is never replaced.
    mine: set[str] = set()
    run.progress("Start: starting sounds", 0.15, "working")
    desk = _guard(obs, run)
    for i, s in enumerate(desk["tracks"]):
        role = s.get("role", "")
        if not role or presets.hands_off(role) or s.get("devices"):
            continue
        made = presets.preset_plan(i, s["name"], role, style)
        if made is None:
            continue
        _guard(obs, run)
        am.apply_chains(obs, [made], False, run)
        mine.add(s["name"])
    summary["racks"] = len(mine)
    if unlabelled:
        print(f"  Needs you: label {len(unlabelled)} tracks")
    # 1b. Pans (2026-11-27: nothing panned the desk in the engine's path): the kit, the guitars, the keys and the BGVs
    #     each get their place (mixprofile.decide_pans). Only tracks still in the centre move: a pan you set is yours.
    run.progress("Start: panning", 0.2, "working")
    desk = _guard(obs, run)
    pitems = pan_items(desk)
    if pitems:
        got = run.apply_plan(pitems, "Start: panning", live=False, desk=desk)
        for sk in got["skipped"]:
            print(f"  the desk skipped: {sk}")
        if not run.wait(PAN_FADE_S + 0.2):
            run.check()
    # 3. Listen on the input.
    run.progress(f"Start: listening to the band ({args.learn:.0f} s)", 0.25, "listening")
    analysis = listen_input(obs, run, float(args.learn), sleep, clock)
    missing = not_heard(desk, analysis)
    if missing:
        raise runs.RunError(missing)
    # 4. Gain stage every track to the zero level (rules G1, G3-G5, unchanged).
    run.progress("Start: gain staging", 0.55, "working")
    fresh = _guard(obs, run)
    plans = make_plans(fresh, analysis, rules, {}, False, targets)
    styles.add_eq(plans)
    chains = am.plan_chains(fresh, analysis, plans, targets or {})
    new_racks, gains = [], {}
    old_gain: list[tuple] = []
    for p, chain in chains:
        if p.name in mine:
            chain = [(sl, k, dict(pr), w) for sl, k, pr, w in chain]
            gi = next((n for n, c in enumerate(chain) if c[0] == "gain"), None)
            target = 0.0
            if gi is None:
                chain.insert(0, ("gain", "utility", {"gain": 0.0}, "gain: 0 dB (no change needed)"))
            else:
                target = float(chain[gi][2]["gain"])
                chain[gi][2]["gain"] = 0.0           # the rack comes in at 0 dB; the Gain ramps in below
            gains[p.name] = target
            new_racks.append((p, chain, target))
        else:
            gain = next((float(c[2]["gain"]) for c in chain if c[0] == "gain"), 0.0)
            old_gain.append((p, gain))
    if new_racks:
        _guard(obs, run)
        am.apply_chains(obs, [(p, c) for p, c, _ in new_racks], False, run)
    fresh = _guard(obs, run)
    by = {s["name"]: s for s in fresh["tracks"]}
    gitems, g_took = [], 0.0
    for p, chain, target in new_racks:
        at = next((k for k, d in enumerate(by[p.name].get("devices", [])) if d.get("type") == "utility"), None)
        if at is not None and abs(target) >= 0.05:
            f = fade_for(target)
            g_took = max(g_took, f)
            gitems.append(runs.item(by[p.name].get("id") or p.name, "param", target, device=at, param="gain", ramp=f, type="utility"))
    for p, target in old_gain:
        s = by.get(p.name)
        at = next((k for k, d in enumerate((s or {}).get("devices", [])) if d.get("type") == "utility"), None)
        if at is None:
            summary["notes"].append(f"{p.name}: its rack has no Gain, so it was not gain staged")
            print(f"  {p.name}: its rack has no Gain: not gain staged (your rack is kept as it is)")
            continue
        cur = float(s["devices"][at].get("params", {}).get("gain", 0.0))
        if abs(target - cur) >= 0.05:
            f = fade_for(target - cur)
            g_took = max(g_took, f)
            gitems.append(runs.item(s.get("id") or p.name, "param", target, device=at, param="gain", ramp=f, type="utility"))
    if gitems:
        got = run.apply_plan(gitems, "Start: gain staging", live=False, desk=fresh)
        for sk in got["skipped"]:
            print(f"  the desk skipped: {sk}")
        if not run.wait(g_took + 0.5):
            run.check()
    if new_racks:
        _guard(obs, run)
        match = [(p, [(sl, k, ({**pr, "gain": t} if sl == "gain" else pr), w) for sl, k, pr, w in c]) for p, c, t in new_racks]
        am.level_match(obs, match, run, sleep=sleep, clock=clock)
    # 4b. Balance by measurement (2026-11-28, rig runs: the safe faders and the riding places disagreed by up to 10 dB,
    #     so right after the 30 s hold the bots pulled the BGVs down 5-10 dB and some parts pumped). Each part's level
    #     after its rack is measured on the loud part of BALANCE_LISTEN_S, and its fader set so it sits at its place
    #     against the lead, exactly as the track bots will measure it; the kick and bass stay the anchor (-6 dB).
    run.progress(f"Start: balancing the band ({BALANCE_LISTEN_S:.0f} s)", 0.7, "listening")
    desk_b = _guard(obs, run)
    peaks: dict[str, float] = {}
    loud = listen_levels(obs, run, desk_b, BALANCE_LISTEN_S, sleep, clock, peaks)
    room_ids = am.room_mics(desk, analysis)
    room = {s["name"] for s in desk["tracks"] if s.get("id") in room_ids}
    set_gain = {**gains, **{p.name: g for p, g in old_gain if any(d.get("type") == "utility" for d in by.get(p.name, {}).get("devices", []))}}
    staged, staged_peaks = {}, {}
    listen_peak = {t.get("id"): t.get("peak_db") for t in analysis.get("tracks", [])}
    for s in desk["tracks"]:
        heard = livechain.loud_loudness((analysis.get("momentary_history") or {}).get(s.get("id")), HEARD_READS / 4)
        if heard is not None and s["name"] in set_gain and s["name"] not in room:
            staged[s["name"]] = heard + set_gain[s["name"]] - STAGED_UNDER_DB
            top = listen_peak.get(s.get("id"))
            if isinstance(top, (int, float)) and math.isfinite(top) and top > -100:
                staged_peaks[s["name"]] = top + set_gain[s["name"]]
    rested = fill_rests(desk_b["tracks"], loud, peaks, staged, staged_peaks)
    if rested:
        print("  balance: " + ", ".join(rested) + " rested while measuring: the level from the listen counts")
    want, notes = balance_targets(desk_b["tracks"], loud, targets or {}, peaks, room)
    peak_set = any(n.startswith("balance: kick and bass peak together") for n in notes)
    for n in notes:
        print(f"  {n}")
    if want:
        bitems, b_took = fader_items(desk_b, want, down_first=False)
        if bitems:
            got = run.apply_plan(bitems, "Start: balance", live=False, desk=desk_b)
            for sk in got["skipped"]:
                print(f"  the desk skipped: {sk}")
            if not run.wait(b_took + 0.5):
                run.check()
    # 5. All the faders up together, slowly. The master is read at EVERY step; the lift only goes up while there is sound.
    run.progress("Start: bringing the faders up together", 0.75, "working")
    desk5 = _guard(obs, run)
    base = {s["name"]: float(s.get("volume", 0.0)) for s in desk5["tracks"]
            if s.get("role") and not presets.hands_off(s["role"])}
    id_of = {s["name"]: s.get("id") or s["name"] for s in desk5["tracks"]}
    aim = float(mp.STREAM["lufs"])
    ceiling = float(mp.STREAM["ceiling_db"])
    lift = 0.0
    step_s = fade_for(LIFT_STEP_DB)
    if peak_set:
        # Rule H2 (owner, 2026-11-28): the kick and bass peak at -6 dBFS and every fader is set around them; lifting the
        # faders together would push them past it. The master's gain takes the loudness instead (step 6).
        print("  the faders stay where the kick and bass peak at -6 dBFS; the master takes the loudness")
    silent_since: float | None = None
    said_wait = -1e9
    # The lift's target from the master's LOUD PART over LIFT_LISTEN_S (2026-11-28 rig run 11: read at one loud moment,
    # the lift was 0 dB and the stream sat 3-4 dB under -14 LUFS through the verses): how much the loud part is under the
    # aim. A master that never played keeps the old way (the lift waits for sound, below).
    # A Master that already ends in its limiter holds the ceiling itself (2026-11-28 rig run 12: its output peak sat at
    # -3 dB, so this guard stopped the lift at 0 dB though the loud part was 2.7 LU under the aim). Without one, the
    # peak guard below keeps the old way.
    limited = master_has_limiter(desk5)
    loud_master = master_loud(obs, run, LIFT_LISTEN_S) if not peak_set else None
    lift_target = None if loud_master is None else max(0.0, min(LIFT_MAX_DB, aim - loud_master))
    if lift_target is not None:
        print(f"  the master's loud part: {loud_master:.1f} LUFS ({aim - loud_master:+.1f} LU to the aim): lift up to {lift_target:.1f} dB")
    while not peak_set:
        short, peak = _master(obs)
        if short is None:                                  # silence, or no reading: never raise on it
            now = clock()
            if silent_since is None:
                silent_since = now
                print("  the lift waits: no sound on the master yet")
            if now - silent_since >= SOUND_WAIT_S:
                text = f"no sound for {SOUND_WAIT_S:.0f} s: the faders were left at {lift:.1f} dB of lift (as step 4 left them)" \
                    if lift == 0.0 else f"no sound for {SOUND_WAIT_S:.0f} s: the lift stopped at {lift:.1f} dB"
                summary["notes"].append(text)
                print(f"  Needs you: {text}")
                break
            if now - said_wait >= SAY_EVERY_S:
                said_wait = now
                run.progress(f"Start: waiting for sound before raising the faders ({max(0.0, SOUND_WAIT_S - (now - silent_since)):.0f} s left)",
                             0.75, "working")
            if not run.wait(1.0):
                run.check()
            _guard(obs, run)
            continue
        silent_since = None
        if not limited and peak is not None and peak > ceiling:   # the last step passed the ceiling: back one
            if lift > 0.0:
                lift = max(0.0, lift - LIFT_STEP_DB)
                _guard(obs, run)
                run.apply_plan([runs.item(id_of[n], "volume", v + lift, ramp=step_s, start=0.0) for n, v in base.items()],
                               "Start: back under the ceiling", live=False)
                run.wait(step_s)
            print(f"  lift stops at {lift:.1f} dB: the master peak reached the {ceiling:g} dB ceiling")
            break
        reached = (lift >= lift_target - LOUDNESS_TOLERANCE_LU) if lift_target is not None else             (short >= aim - LOUDNESS_TOLERANCE_LU)
        if reached or lift >= LIFT_MAX_DB - 1e-9:
            break
        nxt = lift + LIFT_STEP_DB
        if any(v + nxt > FADER_MAX_DB + 1e-9 for v in base.values()):
            print(f"  lift stops at {lift:.1f} dB: a fader would pass +{FADER_MAX_DB:g} dB")
            break
        if not limited and peak is not None and peak + LIFT_STEP_DB > ceiling:   # the next step would pass the ceiling
            print(f"  lift stops at {lift:.1f} dB: the master peak is at the {ceiling:g} dB ceiling")
            break
        _guard(obs, run)                                   # OBS must not have gone live since the last step
        run.apply_plan([runs.item(id_of[n], "volume", v + nxt, ramp=step_s, start=0.0) for n, v in base.items()],
                       "Start: levels up", live=False)
        if not run.wait(step_s + SETTLE_S):
            run.check()
        lift = nxt
    summary["lift"] = lift
    # 6. The master takes the rest.
    run.progress("Start: the master takes the rest", 0.9, "working")
    am.master_chain(obs, obs.mixer("GetAnalysis"), targets_file, rules, run)
    parts = [f"{summary['racks']} starting sounds", f"levels up {lift:.1f} dB together"]
    moved = master_gain_to_aim(obs, run, aim, am)
    if not peak_set and moved is not None and abs(moved) >= 0.5:
        parts.append(f"the master {moved:+.1f} dB to {aim:g} LUFS")
    if peak_set:
        parts = [f"{summary['racks']} starting sounds", "kick and bass set by their peaks (rule H2)",
                 (f"the master {moved:+.1f} dB to {aim:g} LUFS" if moved is not None else "the master as it was (no sound to judge)")]
    if unlabelled:
        run.progress(f"Needs you: label {len(unlabelled)} tracks (the rest is set up: " + ", ".join(parts) + ")", 1.0, "needs-you", undo=True)
    else:
        run.progress("Done: " + ", ".join(parts), 1.0, "done", undo=True)


# ---------------------------------------------------------------- one track

def find_track(desk: dict, ref: str) -> dict | None:
    for s in desk.get("tracks", []):
        if ref in (s.get("id"), s.get("name")):
            return s
    return None


def preset_track(obs, args, rules: dict, am, *, sleep: Callable = time.sleep, clock: Callable = time.monotonic) -> int:
    """`--mode preset --track X [--replace] --apply`: the role's starting rack and the G7 fader for one track."""
    desk = _desk(obs)
    s = find_track(desk, args.track or "")
    if s is None:
        return fail(f"Preset: no track called {args.track!r} on the desk")
    role = s.get("role", "")
    if not role:
        return fail(f"Preset: {s['name']} has no label yet (click its icon to say what it is)")
    if desk.get("live"):
        return fail("label only: no effects change while OBS is live")
    roles = {t["name"]: t.get("role", "") for t in desk["tracks"]}
    level = presets.start_faders(fader_roles(desk["tracks"])).get(s["name"])
    hands = presets.hands_off(role)
    old = list(s.get("devices") or [])
    made = None if hands else presets.preset_plan(desk["tracks"].index(s), s["name"], role, getattr(args, "style", None))
    if old and made is not None and not args.replace:
        return fail(f"Preset: this track already has effects: use Replace ({s['name']} keeps its rack)")
    if not args.apply:
        print(f"Only a plan: nothing changed. {s['name']} [{role}]: " + ("fader to 0 dB (hands off)" if hands else
              ("starting rack, fader " + (f"{level:+.1f} dB" if level is not None else "as it is"))) + ". Add --apply to do it.")
        return 0
    try:
        run = runs.Run(obs, "autopilot", "build", sleep=sleep, clock=clock).begin()
    except runs.RunError as e:
        return fail(f"Preset didn't begin: {e}")
    before = runs.undo_ids(obs)
    try:
        run.progress(f"Preset: {s['name']}", 0.1, "working")
        _guard(obs, run)
        if made is not None:
            strip = {"kind": "track", "index": desk["tracks"].index(s)}
            for at in range(len(old) - 1, -1, -1):                   # --replace: the old devices go first, highest first
                run.structure("RemoveDevice", {"strip": strip, "device": at})
            am.apply_chains(obs, [made], False, run)
        if level is not None:
            fresh = _guard(obs, run)
            items, took = fader_items(fresh, {s["name"]: level}, down_first=False)
            if items:
                got = run.apply_plan(items, f"Preset: {s['name']}", live=False, desk=fresh)
                for sk in got["skipped"]:
                    print(f"  the desk skipped: {sk}")
                run.wait(took)
        run.progress(f"Done: {s['name']} " + ("fader at 0 dB" if hands else "has its starting sound"), 1.0, "done", undo=True)
        return 0
    except Exception as e:  # anything failing rolls the whole run back: the old effects are never lost
        try:
            undone = _undone_text(runs.undo_own(obs, before))
        except Exception as e2:
            undone = f" (and Undo failed: {e2})"
        return fail(f"Preset stopped: {e}{undone}")
    finally:
        run.end()


def run_mode(obs, args, rules: dict, targets_file: dict | None, mode: str, am, **kw) -> int:
    if mode == "start":
        return start(obs, args, rules, targets_file, am, **kw)
    return preset_track(obs, args, rules, am, **kw)
