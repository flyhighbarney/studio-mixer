"""Autopilot Build: the mix built one track at a time, inside, with its own ears.

The owner's way of mixing (2026-11-27), the way an engineer builds a mix:

1. Gain staging first. Every track's input to the zero level (0 VU, about
   -18 dBFS RMS, which is about -20 LUFS; drums -22 so their hits keep under
   -6 dBFS). The rack's Gain slot does that; the faders start at 0 dB.
2. Kick and bass first, to -6 dBFS (Planetshakers): the two together peak at
   -6 dBFS on the mix bus. That leaves the headroom everything else needs.
3. Then each part comes in, one at a time, in build order: the rest of the
   drums, the guitars, the keys, the pads, the lead, the BGVs, the rest. Each
   goes to its place against what is already there (the style's rules or a
   learned mix), and the ears check it:
     - masking: the lead must be heard. When it comes in, an instrument that
       covers its presence (1-5 kHz) within 6 dB gets a cut there, up to 3 dB
       ("make room"). Kick and bass: if the bass sits on the kick's
       fundamental, the bass gets a small cut there.
     - audibility: a part placed by the style's rules alone (no learned
       level) that the mix buries is brought up, up to 3 dB. A learned level
       is kept: the producer tucked it on purpose.
     - headroom: after each part, the mix bus must still peak under -3 dBFS.
       Over it, every fader comes down by the same amount (the balance stays).
4. What it built is applied to the desk once, at the end. Outside, the desk
   plays on the whole time: only the Autopilot hears its virtual mix.

In: each track's audio after its rack, before the fader (offline: the
rendered stems; live: the desk's recorder, CaptureTracks), its role and its
place (LU against the lead). Out: each track's fader, its carve cuts, the
places as built (for the Copilot) and the step by step story.

Needs numpy and scipy. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
import sys
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from mixprofile import FREQUENCY_KINGS  # noqa: E402

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import simulate as sim  # noqa: E402
from engine import Move, Plan  # noqa: E402

# The rules (docs/MIXING_RULES.md). Tune here.
RULES = {
    "zero_level_lufs": -20.0,      # gain staging: 0 VU, about -18 dBFS RMS
    "drum_zero_lufs": -22.0,       # drums lower: their hits are 15-20 dB over their average
    "track_peak_db": -3.0,         # a track's peaks after gain staging (mixprofile.GAIN_STAGE)
    "anchor_peak_db": -6.0,        # kick + bass together peak here (Planetshakers)
    "bus_ceiling_db": -3.0,        # the mix bus never peaks over this before the master
    "mask_window_db": 6.0,         # an instrument within this of the lead's presence masks it
    "carve_most_db": 3.0,          # deepest "make room" cut
    "carve_q": 1.4,                # about an octave wide
    "presence_hz": (1000.0, 5000.0),
    "kick_fund_hz": (40.0, 100.0),
    "bass_carve_db": 2.0,
    "audible_share": 0.25,         # a part must win at least this share of its own bands
    "audible_raise_most_db": 3.0,
    "fader_most_db": 12.0,
    "fader_least_db": -60.0,
}

# Build order: groups of roles, the anchor first.
ANCHOR = ("kick", "bass-guitar")
ORDER = [
    ("drums", ("snare", "cajon", "tom", "overheads", "hihat")),
    ("guitars", ("acoustic-guitar", "electric-guitar")),
    ("keys", ("piano", "organ")),
    ("pads and synths", ("keys",)),
    ("lead", ("lead-vocal", "speech")),
    ("BGVs", ("bgv", "choir")),
    ("the rest", ("sax", "playback")),
]
DRUM_ROLES = ("kick", "snare", "cajon", "tom", "overheads", "hihat")
TEXTURE = ("keys", "hihat", "overheads", "tom")  # may sit under the mix: no audibility lift
# BGVs blend by design (with each other and the lead): their group level is the owner's rule (L2), never lifted.
BLEND = ("bgv", "choir")


@dataclass
class Built:
    fader: dict[str, float] = field(default_factory=dict)     # dB, on audio after the rack
    carves: dict[str, list] = field(default_factory=dict)     # name -> [(hz, gain_db, q, why)]
    places: dict[str, float] = field(default_factory=dict)    # LU against the lead, as built
    story: list[str] = field(default_factory=list)
    peak_db: float = -120.0
    mix: np.ndarray | None = None


def db(v: float) -> float:
    return 20 * math.log10(v) if v > 1e-12 else -120.0


def momentary(x: np.ndarray, rate: int) -> list[float]:
    """400 ms K-weighted loudness (LUFS) every 250 ms, like the Analyzer's momentary as the Autopilot reads it."""
    from scipy.signal import sosfilt
    kw = sosfilt(sim.k_weighting(rate), x, axis=1)
    e = (kw ** 2).sum(axis=0)
    win, hop = int(0.4 * rate), rate // 4
    out = []
    for at in range(0, max(0, e.size - win) + 1, hop):
        m = float(e[at:at + win].mean())
        out.append(-0.691 + 10 * math.log10(m) if m > 1e-12 else -120.0)
    return out


def at_loud_part(tracks: dict[str, dict], rate: int, loud: dict[str, float], most_db: float = 12.0) -> list[str]:
    """Faders are set on the loud part, the way a live engineer does (owner, 2026-11-27): a part the
    recording caught in a quieter section (a verse, the loop's quiet part) is brought up to the loud level
    it is known to reach after its rack (loud: name -> LUFS), so the mix is built as it will be at the
    chorus, and the quiet sections come out quieter (the Copilot rides them). Only up, at most most_db.
    Changes tracks' "x" in place; returns the story lines."""
    import livechain
    story = []
    for n, t in tracks.items():
        want = loud.get(n)
        heard = livechain.loud_loudness(momentary(t["x"], rate))
        if want is None or heard is None or want - heard <= 1.0:
            continue
        up = min(most_db, want - heard)
        t["x"] = t["x"] * 10 ** (up / 20)
        story.append(f"{n}: recorded in a quieter part ({heard:.0f} LUFS, its loud part {want:.0f}): "
                     f"built as at its loud part (+{up:.1f} dB)")
    return story


def peak_db(x: np.ndarray) -> float:
    return db(float(np.abs(x).max())) if x.size else -120.0


def band_db(x: np.ndarray, rate: int) -> np.ndarray:
    """The long 1/6-octave spectrum (dB), as the Analyzer reports it."""
    return np.array([b["db"] for b in sim.analyse(x, rate)["long"]])


def carve(x: np.ndarray, rate: int, hz: float, gain: float, q: float) -> np.ndarray:
    p = Plan("track", 0, "carve", "")
    p.moves = [Move("bell", hz, gain, q)]
    return sim.run_eq(x, p, rate)


def build(tracks: dict[str, dict], rate: int, place: dict[str, float], learned: set[str] | None = None,
          rules: dict | None = None) -> Built:
    """tracks: name -> {"x": (2, n) after the rack, "role"}. place: name -> LU against the lead.
    learned: the names whose place came from a learned mix (kept as heard)."""
    R = {**RULES, **(rules or {})}
    learned = learned or set()
    out = Built()
    x = {n: t["x"].astype(np.float64) for n, t in tracks.items()}
    role = {n: t["role"] for n, t in tracks.items()}
    lev = {n: sim.gated_loudness(x[n], rate) for n in x}
    playing = {n for n in x if lev[n] > -70}
    for n in sorted(set(x) - playing):
        out.story.append(f"{n}: silent while listening: left where it is")
    centres = np.array(sim.CENTRES)

    # 1. Gain staging: where each track arrives (its rack's Gain slot set it).
    out.story.append("1. Gain staging (each track's level after its rack; the zero level is "
                     f"{R['zero_level_lufs']:.0f} LUFS):")
    for n in sorted(playing, key=lambda k: role[k]):
        zero = R["drum_zero_lufs"] if role[n] in DRUM_ROLES else R["zero_level_lufs"]
        off = lev[n] - zero
        pk = peak_db(x[n])
        why = ("   <- held under zero by its peaks (transients)" if pk > R["track_peak_db"] - 1.5 else
               "   <- not gain staged") if abs(off) > 3 else ""
        out.story.append(f"   {n:<26} {lev[n]:6.1f} LUFS ({off:+.1f} from its zero), peak {pk:6.1f} dBFS{why}")

    # 2. The anchor: kick and bass (or, without a kick, the drum stems) to -6 dBFS together.
    anchor = [n for n in playing if role[n] in ANCHOR]
    drums = ("overheads", "snare", "cajon")  # without a kick track, the kit carries the kick
    if not any(role[n] == "kick" for n in anchor):
        anchor += [n for n in playing if role[n] in drums]
    if not anchor:
        anchor = [n for n in playing if role[n] in ("lead-vocal", "speech")][:1] or sorted(playing)[:1]
    # Kick and bass: a bass sitting on the kick's fundamental gets a small cut there.
    rel = {n: place.get(n, 0.0) - lev[n] for n in anchor}           # gains with the lead at 0 LUFS
    kicks = [n for n in anchor if role[n] in ("kick",) + drums]
    basses = [n for n in anchor if role[n] == "bass-guitar"]
    if kicks and basses:
        lo, hi = R["kick_fund_hz"]
        sel = (centres >= lo) & (centres <= hi)
        k_spec = band_db(sum(x[n] * 10 ** (rel[n] / 20) for n in kicks), rate)
        i = int(np.flatnonzero(sel)[int(np.argmax(k_spec[sel]))])
        f = float(centres[i])
        for b in basses:
            # As they will sit: the bass is "on" the kick if it comes within 3 dB of it there.
            gap = band_db(x[b] * 10 ** (rel[b] / 20), rate)[i] - k_spec[i]
            if gap > -3:
                g = -round(min(R["bass_carve_db"], 1.0 + max(0.0, gap) * 0.5), 1)
                x[b] = carve(x[b], rate, f, g, 2.0)
                out.carves.setdefault(b, []).append((round(f), g, 2.0, "room for the kick's fundamental"))
    p0 = peak_db(sum(x[n] * 10 ** (rel[n] / 20) for n in anchor))
    lead_lufs = R["anchor_peak_db"] - p0                              # where the lead will sit
    gain: dict[str, float] = {}
    for n in anchor:
        gain[n] = rel[n] + lead_lufs
    mix = sum(x[n] * 10 ** (gain[n] / 20) for n in anchor)
    out.story.append(f"2. Kick and bass first: {', '.join(sorted(anchor))} together peak at {peak_db(mix):.1f} dBFS "
                     f"(the rule: {R['anchor_peak_db']:.0f}). That puts the lead at {lead_lufs:.1f} LUFS.")

    # 3. Each part in build order, one at a time, with the ears on.
    added = set(anchor)
    step = 3
    lead_names = [n for n in playing if role[n] in ("lead-vocal", "speech")]
    for gname, roles in ORDER + [("unassigned", ())]:
        names = sorted(n for n in playing - added if (role[n] in roles if roles else True))
        if not names:
            continue
        for n in names:
            gain[n] = lead_lufs + place.get(n, -10.0) - lev[n]
        # The lead comes in: make room in the instruments covering its presence.
        if gname == "lead":
            lo, hi = R["presence_hz"]
            sel = (centres >= lo) & (centres <= hi)
            lead_spec = band_db(sum(x[n] * 10 ** (gain[n] / 20) for n in names), rate)
            for m in sorted(added):
                if role[m] in ("bgv", "choir"):
                    continue
                spec = band_db(x[m] * 10 ** (gain[m] / 20), rate)
                # A king is never carved in its home band (T13, 2026-11-28: Build cut the piano -3 dB at 1.1 kHz).
                sel_m = sel.copy()
                for kg in FREQUENCY_KINGS:
                    if role[m] == kg["role"]:
                        sel_m &= ~((centres >= kg["band"][0]) & (centres <= kg["band"][1]))
                if not sel_m.any():
                    continue
                over = spec[sel_m] - (lead_spec[sel_m] - R["mask_window_db"])
                k = int(np.argmax(over))
                if over[k] > 0:
                    f = float(centres[sel_m][k])
                    g = -round(min(R["carve_most_db"], 1.0 + over[k] * 0.5), 1)
                    x[m] = carve(x[m], rate, f, g, R["carve_q"])
                    out.carves.setdefault(m, []).append((round(f), g, R["carve_q"], "room for the lead's presence"))
            mix = sum(x[m] * 10 ** (gain[m] / 20) for m in added)
        for n in names:
            y = x[n] * 10 ** (gain[n] / 20)
            share = audible_share(y, mix, rate)
            note = ""
            if share < R["audible_share"] and n not in learned and role[n] not in TEXTURE + BLEND:
                lift = 0.0
                while share < R["audible_share"] and lift < R["audible_raise_most_db"]:
                    lift += 1.0
                    share = audible_share(y * 10 ** (lift / 20), mix, rate)
                gain[n] += lift
                y = x[n] * 10 ** (gain[n] / 20)
                note = f", buried: brought up {lift:+.0f} dB"
            mix = mix + y
            added.add(n)
            out.story.append(f"{step}. + {n} ({gname}): to {place.get(n, -10.0):+.1f} LU against the lead, "
                             f"heard in {share * 100:.0f}% of its bands{note}; bus peak {peak_db(mix):.1f} dBFS")
            step += 1
        # Headroom: the mix bus stays under the ceiling, all faders down together.
        pk = peak_db(mix)
        if pk > R["bus_ceiling_db"]:
            trim = R["bus_ceiling_db"] - pk
            for m in added:
                gain[m] += trim
            mix = mix * 10 ** (trim / 20)
            lead_lufs += trim
            out.story.append(f"   headroom: the bus peaked at {pk:.1f} dBFS, over {R['bus_ceiling_db']:.0f}: "
                             f"every fader {trim:+.1f} dB (the balance stays)")
    # The faders, within the desk's range; what a fader can't reach is said.
    for n in added:
        g = gain[n]
        if g > R["fader_most_db"]:
            out.story.append(f"   {n}: wants {g:+.1f} dB, the fader stops at {R['fader_most_db']:+.0f}: "
                             "its Gain slot should be higher (gain staging)")
        out.fader[n] = round(max(R["fader_least_db"], min(R["fader_most_db"], g)), 1)
    mix = sum(x[n] * 10 ** (out.fader[n] / 20) for n in added)
    lead_level = esum([lev[n] + out.fader[n] for n in lead_names]) if lead_names else lead_lufs
    for n in added:
        out.places[n] = round(lev[n] + out.fader[n] - lead_level, 2)
    out.peak_db = peak_db(mix)
    out.mix = mix
    out.story.append(f"Done: {len(added)} tracks, the mix bus peaks at {out.peak_db:.1f} dBFS "
                     f"({-out.peak_db:.1f} dB of headroom for the master), "
                     f"{sim.gated_loudness(mix, rate):.1f} LUFS before the master.")
    return out


def esum(levels: list[float]) -> float:
    s = sum(10 ** (v / 10) for v in levels)
    return 10 * math.log10(s) if s > 0 else -120.0


def audible_share(y: np.ndarray, mix, rate: int) -> float:
    """The share of a part's own bands (within 20 dB of its loudest band, 60 Hz-12 kHz) where it is no
    more than 3 dB under the mix already there: where the ear can still find it."""
    ys = band_db(y, rate)
    if isinstance(mix, (int, float)) or not np.any(mix):
        return 1.0
    ms = band_db(mix, rate)
    c = np.array(sim.CENTRES)
    own = (ys > ys.max() - 20) & (c >= 60) & (c <= 12000)
    if not own.any():
        return 0.0
    return float(np.mean(ys[own] > ms[own] - 3.0))
