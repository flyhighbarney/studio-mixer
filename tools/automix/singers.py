"""What Auto Mix remembers about a singer, only when you say so (plan §8b.4).

- Nothing is remembered by silence: after a fix, the banner offers "Remember for Sam"; only that stores the
  correction (rule P4: ask before a choice becomes a rule). `sounds.py` keeps the last fix in a file and
  `--remember` commits it.
- Corrections follow the SINGER field on the strip, not the channel (the strip's `voice` only means male or
  female, so a correction built on it would hit every male lead).
- A correction is stamped like Build's places (rule O6): singer, channel, mic, room and the date, with the
  resonance that was measured.
- The next Build or Tweak re-measures BEFORE the rack and applies the correction only if the resonance is still
  there, net of what the rack already cuts there; otherwise it says "no resonance there now; skipped".
- Room corrections are stored for the room, and only for a resonance that passed the strict room rule.

Standard library only. Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import json
import math
import os
import time
from pathlib import Path

STILL_THERE_OCT = 1 / 6      # a resonance within this of the stored one is "the same"
MIN_NET_CUT_DB = 0.5         # less than this left to cut after the rack: nothing to do


def store_dir() -> Path:
    return Path(os.environ.get("STUDIO_MIXER_STATE") or (Path(os.environ.get("LOCALAPPDATA") or Path.home()) / "studio-mixer"))


def corrections_path() -> Path:
    return store_dir() / "singer-corrections.json"


def last_fix_path() -> Path:
    return store_dir() / "last-sounds-fix.json"


def singer_of(strip: dict) -> str:
    """The strip's singer (GetDesk adds it per strip); '' when none is set."""
    return str(strip.get("singer") or "").strip()


def stamp(singer: str, channel: str, mic: str, room: str, finding: dict, scope: str = "singer", when: str | None = None) -> dict:
    """One correction with its stamp (rule O6)."""
    return {"scope": scope, "singer": singer, "channel": channel, "mic": mic, "room": room,
            "date": when or time.strftime("%Y-%m-%d"), "kind": "box", "hz": round(float(finding["hz"]), 1),
            "cut_db": float(finding.get("cut_db", 3.0)), "q": float(finding.get("q", 4.0)),
            "prominence_db": float(finding.get("prominence_db", 0.0)), "width": finding.get("kind", "narrow")}


def load(path: Path | None = None) -> list[dict]:
    try:
        got = json.loads((path or corrections_path()).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return []
    return [c for c in got.get("corrections", []) if isinstance(c, dict) and "hz" in c]


def save(corrections: list[dict], path: Path | None = None) -> None:
    p = path or corrections_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps({"about": "Auto Mix corrections you asked it to remember (singers and rooms)",
                             "corrections": corrections}, indent=1), encoding="utf-8")


def _key(c: dict) -> tuple:
    return (c["scope"], c.get("singer") if c["scope"] == "singer" else c.get("room"))


def remember(correction: dict, path: Path | None = None) -> list[dict]:
    """Stores a correction (replacing the same singer's or room's at about the same frequency)."""
    got = load(path)
    keep = [c for c in got if not (_key(c) == _key(correction)
                                   and abs(math.log2(c["hz"] / correction["hz"])) <= STILL_THERE_OCT)]
    keep.append(correction)
    save(keep, path)
    return keep


def forget(singer: str, path: Path | None = None) -> int:
    got = load(path)
    keep = [c for c in got if not (c["scope"] == "singer" and c.get("singer") == singer)]
    save(keep, path)
    return len(got) - len(keep)


def for_strip(corrections: list[dict], singer: str, room: str = "") -> list[dict]:
    """The corrections that could apply to a strip: its singer's, and its room's."""
    out = [c for c in corrections if c["scope"] == "singer" and singer and c.get("singer") == singer]
    out += [c for c in corrections if c["scope"] == "room" and room and c.get("room") == room]
    return out


def decide(correction: dict, resonances: list, rack_cut_at) -> tuple[str, float, str]:
    """Whether a stored correction applies now. `resonances` are the narrow fixed resonances measured before the
    rack (detectors.Finding objects or dicts with hz); `rack_cut_at(hz)` is the cut (dB >= 0) the rack already
    makes there. Returns (verdict, the cut still to make, a sentence):
    "apply" | "skip-gone" | "skip-covered"."""
    hz = correction["hz"]
    who = correction.get("singer") or correction.get("room") or "this strip"
    near = None
    for r in resonances:
        rhz = r["hz"] if isinstance(r, dict) else r.hz
        if abs(math.log2(rhz / hz)) <= STILL_THERE_OCT:
            near = r
            break
    if near is None:
        return "skip-gone", 0.0, f"{who}'s cut at {hz:.0f} Hz: no resonance there now; skipped"
    already = rack_cut_at(hz)
    net = correction.get("cut_db", 3.0) - already
    if net < MIN_NET_CUT_DB:
        return "skip-covered", 0.0, f"{who}'s cut at {hz:.0f} Hz: the rack already cuts {already:.1f} dB there; skipped"
    return "apply", round(net, 1), f"{who}: box cut at {hz:.0f} Hz, -{net:.1f} dB (remembered {correction.get('date', '?')})"


# ---------------------------------------------------------------- the Copilot's places, nudged by "Buried" / "Too loud"

PLACE_LIMIT_DB = 6.0


def place_offsets_path() -> Path:
    return store_dir() / "place-offsets.json"


def place_offsets(path: Path | None = None) -> dict[str, float]:
    """Track name -> dB the Copilot adds to that track's place against the lead (the fader stays yours)."""
    try:
        got = json.loads((path or place_offsets_path()).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return {}
    return {k: float(v) for k, v in got.get("offsets", {}).items() if isinstance(v, (int, float))}


def add_place_offset(name: str, delta_db: float, path: Path | None = None) -> float:
    """Moves a track's place by delta_db (at most PLACE_LIMIT_DB either way in all). Returns the new offset."""
    p = path or place_offsets_path()
    cur = place_offsets(p)
    cur[name] = max(-PLACE_LIMIT_DB, min(PLACE_LIMIT_DB, cur.get(name, 0.0) + delta_db))
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps({"about": "dB the Copilot adds to a track's place (Sounds: Buried / Too loud)",
                             "offsets": cur}, indent=1), encoding="utf-8")
    return cur[name]
