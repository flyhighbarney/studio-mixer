"""Offline Autopilot: mixes a folder of stems the way the Sound Desk would,
through the desk's own effects (studio-mixer's DSP, via tests/dsp's
dsp-render), and compares the result with a reference mix.

  python offline_autopilot.py <stems folder> --roles roles.json --exe dsp-render.exe
      [--reference "mix.wav"]        a finished mix of these stems (the demo)
      [--learn targets.json]         learn targets from the stems as they are (a pro mix's parts)
      [--targets targets.json]       Autopilot's targets (learned from a mix you trust)
      [--scramble SEED]              first undo the stems' mix: random level and tone per stem
      [--style church-acoustic]      the mix style
      [--start 60 --seconds 90]      the section rendered
      [--out folder]                 where the mix, the reference excerpt and report.md go

Steps (as on the desk): the Analyzer's measurements of every stem (spectrum,
loudness, peak, loudness spread); Auto EQ's plan (engine.make_plans) and the
style's EQ; each track's rack (livechain.full_chain: gain/gate, cut EQ,
compressor, boost EQ, saturation, air, where each is needed); the rack run
through the real effects; the Copilot's balance (each track to its place
from the style's rules, mixprofile.track_levels); the vocal reverb returns;
the master chain (tonal EQ toward the target, a glue compressor, a limiter).

Needs numpy and scipy (like simulate.py). Copyright (C) 2026 Glad Tidings
Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import livechain  # noqa: E402
import mixprofile as mp  # noqa: E402
import simulate as sim  # noqa: E402
import styles  # noqa: E402
from engine import Move, Plan, Spectrum, make_plans, plan_master  # noqa: E402

GATE = -50.0


def momentary(x: np.ndarray, rate: int) -> list[float]:
    """400 ms K-weighted loudness every 100 ms (the Analyzer's momentary)."""
    from scipy.signal import sosfilt
    kw = sosfilt(sim.k_weighting(rate), x, axis=1)
    block = rate // 10
    nb = x.shape[1] // block
    e = (kw[:, :nb * block] ** 2).reshape(2, nb, block).mean(axis=2).sum(axis=0)
    return [(-0.691 + 10 * math.log10(e[max(0, b - 3):b + 1].mean())) if e[max(0, b - 3):b + 1].mean() > 1e-12
            else -120.0 for b in range(nb)]


def shape_of(an: dict) -> list[float]:
    """The long spectrum smoothed +-1/6 octave, on its 100 Hz-10 kHz mean (learn.py's shape)."""
    db = np.array([b["db"] for b in an["long"]])
    sm = np.array([db[max(0, i - 1):i + 2].mean() for i in range(len(db))])
    mid = [i for i, c in enumerate(sim.CENTRES) if 100 <= c <= 10000]
    return [round(float(v - sm[mid].mean()), 2) for v in sm]


def load(folder: Path, roles: dict) -> dict:
    out = {}
    for f in sorted(folder.glob("*.wav")):
        name = sim.track_name(f)
        key = next((k for k in roles if k.lower() in f.name.lower()), None)
        if key is None:
            continue
        x, rate = sim.read_wav(f)
        out[key] = {"x": x.astype(np.float64), "rate": rate, "role": roles[key], "file": name}
    return out


def learn(tracks: dict, reference: np.ndarray | None, rate: int) -> dict:
    """Targets from stems that are already a finished mix's parts: each role's shape, level against
    the lead, and the measurements that decide what a part needs (spread, tilt, harm)."""
    lead = next(n for n, t in tracks.items() if t["role"] == "lead-vocal")
    meas = {}
    for n, t in tracks.items():
        an = sim.analyse(t["x"], rate)
        spec = ([b for b in sim.CENTRES], [b["db"] for b in an["long"]])
        meas[n] = {"an": an, "lufs": sim.gated_loudness(t["x"], rate),
                   "stats": livechain.track_stats(spec, momentary(t["x"], rate))}
    lead_lu = meas[lead]["lufs"]
    by_role: dict[str, list] = {}
    for n, t in tracks.items():
        by_role.setdefault(t["role"], []).append(n)
    targets = {}
    for role, names in by_role.items():
        shapes = np.array([shape_of(meas[n]["an"]) for n in names])
        stats = {}
        for k in ("spread", "tilt", "harm"):
            vals = [meas[n]["stats"][k] for n in names if k in meas[n]["stats"]]
            if vals:
                stats[k] = round(float(np.median(vals)), 2)
        targets[role] = {"from": names, "shape": [round(float(v), 2) for v in shapes.mean(axis=0)],
                         "level_lu": round(float(np.mean([meas[n]["lufs"] - lead_lu for n in names])), 2),
                         "stats": stats}
    out = {"about": "Learned from a finished mix's stems (offline_autopilot.py --learn)", "bands": sim.CENTRES,
           "targets": targets}
    if reference is not None:
        out["master_shape"] = shape_of(sim.analyse(reference, rate))
    return out


def scramble(tracks: dict, seed: int, rate: int) -> dict:
    """Undo a mix: each stem gets a random level (+-6 dB) and a random tone tilt (+-3 dB shelves)."""
    rng = np.random.default_rng(seed)
    out = {}
    for n, t in tracks.items():
        g = float(rng.uniform(-6, 6))
        lo, hi = float(rng.uniform(-3, 3)), float(rng.uniform(-3, 3))
        p = Plan("track", 0, n, "")
        p.moves = [Move("low-shelf", 200.0, lo, 0.71), Move("high-shelf", 4000.0, hi, 0.71)]
        y = sim.run_eq(t["x"], p, rate) * 10 ** (g / 20)
        out[n] = {**t, "x": y, "scramble": (round(g, 1), round(lo, 1), round(hi, 1))}
    return out


def render(exe: str, kind: str, params: dict, x: np.ndarray, rate: int, work: Path) -> np.ndarray:
    a, b = work / "in.wav", work / "out.wav"
    sim.write_wav(a, x, rate)
    args = [exe, kind, str(a), str(b), "--compensate"] + [f"{k}={v}" for k, v in params.items() if not isinstance(v, str)]
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"dsp-render {kind}: {r.stderr.strip()[:300]}")
    y, _ = sim.read_wav(b)
    return y.astype(np.float64)


def lufs(x: np.ndarray, rate: int) -> float:
    return sim.gated_loudness(x, rate)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="Offline Autopilot through the desk's own effects.")
    ap.add_argument("folder")
    ap.add_argument("--roles", required=True)
    ap.add_argument("--exe", required=True)
    ap.add_argument("--reference")
    ap.add_argument("--learn")
    ap.add_argument("--targets")
    ap.add_argument("--scramble", type=int)
    ap.add_argument("--style", default="church-acoustic")
    ap.add_argument("--start", type=float, default=60.0)
    ap.add_argument("--seconds", type=float, default=90.0)
    ap.add_argument("--out", default="offline-autopilot")
    ap.add_argument("--build", action="store_true",
                    help="Autopilot Build: gain staging, kick+bass to -6 dBFS, then each part one at a time (buildmix.py)")
    ap.add_argument("--stream-lufs", type=float, default=None, help="master loudness (default: the style's stream, -14)")
    args = ap.parse_args(argv)
    styles.apply(args.style)
    roles = json.loads(Path(args.roles).read_text(encoding="utf-8"))
    tracks = load(Path(args.folder), roles)
    rate = next(iter(tracks.values()))["rate"]
    ref = None
    if args.reference:
        ref, _ = sim.read_wav(Path(args.reference))
        ref = ref.astype(np.float64)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    if args.learn:
        t = learn(tracks, ref, rate)
        Path(args.learn).write_text(json.dumps(t, indent=1), encoding="utf-8")
        print(f"learned {len(t['targets'])} roles -> {args.learn}")
    targets = json.loads(Path(args.targets).read_text(encoding="utf-8-sig")) if args.targets else None
    if args.scramble is not None:
        tracks = scramble(tracks, args.scramble, rate)

    # The Analyzer's report and Auto EQ's plan.
    rules = json.loads((HERE / "rules.json").read_text(encoding="utf-8"))
    desk = {"tracks": [], "returns": []}
    analysis = {"bands": [{"hz": c} for c in sim.CENTRES], "tracks": []}
    for i, (n, t) in enumerate(tracks.items()):
        an = sim.analyse(t["x"], rate)
        t["an"], t["id"] = an, f"t{i}"
        desk["tracks"].append({"id": t["id"], "name": n, "role": t["role"], "devices": []})
        analysis["tracks"].append({"id": t["id"], "name": n, "role": t["role"], "active": True, **an})
    plans = {p.name: p for p in make_plans(desk, analysis, rules, {}, False, (targets or {}).get("targets"))}
    styles.add_eq(list(plans.values()))

    a, b = int(args.start * rate), int((args.start + args.seconds) * rate)
    leads = [n for n, t in tracks.items() if t["role"] == "lead-vocal"]
    place = mp.track_levels({n: t["role"] for n, t in tracks.items()}, leads)
    # A learned mix's levels win where there is one for the part's role (as the Copilot does).
    for n, t in tracks.items():
        lt = ((targets or {}).get("targets") or {}).get(t["role"])
        if lt and lt.get("level_lu") is not None and n not in leads:
            place[n] = lt["level_lu"]
    lines = [f"# Offline Autopilot: {Path(args.folder).name}", "",
             f"Style **{args.style}**; section {args.start:.0f}-{args.start + args.seconds:.0f} s; "
             + (f"stems scrambled (seed {args.scramble}); " if args.scramble is not None else "stems as given; ")
             + (f"targets {Path(args.targets).name}" if args.targets else "no learned targets"), "",
             "| Track | Role | Scramble (dB, low, high) | Rack (needed effects) |", "|---|---|---|---|"]
    rendered = {}
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        for n, t in tracks.items():
            p = plans[n]
            spec = (sim.CENTRES, [x["db"] for x in t["an"]["long"]])
            mom = momentary(t["x"], rate)
            st = livechain.track_stats(spec, mom)
            loud = livechain.loud_loudness(mom)
            chain = livechain.full_chain(t["role"], None, (targets or {}).get("targets", {}), t["an"]["peak_db"],
                                         p.moves if not p.skipped else [], p.output_db, spec,
                                         loud if loud is not None else livechain.long_loudness(spec), st)
            y = t["x"][:, a:b]
            for slot, kind, params, why in chain:
                y = render(args.exe, kind, params, y, rate, work)
            rendered[n] = y
            lines.append(f"| {n} | {t['role']} | {t.get('scramble', '-')} | "
                         + " > ".join(f"{slot} ({why.split(':')[0] if ':' in why else why})" for slot, *_rest, why in chain) + " |")
            print(f"  {n:<26} {t['role']:<16} " + " > ".join(s for s, *_ in chain), flush=True)

        if args.build:
            # Autopilot Build: one part at a time inside, kick and bass to -6 dBFS first, headroom kept.
            import buildmix
            learned = {n for n, t in tracks.items()
                       if ((targets or {}).get("targets") or {}).get(t["role"], {}).get("level_lu") is not None}
            built = buildmix.build({n: {"x": y, "role": tracks[n]["role"]} for n, y in rendered.items()},
                                   rate, place, learned)
            for n, cuts in built.carves.items():  # the carves through the desk's own EQ
                rendered[n] = render(args.exe, "eq8", livechain.eq_params([("bell", f, g, q) for f, g, q, _ in cuts]),
                                     rendered[n], rate, work)
            lines += ["", "## Build, one part at a time", "", "```"] + built.story + ["```", ""]
            lines += [f"- carve: {n}: " + ", ".join(f"{g:+.1f} dB at {f} Hz ({why})" for f, g, q, why in c)
                      for n, c in built.carves.items()]
            for s in built.story:
                print("  " + s)
            lev = {n: lufs(y, rate) for n, y in rendered.items()}
            fader = {n: built.fader.get(n, -60.0) for n in rendered}
            lead_lev = 10 * math.log10(sum(10 ** ((lev[n] + fader[n]) / 10) for n in leads))
        else:
            # The Copilot's balance: every track to its place against the lead.
            lev = {n: lufs(y, rate) for n, y in rendered.items()}
            lead_lev = 10 * math.log10(sum(10 ** (lev[n] / 10) for n in leads))
            fader = {n: (0.0 if n in leads else lead_lev + place[n] - lev[n]) for n in rendered}
        mix = sum(rendered[n] * 10 ** (fader[n] / 20) for n in rendered)
        # The vocal reverb returns (Room for the lead, Hall for the BGVs).
        for bus, v in mp.VOCAL_REVERB.items():
            members = [n for n in rendered if mp.vocal_bus_of(tracks[n]["role"]) == bus]
            if not members:
                continue
            send = sum(rendered[n] * 10 ** ((fader[n] + v["send_db"]) / 20) for n in members)
            mix = mix + render(args.exe, "reverb", livechain.vocal_return_params(bus), send, rate, work)
        # The master: tonal EQ toward the target, glue compressor, limiter to the loudness.
        master = mix
        if targets and targets.get("master_shape"):
            an = sim.analyse(master, rate)
            moves, err = plan_master(Spectrum(sim.CENTRES, [x["db"] for x in an["long"]]),
                                     {**rules.get("mix", {}).get("master", {}),
                                      "target_curve": [[h, d] for h, d in zip(targets["bands"], targets["master_shape"])
                                                       if 30 <= h <= 18000]})
            master = render(args.exe, "eq8", livechain.eq_params([(m.shape, m.hz, m.gain, m.q) for m in moves[:8]]),
                            master, rate, work)
            lines += ["", f"Master EQ toward the target: " + ", ".join(f"{m.shape} {m.hz:.0f} Hz {m.gain:+.1f}" for m in moves[:8])
                      + f" (left {err:.1f} dB rms)"]
        integ = lufs(master, rate)
        master = render(args.exe, "compressor", {"character": 1.0, "ratio": 2.0, "attack": 30.0, "release": 300.0,
                                                 "auto_release": 1.0, "threshold": round(integ + 4.0, 1), "knee": 6.0,
                                                 "makeup": 0.0, **livechain.COMP_RESET}, master, rate, work)
        aim = args.stream_lufs if args.stream_lufs is not None else mp.STREAM["lufs"]
        ceiling = -1.0 if args.stream_lufs is not None else mp.STREAM["ceiling_db"]
        g = aim - lufs(master, rate)
        for _ in range(2):
            lim = render(args.exe, "limiter", {"gain": round(max(-24.0, min(24.0, g)), 2), "ceiling": ceiling,
                                               "max_output": ceiling, "auto_release": 1.0, "lookahead": 1.0}, master, rate, work)
            g += aim - lufs(lim, rate)
        master = lim
    sim.write_wav(out / "autopilot-mix.wav", master.astype(np.float32), rate)

    # Against the reference: the same section, the same loudness.
    lines += ["", "## Balance (LU against the lead, each track as it sits in the mix)", "",
              "| Track | Fader | Autopilot | Reference | Off |", "|---|---|---|---|---|"]
    if ref is not None:
        rsec = ref[:, a:b]
        rsec = rsec * 10 ** ((lufs(master, rate) - lufs(rsec, rate)) / 20)
        sim.write_wav(out / "reference-excerpt.wav", rsec.astype(np.float32), rate)
        orig = load(Path(args.folder), roles)
        rl = {n: lufs(orig[n]["x"][:, a:b], rate) for n in rendered}
        rlead = 10 * math.log10(sum(10 ** (rl[n] / 10) for n in leads))
        errs = []
        for n in rendered:
            mine = lev[n] + fader[n] - lead_lev
            theirs = rl[n] - rlead
            errs.append(mine - theirs)
            lines.append(f"| {n} | {fader[n]:+.1f} | {mine:+.1f} | {theirs:+.1f} | {mine - theirs:+.1f} |")
        rms = math.sqrt(sum(e * e for e in errs) / len(errs))
        sm, sr = shape_of(sim.analyse(master, rate)), shape_of(sim.analyse(rsec, rate))
        sel = [i for i, c in enumerate(sim.CENTRES) if 40 <= c <= 16000]
        tone = math.sqrt(sum((sm[i] - sr[i]) ** 2 for i in sel) / len(sel))
        lines += ["", f"**Balance error: {rms:.1f} dB rms** over {len(errs)} tracks. **Tone error: {tone:.1f} dB rms** "
                  f"(1/6-octave shape, 40 Hz-16 kHz). Loudness {lufs(master, rate):.1f} LUFS, peak "
                  f"{20 * math.log10(np.abs(master).max()):.1f} dBFS; reference {lufs(ref[:, a:b], rate):.1f} LUFS."]
        print(f"balance error {rms:.1f} dB rms, tone error {tone:.1f} dB rms")
    (out / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"-> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
