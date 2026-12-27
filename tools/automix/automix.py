"""Auto EQ for Studio Mixer.

Listens to every track through the Analyzer, then sets each track's EQ from
its role's rules (rules.json): the high-pass, the cuts the track needs, the
boosts, and the pair rules between tracks (the lead vocal's pocket, the
vocal's warmth, the kick and bass sandwich…).

  python automix.py                 listen 20 s, show what it would do
  python automix.py --apply         ...and do it
  python automix.py --learn 40 --apply --pan
  python automix.py --voice "Pastor=male" --voice "Sarah=female"

Give each track a role first: right-click its strip on the Sound Desk, Role.
OBS must be running with obs-websocket on (Tools, WebSocket Server
Settings). The password comes from --password or OBS_WEBSOCKET_PASSWORD.

What it changes, with --apply only: the first EQ Eight on each track with
a role (one is added at the start of the rack if there's none; its bands
are replaced), and the pan with --pan. With --chain it sets each track's
whole rack instead, in one order (livechain.py): gain or gate, subtractive
EQ, compressor, additive EQ, saturation, air (only the slots the part
needs), an instrument's own reverb last; vocals send to two shared reverb
returns, "Lead Room" (room) and "BGV Hall" (hall), added if missing; and
the lead's faint delay on a delay return. Devices already there are reused
and moved into place, managed leftovers removed (an old de-esser, a vocal's
own reverb; hosted plug-ins stay), so running it again changes nothing.

  python automix.py --targets my-targets.json --chain --apply

The options (--mode):
  eq       Auto EQ only (the default): each track's first EQ.
  full     Auto Mix, full control: every rack built in the chain order,
           the shared vocal reverbs added, leftovers removed (= --chain).
  fix      Auto Mix, fix what is there: retunes only the effects already on
           each rack (EQ, compressor, gate, saturation, air, an
           instrument's reverb) and the sends to vocal reverbs that already
           exist; never adds, removes or moves anything, and lists what Full
           would add.
  build    Autopilot Build (buildmix.py): Full's racks (every track gain
           staged first), then the desk records every track for --capture
           seconds and the Autopilot builds the mix inside, one part at a
           time: kick and bass to -6 dBFS first, then each part to its place
           with its ears on (make room for the lead, bring up a buried part,
           keep the bus under -3 dBFS). The faders and carve cuts go to the
           desk once, then the Master is set from the built mix. The desk
           plays on as it was while it builds. Needs numpy and scipy.
  copilot  the live co-pilot (copilot.py): keeps the levels on the rules
           while the band plays; the other options set the racks once.
  tweak    the live fix (livefix.py): listens 30 s before the racks, fixes only what is clearly off in the
           effects already there, checks 10 s, rolls back on harm ("Tweak live now"). Without --apply it only
           plans and judges (livefix.py --dry-run).
  sounds   Sounds... (sounds.py): --strip NAME --word boxy|phone|muddy|harsh|dull|boomy|wet|dry|buried|loud
           --amount bit|clearly.
  start    the Autopilot's start-up order (startup.py, rule G7), never while OBS is live: starting sounds on the empty
           racks, safe faders (drums and bass at -6 dB), listen --learn s, gain stage, all faders up together to the
           stream loudness, the master takes the rest. One run, one Undo.
  preset   one track's starting rack and G7 fader (--track NAME or id; --replace swaps a rack that has effects, in
           one run: one Undo brings the old effects back, a failure rolls it all back). Not while live.

  python automix.py --mode fix --targets my-targets.json --apply
  python automix.py --mode copilot --apply

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from engine import SHAPES, EQ_BANDS, Plan, make_plans  # noqa: E402
from mixprofile import HANDS_OFF_ROLES  # noqa: E402
from obsws import Obs, ObsError  # noqa: E402
import runs  # noqa: E402


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = runs.CliParser(description="Auto EQ for Studio Mixer (the Sound Desk).", kind="build")
    p.add_argument("--host", default="localhost")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    p.add_argument("--rules", default=str(HERE / "rules.json"), help="the rulebook (default: rules.json here)")
    p.add_argument("--learn", type=runs.positive_float, default=20, help="seconds to listen before deciding (default 20)")
    p.add_argument("--keep", action="store_true", help="keep what the Analyzer heard before (no fresh start)")
    p.add_argument("--apply", action="store_true", help="set the EQs (without it, only show the plan)")
    p.add_argument("--pan", action="store_true", help="also pan by role (lead vocal, kick, bass, snare to the centre)")
    p.add_argument("--voice", action="append", default=[], metavar="NAME=male|female",
                   help="a vocal track's voice, instead of guessing it from the sound")
    p.add_argument("--targets", metavar="JSON",
                   help="targets learned from a mix made by ear (each track's EQ takes it toward how it sounded there)")
    p.add_argument("--chain", action="store_true",
                   help="set each track's whole rack in order (gain/gate, cut EQ, compressor, boost EQ, saturation, "
                        "air; instruments keep their reverb), the shared vocal reverbs (lead: room, BGVs: hall) and "
                        "the lead's faint delay: livechain.py")
    p.add_argument("--capture", type=runs.positive_float, default=20.0, help="build: seconds the desk records (default 20)")
    p.add_argument("--places-out", metavar="JSON", help="build: write the built places here (copilot.py --places)")
    p.add_argument("--track", help="preset: the track's name or id")
    p.add_argument("--replace", action="store_true",
                   help="preset: replace the effects the track already has (one run, one Undo); without it a track "
                        "with effects is refused")
    p.add_argument("--mode", choices=("eq", "full", "fix", "build", "copilot", "tweak", "sounds", "start", "preset"), default=None,
                   help="eq: Auto EQ only (default); full: Auto Mix with full control (= --chain); fix: Auto Mix "
                        "retuning only what is already on each rack; copilot: the live co-pilot (copilot.py)")
    import styles as _styles
    p.add_argument("--style", default="church-acoustic", choices=_styles.names(),
                   help="the mix style: its levels, compression, reverbs, saturation, air and EQ direction "
                        "(styles.py; church-acoustic = the owner's own rules)")
    p.add_argument("--strip", help="sounds: the track's name or id")
    p.add_argument("--word", help="sounds: boxy, phone, muddy, harsh, dull, boomy, wet, dry, buried or loud")
    p.add_argument("--amount", default="bit", help="sounds: bit (3 dB) or clearly (5 dB)")
    p.add_argument("--seconds", type=runs.positive_float, default=None,
                   help="tweak and sounds: seconds to listen (tweak: 30, sounds: 40 by default)")
    p.add_argument("--dry-run", action="store_true", help="tweak and sounds: plan and judge only, take no lease, change nothing")
    p.add_argument("--client", default=None, help="tweak and sounds: the name the desk shows for the run")
    p.add_argument("--singer", default="", help="sounds: the track's singer (for Remember)")
    p.add_argument("--remember", action="store_true", help="sounds: store the last box fix for its singer")
    p.add_argument("--save", metavar="FILE", help="save what was measured (desk + analysis) as JSON")
    p.add_argument("--offline", metavar="FILE", help="plan from a saved file instead of OBS (never applies)")
    p.add_argument("--json", action="store_true", help="print the plan as JSON")
    return p.parse_args(argv)


def describe(m) -> str:
    if m.shape.startswith("low-cut") or m.shape.startswith("high-cut"):
        what = f"{m.shape:<12} {m.hz:>6.0f} Hz"
    else:
        what = f"{m.shape:<12} {m.hz:>6.0f} Hz {m.gain:+5.1f} dB  Q {m.q:.2f}"
    return f"{what}   {m.why}"


def show(plans: list[Plan]) -> None:
    for p in plans:
        head = f"{p.kind} {p.index + 1}: {p.name}" + (f"  [{p.role}]" if p.role else "")
        print(head)
        if p.skipped:
            print(f"    -- {p.skipped}")
            continue
        for m in p.moves:
            print(f"    {describe(m)}")
        if p.output_db:
            print(f"    output {p.output_db:+.1f} dB")
        if p.pan is not None:
            print(f"    pan {p.pan:+.2f}")
        for n in p.notes:
            print(f"    - {n}")
    print()


def listen(obs: Obs, seconds: float, keep: bool, sleep=time.sleep, clock=time.time) -> dict:
    """Runs the Analyzer for `seconds`, showing what it hears."""
    analysis = obs.mixer("GetAnalysis", {"reset": not keep})
    end = clock() + seconds
    history: dict[str, list[float]] = {}  # each track's 400 ms loudness, 4 times a second (its spread)
    last_print = 0.0
    while clock() < end:
        sleep(0.25)
        analysis = obs.mixer("GetAnalysis")
        for t in analysis.get("tracks", []):
            history.setdefault(t.get("id"), []).append(t.get("momentary_lufs", -120.0))
        if clock() - last_print < 1.0:
            continue
        last_print = clock()
        parts = []
        for t in analysis.get("tracks", []):
            if not t.get("role"):
                continue
            level = f"{t['short_lufs']:.0f}" if t["short_lufs"] > -100 else "--"
            parts.append(f"{t['name'][:10]} {level} LUFS {t['long_seconds']:.0f}s{'*' if t['active'] else ''}")
        left = max(0, end - clock())
        print(f"\r  listening {left:4.0f} s  " + "  ".join(parts) + " " * 8, end="", flush=True)
    print()
    final = obs.mixer("GetAnalysis")
    final["momentary_history"] = history
    return final


def send(obs: Obs, run, kind: str, data: dict) -> dict:
    """One write. In a run it carries the run's token (the desk journals it and does not take it for the operator);
    outside a run (Full, Fix, Auto EQ) it is the operator's, as before."""
    return run.structure(kind, data) if run is not None else obs.mixer(kind, data)


def apply(obs: Obs, desk: dict, plans: list[Plan], run=None) -> None:
    for p in plans:
        if p.skipped or not p.moves:
            continue
        strip = {"kind": p.kind, "index": p.index}
        strips = desk["tracks"] if p.kind == "track" else desk["returns"]
        devices = strips[p.index].get("devices", [])
        at = next((k for k, d in enumerate(devices) if d.get("type") == "eq8"), None)
        values: dict[str, float] = {"mode": 0, "scale": 100, "output": p.output_db}
        for n in range(1, EQ_BANDS + 1):
            if n <= len(p.moves):
                m = p.moves[n - 1]
                values.update({f"a{n}_type": SHAPES[m.shape], f"a{n}_freq": m.hz, f"a{n}_gain": m.gain,
                               f"a{n}_q": m.q, f"a{n}_on": 1})
            else:
                values[f"a{n}_on"] = 0
        values = {k: float(v) for k, v in values.items()}
        if at is None:
            # A new EQ comes in with its settings in the one request (tokened in a run).
            at = send(obs, run, "AddDevice", {"strip": strip, "type": "eq8", "position": 0, "params": values, "on": True})["device"]
            print(f"  {p.name}: added an EQ Eight at the start of the rack")
        else:
            set_params(obs, strip, at, values, run)
        if p.pan is not None:
            send(obs, run, "SetStrip", {"strip": strip, "pan": p.pan})
        print(f"  {p.name}: EQ set ({len(p.moves)} bands)")


def voice_of(plan: Plan) -> str | None:
    return next((n.split(": ", 1)[1] for n in plan.notes if n.startswith("voice: ")), None)


# An open mic far under the singer's loud part may only hear the room (the pastor's or a backing singer's while the band
# rehearses): a Gain made from that would blast when it is used. It gets at most ROOM_GAIN_DB; the balance and the live
# engine do the rest.
ROOM_UNDER_LEAD_DB, ROOM_GAIN_DB = 8.0, 8.0
ROOM_ROLES = ("lead-vocal", "bgv", "choir", "vocal", "speech")


def room_mics(desk: dict, analysis: dict) -> set[str]:
    """The ids of the open voice mics that may only have heard the room in the listen (never the main lead). Pure."""
    import livechain
    history = analysis.get("momentary_history") or {}
    heard = {s.get("id"): livechain.loud_loudness(history.get(s.get("id")), 1.5) for s in desk.get("tracks", [])}
    sung = max((heard[s.get("id")] for s in desk.get("tracks", []) if s.get("role") == "lead-vocal" and not s.get("second_lead")
                and heard[s.get("id")] is not None), default=None)
    if sung is None:
        return set()
    return {s.get("id") for s in desk.get("tracks", []) if s.get("role") in ROOM_ROLES
            and (s["role"] != "lead-vocal" or s.get("second_lead"))
            and (heard[s.get("id")] is None or heard[s.get("id")] < sung - ROOM_UNDER_LEAD_DB)}


def plan_chains(desk: dict, analysis: dict, plans: list[Plan], targets: dict) -> list[tuple[Plan, list]]:
    """Each track's whole rack (livechain.full_chain), from its role, voice,
    learned target, measured peak and its planned EQ bands."""
    import livechain
    from mixprofile import GAIN_STAGE
    # A peak counts only after the track has played a while: in an intro a part is quiet or silent, and a
    # Gain or a threshold set from that is wrong (2026-11-26: +24 dB Gains from the intro).
    peaks = {t.get("id"): (t.get("peak_db", -120.0) if t.get("long_seconds", 0.0) >= 15.0 else -120.0)
             for t in analysis.get("tracks", [])}
    centres = [b["hz"] if isinstance(b, dict) else float(b) for b in analysis.get("bands", [])]
    spectra = {}
    for t in analysis.get("tracks", []):
        lv = [b["db"] if isinstance(b, dict) else float(b) for b in t.get("long", [])]
        if centres and len(lv) == len(centres) and max(lv, default=-120.0) > -100.0:
            spectra[t.get("id")] = (centres, lv)
    out = []
    memory = loud_memory()
    room = room_mics(desk, analysis)
    for p in plans:
        if p.kind != "track" or p.skipped or not p.role:
            continue
        tid = desk["tracks"][p.index].get("id")
        long_s = next((t.get("long_seconds", 0.0) for t in analysis.get("tracks", []) if t.get("id") == tid), 0.0)
        history = (analysis.get("momentary_history") or {}).get(tid)
        # Live gain staging: on the loudest part heard this service, never on a quieter listen (a verse, the
        # intro); the long average (intro included) only as a fallback.
        lufs = livechain.loud_loudness(history)
        key = f"{tid}|{p.name}"
        was = memory.get(key)
        if was and (lufs is None or was["lufs"] > lufs):
            heard = f"{lufs:.0f}" if lufs is not None else "too little"
            print(f"  {p.name}: gain from its loudest part this service ({was['lufs']:.0f} LUFS at {was['at']}); "
                  f"this listen heard {heard} (a quieter part)")
            lufs = was["lufs"]
        elif lufs is not None and tid not in room:
            memory[key] = {"lufs": round(lufs, 1), "at": time.strftime("%H:%M"), "t": time.time()}
        if lufs is None:
            lufs = livechain.long_loudness(spectra.get(tid)) if long_s >= 15.0 else None
        if tid in room and not was and lufs is not None:
            lufs = max(lufs, GAIN_STAGE["target_lufs"] - ROOM_GAIN_DB)
        # What decides the needed effects: the long spectrum's tilt and harmonics, the loudness spread.
        stats = livechain.track_stats(spectra.get(tid), history)
        chain = livechain.full_chain(p.role, voice_of(p), targets, peaks.get(tid, -120.0), p.moves, p.output_db,
                                     spectra.get(tid), lufs, stats)
        out.append((p, chain))
    save_loud_memory(memory)
    return out


def loud_memory_path() -> Path:
    import os
    return Path(os.environ.get("LOCALAPPDATA") or Path.home()) / "studio-mixer" / "loud-levels.json"


def loud_memory() -> dict:
    """Each track's loudest part heard this service ({"id|name": {"lufs", "at", "t"}}), like an engineer's
    soundcheck notes; readings older than GAIN_STAGE["loud_keep_h"] are dropped (a new service)."""
    from mixprofile import GAIN_STAGE
    try:
        got = json.loads(loud_memory_path().read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    keep = GAIN_STAGE["loud_keep_h"] * 3600
    return {k: v for k, v in got.items() if isinstance(v, dict) and time.time() - v.get("t", 0) < keep}


def save_loud_memory(memory: dict) -> None:
    try:
        path = loud_memory_path()
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(memory, indent=1), encoding="utf-8")
    except OSError as e:
        print(f"  (couldn't keep the loud levels: {e})")


def show_chains(chains: list[tuple[Plan, list]], lead_delay: bool) -> None:
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    for p, chain in chains:
        print(f"track {p.index + 1}: {p.name}  [{p.role}]  rack:")
        for slot, kind, params, why in chain:
            print(f"    {slot:<10} {kind:<10} {why}")
        bus = vocal_bus_of(p.role)
        if bus:
            v = VOCAL_REVERB[bus]
            print(f"    send       {v['name']} at {v['send_db']:.0f} dB ({v['type'].lower()} reverb, shared)")
    for bus, v in VOCAL_REVERB.items():
        if any(vocal_bus_of(p.role) == bus for p, _ in chains):
            print(f"return {v['name']}: Reverb type {v['type']}, decay {v['decay']} s, predelay {v['predelay']:.0f} ms, "
                  f"{v['lo_cut']:.0f} Hz-{v['hi_cut'] / 1000:.0f} kHz, 100% wet")
    if lead_delay:
        from mixprofile import LEAD_DELAY as _d
        print(f"lead: a delay on the delay return: send {_d['send_db']:.0f} dB, {_d['time_ms']:.0f} ms, "
              f"{_d['feedback'] * 100:.0f}% feedback")
    print()


def added_positions(current: list[str], steps: list[tuple]) -> dict[int, int]:
    """Where each device the steps ADD ends up: {the add's number (0, 1, ...): its final index in the rack}. Pure."""
    rack: list[tuple] = [("old", i) for i in range(len(current))]
    n_new = 0
    for st in steps:
        if st[0] == "add":
            rack.insert(st[2], ("new", n_new))
            n_new += 1
        elif st[0] == "move":
            rack.insert(st[2], rack.pop(st[1]))
        else:
            rack.pop(st[1])
    return {tag[1]: pos for pos, tag in enumerate(rack) if tag[0] == "new"}


def sync_rack(obs: Obs, strip: dict, current: list[str], wanted: list[str], run=None,
              params_at: dict[int, dict] | None = None, also_managed: frozenset = frozenset()) -> set[int]:
    """Brings a strip's rack to the wanted device types in order (reusing
    devices of the same type, removing managed leftovers: livechain.rack_steps).
    In a run every step carries the token, and a device that is added comes in with its settings and switched on
    in the one request (`params_at`: final index -> params), never one SetParam per parameter, so the desk makes
    and warms it before it enters the rack. Returns the final indexes of the devices it added with their settings
    (the caller sets the others)."""
    import livechain
    steps = livechain.rack_steps(current, wanted, also_managed)
    final = added_positions(current, steps)
    done: set[int] = set()
    n_add = 0
    for step in steps:
        if step[0] == "add":
            req = {"strip": strip, "type": step[1], "position": step[2]}
            at = final[n_add]
            n_add += 1
            if run is not None and params_at and params_at.get(at):
                req["params"] = {k: float(v) for k, v in params_at[at].items()}
                req["on"] = True
                done.add(at)
            send(obs, run, "AddDevice", req)
        elif step[0] == "move":
            send(obs, run, "MoveDevice", {"strip": strip, "from": step[1], "to": step[2]})
        else:
            send(obs, run, "RemoveDevice", {"strip": strip, "device": step[1]})
    return done


def set_params(obs: Obs, strip: dict, at: int, params: dict, run=None) -> None:
    """A device's settings. In a run: ONE tokened SetParams (the desk checks and journals it whole); a parameter
    this build doesn't have is named by the desk, dropped, and the rest sent again. Outside a run: as before, one
    SetParam each."""
    if run is None:
        obs.mixer("SetParam", {"strip": strip, "device": at, "on": True})
        for pid, value in params.items():
            try:
                obs.mixer("SetParam", {"strip": strip, "device": at, "id": pid, "value": float(value)})
            except ObsError:
                print(f"    (this build has no '{pid}' on device {at}: skipped)")
        return
    values = {k: float(v) for k, v in params.items()}
    while True:
        try:
            run.structure("SetParams", {"strip": strip, "device": at, "values": values, "on": True})
            return
        except ObsError as e:
            m = re.search(r"no such parameter: (\S+)", str(e))
            if not m or m.group(1) not in values:
                raise
            values.pop(m.group(1))
            print(f"    (this build has no '{m.group(1)}' on device {at}: skipped)")


def vocal_returns(obs: Obs, chains: list[tuple[Plan, list]], run=None) -> dict[str, int]:
    """The shared vocal reverbs: a Return per bus in use, found by name or
    added, holding one Reverb set to the bus's type. {bus: return index}."""
    import livechain
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    used = {vocal_bus_of(p.role) for p, _ in chains} - {None}
    out: dict[str, int] = {}
    for bus in sorted(used):
        v = VOCAL_REVERB[bus]
        returns = obs.mixer("GetDesk")["desk"].get("returns", [])
        at = next((k for k, r in enumerate(returns) if r.get("name") == v["name"]), None)
        if at is None:
            at = send(obs, run, "AddReturn", {"name": v["name"], "role": "fx-return"})["return"]
            print(f"  added the return {v['name']}")
            returns = obs.mixer("GetDesk")["desk"].get("returns", [])
        strip = {"kind": "return", "index": at}
        # The return's own EQ (Auto EQ's fx-return rules set it) stays first, the Reverb after it.
        done = sync_rack(obs, strip, [d.get("type", "") for d in returns[at].get("devices", [])], ["eq8", "reverb"], run,
                         {1: livechain.vocal_return_params(bus)})
        if 1 not in done:
            set_params(obs, strip, 1, livechain.vocal_return_params(bus), run)
        print(f"  {v['name']}: Reverb type {v['type']} set")
        out[bus] = at
    return out


MAX_RETURNS = 4             # the desk's own limit (console.hpp kMaxReturns: the four send controls)


def free_return(desk: dict) -> int | None:
    """A return nothing uses: no track sends to it above -60 dB, it is not a shared vocal reverb and holds no Delay
    (the lead's delay return). None when every return is in use. Pure."""
    from mixprofile import VOCAL_REVERB
    vocal = {v["name"] for v in VOCAL_REVERB.values()}
    used = {int(x.get("index", -1)) for t in desk.get("tracks", []) for x in t.get("sends", [])
            if float(x.get("db", -120.0)) > -60.0}
    for k, r in enumerate(desk.get("returns", [])):
        if k in used or r.get("name") in vocal or any(d.get("type") == "delay" for d in r.get("devices", [])):
            continue
        return k
    return None


def drum_room(obs: Obs, chains: list[tuple[Plan, list]], run=None) -> int | None:
    """The drums' shared short room (mixprofile.DRUM_ROOM): a Return found by name or added, with one Reverb (type
    Drum, under 1 s, cut under 300 Hz and over 7 kHz); the snare, toms, cajon and overheads in these chains send to it,
    the kick and hi-hat stay dry. Nothing when no drum part is in the chains. The return's index, or None."""
    import livechain
    from mixprofile import DRUM_ROOM, drum_send_db
    drums = [(p, drum_send_db(p.role)) for p, _ in chains if drum_send_db(p.role) is not None]
    if not drums:
        return None
    desk = obs.mixer("GetDesk")["desk"]
    returns = desk.get("returns", [])
    at = next((k for k, r in enumerate(returns) if r.get("name") == DRUM_ROOM["name"]), None)
    if at is None and len(returns) < MAX_RETURNS:
        at = send(obs, run, "AddReturn", {"name": DRUM_ROOM["name"], "role": "fx-return"})["return"]
        print(f"  added the return {DRUM_ROOM['name']}")
        returns = obs.mixer("GetDesk")["desk"].get("returns", [])
    elif at is None:
        # The desk holds four returns at most (rig 2026-11-27: a full desk stopped the whole start). A return nobody
        # sends to, that is not a vocal reverb or the delay return, becomes the Drum room; with none free, the
        # drums stay dry and the start goes on.
        at = free_return(desk)
        if at is None:
            print(f"  Needs you: no free return for the {DRUM_ROOM['name']} (the desk holds {MAX_RETURNS}): the drums stay dry")
            return None
        send(obs, run, "SetStrip", {"strip": {"kind": "return", "index": at}, "name": DRUM_ROOM["name"]})
        print(f"  {returns[at].get('name') or 'a return'} (no sends) is now the {DRUM_ROOM['name']}")
        returns = obs.mixer("GetDesk")["desk"].get("returns", [])
    strip = {"kind": "return", "index": at}
    done = sync_rack(obs, strip, [d.get("type", "") for d in returns[at].get("devices", [])], ["reverb"], run,
                     {0: livechain.drum_room_params()})
    if 0 not in done:
        set_params(obs, strip, 0, livechain.drum_room_params(), run)
    for p, db in drums:
        send(obs, run, "SetStrip", {"strip": {"kind": "track", "index": p.index}, "sends": [{"index": at, "db": db}]})
        print(f"  {p.name}: send to {DRUM_ROOM['name']} at {db:.0f} dB ({DRUM_ROOM['decay']:.1f} s, "
              f"{DRUM_ROOM['lo_cut']:.0f} Hz-{DRUM_ROOM['hi_cut'] / 1000:.0f} kHz)")
    return at


def master_chain(obs: Obs, analysis: dict, targets_file: dict | None, rules: dict, run=None) -> None:
    """The Master's own chain (Full only): an EQ pulling the whole mix's tone toward the learned mix's
    (engine.plan_master, from the Master's measured long spectrum), a glue compressor (VCA bus, 2:1, slow,
    a dB or two), and the stream limiter last (its gain is the Copilot's). Its Analyzer reading is the
    out's (GetAnalysis 'outs'); without a learned master shape the EQ stays flat."""
    import livechain
    from engine import Spectrum, plan_master
    from mixprofile import STREAM
    desk = obs.mixer("GetDesk")["desk"]
    if not desk.get("outs"):
        return
    strip = {"kind": "out", "index": 0}
    out_an = (analysis.get("outs") or [{}])[0]
    centres = [b["hz"] if isinstance(b, dict) else float(b) for b in analysis.get("bands", [])]
    bands: list[tuple] = []
    if targets_file and targets_file.get("master_shape") and out_an.get("long"):
        lv = [b["db"] for b in out_an["long"]]
        if max(lv, default=-120) > -100:
            moves, err = plan_master(Spectrum(centres, lv), {**rules.get("mix", {}).get("master", {}),
                                     "target_curve": [[h, d] for h, d in zip(targets_file["bands"], targets_file["master_shape"])
                                                      if 30 <= h <= 18000]})
            bands = [(m.shape, m.hz, m.gain, m.q) for m in moves[:8]]
            print(f"  Master: EQ toward the learned mix's tone ({len(bands)} bands, {err:.1f} dB rms left)")
    current = [d.get("type", "") for d in desk["outs"][0].get("devices", [])]
    short = out_an.get("short_lufs", -120.0)
    thr = round(short + 4.0, 1) if short > -60 else -18.0
    wanted = {0: livechain.eq_params(bands),
              1: {"character": 1.0, "ratio": 2.0, "attack": 30.0, "release": 300.0, "auto_release": 1.0,
                  "threshold": thr, "knee": 6.0, "makeup": 0.0, "dry_wet": 100.0, "model": 0.0, **livechain.COMP_RESET},
              2: {"ceiling": STREAM["ceiling_db"], "max_output": STREAM["ceiling_db"], "auto_release": 1.0, "lookahead": 1.0}}
    # A second limiter on the Master is never wanted (rig 2026-11-27: two stream limiters in series after older runs).
    done = sync_rack(obs, strip, current, ["eq8", "compressor", "limiter"], run, wanted, frozenset({"limiter"}))
    for at, params in wanted.items():
        if at not in done:
            set_params(obs, strip, at, params, run)
    print(f"  Master: glue compressor (VCA bus 2:1, threshold {thr:.1f} dB), limiter at {STREAM['ceiling_db']:.0f} dBFS")


def apply_chains(obs: Obs, chains: list[tuple[Plan, list]], lead_delay: bool, run=None) -> None:
    """Puts each track's rack in order (livechain.full_chain): devices of the
    same type are reused and moved into place, missing ones added, managed
    leftovers (an old de-esser, a vocal's own reverb) removed; then every
    device's settings, the pan, the sends to the shared vocal reverbs and
    the lead's faint delay. Running it again changes nothing more."""
    import livechain
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    for p, chain in chains:
        strip = {"kind": "track", "index": p.index}
        devices = obs.mixer("GetDesk")["desk"]["tracks"][p.index].get("devices", [])
        done = sync_rack(obs, strip, [d.get("type", "") for d in devices], [kind for _, kind, _, _ in chain], run,
                         {k: c[2] for k, c in enumerate(chain)})
        for at, (slot, kind, params, why) in enumerate(chain):
            if at not in done:
                set_params(obs, strip, at, params, run)
        if p.pan is not None:
            send(obs, run, "SetStrip", {"strip": strip, "pan": p.pan})
        print(f"  {p.name}: rack " + " > ".join(slot for slot, *_ in chain))
    buses = vocal_returns(obs, chains, run)
    for p, _ in chains:
        mine = vocal_bus_of(p.role)
        sends = [{"index": at, "db": VOCAL_REVERB[bus]["send_db"] if bus == mine else -100.0}
                 for bus, at in buses.items()]
        if sends:
            send(obs, run, "SetStrip", {"strip": {"kind": "track", "index": p.index}, "sends": sends})
        if mine and mine in buses:
            print(f"  {p.name}: send to {VOCAL_REVERB[mine]['name']} at {VOCAL_REVERB[mine]['send_db']:.0f} dB")
    drum_room(obs, chains, run)
    if lead_delay:
        desk = obs.mixer("GetDesk")["desk"]
        ret = next((k for k, r in enumerate(desk.get("returns", []))
                    if any(d.get("type") == "delay" for d in r.get("devices", []))), None)
        leads = [p for p, _ in chains if p.role == "lead-vocal"]
        if ret is None:
            print("  lead delay: no return with a Delay on the desk; add one (Return, then a Delay) and run again")
        elif leads:
            rstrip = {"kind": "return", "index": ret}
            dev = next(k for k, d in enumerate(desk["returns"][ret]["devices"]) if d.get("type") == "delay")
            if run is not None:
                set_params(obs, rstrip, dev, livechain.delay_return_params(), run)
            else:
                for pid, value in livechain.delay_return_params().items():
                    try:
                        obs.mixer("SetParam", {"strip": rstrip, "device": dev, "id": pid, "value": float(value)})
                    except ObsError:
                        pass  # an older Delay without that control
            from mixprofile import LEAD_DELAY
            for p in leads:
                send(obs, run, "SetStrip", {"strip": {"kind": "track", "index": p.index},
                                            "sends": [{"index": ret, "db": LEAD_DELAY["send_db"]}]})
                print(f"  {p.name}: faint delay (send to {desk['returns'][ret]['name']} at {LEAD_DELAY['send_db']:.0f} dB)")


def level_match(obs: Obs, chains: list[tuple[Plan, list]], run=None, sleep=time.sleep, clock=time.time) -> None:
    """Level-matches the new racks, as a live engineer A/B's a compressor at equal loudness: each track's
    input and rack output are read together for GAIN_STAGE["match_s"] seconds; a rack that makes its part
    louder than its Gain asked (livechain.rack_excess_db) has its compressor's output turned down by the
    difference (else its Gain). Only down: a quieter rack is the fader's job."""
    import livechain
    from mixprofile import GAIN_STAGE
    pre: dict[str, list[float]] = {}
    post: dict[str, list[float]] = {}
    end = clock() + GAIN_STAGE["match_s"]
    while clock() < end:
        for t in obs.mixer("GetAnalysis").get("tracks", []):
            pre.setdefault(t.get("id"), []).append(t.get("momentary_lufs", -120.0))
            post.setdefault(t.get("id"), []).append(t.get("post_momentary_lufs", -120.0))
        sleep(0.25)
    desk = obs.mixer("GetDesk")["desk"]
    for p, chain in chains:
        t = desk["tracks"][p.index]
        gain = next((params["gain"] for slot, _, params, _ in chain if slot == "gain"), 0.0)
        over = livechain.rack_excess_db(pre.get(t.get("id"), []), post.get(t.get("id"), []), gain)
        if not over:
            continue
        devices = t.get("devices", [])
        at = next((k for k, d in enumerate(devices) if d.get("type") == "compressor"), None)
        pid = "output"
        if at is None:
            at, pid = next((k for k, d in enumerate(devices) if d.get("type") == "utility"), None), "gain"
        if at is None:
            print(f"  {p.name}: its rack adds {over:+.1f} dB, nothing to turn down (the fader takes it)")
            continue
        params = devices[at].get("params") or {}
        now = float(params.get(pid, 0.0)) if isinstance(params, dict) else 0.0
        if run is not None:
            run.structure("SetParams", {"strip": {"kind": "track", "index": p.index}, "device": at,
                                        "values": {pid: round(now - over, 1)}})
        else:
            obs.mixer("SetParam", {"strip": {"kind": "track", "index": p.index}, "device": at, "id": pid,
                                   "value": round(now - over, 1)})
        what = "compressor output" if pid == "output" else "Gain"
        print(f"  {p.name}: level-matched: the rack added {over:+.1f} dB over its Gain; {what} {now:+.1f} -> "
              f"{now - over:+.1f} dB")


def build_live(obs: Obs, chains: list[tuple[Plan, list]], targets: dict | None, args, run=None) -> None:
    """Autopilot Build on the desk (buildmix.py): the recorder takes every track after its new rack, the
    mix is built inside one part at a time, then the faders and the carve cuts are set once. `run` is the lease
    Build holds from its start (BeginRun first); the Copilot is turned off while Build sets the faders and back on
    at the end, as it was (plan S11: it is on by default)."""
    was_on = None
    try:
        was_on = bool(obs.mixer("GetCopilot").get("on", True))
    except ObsError:
        pass
    try:
        obs.mixer("SetCopilot", {"on": False})  # its gains fold into the faders; Build sets them anew
    except ObsError:
        pass
    try:
        _build_live(obs, chains, targets, args, run)
    finally:
        if was_on is not False:
            try:
                obs.mixer("SetCopilot", {"on": True})
                print("  the Copilot is back on: it holds the mix that was built")
            except ObsError:
                pass


def _build_live(obs: Obs, chains: list[tuple[Plan, list]], targets: dict | None, args, run=None) -> None:
    import tempfile

    def stop(text: str) -> None:
        print("  " + text)
        if run is not None:
            run.progress(text, None, "needs-you")

    try:
        import buildmix
        import simulate as sim
    except ImportError as e:
        stop(f"Build needs numpy and scipy ({e}): py -3 -m pip install numpy scipy. The racks are set; "
             "the faders were not built.")
        return
    import livechain
    from mixprofile import track_levels
    folder = Path(tempfile.mkdtemp(prefix="studio-mixer-build-"))
    st = obs.mixer("CaptureTracks", {"seconds": args.capture, "folder": str(folder), "tap": "post"})
    give_up = time.time() + args.capture + 15.0
    while st.get("state") == "recording" and time.time() < give_up:
        print(f"\r  the Autopilot's ears: recording every track {st.get('recorded', 0):4.0f} / {args.capture:.0f} s",
              end="", flush=True)
        time.sleep(0.5)
        st = obs.mixer("CaptureTracks")
    print()
    if st.get("state") != "done":
        stop("Build: the desk stopped recording (is the Sound Desk still running?): the faders were not built")
        return
    files = {f["name"]: f for f in st.get("files", [])}
    desk = obs.mixer("GetDesk")["desk"]
    index = {t["name"]: k for k, t in enumerate(desk["tracks"])}
    tracks, rate = {}, 48000
    for name, f in files.items():
        if not f.get("role") or f["role"] in HANDS_OFF_ROLES:
            continue                                        # unlabelled, AUX and presentation: not part of the built mix
        x, rate = sim.read_wav(Path(f["path"]))
        tracks[name] = {"x": x, "role": f["role"]}
    if not tracks:
        stop("Build: nothing was recorded (is the desk playing?): the faders were not built")
        return
    leads = [n for n, t in tracks.items() if t["role"] in ("lead-vocal", "speech")]
    place = track_levels({n: t["role"] for n, t in tracks.items()}, leads)
    learned = set()
    for n, t in tracks.items():
        lt = (targets or {}).get(t["role"])
        if lt and lt.get("level_lu") is not None and n not in leads:
            place[n] = lt["level_lu"]
            learned.add(n)
    # Each part's loud level after its rack: its loudest input this service plus its Gain (the racks are
    # level-matched), so the faders are set on the loud part, not on the section the recording caught.
    memory = loud_memory()
    loud = {}
    for p, chain in chains:
        was = memory.get(f"{desk['tracks'][p.index].get('id')}|{p.name}")
        if was:
            loud[p.name] = was["lufs"] + next((c[2]["gain"] for c in chain if c[0] == "gain"), 0.0)
    for line in buildmix.at_loud_part(tracks, rate, loud):
        print("  " + line)
    built = buildmix.build(tracks, rate, place, learned)
    for line in built.story:
        print("  " + line)
    # T9 box cuts on the vocals (plan §8b.5): a narrow fixed resonance 6 dB or more over its neighbours, net of the
    # rack, and any remembered correction for the singer that is still needed. They count toward the 9 dB cap.
    import singers
    import stagedmix
    racks = {p.name: [{"type": kind, "on": True, "params": params} for _, kind, params, _ in chain] for p, chain in chains}
    box, box_notes = stagedmix.box_cuts(tracks, rate, racks, {t["name"]: singers.singer_of(t) for t in desk["tracks"]},
                                        singers.load(), existing=built.carves)
    for line in box_notes:
        print("  " + line)
    for n, cuts in box.items():
        built.carves.setdefault(n, []).extend(cuts)
    # The carves go into each track's subtractive EQ (its first EQ Eight), after the bands already there.
    chain_of = {p.name: chain for p, chain in chains}
    eq_updates: dict[str, tuple[int, dict]] = {}
    for n, cuts in built.carves.items():
        chain = chain_of.get(n, [])
        at = next((k for k, c in enumerate(chain) if c[0] == "eq_cut"), None)
        if at is None:
            print(f"  {n}: no subtractive EQ to carve in: skipped")
            continue
        params = chain[at][2]
        bands = []
        for k in range(1, livechain.EQ_BANDS + 1):
            if params.get(f"a{k}_on"):
                shape = next(sh for sh, v in livechain.SHAPE_IDS.items() if v == int(params[f"a{k}_type"]))
                bands.append((shape, params[f"a{k}_freq"], params[f"a{k}_gain"], params[f"a{k}_q"]))
        room = livechain.EQ_BANDS - len(bands)
        bands += [("bell", float(f), float(g), float(q)) for f, g, q, _ in cuts[:room]]
        eq_updates[n] = (at, livechain.eq_params(bands, params.get("output", 0.0)))
        print(f"  {n}: carve " + ", ".join(f"{g:+.1f} dB at {f} Hz ({why})" for f, g, q, why in cuts[:room]))
    ids = {t["name"]: t.get("id") or t["name"] for t in desk["tracks"]}
    roles = {n: t["role"] for n, t in tracks.items()}
    if run is not None:
        # One staged ApplyPlan (plan §5.2): kick and bass first, then each group about a second apart; the desk
        # checks it whole and commits it in one go. Undo puts everything back. The run is the one Build opened
        # first (BeginRun, the live gate, the racks), and main ends it.
        fresh = obs.mixer("GetDesk")["desk"]
        items, sched = stagedmix.staged_items(built.fader, roles, ids, eq_params=eq_updates)
        run.progress("Building the mix: " + sched[0][1] + " first", 0.0, "working")
        got = run.apply_plan(items, "Autopilot: mix from scratch", live=bool(fresh.get("live")), desk=fresh)
        for sk in got["skipped"]:
            print(f"  the desk skipped: {sk}")
        for line in got["trimmed"]:
            print(f"  not sent: {line}")
        # Never "Done" over a plan that lost items: say how many, and why.
        lost = got["dropped"] + len(got["skipped"])
        done_text = "" if lost else f"Done: bus {built.peak_db:.1f} dBFS"
        stagedmix.narrate(run, sched, done_text=done_text)
        if lost and run.alive():
            why = "; ".join(got["trimmed"][:2]) or "the desk skipped them"
            run.progress(f"Built, but {lost} of {len(items)} changes were not applied ({why})", 1.0, "needs-you", undo=True)
    else:
        for n, (at, params) in eq_updates.items():
            set_params(obs, {"kind": "track", "index": index[n]}, at, params)
        for n, db in built.fader.items():
            obs.mixer("SetStrip", {"strip": {"kind": "track", "index": index[n]}, "volume": db})
    print("  faders: " + ", ".join(f"{n} {db:+.1f}" for n, db in sorted(built.fader.items(), key=lambda kv: index[kv[0]])))
    if args.places_out:
        Path(args.places_out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.places_out).write_text(json.dumps({
            "about": "Autopilot Build's places (LU against the lead), for the Copilot (copilot.py --places)",
            "made": time.strftime("%Y-%m-%d %H:%M:%S"), "style": args.style,
            # The desk it was built on: the Copilot uses these places only on the same tracks and roles.
            "desk": [[t["name"], t.get("role", "")] for t in desk["tracks"]],
            "places": built.places}, indent=1), encoding="utf-8")
        print(f"  the Copilot will hold these places: {args.places_out}")
    for f in folder.glob("*.wav"):
        f.unlink()
    folder.rmdir()


def show_fix(chains: list[tuple[Plan, list]], desk: dict) -> None:
    """What Fix would retune on each rack, and what it leaves for Full."""
    import livechain
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    names = {r.get("name") for r in desk.get("returns", [])}
    for p, chain in chains:
        rack = [d.get("type", "") for d in desk["tracks"][p.index].get("devices", [])]
        mapping, merged = livechain.fix_mapping(rack, chain)
        print(f"track {p.index + 1}: {p.name}  [{p.role}]  rack now: {' > '.join(rack) or '(empty)'}")
        for i, at in mapping:
            slot, kind, _, why = chain[i]
            if at is None:
                print(f"    suggest    {kind:<10} {why}  (not on the rack: Full would add it)")
            else:
                extra = " (merged into the one EQ)" if merged and slot.startswith("eq") else ""
                print(f"    retune     {kind:<10} device {at + 1}: {why}{extra}")
        bus = vocal_bus_of(p.role)
        if bus:
            v = VOCAL_REVERB[bus]
            if v["name"] in names:
                print(f"    send       {v['name']} at {v['send_db']:.0f} dB")
            else:
                print(f"    suggest    the shared {v['name']} ({v['type'].lower()}): not on the desk, Full would add it")
            if "reverb" in rack:
                print("    keeps      its own reverb (Full moves vocals to the shared reverb)")
    print()


def apply_fix(obs: Obs, chains: list[tuple[Plan, list]]) -> None:
    """Auto Mix "Fix": retunes only the devices already on each rack (and the
    sends to vocal reverbs that already exist). Nothing added, removed, moved."""
    import livechain
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    desk = obs.mixer("GetDesk")["desk"]
    returns = {r.get("name"): k for k, r in enumerate(desk.get("returns", []))}
    for p, chain in chains:
        strip = {"kind": "track", "index": p.index}
        rack = [d.get("type", "") for d in desk["tracks"][p.index].get("devices", [])]
        mapping, merged = livechain.fix_mapping(rack, chain)
        done = []
        for i, at in mapping:
            if at is None:
                continue
            slot, kind, params, _ = chain[i]
            if merged and slot == "eq_boost":
                continue  # already in the merged EQ
            if merged and slot == "eq_cut":
                params = livechain.merged_eq_params(chain)
            set_params(obs, strip, at, params)
            done.append(slot)
        if p.pan is not None:
            obs.mixer("SetStrip", {"strip": strip, "pan": p.pan})
        bus = vocal_bus_of(p.role)
        if bus and VOCAL_REVERB[bus]["name"] in returns:
            obs.mixer("SetStrip", {"strip": strip, "sends": [{"index": returns[VOCAL_REVERB[bus]["name"]],
                                                              "db": VOCAL_REVERB[bus]["send_db"]}]})
            done.append("send")
        print(f"  {p.name}: retuned " + (", ".join(done) if done else "nothing (no matching device)"))


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    mode = args.mode or ("full" if args.chain else "eq")
    if mode in ("start", "preset"):
        kind = "build"
    elif mode in ("eq", "full", "fix"):
        kind = "tweak"   # the banner's kinds are the run kinds; a non-run mode reports as an ordinary tweak
    else:
        kind = mode if mode in runs.KINDS else "tweak"
    import styles
    styles.apply(args.style)
    args.targets = styles.targets_file(args.style, args.targets)  # the style's own tone, unless one was named
    print(f"style: {args.style}  ({styles.STYLE_NOTES.get(args.style, '')})")
    if mode in ("tweak", "sounds"):
        import livefix
        import sounds
        fwd = ["--host", args.host, "--port", str(args.port)]
        if args.password:
            fwd += ["--password", args.password]
        if args.client:
            fwd += ["--client", args.client]
        if mode == "tweak":
            seconds = args.seconds if args.seconds is not None else (args.learn if args.learn != 20 else 30)
            return livefix.main(fwd + ["--style", args.style] + (["--targets", args.targets] if args.targets else []) +
                                (["--dry-run"] if (args.dry_run or not args.apply) else []) + ["--seconds", str(seconds)])
        if args.remember:
            return sounds.main(["--remember"])
        return sounds.main(fwd + (["--targets", args.targets] if args.targets else []) +
                           (["--seconds", str(args.seconds)] if args.seconds is not None else []) +
                           (["--dry-run"] if args.dry_run else []) + (["--singer", args.singer] if args.singer else []) +
                           ["--strip", args.strip or "", "--word", args.word or "", "--amount", args.amount])
    if mode == "copilot":
        import copilot
        fwd = ["--host", args.host, "--port", str(args.port), "--style", args.style] + (["--apply"] if args.apply else [])
        if args.password:
            fwd += ["--password", args.password]
        return copilot.main(fwd)
    args.chain = mode in ("full", "fix", "build")
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    rules = runs.read_json_file(args.rules, kind, "the rulebook")
    targets_file = runs.read_json_file(args.targets, kind) if args.targets else None
    if targets_file is not None and not isinstance(targets_file.get("targets"), dict):
        runs.progress(kind, f"The targets file {args.targets} has no \"targets\" in it", None, "failed")
        return 2
    targets = targets_file["targets"] if targets_file else None
    voices = {}
    for v in args.voice:
        name, _, voice = v.partition("=")
        voices[name.strip()] = voice.strip().lower()

    if args.offline:
        snap = json.loads(Path(args.offline).read_text(encoding="utf-8"))
        plans = make_plans(snap["desk"], snap["analysis"], rules, voices, args.pan, targets)
        styles.add_eq(plans)
        print(json.dumps([plan_json(p) for p in plans], indent=2)) if args.json else show(plans)
        if args.chain:
            chains = plan_chains(snap["desk"], snap["analysis"], plans, targets or {})
            if mode == "fix":
                show_fix(chains, snap["desk"])
            else:
                show_chains(chains, any(p.role == "lead-vocal" for p, _ in chains))
        return 0

    try:
        obs = Obs(args.host, args.port, args.password)
    except (OSError, ObsError) as e:
        runs.progress(kind, f"Can't reach OBS at {args.host}:{args.port}: {e}", None, "failed")
        print(f"Can't reach OBS at {args.host}:{args.port}: {e}", file=sys.stderr)
        return 2
    run = None
    undo_before = None
    try:
        got = obs.mixer("GetDesk")
        if not got.get("running") or "desk" not in got:
            print("The Sound Desk isn't running: open it in OBS first.", file=sys.stderr)
            return 2
        desk = got["desk"]
        if mode in ("start", "preset"):
            import startup
            return startup.run_mode(obs, args, rules, targets_file, mode, sys.modules[__name__])
        if not any(s.get("role") for s in desk.get("tracks", []) + desk.get("returns", [])):
            print("No track has a role yet: right-click a strip on the Sound Desk, Role.", file=sys.stderr)
            return 2
        if args.apply and mode == "build":
            # BeginRun FIRST: the live gate (the owner's yes while OBS streams or records) is answered before anything on
            # the desk changes, and every rack write after it carries the token (plan B1, I1).
            try:
                run = runs.try_run(obs, "autopilot", "build")
            except runs.RunError as e:
                runs.progress("build", f"Build didn't start: {e}", None, "failed")
                print(f"Build didn't start: {e}", file=sys.stderr)
                return 1
            if run is not None:
                # The Undo list as the run found it (a run's own entry only exists after its first committed write, so
                # now and before BeginRun are the same): its own entry is the one that is new, if the run fails.
                undo_before = runs.undo_ids(obs)
                run.progress("Build: listening to the band", 0.0, "listening")
        analysis = listen(obs, args.learn, args.keep)
        if args.save:
            Path(args.save).write_text(json.dumps({"desk": desk, "analysis": analysis}, indent=1), encoding="utf-8")
            print(f"  saved what was measured to {args.save}")
        plans = make_plans(desk, analysis, rules, voices, args.pan, targets)
        styles.add_eq(plans)
        if args.json:
            print(json.dumps([plan_json(p) for p in plans], indent=2))
        else:
            show(plans)
        chains = plan_chains(desk, analysis, plans, targets or {}) if args.chain else []
        lead_delay = args.chain and any(p.role == "lead-vocal" for p, _ in chains)
        if args.chain:
            show_fix(chains, desk) if mode == "fix" else show_chains(chains, lead_delay)
        if args.apply:
            if run is not None and not run.alive():
                raise runs.RunError("the run was stopped before the racks were set")
            if mode == "fix":
                apply_fix(obs, chains)
                apply(obs, obs.mixer("GetDesk")["desk"], [p for p in plans if p.kind == "return"])  # fresh: the chain changed the racks
            elif args.chain:
                # The chain holds both EQs (cuts, then boosts after the compressor) and the pan.
                apply_chains(obs, chains, lead_delay, run)
                if mode in ("full", "build"):
                    level_match(obs, chains, run)  # the racks come out at the gain-staged level
                if mode == "build":
                    build_live(obs, chains, targets, args, run)
                    analysis = listen(obs, 10, False)  # the Master is set from the built mix
                if mode in ("full", "build"):
                    master_chain(obs, analysis, targets_file, rules, run)
                apply(obs, obs.mixer("GetDesk")["desk"], [p for p in plans if p.kind == "return"], run)  # fresh: the chain changed the racks
            else:
                apply(obs, desk, plans)
        else:
            print("Only a plan: nothing changed. Add --apply to set them.")
        return 0
    except (ObsError, runs.RunError) as e:
        print(f"Stopped: {e}", file=sys.stderr)
        if run is not None:
            # The desk rolls back what a stopped build had applied; the banner says it did not finish.
            runs.progress("build", f"Build stopped: {e}", None, "failed")
        return 1
    except Exception as e:      # anything else leaves no half-built desk: the run's OWN Undo entry is undone (by its id)
        print(f"Stopped: {e}", file=sys.stderr)
        if run is not None:
            try:
                result = runs.undo_own(obs, undo_before)
            except Exception:
                result = "unknown"
            said = {"undone": " (what it had set is undone)", "nothing": " (nothing had been changed)"}.get(
                result, " (look at Undo in the list)")
            runs.progress("build", f"Build stopped: {e}{said}", None, "failed")
        return 1
    finally:
        if run is not None:
            run.end()
        obs.close()


def plan_json(p: Plan) -> dict:
    return {"kind": p.kind, "index": p.index, "name": p.name, "role": p.role, "skipped": p.skipped,
            "output_db": p.output_db, "pan": p.pan, "notes": p.notes,
            "bands": [{"shape": m.shape, "hz": m.hz, "gain": m.gain, "q": m.q, "why": m.why} for m in p.moves]}


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
