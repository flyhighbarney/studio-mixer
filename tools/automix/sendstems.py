"""Sends a multitrack recording to the Sound Desk: a track per stem (WAV),
named from its file and given its role, all playing from the desk's stem
transport, sample-locked. Then mix it on the desk as you would in a DAW
(faders, EQ, compressor, sends), with OBS open and its WebSocket server on.

  python sendstems.py <folder> [--only TEXT] [--roles roles.json] [--replace] [--play]
  python sendstems.py --transport play|stop|start|state [--seek SECONDS] [--loop on|off]
  python sendstems.py --save mix.json     keep the desk as you mixed it (GetDesk)

--only TEXT    only the WAVs whose names contain TEXT (one song of several)
--roles FILE   roles.json as simulate.py reads it: {"NAME": "role" or {"role": ...}}
--replace      remove the desk's tracks first (returns and outs stay)

Needs nothing installed. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from obsws import Obs, ObsError  # noqa: E402


def track_name(path: Path) -> str:
    m = re.search(r"\d{1,2}-\d{2}-\d{2}_(.+)$", path.stem)
    return (m.group(1) if m else path.stem).strip()


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser()
    p.add_argument("folder", nargs="?")
    p.add_argument("--only")
    p.add_argument("--roles")
    p.add_argument("--replace", action="store_true")
    p.add_argument("--play", action="store_true")
    p.add_argument("--transport", choices=["play", "stop", "start", "state"])
    p.add_argument("--seek", type=float)
    p.add_argument("--loop", choices=["on", "off"])
    p.add_argument("--save", metavar="FILE")
    p.add_argument("--port", type=int, default=4455)
    p.add_argument("--password", default=os.environ.get("OBS_WEBSOCKET_PASSWORD"))
    args = p.parse_args(argv)

    obs = Obs(port=args.port, password=args.password, timeout=180.0)  # reading stems takes a few seconds
    try:
        if args.folder:
            files = sorted(f for f in Path(args.folder).iterdir()
                           if f.suffix.lower() in (".wav", ".wave") and (not args.only or args.only in f.name))
            if not files:
                print("no WAV files there" + (f" with '{args.only}'" if args.only else ""))
                return 1
            roles = json.loads(Path(args.roles).read_text(encoding="utf-8-sig")) if args.roles else {}
            tracks = []
            for f in files:
                name = track_name(f)
                spec = roles.get(name)
                role = spec.get("role", "") if isinstance(spec, dict) else (spec or "")
                tracks.append({"file": str(f.resolve()), "name": name, **({"role": role} if role else {})})
            res = obs.mixer("LoadStems", {"tracks": tracks, "replace": args.replace})
            print(f"added {res.get('added', 0)} stem tracks, {res.get('length', 0):.1f} s")
            for t in tracks:
                print(f"  {t['name']:<20} {t.get('role', '(no role)')}")
            if res.get("failed"):
                print("not added:\n  " + res["failed"].replace("\n", "\n  "))
        action = args.transport or ("play" if args.play else None)
        if action or args.seek is not None or args.loop:
            if args.seek is not None:
                obs.mixer("Stems", {"action": "seek", "seconds": args.seek})
            if action and action != "state":
                obs.mixer("Stems", {"action": action})
            state = {"action": "state", **({"loop": args.loop == "on"} if args.loop else {})}
            st = obs.mixer("Stems", state)
            print(f"stems: {'playing' if st['playing'] else 'stopped'} at {st['position']:.1f} of {st['length']:.1f} s"
                  f", loop {'on' if st['loop'] else 'off'}")
        if args.save:
            desk = obs.mixer("GetDesk")
            Path(args.save).write_text(json.dumps(desk, indent=1), encoding="utf-8")
            print(f"saved the desk to {args.save}")
    except ObsError as e:
        print(f"error: {e}")
        return 1
    finally:
        obs.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
