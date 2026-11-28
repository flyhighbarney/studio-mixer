"""A run on the desk: the lease, the heartbeat, the plan, the progress lines (plan §1 S3-S6, §5.1).

Every automatic write goes through one of these:

    with Run(obs, "autopilot", "tweak") as run:        # BeginRun ... EndRun
        run.progress("Listening: 30 s", 0.1, "listening")
        run.apply_plan(items, "Tweak live", live=True)  # one ApplyPlan, checked whole by the desk
        run.wait(4.0)                                    # the heartbeat keeps the lease meanwhile
        run.progress("Done", 1.0, "done", undo=True)

- BeginRun {client, kind} -> {token}; Heartbeat {token} every 5 s from a thread; ApplyPlan {token, label, live,
  items}; EndRun {token}; Undo {index?}. The desk revokes the lease on Stop, a collection switch, the desk
  stopping or an operator rack edit: a heartbeat the desk refuses sets `revoked`, and the run stops.
- `@progress {json}` lines on stdout (kind, text, fraction, state, undo) are what the desk reads for its banner.
- Python trims the plan to the limits before sending (limits.trim_items); a plan the desk still refuses is a bug,
  logged to stderr as such.

Standard library only. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
import threading
import time
from pathlib import Path
from typing import Callable

import limits

HEARTBEAT_S = 5.0
MISSES_TO_REVOKE = 2    # the lease is 15 s and a beat 5 s: two missed beats in a row still leave a third chance
KINDS = ("build", "tweak", "copilot-fix", "sounds", "undo")
STATES = ("listening", "working", "done", "failed", "needs-you", "needs")


class RunError(RuntimeError):
    """The desk would not start the run, or the lease is gone."""


class RunRefused(RunError):
    """The desk refused a plan. The plan was trimmed first, so this is a bug to report."""


def progress(kind: str, text: str, fraction: float | None = None, state: str = "working", undo: bool = False,
             out=None, **extra) -> str:
    """Prints one `@progress {json}` line (the contract's format) and returns it. `extra` adds optional fields
    (`remember`: the singer a "Remember for ..." button is offered for); the desk ignores fields it doesn't know."""
    if state not in STATES:
        raise ValueError(f"progress state {state!r}")
    if kind in ("copilot", "copilot-fix") and state == "needs-you":
        state = "needs"        # the Auto bar's word for "needs you" (the Autopilot / Copilot lines)
    # A NaN or infinite fraction is "unknown" (null), never 100 % (W9).
    frac = None if fraction is None or not math.isfinite(float(fraction)) else max(0.0, min(1.0, float(fraction)))
    body = {"kind": kind, "text": text, "fraction": frac, "state": state, "undo": bool(undo)}
    body.update({k: v for k, v in extra.items() if v is not None})
    line = "@progress " + json.dumps(body, ensure_ascii=False)
    stream = out or sys.stdout
    print(line, file=stream, flush=True)
    return line


class CliParser(argparse.ArgumentParser):
    """An argument parser for the tools the desk starts: a bad argument is a failed `@progress` line (the banner shows
    it) and exit code 2, never a traceback (plan K3)."""

    def __init__(self, *a, kind: str = "tweak", **k):
        super().__init__(*a, **k)
        self.kind = kind

    def error(self, message: str):
        progress(self.kind, f"Can't start: {message}", None, "failed")
        self.print_usage(sys.stderr)
        print(f"{self.prog}: error: {message}", file=sys.stderr, flush=True)
        raise SystemExit(2)


def positive_float(text: str) -> float:
    """argparse type: a number above zero (not 0, not negative, not NaN or infinite)."""
    try:
        v = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f"{text!r} is not a number") from None
    if not math.isfinite(v) or v <= 0:
        raise argparse.ArgumentTypeError(f"{text!r} must be more than 0")
    return v


def read_json_file(path: str, kind: str, what: str = "the targets file") -> dict:
    """A JSON file the user named (targets, places): a missing or broken file is a failed line and exit code 2."""
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8-sig"))
        if not isinstance(data, dict):
            raise ValueError("it is not a JSON object")
        return data
    except (OSError, ValueError) as e:
        progress(kind, f"Can't read {what} {path}: {e}", None, "failed")
        raise SystemExit(2) from None


def item(strip: str, what: str, value: float, *, device: int | None = None, param: str | None = None,
         send: int | None = None, ramp: float = 0.0, start: float = 0.0, type: str | None = None) -> dict:
    """One PlanItem as the desk's JSON: {strip, what: volume|pan|send|param|on, send, device, param, value,
    ramp, start}. `type` (the device type) is only for the live whitelist check here; the desk knows its own."""
    d: dict = {"strip": strip, "what": what, "value": float(value), "ramp": float(ramp), "start": float(start)}
    if device is not None:
        d["device"] = int(device)
    if param is not None:
        d["param"] = param
    if send is not None:
        d["send"] = int(send)
    if type is not None:
        d["type"] = type
    return d


def wire(items: list[dict]) -> list[dict]:
    """The items as sent: the helper-only `type` field removed."""
    return [{k: v for k, v in it.items() if k != "type"} for it in items]


class Run:
    def __init__(self, obs, client: str, kind: str, heartbeat_s: float = HEARTBEAT_S, say: Callable | None = None,
                 sleep: Callable[[float], None] = time.sleep, clock: Callable[[], float] = time.monotonic):
        if kind not in KINDS:
            raise ValueError(f"run kind {kind!r}")
        self.obs, self.client, self.kind = obs, client, kind
        self.heartbeat_s = heartbeat_s
        self.token: int | None = None
        self.revoked = threading.Event()
        self.revoked_why = ""
        self.beats = 0
        self.misses = 0                  # consecutive heartbeats that got no answer (transport error, busy desk)
        self.pending = 0                 # EndRun's reply: staged changes the desk is still applying after we left
        self.last_result: dict = {}
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._say = say or progress
        self._sleep, self._clock = sleep, clock

    # ------------------------------------------------------------ lease

    def begin(self) -> "Run":
        try:
            got = self.obs.mixer("BeginRun", {"client": self.client, "kind": self.kind})
        except Exception as e:  # the desk said no (a run is going, no desk, an old build)
            raise RunError(str(e)) from e
        if got.get("token") is None:
            raise RunError(got.get("error") or "the desk gave no run token")
        self.token = got["token"]
        self.revoked.clear()
        self._stop.clear()
        self._thread = threading.Thread(target=self._beat, name="run-heartbeat", daemon=True)
        self._thread.start()
        return self

    def _beat(self) -> None:
        period = self.heartbeat_s
        while not self._stop.wait(period):
            if not self.beat():
                return
            # After a miss, try again soon (the lease outlives one missed beat).
            period = min(1.0, self.heartbeat_s / 2) if self.misses else self.heartbeat_s

    @staticmethod
    def _transient(e: BaseException) -> bool:
        """A transport error or a busy desk says nothing about the lease; only an explicit refusal does."""
        text = str(e).lower()
        return isinstance(e, (OSError, TimeoutError)) or any(w in text for w in ("busy", "closed", "timed out", "timeout"))

    def beat(self) -> bool:
        """One heartbeat. Only an explicit ok:false / valid:false from the desk revokes at once; a transport error or a
        busy reply is retried, and the run is revoked after MISSES_TO_REVOKE of them in a row (plan B4, W5)."""
        if self.token is None:
            return False
        explicit, miss, why = False, False, ""
        try:
            got = self.obs.mixer("Heartbeat", {"token": self.token})
            if got.get("ok") is False or got.get("valid") is False:
                why = str(got.get("error") or "the desk no longer knows the run")
                if "busy" in why.lower():
                    miss = True
                else:
                    explicit = True
        except Exception as e:
            why = str(e)
            if self._transient(e):
                miss = True
            else:
                explicit = True
        if not explicit and not miss:
            self.beats += 1
            self.misses = 0
            return True
        if miss:
            self.misses += 1
            if self.misses < MISSES_TO_REVOKE:
                return True
        self.revoked_why = why
        self.revoked.set()
        return False

    def alive(self) -> bool:
        return self.token is not None and not self.revoked.is_set()

    def check(self) -> None:
        if not self.alive():
            raise RunError("the run was stopped" + (f": {self.revoked_why}" if self.revoked_why else ""))

    def end(self) -> None:
        self._stop.set()
        if self._thread is not None and self._thread is not threading.current_thread():
            self._thread.join(timeout=1.0)
        self._thread = None
        if self.token is not None:
            try:
                got = self.obs.mixer("EndRun", {"token": self.token})
                # The desk keeps the lease until the last staged batch has committed (reply: {ok, pending: N}).
                try:
                    self.pending = max(0, int(got.get("pending", 0) or 0))
                except (TypeError, ValueError):
                    self.pending = 0
            except Exception:
                pass  # the lease expires by itself after 15 s
            self.token = None

    def __enter__(self) -> "Run":
        return self.begin()

    def __exit__(self, *exc) -> None:
        self.end()

    # ------------------------------------------------------------ plans

    def apply_plan(self, items: list[dict], label: str, live: bool = False, desk: dict | None = None) -> dict:
        """Trims to the limits, then one ApplyPlan. Returns {"ok", "skipped", "sent", "trimmed", "dropped"}.
        "dropped" counts the items trimmed away, so a caller never says "Done" over a plan that lost items."""
        self.check()
        kept, why = trim_for(self.kind, items, live, desk)
        dropped = len(items) - len(kept)
        if not kept:
            return {"ok": True, "skipped": [], "sent": 0, "trimmed": why, "dropped": dropped}
        try:
            got = self.obs.mixer("ApplyPlan", {"token": self.token, "label": label, "live": bool(live),
                                               "items": wire(kept)})
        except Exception as e:
            print(f"BUG: the desk refused a plan Python had trimmed ({label}): {e}", file=sys.stderr, flush=True)
            raise RunRefused(str(e)) from e
        self.last_result = got
        return {"ok": got.get("ok", True), "skipped": list(got.get("skipped", [])), "sent": len(kept),
                "trimmed": why, "dropped": dropped}

    def structure(self, kind: str, data: dict) -> dict:
        """A rack-structure request (AddDevice, MoveDevice, RemoveDevice, AddReturn...) or a SetParams / SetStrip write
        carrying this run's token, so the desk journals it and does not take it for the operator (plan I1)."""
        self.check()
        return self.obs.mixer(kind, {**data, "token": self.token})

    def undo(self, index: int | None = None) -> dict:
        data = {} if index is None else {"index": int(index)}
        return self.obs.mixer("Undo", data)

    def wait(self, seconds: float, step: float = 0.25) -> bool:
        """Waits (the heartbeat thread keeps the lease); False when the run was revoked meanwhile."""
        end = self._clock() + seconds
        while self._clock() < end:
            if self.revoked.is_set():
                return False
            self._sleep(min(step, max(0.0, end - self._clock())))
        return not self.revoked.is_set()

    # ------------------------------------------------------------ banner

    def progress(self, text: str, fraction: float | None = None, state: str = "working", undo: bool = False,
                 **extra) -> str:
        return self._say(self.kind, text, fraction, state, undo, **extra) if extra else self._say(self.kind, text, fraction, state, undo)


def trim_for(kind: str, items: list[dict], live: bool, desk: dict | None = None) -> tuple[list[dict], list[str]]:
    """The items a run of this kind may send. The live-fix whitelist (limits.trim_items live=True) is the TWEAK rule:
    a "build" run keeps volume, pan, send and on (the desk's Build / BuildLive modes), and while live only the
    latency parameters are refused (plan-limits.hpp whatAllowed / paramAllowed)."""
    if kind != "build":
        return limits.trim_items(items, live, desk)
    kept, why = limits.trim_items(items, False, desk)
    if live:
        ok = []
        for it in kept:
            if it.get("what") == "param" and it.get("param") in limits.LATENCY_PARAMS:
                why.append(f"{it.get('strip')}: {it.get('param')} changes latency: not while live: dropped")
            else:
                ok.append(it)
        kept = ok
    return kept, why


def undo_ids(obs) -> list | None:
    """The ids of the desk's Undo entries now (GetUndo), or None when the desk can't say. Taken BEFORE a run begins,
    so that a failed run can find its OWN entry afterwards (`undo_own`)."""
    try:
        got = obs.mixer("GetUndo")
    except Exception:
        return None
    rows = got.get("undo") if isinstance(got, dict) else None
    if not isinstance(rows, list):
        return None
    return [r.get("id") for r in rows if isinstance(r, dict)]


def undo_own(obs, before: list | None) -> str:
    """Undoes the entries this run made: those in GetUndo now that were not there before (`before`, from `undo_ids`).
    The desk's Undo with no index takes the NEWEST entry, which is an EARLIER run's when this run had not committed
    anything yet, so the entry is always chosen by its id. Returns "undone", "nothing" (the run changed nothing the desk
    journals: nothing to undo) or "unknown" (the desk could not say which entry is ours: nothing was undone)."""
    if before is None:
        return "unknown"
    try:
        rows = obs.mixer("GetUndo").get("undo")
    except Exception:
        return "unknown"
    if not isinstance(rows, list):
        return "unknown"
    mine = sorted((r for r in rows if isinstance(r, dict) and r.get("id") not in before), key=lambda r: -int(r.get("index", 0)))
    for r in mine:                                  # the highest index first: the others keep their place
        obs.mixer("Undo", {"index": int(r.get("index", 0))})
    return "undone" if mine else "nothing"


class NoRun:
    """A run that takes no lease, for a dry run, which only reads (plan K9). The same calls as Run, no writes."""

    token = None
    pending = 0
    beats = 0

    def __init__(self, obs=None, client: str = "", kind: str = "tweak", say: Callable | None = None,
                 sleep: Callable[[float], None] = time.sleep, clock: Callable[[], float] = time.monotonic, **_):
        self.obs, self.client, self.kind = obs, client, kind
        self.revoked = threading.Event()
        self.revoked_why = ""
        self._say, self._sleep, self._clock = say or progress, sleep, clock

    def begin(self) -> "NoRun":
        return self

    def end(self) -> None:
        pass

    def __enter__(self) -> "NoRun":
        return self

    def __exit__(self, *exc) -> None:
        pass

    def alive(self) -> bool:
        return True

    def check(self) -> None:
        pass

    def apply_plan(self, *a, **k):
        raise RunError("a dry run changes nothing")

    structure = undo = apply_plan

    def wait(self, seconds: float, step: float = 0.25) -> bool:
        end = self._clock() + seconds
        while self._clock() < end:
            self._sleep(min(step, max(0.0, end - self._clock())))
        return True

    def progress(self, text: str, fraction: float | None = None, state: str = "working", undo: bool = False,
                 **extra) -> str:
        return self._say(self.kind, text, fraction, state, undo, **extra) if extra else self._say(self.kind, text, fraction, state, undo)


def try_run(obs, client: str, kind: str, **kw) -> Run | None:
    """A started run, or None when this desk build has no runs (an older plug-in): callers then use the
    old direct requests. A desk that has runs but says no (one is going already) raises RunError."""
    run = Run(obs, client, kind, **kw)
    try:
        return run.begin()
    except RunError as e:
        text = str(e).lower()
        if any(w in text for w in ("unknown", "not supported", "no such", "not implemented", "unrecognized")):
            return None
        raise
