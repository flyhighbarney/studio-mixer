"""The Autopilot's ears: the desk records every track (CaptureTracks) and this reads the files back.

`tap="pre"` records before each rack (what the source does, not what the Auto Mix did to it earlier);
`tap="post"` after the rack, before the fader. `outs=True` also records the outs (the Master and the buses), for
the glitch check (the plug-in adds that with the Automation work, 2026-11-27).

Needs numpy for loading (simulate.read_wav). Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import shutil
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable


@dataclass
class Capture:
    id: str
    name: str
    role: str
    path: str
    x: object = None            # (2, n) float array once loaded
    rate: int = 48000
    out: bool = False


@dataclass
class Recording:
    ok: bool
    why: str = ""
    files: dict[str, Capture] = field(default_factory=dict)   # by track name
    folder: Path | None = None
    rate: int = 48000

    def cleanup(self) -> None:
        if self.folder and self.folder.exists():
            shutil.rmtree(self.folder, ignore_errors=True)


def record(obs, seconds: float, tap: str = "pre", *, outs: bool = False, load: bool = True,
           tick: Callable[[float, float], None] | None = None, check: Callable[[], None] | None = None,
           sleep: Callable[[float], None] = time.sleep, clock: Callable[[], float] = time.monotonic,
           folder: Path | None = None) -> Recording:
    """Records every track for `seconds` and loads the files. `tick(recorded, seconds)` is called while it runs
    (the banner's progress); `check()` may raise to stop (a revoked run)."""
    folder = folder or Path(tempfile.mkdtemp(prefix="studio-mixer-ears-"))
    req = {"seconds": float(seconds), "folder": str(folder), "tap": tap}
    if outs:
        req["outs"] = True
    st = obs.mixer("CaptureTracks", req)
    give_up = clock() + seconds + 20.0
    while st.get("state") == "recording" and clock() < give_up:
        if tick:
            tick(float(st.get("recorded", 0.0)), seconds)
        if check:
            check()
        sleep(0.5)
        st = obs.mixer("CaptureTracks")
    rec = Recording(False, folder=folder)
    if st.get("state") != "done":
        rec.why = "the desk stopped recording (is the Sound Desk still running?)"
        return rec
    for f in st.get("files", []):
        cap = Capture(f.get("id", f.get("name", "")), f["name"], f.get("role", ""), f["path"], out=bool(f.get("out")))
        rec.files[cap.name] = cap
    if load:
        import simulate as sim
        for cap in rec.files.values():
            cap.x, cap.rate = sim.read_wav(Path(cap.path))
            rec.rate = cap.rate
    rec.ok = bool(rec.files)
    if not rec.ok:
        rec.why = "nothing was recorded (is the desk playing?)"
    return rec
