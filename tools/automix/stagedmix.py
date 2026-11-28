"""Mix from scratch as one staged ApplyPlan (plan §5.2), and Build's box cuts (§8b.5).

- The faders (and Build's carve cuts) go to the desk as ONE plan with a start time per item, in build order:
  kick and bass, then the drums, guitars, keys, the lead, the BGVs, about 1 s apart, each fader gliding 1.5 s
  (pans and sends 1 s). The desk accepts or refuses the plan whole (S2). Stop cancels the items not started and
  ramps the started ones back (Undo). The banner's messages (§5.1) are narrated while the schedule runs.
- Build's T9 box cut: on a vocal, a narrow fixed resonance 6 dB or more over its neighbours, in at least 3 pitch
  groups, measured on the recording net of what the new rack already cuts there, at the 3 dB default and inside
  the 9 dB per-frequency cap with the carve cuts. A singer's remembered correction applies only if the resonance
  is still there, net of the rack.

Needs numpy and scipy for the box cuts. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import time
from typing import Callable

import limits
import runs

GAP_S = 1.0
FADER_GLIDE_S = 1.5
PAN_GLIDE_S = 1.0
EQ_RAMP_S = 1.0

# Build order as groups of roles (buildmix.ANCHOR, buildmix.ORDER), with the names the banner shows.
GROUPS = [
    ("kick and bass", ("kick", "bass-guitar")),
    ("drums", ("snare", "cajon", "tom", "overheads", "hihat")),
    ("guitars", ("acoustic-guitar", "electric-guitar")),
    ("keys", ("piano", "organ", "keys")),
    ("the lead", ("lead-vocal", "speech")),
    ("BGVs", ("bgv", "choir")),
    ("the rest", ("sax", "playback")),
]


def group_index(role: str) -> int:
    for k, (_, roles) in enumerate(GROUPS):
        if role in roles:
            return k
    return len(GROUPS)  # anything else comes last


def schedule_of(roles: dict[str, str], gap_s: float = GAP_S) -> list[tuple[float, str, list[str]]]:
    """[(start seconds, group name, track names)] for the groups that have tracks, one after another."""
    by: dict[int, list[str]] = {}
    for n, r in roles.items():
        by.setdefault(group_index(r), []).append(n)
    out = []
    for step, k in enumerate(sorted(by)):
        name = GROUPS[k][0] if k < len(GROUPS) else "the rest"
        out.append((step * gap_s, name, sorted(by[k])))
    return out


def staged_items(faders: dict[str, float], roles: dict[str, str], ids: dict[str, str], *,
                 eq_params: dict[str, tuple[int, dict]] | None = None, pans: dict[str, float] | None = None,
                 sends: dict[str, list[tuple[int, float]]] | None = None, gap_s: float = GAP_S) -> tuple[list[dict], list]:
    """The whole mix as PlanItems with start times, and the schedule.
    faders: name -> dB; eq_params: name -> (device index, params) for the carve and box cuts; pans: name -> pan."""
    sched = schedule_of({n: roles.get(n, "") for n in set(faders) | set(eq_params or {}) | set(pans or {})}, gap_s)
    start_of = {n: t for t, _, names in sched for n in names}
    items: list[dict] = []
    for n, (at, params) in (eq_params or {}).items():
        for pid, val in params.items():
            ramp = 0.0 if pid.endswith("_type") or pid.endswith("_on") else EQ_RAMP_S
            items.append(runs.item(ids[n], "param", float(val), device=at, param=pid, ramp=ramp, start=start_of[n], type="eq8"))
    for n, db in faders.items():
        items.append(runs.item(ids[n], "volume", float(db), ramp=FADER_GLIDE_S, start=start_of[n]))
    for n, pan in (pans or {}).items():
        items.append(runs.item(ids[n], "pan", float(pan), ramp=PAN_GLIDE_S, start=start_of[n]))
    for n, lst in (sends or {}).items():
        for idx, db in lst:
            items.append(runs.item(ids[n], "send", float(db), send=idx, ramp=PAN_GLIDE_S, start=start_of[n]))
    items.sort(key=lambda it: it["start"])
    return items, sched


def not_applied(sched: list, first_group: int) -> list[str]:
    """The tracks of the groups that had not started when the run ended: what "N changes not applied" is about."""
    return [t for _, _, tracks in sched[first_group:] for t in tracks]


def stopped(run: runs.Run, sched: list, first_group: int) -> None:
    """The lease is gone (Stop, a collection switch, an operator rack edit): a failed line that names what was not
    applied. The desk rolls a stopped build back and says so itself; this is the tool's own word for the banner."""
    left = not_applied(sched, first_group)
    why = f": {run.revoked_why}" if getattr(run, "revoked_why", "") else ""
    named = f"; not applied: {', '.join(left)}" if left else ""
    run.progress(f"Stopped before the mix was finished{why}{named}", None, "failed")


def narrate(run: runs.Run, sched: list, sleep: Callable[[float], None] = time.sleep, done_text: str = "") -> bool:
    """The banner's messages while the staged plan plays: "Building the mix: kick and bass first ... guitars ...".
    The heartbeat thread keeps the lease meanwhile (the desk holds it until the last batch commits). Returns False,
    with a failed line naming the groups not applied, when the run was revoked before the schedule ended."""
    last = 0.0
    names = [n for _, n, _ in sched]
    for k, (t, name, tracks) in enumerate(sched):
        if t > last:
            if not run.wait(t - last):
                stopped(run, sched, k)
                return False
            last = t
        said = " ... ".join(names[:k + 1])
        run.progress(f"Building the mix: {said}" if k else f"Building the mix: {name} first",
                     (k + 1) / (len(sched) + 1), "working")
    if not run.wait(FADER_GLIDE_S):
        stopped(run, sched, len(sched))
        return False
    if done_text:
        run.progress(done_text, 1.0, "done", undo=True)
    return True


# ---------------------------------------------------------------- Build's box cuts (§8b.5)

def box_cuts(tracks: dict[str, dict], rate: int, racks: dict[str, list[dict]], singers_of: dict[str, str],
             corrections: list[dict] | None = None, room: str = "", existing: dict[str, list] | None = None
             ) -> tuple[dict[str, list[tuple]], list[str]]:
    """T9 cuts for Build. tracks: name -> {"x", "role"} (the recording after the new rack); racks: name -> the
    planned rack (devices with params) for the net-of-rack measure. Returns ({name: [(hz, gain, q, why)]}, notes)."""
    import detectors
    import livefix
    import singers
    cuts: dict[str, list[tuple]] = {}
    notes: list[str] = []
    for name, t in tracks.items():
        role = t["role"]
        if role not in livefix.BOX_ROLES:
            continue
        rack = racks.get(name, [])
        others = [o["x"] for n, o in tracks.items() if n != name]
        scan = detectors.Scan(t["x"], rate, others)
        found, why = detectors.fixed_resonances(scan, 500.0, 800.0)
        if why:
            notes.append(f"{name}: box check not sure ({why})")
            continue
        narrow = [f for f in found if f.kind == "narrow"]
        cut_at = lambda hz, rack=rack: livefix.eq_cut_at(rack, hz)  # noqa: E731
        chosen: tuple | None = None
        for corr in singers.for_strip(corrections or [], singers_of.get(name, ""), room):
            verdict, net, sentence = singers.decide(corr, narrow, cut_at)
            notes.append(sentence)
            if verdict == "apply":
                f = next(r for r in narrow if abs(__import__("math").log2(r.hz / corr["hz"])) <= singers.STILL_THERE_OCT)
                chosen = (f.hz, net, corr.get("q", 4.0), f"{singers_of.get(name)}'s remembered box cut")
                break
        if chosen is None:
            strong = [f for f in narrow if f.prominence_db >= detectors.AUTO_PROMINENCE_DB]
            if strong:
                f = strong[0]
                net = 3.0 - cut_at(f.hz)
                if net >= singers.MIN_NET_CUT_DB:
                    chosen = (f.hz, net, 4.0, f"box (T9): {f.prominence_db:.1f} dB over its neighbours at {f.hz:.0f} Hz")
                else:
                    notes.append(f"{name}: box at {f.hz:.0f} Hz, the rack already cuts {cut_at(f.hz):.1f} dB there")
            elif narrow:
                notes.append(f"{name}: a possible box at {narrow[0].hz:.0f} Hz ({narrow[0].prominence_db:.1f} dB, under the "
                             f"{detectors.AUTO_PROMINENCE_DB:.0f} dB bar): left alone")
        if chosen:
            hz, net, q, why_ = chosen
            # The 9 dB cap counts the rack's cuts and Build's carves already on this track.
            bands = [b for d in rack if d.get("type") == "eq8" for b in limits.eq_bands_of(d.get("params") or {})]
            for chz, cg, cq, _ in (existing or {}).get(name, []):
                bands.append({"n": 0, "type": 3, "freq": float(chz), "gain": float(cg), "q": float(cq), "on": True})
            room_db = limits.room_for_cut(bands, hz, net)
            if room_db < singers.MIN_NET_CUT_DB:
                notes.append(f"{name}: box at {hz:.0f} Hz, already cut {limits.cut_depth_at(bands, hz):.1f} dB there (the most is 9)")
                continue
            cuts.setdefault(name, []).append((round(hz), -round(room_db, 1), q, why_))
    return cuts, notes
