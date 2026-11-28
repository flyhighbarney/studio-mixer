"""Sounds...: tell Auto Mix what you hear, and it makes the same fix (plan §8b.2).

  python sounds.py --strip Sam --word boxy --amount bit
  python sounds.py --strip Keys --word muddy --amount clearly --targets learned.json
  python sounds.py --remember            store the last box fix for its singer (the banner's "Remember for ...")

Auto Mix can't hear "boxy" or "like a phone call", but it can make the fix when asked. Fixed words, never free
text, so it can't misread you live:

  boxy    a narrow fixed resonance in 500-800 Hz, else a broad build-up there against the role's target (T9)
  phone   (thin) cuts under 300 Hz eased to at most -3 dB, presence boosts at 1.2-5 kHz removed (T10, T4)
  muddy   200-400 Hz against the role's target: a wide cut
  harsh   a narrow resonance in 2.5-5 kHz (the lead: inside the 2 dB intelligibility cap); more de-essing only
          if a de-esser is on the rack
  dull    9-16 kHz against the role's target: the air shelf up
  boomy   80-200 Hz against the role's target: the high-pass up, else a low shelf down
  wet / dry   the strip's reverb send 2 or 4 dB
  buried / loud   the Copilot's place for the strip 1.5 or 3 dB (the fader stays yours)

How it hears: 40 s of the strip BEFORE its rack (so it judges the source, not its own earlier fixes), and it reads
what the rack already does at each frequency, so every move is net of the rack. Limits (the desk enforces them
again): "a bit" 3 dB, "clearly" 5 dB a move; at most 9 dB of cut at one frequency across the whole rack, Build's
cuts counted; the existing band within 1/3 octave first, else a free band, else "all 8 EQ bands are in use". It
never adds an effect. When it isn't sure it says so and changes nothing. Every move is one ApplyPlan with a ramp,
the no-harm check and Undo.

Needs numpy and scipy for the audio words. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import eqplan  # noqa: E402
import limits  # noqa: E402
import runs  # noqa: E402
import singers  # noqa: E402
from obsws import Obs, ObsError  # noqa: E402

LISTEN_S = 40.0
RAMP_S = 2.0
CHECK_S = 10.0
AUDIO_WORDS = ("boxy", "phone", "muddy", "harsh", "dull", "boomy")
SEND_WORDS = ("wet", "dry")
PLACE_WORDS = ("buried", "loud")
WORDS = AUDIO_WORDS + SEND_WORDS + PLACE_WORDS
ALIASES = {"thin": "phone", "phone / thin": "phone", "phone/thin": "phone", "too wet": "wet", "too dry": "dry",
           "too loud": "loud", "too-wet": "wet", "too-dry": "dry", "too-loud": "loud", "a bit": "bit"}
AMOUNTS = ("bit", "clearly")
INTELLIGIBILITY_CUT_DB = limits.LIVE["lead_presence_cut_db"]
VOCAL = ("lead-vocal", "bgv", "choir", "speech")


def normalise_word(word: str) -> str:
    w = ALIASES.get(word.strip().lower(), word.strip().lower())
    if w not in WORDS:
        raise ValueError(f"no word {word!r}: use one of {', '.join(WORDS)}")
    return w


def normalise_amount(amount: str) -> str:
    a = ALIASES.get(amount.strip().lower(), amount.strip().lower())
    if a not in AMOUNTS:
        raise ValueError(f"no amount {amount!r}: use 'bit' or 'clearly'")
    return a


@dataclass
class SoundsPlan:
    word: str
    amount: str
    changes: dict[int, dict] = field(default_factory=dict)       # {device index: {param: value}}
    sends: list[tuple[int, float]] = field(default_factory=list)  # (return index, new dB)
    offset_db: float = 0.0                                        # the Copilot's place for the strip
    says: list[str] = field(default_factory=list)                 # what it did and measured
    unsure: str = ""                                              # why it changed nothing
    finding: dict | None = None                                   # a box finding, for "Remember for ..."
    summary: str = ""

    @property
    def ok(self) -> bool:
        return bool(self.changes or self.sends or self.offset_db)


def rack_cut_fn(devices: list[dict]) -> Callable[[float], float]:
    import livefix
    return lambda hz: livefix.eq_cut_at(devices, hz)


def eq_bands_all(devices: list[dict]) -> list[dict]:
    return [b for d in devices if d.get("type") == "eq8" and d.get("on", True) for b in limits.eq_bands_of(d["params"])]


# ---------------------------------------------------------------- the words

def plan_phone(devices: list[dict], amount_db: float) -> tuple[dict, list[str]]:
    """T10 and T4: ease every cut under 300 Hz to at most -3 dB and take presence boosts out (1.2-5 kHz)."""
    changes: dict[int, dict] = {}
    says: list[str] = []
    for at, d in enumerate(devices):
        if d.get("type") != "eq8" or not d.get("on", True):
            continue
        for b in limits.eq_bands_of(d["params"]):
            if not b["on"]:
                continue
            shape = limits.SHAPE_NAMES.get(b["type"], "bell")
            n = b["n"]
            if shape in ("bell", "low-shelf") and b["freq"] <= 300 and b["gain"] < -3.0:
                ease = min(amount_db, -3.0 - b["gain"])
                changes.setdefault(at, {})[f"a{n}_gain"] = round(b["gain"] + ease, 2)
                says.append(f"chest: {b['gain']:+.1f} -> {b['gain'] + ease:+.1f} dB at {b['freq']:.0f} Hz")
            elif shape in ("bell", "high-shelf") and 1200 <= b["freq"] <= 5000 and b["gain"] > 0.05:
                new = max(0.0, b["gain"] - amount_db)
                changes.setdefault(at, {})[f"a{n}_gain"] = round(new, 2)
                says.append(f"presence: {b['gain']:+.1f} -> {new:+.1f} dB at {b['freq']:.0f} Hz")
    return changes, says


def plan_boomy(devices: list[dict], amount: str, cut_db: float) -> tuple[dict, list[str]]:
    """The high-pass up (1/3 or 1/2 octave), else a low shelf down."""
    octave = {"bit": 1 / 3, "clearly": 1 / 2}[amount]
    for at, d in enumerate(devices):
        if d.get("type") != "eq8" or not d.get("on", True):
            continue
        for b in limits.eq_bands_of(d["params"]):
            if b["on"] and b["type"] in (0, 1) and b["freq"] < 250:
                new = min(250.0, b["freq"] * 2 ** octave)
                if new > b["freq"] + 1:
                    return {at: {f"a{b['n']}_freq": round(new, 1)}}, [f"high-pass {b['freq']:.0f} -> {new:.0f} Hz"]
    ch, claims, refused = eqplan.apply_moves(devices, [("low-shelf", 160.0, -cut_db, 0.71)], live=False,
                                             cut_cap_db=limits.REQUEST["cut_cap_db"])
    if not claims:
        return {}, refused
    return ch, [f"low shelf {c.applied_db:+.1f} dB at 160 Hz" for c in claims]


def plan_audio(word: str, amount: str, ctx, others_x: list, targets: dict, corrections: list[dict] | None = None,
               room: str = "") -> SoundsPlan:
    """An audio word on one strip: measures before the rack, plans net of the rack. ctx is a livefix.Ctx."""
    import detectors
    import livefix
    import rackmodel as rm
    import simulate as sim
    plan = SoundsPlan(word, amount)
    amt = limits.REQUEST["amount_db"][amount]
    devices = ctx.devices
    if not any(d.get("type") == "eq8" for d in devices) and word != "harsh":
        plan.unsure = f"{ctx.name}: no EQ on the rack to tweak (it never adds one)"
        return plan
    if rm.loudness(ctx.x, ctx.rate) < -60:
        plan.unsure = f"Couldn't hear {ctx.name}" + (" sing." if ctx.role in VOCAL else " play.")
        return plan
    scan = detectors.Scan(ctx.x, ctx.rate, others_x, need_pitch=ctx.role in VOCAL)
    centres = list(sim.CENTRES)
    shape = (targets.get(ctx.role) or {}).get("shape")
    cut_at = rack_cut_fn(devices)
    if scan.frames == 0:
        plan.unsure = f"Couldn't hear {ctx.name}: too little audio"
        return plan

    def claim_moves(moves, why):
        ch, claims, refused = eqplan.apply_moves(devices, moves, live=False, cut_cap_db=limits.REQUEST["cut_cap_db"])
        if not claims:
            plan.unsure = f"{ctx.name}: " + ("; ".join(refused) or "nothing fits inside the limits")
            return
        plan.changes = ch
        plan.says += [f"{why}: {c.applied_db:+.1f} dB (band {c.band}, {c.how})" for c in claims]

    if word == "boxy":
        f = detectors.box(scan, centres, shape, cut_at)
        if f.kind == "not-sure":
            plan.unsure = f"{ctx.name}: not sure ({f.why})"
            return plan
        if not f.found:
            plan.unsure = f"{ctx.name}: {f.why}"
            return plan
        already = cut_at(f.hz)
        net = min(amt, max(0.0, amt - already)) if f.kind == "narrow" else min(amt, max(0.0, f.prominence_db - already))
        if net < singers.MIN_NET_CUT_DB:
            plan.unsure = f"{ctx.name}: the rack already cuts {already:.1f} dB at {f.hz:.0f} Hz"
            return plan
        claim_moves([("bell", f.hz, -round(net, 1), f.q)], f"box cut at {f.hz:.0f} Hz ({f.why})")
        if plan.changes:
            plan.finding = {"hz": f.hz, "cut_db": round(net, 1), "q": f.q, "prominence_db": f.prominence_db, "kind": f.kind}
            plan.summary = f"box cut {net:.1f} dB at {f.hz:.0f} Hz"
        return plan
    if word == "harsh":
        f = detectors.narrow_in(scan, 2500.0, 5000.0, "harsh")
        ess = detectors.ess_spike_db(ctx.x, ctx.rate)
        moves = []
        if f.found:
            net = amt
            if ctx.role == "lead-vocal":
                net = max(0.0, min(amt, INTELLIGIBILITY_CUT_DB - cut_at(f.hz)))
                if net < singers.MIN_NET_CUT_DB:
                    plan.says.append(f"the lead's 1-4 kHz is already cut as far as intelligibility allows ({INTELLIGIBILITY_CUT_DB:g} dB)")
                    net = 0.0
            if net >= singers.MIN_NET_CUT_DB:
                moves.append(("bell", f.hz, -round(net, 1), f.q))
        if moves:
            claim_moves(moves, f"harsh: narrow cut at {f.hz:.0f} Hz")
        if ess >= 9.0:
            for at, d in enumerate(devices):
                if d.get("type") == "deesser" and "threshold" in d["params"] and limits.request_param_allowed("deesser", "threshold"):
                    thr = float(d["params"]["threshold"])
                    plan.changes.setdefault(at, {})["threshold"] = round(thr - amt, 1)
                    plan.says.append(f"more de-essing: threshold {thr:+.1f} -> {thr - amt:+.1f} dB (esses spike {ess:.1f} dB)")
                    break
        if not plan.changes and not plan.unsure:
            plan.unsure = f"{ctx.name}: " + (f.why if not f.found else "nothing to change inside the limits")
        if plan.changes:
            plan.summary = "harsh: " + "; ".join(plan.says)
        return plan
    if word == "phone":
        pre = rm.band_levels(ctx.x, ctx.rate)
        post = rm.band_levels(rm.render_rack(ctx.x, ctx.rate, devices)[0], ctx.rate)
        sel = [i for i, c in enumerate(centres) if 150 <= c <= 300]
        loss = float((pre[sel] - post[sel]).mean())
        plan.says.append(f"chest (150-300 Hz) after the rack is {loss:+.1f} dB against the singer's own level before it")
        ch, says = plan_phone(devices, amt)
        if not ch:
            plan.unsure = (f"{ctx.name}: the rack has no cut deeper than 3 dB under 300 Hz and no presence boost; "
                           "the thinness is in the source (its register or the mic)")
            return plan
        plan.changes, plan.says = ch, plan.says + says
        plan.summary = "phone: " + "; ".join(says)
        return plan
    # The words judged against the role's target.
    if shape is None:
        plan.unsure = f"{ctx.name}: not sure (no learned target for {ctx.role or 'this strip'} to compare against)"
        return plan
    if word == "muddy":
        ex, hz, why = detectors.band_excess_db(scan, centres, shape, 200.0, 400.0)
        if why:
            plan.unsure = f"{ctx.name}: not sure ({why})"
            return plan
        net_ex = ex - cut_at(hz)
        if net_ex < 1.0:
            plan.unsure = f"{ctx.name}: 200-400 Hz isn't over the role's target (try Boxy?)" if ex < 1.0 else \
                f"{ctx.name}: the rack already cuts {cut_at(hz):.1f} dB at {hz:.0f} Hz"
            return plan
        claim_moves([("bell", hz, -round(min(amt, net_ex), 1), 1.4)], f"muddy: wide cut at {hz:.0f} Hz ({ex:.1f} dB over the target)")
        plan.summary = f"muddy: wide cut at {hz:.0f} Hz"
        return plan
    if word == "boomy":
        ex, hz, why = detectors.band_excess_db(scan, centres, shape, 80.0, 200.0)
        if why:
            plan.unsure = f"{ctx.name}: not sure ({why})"
            return plan
        if ex < 2.0:
            plan.unsure = f"{ctx.name}: 80-200 Hz isn't clearly over the role's target"
            return plan
        ch, says = plan_boomy(devices, amount, min(amt, ex))
        if not ch:
            plan.unsure = f"{ctx.name}: " + "; ".join(says or ["nothing fits inside the limits"])
            return plan
        plan.changes, plan.says = ch, plan.says + [f"boomy ({ex:.1f} dB over the target): " + "; ".join(says)]
        plan.summary = "boomy: " + "; ".join(says)
        return plan
    if word == "dull":
        ex, hz, why = detectors.band_excess_db(scan, centres, shape, 9000.0, 16000.0)
        if why:
            plan.unsure = f"{ctx.name}: not sure ({why})"
            return plan
        if ex > -2.0:
            plan.unsure = f"{ctx.name}: 9-16 kHz isn't clearly under the role's target"
            return plan
        claim_moves([("high-shelf", 10000.0, amt, 0.71)], f"dull: air shelf up ({-ex:.1f} dB under the target)")
        plan.summary = f"dull: air shelf +{amt:g} dB"
        return plan
    plan.unsure = f"no measure for {word}"
    return plan


def plan_send(word: str, amount: str, strip: dict, desk: dict) -> SoundsPlan:
    """Too wet / too dry: the strip's reverb send moves 2 or 4 dB."""
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    plan = SoundsPlan(word, amount)
    step = limits.REQUEST["send_db"][amount] * (1 if word == "wet" else -1)
    returns = desk.get("returns", [])
    sends = {int(s.get("index", -1)): float(s.get("db", -100.0)) for s in strip.get("sends", []) if isinstance(s, dict)}
    want = None
    bus = vocal_bus_of(strip.get("role", ""))
    if bus:
        want = next((k for k, r in enumerate(returns) if r.get("name") == VOCAL_REVERB[bus]["name"]), None)
    if want is None:
        want = next((i for i, db in sends.items() if db > -99), None)
    if want is None:
        plan.unsure = f"{strip.get('name')}: no reverb send to move (it never adds one)"
        return plan
    cur = sends.get(want, -100.0)
    new = max(-100.0, min(0.0, (-24.0 if cur <= -99 and step > 0 else cur) + step))
    if cur <= -99 and step < 0:
        plan.unsure = f"{strip.get('name')}: the send is already off"
        return plan
    plan.sends = [(want, round(new, 1))]
    name = returns[want].get("name", f"return {want + 1}") if want < len(returns) else f"return {want + 1}"
    plan.says = [f"send to {name}: {cur:+.1f} -> {new:+.1f} dB"]
    plan.summary = f"{'wetter' if step > 0 else 'drier'}: send {new:+.1f} dB"
    return plan


def plan_place(word: str, amount: str, strip: dict) -> SoundsPlan:
    plan = SoundsPlan(word, amount)
    if strip.get("role") == "lead-vocal":
        plan.unsure = f"{strip.get('name')} is the lead: everything is placed against it. Move the others with Too loud / Buried."
        return plan
    step = limits.REQUEST["place_db"][amount] * (1 if word == "buried" else -1)
    plan.offset_db = step
    plan.says = [f"the Copilot's place for {strip.get('name')} moves {step:+.1f} dB (the fader stays yours)"]
    plan.summary = f"{'brought up' if step > 0 else 'pulled back'} {abs(step):g} dB in the Copilot's place"
    return plan


# ---------------------------------------------------------------- the run

def items_for(plan: SoundsPlan, strip_id: str, devices: list[dict], ramp: float = RAMP_S) -> tuple[list[dict], list[str]]:
    """The plan as PlanItems; a parameter that isn't on the request whitelist is dropped and said."""
    items: list[dict] = []
    dropped: list[str] = []
    for at, params in plan.changes.items():
        dtype = devices[at]["type"]
        for pid, val in params.items():
            if not limits.request_param_allowed(dtype, pid):
                dropped.append(f"{dtype}.{pid} is not on the request list")
                continue
            r = 0.0 if pid.endswith("_type") or pid.endswith("_on") else ramp
            items.append(runs.item(strip_id, "param", float(val), device=at, param=pid, ramp=r, type=dtype))
    for idx, db in plan.sends:
        items.append(runs.item(strip_id, "send", db, send=idx, ramp=1.0))
    return items, dropped


def find_strip(desk: dict, ref: str) -> tuple[int, dict] | None:
    for i, s in enumerate(desk.get("tracks", [])):
        if ref in (s.get("id"), s.get("name")):
            return i, s
    low = ref.lower()
    for i, s in enumerate(desk.get("tracks", [])):
        if str(s.get("name", "")).lower() == low:
            return i, s
    return None


def run_sounds(obs, ref: str, word: str, amount: str, *, targets: dict | None = None, seconds: float = LISTEN_S,
               dry_run: bool = False, client: str = "sounds", say: Callable | None = None, sleep: Callable = time.sleep,
               clock: Callable = time.monotonic, singer: str = "", mic: str = "", room: str = "",
               corrections_path: Path | None = None, check_s: float = CHECK_S, hold: Callable | None = None,
               heartbeat_s: float = runs.HEARTBEAT_S) -> dict:
    """One Sounds request end to end. Returns {"state", "text", "plan", "applied", "rolled_back"}."""
    word, amount = normalise_word(word), normalise_amount(amount)
    say = say or runs.progress
    out = {"state": "done", "text": "", "plan": None, "applied": False, "rolled_back": False}

    def finish(state: str, text: str, undo: bool = False, **extra):
        out["state"], out["text"] = state, text
        say("sounds", text, 1.0 if state == "done" else None, state, undo, **extra) if extra else \
            say("sounds", text, 1.0 if state == "done" else None, state, undo)
        return out

    desk = (obs.mixer("GetDesk").get("desk") or {})
    found = find_strip(desk, ref)
    if not found:
        return finish("failed", f"No track called {ref!r} on the desk")
    index, strip = found
    name = strip.get("name", ref)
    sid = strip.get("id") or name
    # A device the desk reports as null (a plug-in that did not load) stays as a placeholder, never touched (W9).
    devices = [{"type": (d or {}).get("type") or "", "on": (d or {}).get("on", True), "params": dict((d or {}).get("params") or {})}
               for d in (strip.get("devices") or [])]
    singer = singer or singers.singer_of(strip)
    run = None
    rec = None
    try:
        if word in PLACE_WORDS:
            plan = plan_place(word, amount, strip)
        elif word in SEND_WORDS:
            plan = plan_send(word, amount, strip, desk)
        else:
            run0 = (runs.NoRun if dry_run else runs.Run)(obs, client, "sounds", heartbeat_s=heartbeat_s, say=say, sleep=sleep,
                                                         clock=clock)  # a dry run takes no lease (K9)
            run = run0.begin()
            if hold:
                hold(True)
            run.progress(f"Listening to {name}: {seconds:.0f} s" + (" (Sounds: " + word + ")"), 0.0, "listening")
            import listen
            import livefix
            rec = listen.record(obs, seconds, "pre", sleep=sleep, clock=clock, check=run.check,
                                tick=lambda got, total: run.progress(f"Listening to {name}: {total:.0f} s", 0.7 * got / max(total, 1e-9), "listening"))
            if not rec.ok or name not in rec.files:
                return finish("failed", f"Couldn't hear {name}: nothing changed ({rec.why or 'it was not recorded'})")
            cap = rec.files[name]
            ctx = livefix.Ctx(sid, name, strip.get("role") or cap.role, singer, float(strip.get("volume", 0.0)), devices,
                              cap.x, cap.rate, index)
            others = [c.x for n, c in rec.files.items() if n != name and c.x is not None and not c.out]
            plan = plan_audio(word, amount, ctx, others, targets or {}, singers.load(corrections_path), room)
        out["plan"] = plan
        if not plan.ok:
            return finish("needs-you", plan.unsure or "Nothing changed")
        if dry_run:
            return finish("done", "Dry run: " + "; ".join(plan.says))
        if word in PLACE_WORDS:
            new = singers.add_place_offset(name, plan.offset_db)
            plan.says.append(f"its place is now {new:+.1f} dB from the style's")
            try:
                on = obs.mixer("GetCopilot").get("on", False)
            except Exception:
                on = False
            text = "Done: " + plan.summary + ("" if on else " (the Copilot is off: it takes effect when it runs)")
            return finish("done", text, False)
        items, dropped = items_for(plan, sid, devices)
        if not items:
            return finish("needs-you", "Nothing changed (" + "; ".join(dropped or ["no change inside the limits"]) + ")")
        if run is None:
            run = runs.Run(obs, client, "sounds", heartbeat_s=heartbeat_s, say=say, sleep=sleep, clock=clock).begin()
        run.progress(f"Adjusting {name}: {plan.summary}", 0.8, "working")
        baseline = {}
        try:
            for t in obs.mixer("GetAnalysis").get("tracks", []):
                if t.get("id") == sid:
                    baseline[name] = float(t.get("post_peak_db", -120.0))
        except Exception:
            pass
        got = run.apply_plan(items, f"Sounds: {word} ({amount})", live=False, desk=desk)
        out["applied"] = got["sent"] > 0
        run.wait(RAMP_S)
        import livefix
        harm = livefix.check_no_harm(obs, run, {name: sid}, baseline, check_s, sleep, clock)
        if harm:
            try:
                run.undo()
            except Exception as e:
                harm += f" (Undo failed: {e})"
            out["rolled_back"] = True
            return finish("needs-you", f"Rolled back: {harm}")
        if plan.finding is not None:
            # Kept for "Remember for <singer>": only that button stores it (rule P4).
            singers.last_fix_path().parent.mkdir(parents=True, exist_ok=True)
            singers.last_fix_path().write_text(json.dumps({"singer": singer, "channel": name, "mic": mic or str(strip.get("mic", "")),
                                                           "room": room, "finding": plan.finding, "when": time.strftime("%Y-%m-%d %H:%M:%S")},
                                                          indent=1), encoding="utf-8")
        extra = {"remember": singer} if (plan.finding is not None and singer) else {}
        return finish("done", "Done: " + (plan.summary or "; ".join(plan.says)), True, **extra)
    except runs.RunError as e:
        return finish("failed", f"Stopped: {e}")
    except ObsError as e:
        return finish("failed", f"Stopped: {e}")
    finally:
        if hold and word in AUDIO_WORDS:
            hold(False)
        if rec is not None:
            rec.cleanup()
        if run is not None:
            run.end()


def remember_last(path: Path | None = None, corrections_path: Path | None = None, say: Callable | None = None) -> bool:
    """"Remember for <singer>": stores the last box fix (singers.last_fix_path) as a stamped correction."""
    say = say or runs.progress
    try:
        last = json.loads((path or singers.last_fix_path()).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        say("sounds", "Nothing to remember: no box fix was made", None, "failed", False)
        return False
    who = last.get("singer") or ""
    if not who:
        say("sounds", "Set the strip's singer first, then it can remember", None, "needs-you", False)
        return False
    corr = singers.stamp(who, last.get("channel", ""), last.get("mic", ""), last.get("room", ""), last["finding"])
    singers.remember(corr, corrections_path)
    say("sounds", f"Remembered for {who}: box cut at {corr['hz']:.0f} Hz (checked again next time)", 1.0, "done", False)
    return True


def main(argv: list[str]) -> int:
    p = runs.CliParser(description="Sounds...: tell Auto Mix what you hear.", kind="sounds")
    p.add_argument("--host", default="localhost")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    p.add_argument("--strip", help="the track's name or id")
    p.add_argument("--word", help="one of: " + ", ".join(WORDS))
    p.add_argument("--amount", default="bit", help="bit (3 dB) or clearly (5 dB)")
    p.add_argument("--targets", help="learned targets (learn.py), for the words judged against a role's target")
    p.add_argument("--seconds", type=runs.positive_float, default=LISTEN_S, help="seconds to listen (more than 0)")
    p.add_argument("--singer", default="")
    p.add_argument("--mic", default="")
    p.add_argument("--room", default="")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--remember", action="store_true", help="store the last box fix for its singer")
    p.add_argument("--client", default="sounds")
    args = p.parse_args(argv)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    if args.remember:
        return 0 if remember_last() else 1
    if not args.strip or not args.word:
        p.error("--strip and --word are needed")  # a failed line and exit code 2
    try:
        normalise_word(args.word)
        normalise_amount(args.amount)
    except ValueError as e:
        runs.progress("sounds", str(e), None, "failed")
        return 2
    targets = runs.read_json_file(args.targets, "sounds").get("targets", {}) if args.targets else {}
    try:
        obs = Obs(args.host, args.port, args.password)
    except (OSError, ObsError) as e:
        runs.progress("sounds", f"Can't reach OBS at {args.host}:{args.port}: {e}", None, "failed")
        return 2
    try:
        res = run_sounds(obs, args.strip, args.word, args.amount, targets=targets, seconds=args.seconds, dry_run=args.dry_run,
                         client=args.client, singer=args.singer, mic=args.mic, room=args.room)
        if res["plan"]:
            for line in res["plan"].says:
                print("  " + line)
        return 0 if res["state"] != "failed" else 1
    finally:
        obs.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
