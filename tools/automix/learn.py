"""Learns targets from a mix you made (the mixer page's my-mix.json): how
each track SOUNDS in your finished mix, not how you set the knobs.

For each track it renders the track through your chain (pagemix.py), then
measures its output with the Analyzer: its tonal shape (1/6-octave band
power, smoothed, lined up on its 100 Hz-10 kHz average) and its loudness
against the lead vocal. Plus each track's pan and reverb send, and the whole
mix's tonal shape for the master. Auto Mix then works out on its own the EQ
and levels that take any raw track to that sound (engine.fit_to_target).

  python learn.py <mixer-page folder> <roles.json> --out targets.json
      [--from NAME=KEY ...]   learn KEY ("bgv:male") only from track NAME
      [--skip NAME ...]       leave a track out (it keeps the sheet rules)

Keys are role:voice for vocals (lead-vocal:female, bgv:male…) and the role
for everything else. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import pagemix as pm  # noqa: E402
import simulate as sim  # noqa: E402


def shape_of(x2: np.ndarray, rate: int) -> list[float]:
    """The Analyzer's long spectrum, smoothed ±1/6 octave, on its 100 Hz-10 kHz mean."""
    db = np.array([b["db"] for b in sim.analyse(x2, rate)["long"]])
    sm = np.array([db[max(0, i - 1):i + 2].mean() for i in range(len(db))])
    mid = [i for i, c in enumerate(sim.CENTRES) if 100 <= c <= 10000]
    return [round(float(v), 2) for v in sm - sm[mid].mean()]


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser()
    p.add_argument("folder")
    p.add_argument("roles")
    p.add_argument("--settings", default=None)
    p.add_argument("--out", required=True)
    p.add_argument("--from", dest="pick", action="append", default=[], metavar="NAME=KEY")
    p.add_argument("--skip", action="append", default=[])
    args = p.parse_args(argv)
    folder = Path(args.folder)
    settings = json.loads(Path(args.settings or folder / "my-mix.json").read_text(encoding="utf-8"))
    roles = json.loads(Path(args.roles).read_text(encoding="utf-8"))
    session = json.loads((folder / "session.json").read_text(encoding="utf-8"))
    files = {t["name"]: folder / t["file"] for t in session["tracks"]}
    picks = dict(v.split("=", 1) for v in args.pick)

    def key_of(name: str) -> str:
        spec = roles.get(name, "")
        role = spec.get("role", "") if isinstance(spec, dict) else spec
        voice = spec.get("voice") if isinstance(spec, dict) else None
        return f"{role}:{voice}" if voice else role

    learned: dict[str, list] = {}
    lead_loud = None
    rate = 48000
    tracks = [s for s in settings["strips"] if s["kind"] == "track"]
    for s in tracks:
        x, rate = pm.read_mono(files[s["name"]])
        y = pm.eq(x, s["bands"], rate) * 10 ** (s["trim_db"] / 20)
        if s["compressor"] and s["compressor"]["on"]:
            y = pm.compress_fixed(y, rate, s["compressor"])
        y = y * (0.0 if s["fader_db"] <= -60 else 10 ** (s["fader_db"] / 20))
        y2 = np.vstack([y, y])
        loud = sim.gated_loudness(y2, rate) if np.abs(y).max() > 1e-6 else -120.0
        if key_of(s["name"]).startswith("lead-vocal"):
            lead_loud = loud
        s["_out"] = (y2, loud)
    for s in tracks:
        name, key = s["name"], key_of(s["name"])
        if not key or name in args.skip:
            print(f"  {name:<18} left out")
            continue
        y2, loud = s["_out"]
        # --from: the shape comes only from the picked track; levels and pans from all.
        shape_too = not (any(k == key for k in picks.values()) and picks.get(name) != key)
        if loud < -100:
            print(f"  {name:<18} silent in this mix: left out")
            continue
        pitch = None
        if shape_too and key.split(":")[0] in ("lead-vocal", "bgv", "choir"):
            try:  # the reference's own median pitch (rule T10: its register is not matched, only its colour)
                import detectors
                pitch = detectors.median_pitch(y2, rate)
            except Exception:
                pitch = None
        entry = {"track": name, "shape": shape_of(y2, rate) if shape_too else None, "level_lu": round(loud - lead_loud, 1),
                 "pitch_hz": pitch,
                 "pan": s["pan"], "reverb_db": s["reverb_send_db"]}
        learned.setdefault(key, []).append(entry)
        print(f"  {name:<18} -> {key:<20} {entry['level_lu']:+5.1f} LU  pan {s['pan']:+.2f}" + ("" if shape_too else "  (level and pan only)"))

    targets = {}
    for key, entries in learned.items():
        shape = np.mean([e["shape"] for e in entries if e["shape"] is not None], axis=0)
        targets[key] = {"from": [e["track"] for e in entries if e["shape"] is not None],
                        "shape": [round(float(v), 2) for v in shape],
                        "level_lu": round(float(np.mean([e["level_lu"] for e in entries])), 1),
                        "pans": [e["pan"] for e in entries],
                        "ref_pitch_hz": next((round(e["pitch_hz"], 1) for e in entries if e.get("pitch_hz")), None),
                        "reverb_db": entries[0]["reverb_db"]}
    # The vocal bus and the music bus as they sounded (for their corridors).
    import mixrules as mr
    buses = {"vocals": None, "music": None}
    for s in tracks:
        if "_out" not in s:
            continue
        role = key_of(s["name"]).split(":")[0]
        which = "vocals" if role in mr.VOCAL_ROLES + ("speech",) else "music" if role in mr.MUSIC_ROLES else None
        if which and s["_out"][1] > -100:
            y2 = s["_out"][0]
            buses[which] = y2 if buses[which] is None else buses[which] + y2
    bus_shapes = {k: shape_of(v, rate) for k, v in buses.items() if v is not None}
    mix, rate = pm.render(folder, settings)
    out = {"about": "Learned from a mix made by ear: each key's tonal shape (dB per Analyzer band, on its 100 Hz-10 kHz "
                    "mean), level against the lead vocal, pans and reverb send; 'master' is the whole mix's shape.",
           "source": str(Path(args.settings or folder / "my-mix.json").name),
           "bands": [round(c, 2) for c in sim.CENTRES],
           "master_shape": shape_of(mix, rate),
           "bus_shapes": bus_shapes,
           "targets": targets}
    Path(args.out).write_text(json.dumps(out, indent=1), encoding="utf-8")
    print(f"Wrote {args.out}: {len(targets)} targets")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
