"""Auto EQ's rule engine: the Analyzer's spectra + rules.json -> an EQ plan.

Pure functions, no OBS: automix.py feeds it what GetDesk and GetAnalysis
return, and test_engine.py feeds it made-up spectra.

Spectra are 1/6-octave band levels in dB (pink noise reads flat), the
Analyzer's "long" average over the time each track was playing.

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

# EQ Eight's band shapes (src/dsp/eq8.cpp, param a<n>_type).
SHAPES = {
    "low-cut-48": 0, "low-cut-12": 1, "low-shelf": 2, "bell": 3,
    "notch": 4, "high-shelf": 5, "high-cut-12": 6, "high-cut-48": 7,
}
EQ_BANDS = 8
EQ_GAIN_LIMIT = 15.0
FLOOR_DB = -120.0


@dataclass
class Move:
    """One EQ band: what the rules ask for, and why."""
    shape: str
    hz: float
    gain: float = 0.0
    q: float = 0.71
    why: str = ""
    priority: int = 50  # higher keeps its band when there are too many moves


@dataclass
class Plan:
    """What Auto EQ would do to one strip."""
    kind: str  # "track" or "return"
    index: int
    name: str
    role: str
    moves: list[Move] = field(default_factory=list)
    output_db: float = 0.0
    pan: float | None = None
    matched: bool = False  # EQ from a learned target: no pair rules on top
    notes: list[str] = field(default_factory=list)
    skipped: str = ""  # why nothing is planned
    bench_shape: list[float] | None = None  # the benchmark curve this plan was fitted to (with the home bands)


# ---------------------------------------------------------------- spectra

class Spectrum:
    """A track's measured spectrum, with the questions the rules ask of it."""

    def __init__(self, centres: list[float], levels: list[float]):
        self.hz = list(centres)
        self.db = list(levels)
        self.pitch_hz: float | None = None   # the singer's median pitch, when measured (T10's register corridor)
        self.top = max(self.db) if self.db else FLOOR_DB
        # The trend: the median of each band's neighbourhood (2/3 octave each
        # side), so a bump or a dip shows as prominence above or below it.
        # A median, not a mean: the slope of a roll-off (the knee at a
        # source's low end) must not read as a bump.
        n = len(self.db)
        self.trend = []
        for i in range(n):
            lo, hi = max(0, i - 4), min(n, i + 5)
            window = sorted(v for v in self.db[lo:hi] if v > FLOOR_DB + 1)
            if not window:
                self.trend.append(FLOOR_DB)
            elif len(window) % 2:
                self.trend.append(window[len(window) // 2])
            else:
                self.trend.append(0.5 * (window[len(window) // 2 - 1] + window[len(window) // 2]))

    def bands_in(self, lo: float, hi: float) -> list[int]:
        """Bands whose 1/6-octave reach overlaps lo..hi (at least the nearest one)."""
        edge = 2 ** (1 / 12)
        found = [i for i, c in enumerate(self.hz) if c * edge >= lo and c / edge <= hi]
        if not found:
            mid = math.sqrt(lo * hi)
            found = [min(range(len(self.hz)), key=lambda i: abs(math.log(self.hz[i] / mid)))]
        return found

    def has_content(self, i: int, below_top_db: float = 35.0) -> bool:
        return self.db[i] > self.top - below_top_db

    def prominence(self, i: int) -> float:
        return self.db[i] - self.trend[i]

    def peak(self, lo: float, hi: float) -> tuple[float, float, int]:
        """The most prominent band in lo..hi: (hz, prominence dB, band)."""
        best = max(self.bands_in(lo, hi), key=self.prominence)
        return self.hz[best], self.prominence(best), best

    def level_at(self, hz: float) -> float:
        i = min(range(len(self.hz)), key=lambda k: abs(math.log(self.hz[k] / hz)))
        return self.db[i]

    def body_start(self, search_lo: float, search_hi: float, within_db: float) -> float | None:
        """The lowest frequency where the body begins: the first band from
        search_lo up whose level is within `within_db` of the body's peak
        (the loudest band in search_lo..search_hi)."""
        bands = self.bands_in(search_lo, search_hi)
        if not bands:
            return None
        peak = max(self.db[i] for i in bands)
        if peak <= FLOOR_DB + 1:
            return None
        for i in range(len(self.hz)):
            if self.hz[i] >= search_lo / 2 and self.db[i] >= peak - within_db:
                return self.hz[i]
        return None

    def low_centroid(self, lo: float, hi: float) -> float:
        """Power-weighted centre of lo..hi (to tell a low voice from a high one)."""
        num = den = 0.0
        for i in self.bands_in(lo, hi):
            p = 10 ** (self.db[i] / 10)
            num += p * math.log(self.hz[i])
            den += p
        return math.exp(num / den) if den > 0 else math.sqrt(lo * hi)


def clamp(v: float, lo: float, hi: float) -> float:
    return max(lo, min(hi, v))


def geo_mid(r: list[float]) -> float:
    return math.sqrt(r[0] * r[1]) if isinstance(r, list) else float(r)


# ---------------------------------------------------------------- rules

def resolve_voice(rule: dict, spec: Spectrum | None, override: str | None, settings: dict) -> tuple[dict, str]:
    """A role with "voices" (male / female): the one set by hand, else the
    one the spectrum suggests. Returns the merged rule and the voice."""
    voices = rule.get("voices")
    if not voices:
        return rule, ""
    voice = override
    if voice not in voices:
        voice = None
    if voice is None and spec is not None:
        split = settings.get("voice_split_hz", 210)
        voice = "male" if spec.low_centroid(80, 350) < split else "female"
    if voice is None:
        voice = next(iter(voices))
    merged = {k: v for k, v in rule.items() if k != "voices"}
    for k, v in voices[voice].items():
        if k == "moves":
            merged["moves"] = list(merged.get("moves", [])) + list(v)
        else:
            merged[k] = v
    return merged, voice


def present(roles: set[str], names: list[str]) -> bool:
    return any(r in roles for r in names)


def plan_hpf(rule: dict, spec: Spectrum | None, roles: set[str]) -> Move | None:
    hpf = rule.get("hpf")
    if not hpf:
        return None
    for alt in rule.get("hpf_when", []):
        if present(roles, alt["present"]):
            hpf = {**hpf, **{k: v for k, v in alt.items() if k != "present"}}
            break
    rng = hpf["hz"] if isinstance(hpf["hz"], list) else [hpf["hz"], hpf["hz"]]
    shape = "low-cut-48" if hpf.get("slope", 12) == 48 else "low-cut-12"
    why = hpf.get("why", "high-pass")
    if hpf.get("method") == "body" and spec is not None:
        start = spec.body_start(rng[0], rng[1] * 3, hpf.get("within_db", 6))
        if start is not None:
            hz = clamp(start / hpf.get("back_off", 1.25), rng[0], rng[1])
            return Move(shape, round(hz), 0, 0.71, f"{why}: the body starts near {start:.0f} Hz", 100)
    return Move(shape, round(geo_mid(rng)), 0, 0.71, why, 100)


def plan_move(m: dict, spec: Spectrum | None, settings: dict) -> Move | None:
    """One rule move -> a band, or None when the track doesn't need it."""
    kind = m["kind"]
    rng = m["hz"] if isinstance(m["hz"], list) else [m["hz"], m["hz"]]
    q = m.get("q", 1.0)
    why = m.get("why", m.get("name", kind))
    prio = m.get("priority", 50)

    if kind in ("cut-if-excess", "wide-cut-if-excess"):
        if spec is None:
            return None
        hz, prom, band = spec.peak(rng[0], rng[1])
        need = m.get("excess_db", settings.get("excess_db", 2.0))
        if prom < need or not spec.has_content(band):
            return None
        lo, hi = sorted(abs(v) for v in m["db"])
        cut = clamp(prom * m.get("scale", 0.75), lo, hi)
        return Move("bell", round(hz), -round(cut, 1), q, f"{why}: {prom:+.1f} dB bump at {hz:.0f} Hz", prio)

    if kind == "boost-peak":
        hz = float(m.get("at", geo_mid(rng)))
        prom = 0.0
        if spec is not None:
            peak_hz, prom, band = spec.peak(rng[0], rng[1])
            if not spec.has_content(band):
                return None
            if prom >= m.get("skip_if_prominent", 4.0):
                return None  # it already stands out there
            if prom >= settings.get("peak_db", 1.0):
                hz = peak_hz  # its own sweet spot; else the rule's frequency
        gain = float(m["db"])
        return Move("bell", round(hz), round(gain, 1), q, f"{why} at {hz:.0f} Hz", prio)

    if kind in ("bell", "cut"):
        return Move("bell", round(geo_mid(rng)), float(m["db"]), q, why, prio)

    if kind in ("high-shelf", "low-shelf"):
        return Move(kind, round(geo_mid(rng)), float(m["db"]), m.get("q", 0.71), why, prio)

    if kind == "lpf":
        shape = "high-cut-48" if m.get("slope", 12) == 48 else "high-cut-12"
        return Move(shape, round(geo_mid(rng)), 0, 0.71, why, 100)

    raise ValueError(f"unknown move kind {kind!r}")


BOOST_SHAPES = ("bell", "low-shelf", "high-shelf")


def _boosts(moves: list[Move]) -> list[Move]:
    """The moves that go on the boost EQ (livechain.split_moves' rule)."""
    return [m for m in moves if m.shape in BOOST_SHAPES and m.gain > 0.05]


def _cuts(moves: list[Move]) -> list[Move]:
    return [m for m in moves if not (m.shape in BOOST_SHAPES and m.gain > 0.05)]


def over_budget(moves: list[Move]) -> list[Move] | None:
    """The group (cuts or boosts) with more than EQ_BANDS moves, or None."""
    for g in (_cuts(moves), _boosts(moves)):
        if len(g) > EQ_BANDS:
            return g
    return None


def fit_bands(moves: list[Move], notes: list[str]) -> list[Move]:
    """EQ Eight has 8 bands: keep the most important moves, low to high.
    Two bells closer than 1/3 octave become one (the bigger)."""
    moves = sorted(moves, key=lambda m: m.hz)
    merged: list[Move] = []
    for m in moves:
        last = merged[-1] if merged else None
        # Two bells, or two shelves of one kind (2026-11-28: the fit's +3 dB air shelf and the rulebook's +2 dB at 8 kHz
        # stacked to +5 and overshot), closer than 1/3 octave become one.
        if (last and last.shape == m.shape and m.shape in ("bell", "high-shelf", "low-shelf")
                and abs(math.log2(m.hz / last.hz)) < 1 / 3):
            space = [x for x in (last, m) if x.why.startswith("space for")]
            if len(space) == 1:
                # A space cut lands on a band already there: it adds to that band.
                base = last if space[0] is m else m
                base.gain = round(base.gain + space[0].gain, 1)
                base.why = f"{base.why}; {space[0].why}"
                merged[-1] = base
                continue
            if (m.gain < 0) != (last.gain < 0):
                # A cut and a boost on the same spot: cut what you don't want
                # rather than boosting.
                keep = m if m.gain < 0 else last
            else:
                keep = m if abs(m.gain) > abs(last.gain) else last
            other = last if keep is m else m
            notes.append(f"{other.why} merged into {keep.why}")
            merged[-1] = keep
        else:
            merged.append(m)
    # Two EQs per rack (livechain.split_moves: the cuts on the first, the boosts on the second): EQ_BANDS each
    # (2026-11-28: one shared budget left most EQs with one or two gentle bands).
    keep: list[Move] = []
    for group in (_cuts(merged), _boosts(merged)):
        ranked = sorted(group, key=lambda m: (m.priority, abs(m.gain)), reverse=True)
        keep += ranked[:EQ_BANDS]
        for m in ranked[EQ_BANDS:]:
            notes.append(f"left out (no band free): {m.why}")
    merged = sorted(keep, key=lambda m: m.hz)
    for m in merged:
        m.gain = clamp(m.gain, -EQ_GAIN_LIMIT, EQ_GAIN_LIMIT)
    return merged


def spectrum_of(track: dict, centres: list[float]) -> Spectrum | None:
    levels = [b["db"] if isinstance(b, dict) else float(b) for b in track.get("long", [])]
    if len(levels) != len(centres) or max(levels, default=FLOOR_DB) <= FLOOR_DB + 1:
        return None
    spec = Spectrum(centres, levels)
    p = track.get("pitch_hz")
    spec.pitch_hz = float(p) if isinstance(p, (int, float)) and math.isfinite(p) and p > 0 else None
    return spec


def measure_pitches(audio: dict) -> dict[str, float]:
    """{track name or id: median pitch (Hz)} from the audio the caller has ({name: (samples, rate)}), for the
    `pitches` argument of make_plans. A track whose pitch can't be measured is left out."""
    import detectors
    out: dict[str, float] = {}
    for name, (x, rate) in audio.items():
        try:
            hz = detectors.median_pitch(x, rate)
        except Exception:
            hz = None
        if hz and math.isfinite(hz) and hz > 0:
            out[name] = float(hz)
    return out


def make_plans(desk: dict, analysis: dict, rules: dict, voices: dict | None = None,
               pan: bool = False, targets: dict | None = None, pitches: dict | None = None) -> list[Plan]:
    """The whole desk: each strip's own rules, then the pair rules. `pitches` ({track name or id: Hz}, see
    measure_pitches) lets a vocal's register be compared with its target's (T10); an analysis track may also
    carry its own "pitch_hz"."""
    settings = rules.get("settings", {})
    centres = [b["hz"] if isinstance(b, dict) else float(b) for b in analysis.get("bands", [])]
    measured = {t.get("id"): t for t in analysis.get("tracks", [])}
    min_seconds = settings.get("min_long_seconds", 8)
    voices = voices or {}

    strips: list[tuple[str, int, dict]] = [("track", i, s) for i, s in enumerate(desk.get("tracks", []))]
    strips += [("return", i, s) for i, s in enumerate(desk.get("returns", []))]
    roles = {s.get("role", "") for _, _, s in strips if s.get("role")}

    plans: list[Plan] = []
    specs: dict[int, Spectrum] = {}  # plan index -> spectrum
    for kind, i, s in strips:
        role = s.get("role", "")
        plan = Plan(kind, i, s.get("name", f"{kind} {i + 1}"), role)
        plans.append(plan)
        rule = rules["roles"].get(role)
        if not role:
            plan.skipped = "no role (right-click the strip, Role)"
            continue
        if (rule or {}).get("hands_off"):
            plan.skipped = "hands off: stays at 0 dB, no effects (rule O10)"
            continue
        if rule is None:
            plan.skipped = f"no rules for role {role!r}"
            continue
        spec = None
        if rule.get("needs_sound", True):
            t = measured.get(s.get("id"))
            if not t or t.get("long_seconds", 0) < min_seconds:
                have = t.get("long_seconds", 0) if t else 0
                plan.skipped = f"not enough sound yet ({have:.0f} of {min_seconds} s)"
                continue
            spec = spectrum_of(t, centres)
            if spec is None:
                plan.skipped = "no sound measured"
                continue
            specs[len(plans) - 1] = spec
            hz = (pitches or {}).get(plan.name) or (pitches or {}).get(s.get("id", ""))
            if isinstance(hz, (int, float)) and math.isfinite(hz) and hz > 0:
                spec.pitch_hz = float(hz)
        rule, voice = resolve_voice(rule, spec, voices.get(plan.name) or voices.get(s.get("id", "")), settings)
        if voice:
            plan.notes.append(f"voice: {voice}")
        # A learned target (from a mix made by ear) wins over the sheet rules:
        # the EQ that takes this track to how it sounded there.
        learned = ((targets or {}).get(s.get("sound", "")) or (targets or {}).get(f"{role}:{voice}" if voice else role)
                   or (targets or {}).get(role))
        if learned and spec is not None:
            cor = rules.get("corridor")
            fl = floor_for(role, rules) if kind == "track" else None
            moves, err = fit_to_target(spec, with_home_bands(learned["shape"], spec.hz, role, roles), why=f"into its corridor ({', '.join(learned['from'])})"
                                       if cor else f"toward your mix ({', '.join(learned['from'])})", corridor=cor,
                                       floor_hz=fl["hz"] if fl else None,
                                       pitch_hz=getattr(spec, "pitch_hz", None), ref_pitch_hz=learned.get("ref_pitch_hz"),
                                       vocal=role in ("lead-vocal", "bgv", "choir", "speech"))
            if not moves and err == 0.0:
                plan.matched = True
                plan.notes.append("inside its corridor: no EQ needed")
                continue
            if moves:
                plan.moves = moves
                plan.matched = True
                plan.notes.append(f"{'into its corridor' if rules.get('corridor') else 'matched to your mix'}: {err:.1f} dB rms left")
                # The role's own character on top of the benchmark (2026-11-28, owner: the EQs were flat, one band
                # 3 dB down; "utilize at least 5 bands... cut the ringing, give character, add flavour, make space"):
                # the rulebook's moves (punch, click, crispness, air, warmth, box), each measured on this part's own
                # sound; one that lands on a fit band merges there (fit_bands: a cut and a boost on one spot -> cut).
                # A character move never fights the benchmark: a boost where the benchmark wants less (or a cut where
                # it wants more) by over BENCH_AGREE_DB is left out, as an engineer A/B-ing against the reference would.
                bshape = with_home_bands(learned["shape"], spec.hz, role, roles)
                plan.bench_shape = bshape
                for m in rule.get("moves", []):
                    if "unless_present" in m and present(roles, m["unless_present"]):
                        continue
                    if "if_present" in m and not present(roles, m["if_present"]):
                        continue
                    mv = plan_move(m, spec, settings)
                    if not mv:
                        continue
                    if mv.shape in BOOST_SHAPES or mv.shape == "notch":
                        g = benchmark_gap(spec, bshape, mv.hz)
                        if (mv.gain > 0 and g < -BENCH_AGREE_DB) or (mv.gain < 0 and g > BENCH_AGREE_DB):
                            plan.notes.append(f"left out, the benchmark wants {'less' if g < 0 else 'more'} there "
                                              f"({g:+.1f} dB at {mv.hz:.0f} Hz): {mv.why}")
                            continue
                    plan.moves.append(mv)
                continue
        hpf = plan_hpf(rule, spec, roles)
        if hpf:
            plan.moves.append(hpf)
        for m in rule.get("moves", []):
            if "unless_present" in m and present(roles, m["unless_present"]):
                continue
            if "if_present" in m and not present(roles, m["if_present"]):
                continue
            mv = plan_move(m, spec, settings)
            if mv:
                plan.moves.append(mv)
        if rule.get("lpf"):
            plan.moves.append(plan_move({**rule["lpf"], "kind": "lpf"}, spec, settings))
        plan.output_db += rule.get("output_db", 0.0)
        if pan and "pan" in rule:
            plan.pan = float(rule["pan"])
        for n in rule.get("advice", []):
            plan.notes.append(n)

    apply_pairs(plans, specs, rules, settings)
    for k, p in enumerate(plans):
        if not p.skipped:
            if p.kind == "track":
                add_resonance_cuts(p, specs.get(k))
            p.moves = fit_bands(p.moves, p.notes)
            fl = floor_for(p.role, rules) if p.kind == "track" else None
            if fl:
                enforce_floor(p, fl)
            elif p.kind == "track":
                keep_lows(p)
    enforce_kings(plans)
    return plans


# The fit's broad moves, the resonance cuts and the home-band bands share the eight bands on equal footing (2026-11-28:
# at higher priorities the rules pushed the benchmark's big low cuts off the EQ and the vocals ended 8 dB too full):
# when there are too many, the smallest moves give way.
BAND_PRIORITY = 80
LOWS_KEPT_UNDER_HZ = 60.0   # kick, cajon and bass: no high-pass above this (the bass may sit at 50 Hz under the kick)


def keep_lows(plan: Plan) -> None:
    """The parts that carry the low end (the low floor's exempt roles: kick, cajon, bass) keep it (owner, 2026-11-27):
    a high-pass above LOWS_KEPT_UNDER_HZ (a learned target's, say 89 Hz on the bass) becomes a 30 Hz subsonic cut."""
    from mixprofile import LOW_FLOOR
    if plan.role not in LOW_FLOOR.get("exempt", ()):
        return
    high = [m for m in plan.moves if m.shape.startswith("low-cut") and m.hz > LOWS_KEPT_UNDER_HZ]
    if not high:
        return
    plan.moves = [m for m in plan.moves if m not in high]
    if not any(m.shape.startswith("low-cut") for m in plan.moves):
        plan.moves.insert(0, Move("low-cut-12", 30.0, 0.0, 0.71, "high-pass (subsonic): the low end stays (owner)", 1000))
    plan.notes.append(f"kept its lows: {', '.join(f'{m.hz:.0f} Hz' for m in high)} high-pass left out (owner)")
    plan.moves.sort(key=lambda m: m.hz)


VOICE_ROLES_WARM = ("lead-vocal", "second-lead", "bgv", "choir", "speech")
VOICE_BODY_MAX_CUT_DB = 4.0   # the older "be gentle with a voice's 400 Hz-1 kHz" principle, met halfway with T14


def resonance_cuts(role: str, spec: "Spectrum | None") -> list[Move]:
    """A part's ring cuts: the owner's always-cut zones (the vocal honk), then its most prominent narrow peaks anywhere
    in its range outside its protected bands (mixprofile.RING_PROTECTED, a king's home band), each cut 3-6 dB by how far
    it sticks out, Q 4; three for an instrument, two for a voice (its moving rings are the Resonance effect's)."""
    from mixprofile import (FREQUENCY_KINGS, RESONANCE, RESONANCE_ZONES, RING_MAX_DB, RING_PROTECTED, RING_SEARCH_LO,
                            VOCAL_RESONANCE_ROLES)
    if spec is None or role in RESONANCE.get("skip_roles", ()):
        return []
    zones = RESONANCE_ZONES.get(role, [])
    protected = list(RING_PROTECTED.get(role, [])) + [k["band"] for k in FREQUENCY_KINGS if k["role"] == role]

    def name_of(hz: float) -> str:
        return next((what for lo, hi, _, what in zones if lo <= hz <= hi), "ring")

    def depth(hz: float, prom: float) -> float:
        cut = min(RESONANCE["max_db"], max(RESONANCE["min_db"], prom + 1.0))
        if role in VOICE_ROLES_WARM and 400.0 <= hz <= 1000.0:
            cut = min(cut, VOICE_BODY_MAX_CUT_DB)      # a voice's warm body: a ring there is cut, the warmth kept
        return min(cut, RING_MAX_DB.get(role, cut))

    out: list[Move] = []
    # The owner's always-cut zones (the vocal honk) first.
    for lo, hi, always, what in zones:
        if not always or not spec.bands_in(lo, hi):
            continue
        hz, prom, band = spec.peak(lo, hi)
        if spec.has_content(band):
            hz = min(max(hz, lo), hi)                  # a neighbouring band that reaches into the zone: cut inside it
            out.append(Move("bell", round(hz), -round(depth(hz, prom), 1), RESONANCE["q"],
                            f"resonance: {what}, {prom:+.1f} dB bump at {hz:.0f} Hz", BAND_PRIORITY))
    # Then the most prominent narrow peaks anywhere in the part's range (owner, 2026-11-28: its top three rings),
    # outside its protected bands (what makes the part itself), at least a third of an octave apart.
    lo0, hi0 = RESONANCE["search_hz"]
    lo0 = max(lo0, RING_SEARCH_LO.get(role, lo0))
    peaks = []
    for i in range(1, len(spec.hz) - 1):
        f = spec.hz[i]
        if not (lo0 <= f <= hi0) or not spec.has_content(i) or any(a <= f <= b for a, b in protected):
            continue
        pr = spec.prominence(i)
        if pr >= RESONANCE["min_prom"] and pr >= spec.prominence(i - 1) and pr >= spec.prominence(i + 1):
            peaks.append((pr, f))
    for prom, hz in sorted(peaks, reverse=True):
        if any(abs(math.log2(hz / m.hz)) < 1 / 3 for m in out):
            continue
        out.append(Move("bell", round(hz), -round(depth(hz, prom), 1), RESONANCE["q"],
                        f"resonance: {name_of(hz)}, {prom:+.1f} dB bump at {hz:.0f} Hz", BAND_PRIORITY))
    most = RESONANCE["vocal_max_cuts"] if role in VOCAL_RESONANCE_ROLES else RESONANCE["max_cuts"]
    return out[:most]


def add_resonance_cuts(plan: Plan, spec: "Spectrum | None") -> None:
    """(See below.) On a part fitted to a benchmark, a ring cut where the benchmark clearly wants MORE (over
    BENCH_AGREE_DB) is left out: the reference has that region fuller (the owner's always-cut vocal honk excepted)."""
    if spec is not None and plan.bench_shape is not None:
        from mixprofile import RESONANCE_ZONES
        always = [(lo, hi) for lo, hi, a, _ in RESONANCE_ZONES.get(plan.role, []) if a]
        keep = []
        for m in resonance_cuts(plan.role, spec):
            g = benchmark_gap(spec, plan.bench_shape, m.hz)
            if g > BENCH_AGREE_DB and not any(lo <= m.hz <= hi for lo, hi in always):
                plan.notes.append(f"ring cut left out, the benchmark wants more there ({g:+.1f} dB at {m.hz:.0f} Hz)")
                continue
            keep.append(m)
        return _add_cuts(plan, keep)
    return _add_cuts(plan, resonance_cuts(plan.role, spec))


def _add_cuts(plan: Plan, cuts: list[Move]) -> None:
    """Adds resonance_cuts to the plan. A bell already within a third of an octave keeps its place and its reason and
    is only made deeper (a space cut for the lead stays a space cut)."""
    for m in cuts:
        near = [x for x in plan.moves if x.shape in ("bell", "notch") and abs(math.log2(x.hz / m.hz)) < 1 / 3]
        if near:
            x = min(near, key=lambda x: x.gain)
            if x.gain > m.gain:
                x.gain = m.gain
                x.q = max(x.q, m.q) if x.gain < 0 else m.q
                x.why = f"{x.why}; {m.why}"
                x.priority = max(x.priority, m.priority)
                plan.notes.append(m.why)
            continue
        plan.moves.append(m)
        plan.notes.append(m.why)


INSTRUMENT_PRESENCE_DB = 3.0   # fit_to_target: an instrument's bells from 2 kHz up may lift this much
BENCH_AGREE_DB = 1.0   # a character move may go against the benchmark by at most this much at its frequency


def benchmark_gap(spec: "Spectrum", shape: list[float], hz: float) -> float:
    """How much more the benchmark wants at `hz` than this part has (dB, both on their 100 Hz-10 kHz mean; + = the
    benchmark has more there). Smoothed over the band and its two neighbours."""
    f = list(spec.hz)
    mid = [i for i, c in enumerate(f) if 100.0 <= c <= 10000.0 and i < len(shape)]
    if not mid:
        return 0.0
    sm = sum(spec.db[i] for i in mid) / len(mid)
    tm = sum(shape[i] for i in mid) / len(mid)
    i0 = min(range(min(len(f), len(shape))), key=lambda i: abs(math.log2(f[i] / hz)) if f[i] > 0 else 99)
    near = [i for i in (i0 - 1, i0, i0 + 1) if 0 <= i < min(len(f), len(shape))]
    return sum((shape[i] - tm) - (spec.db[i] - sm) for i in near) / len(near)


def with_home_bands(shape: list[float], hz: list[float], role: str, roles_present: set[str]) -> list[float]:
    """The benchmark curve with the home bands folded in (2026-11-28): a king's target gets its lift and the parts it
    shares the band with their dip, as smooth bells (half an octave each side), so ONE fit builds them into its own
    broad bands instead of each rule taking a band of the eight and pushing the benchmark's cuts out."""
    from mixprofile import FREQUENCY_KINGS
    out = list(shape)
    for k in FREQUENCY_KINGS:
        if k["role"] not in roles_present:
            continue
        g = k["king_db"] if role == k["role"] else (k["dip_db"] if role in k["others"] else 0.0)
        if not g:
            continue
        for i, f in enumerate(hz[:len(out)]):
            if f > 0:
                out[i] += g * math.exp(-0.5 * (math.log2(f / k["hz"]) / 0.5) ** 2)
    return out


def enforce_kings(plans: list[Plan]) -> None:
    """Each part's home band (mixprofile.FREQUENCY_KINGS): when a king's role is among the plans, the king is never
    cut in its band and gets a gentle bell there; each part it shares the band with is never boosted there and gets a
    gentle dip (a deeper cut already there stays). A band is freed if all 8 are used (the smallest move goes)."""
    from mixprofile import FREQUENCY_KINGS
    live = [p for p in plans if not p.skipped and p.kind == "track"]
    roles = {p.role for p in live}
    for k in FREQUENCY_KINGS:
        if k["role"] not in roles:
            continue
        lo, hi = k["band"]
        for p in live:
            if p.role == k["role"]:
                keep = [m for m in p.moves if not (m.shape in ("bell", "notch") and lo <= m.hz <= hi and m.gain < 0)]
                had = any(m.shape == "bell" and lo <= m.hz <= hi and m.gain >= k["king_db"] for m in keep)
                p.moves = keep
                if not had and not p.matched:      # a fitted part has the lift folded into its target already
                    p.moves = [m for m in p.moves if not (m.shape == "bell" and lo <= m.hz <= hi)]
                    p.moves.append(Move("bell", k["hz"], k["king_db"], k["q"], k["why"], BAND_PRIORITY))
            elif p.role in k["others"]:
                p.moves = [m for m in p.moves if not (m.shape == "bell" and lo <= m.hz <= hi and m.gain > 0)]
                if not p.matched and not any(m.shape in ("bell", "notch") and lo <= m.hz <= hi and m.gain <= k["dip_db"]
                                             for m in p.moves):
                    p.moves = [m for m in p.moves if not (m.shape == "bell" and lo <= m.hz <= hi)]
                    p.moves.append(Move("bell", k["hz"], k["dip_db"], k["q"], f"room for the {k['role']}: {k['why']}", BAND_PRIORITY))
            else:
                continue
            full = over_budget(p.moves)
            if full:
                drop = min((m for m in full if not m.shape.startswith("low-cut")),
                           key=lambda m: (m.priority, abs(m.gain)))
                p.moves.remove(drop)
                p.notes.append(f"left out for the home band (no band free): {drop.why}")
            p.moves.sort(key=lambda m: m.hz)
            if k["why"] not in p.notes:
                p.notes.append(k["why"])


def king_limits(role: str, roles_present: set[str], moves: list[tuple]) -> list[tuple]:
    """The tone layer's steps (shape, hz, gain, q) kept inside the home bands: a king is never cut in its band and the
    parts it shares the band with are never boosted there."""
    from mixprofile import FREQUENCY_KINGS
    out = []
    for s, hz, g, q in moves:
        for k in FREQUENCY_KINGS:
            if k["role"] in roles_present and k["band"][0] <= hz <= k["band"][1]:
                if role == k["role"] and g < 0:
                    g = 0.0
                elif role in k["others"] and g > 0:
                    g = 0.0
        if abs(g) >= 0.05:
            out.append((s, hz, g, q))
    return out


def apply_pairs(plans: list[Plan], specs: dict[int, Spectrum], rules: dict, settings: dict) -> None:
    by_role: dict[str, list[int]] = {}
    for k, p in enumerate(plans):
        if not p.skipped and p.role:
            by_role.setdefault(p.role, []).append(k)
    # Matched strips still count as anchors, but get no moves added.
    targetable = {k for k, p in enumerate(plans) if not p.matched}

    def first(names: list[str]) -> int | None:
        for n in names:
            if by_role.get(n):
                return by_role[n][0]
        return None

    def high_pass(k: int) -> float:
        """The strip's planned high-pass (0 without one)."""
        return max((m.hz for m in plans[k].moves if m.shape.startswith("low-cut")), default=0.0)

    def above_high_pass(k: int, hz: float) -> bool:
        """A pocket or a sweet spot under a strip's own high-pass means nothing."""
        return hz >= 1.25 * high_pass(k)

    sweet_hz: float | None = None
    for pair in rules.get("pairs", []):
        kind = pair["kind"]
        anchor = first(pair.get("anchor", []))
        targets = [k for r in pair.get("targets", []) for k in by_role.get(r, []) if k in targetable]

        if kind == "sweet-spot":
            if anchor is None or anchor not in specs:
                continue
            spec = specs[anchor]
            # Where the anchor is strongest, leaving out what its own EQ cuts
            # and what its high-pass takes away.
            own_cuts = [m.hz for m in plans[anchor].moves if m.shape == "bell" and m.gain < 0]
            found = []
            for lo, hi in pair["candidates"]:
                bands = [i for i in spec.bands_in(lo, hi)
                         if above_high_pass(anchor, spec.hz[i]) and spec.has_content(i)
                         and all(abs(math.log2(spec.hz[i] / c)) >= 1 / 3 for c in own_cuts)]
                if bands:
                    i = max(bands, key=spec.prominence)
                    found.append((spec.hz[i], spec.prominence(i), i))
            if not found:
                continue
            best = max(found, key=lambda x: x[1])
            sweet_hz = best[0]
            plans[anchor].notes.append(f"sweet spot: {sweet_hz:.0f} Hz ({best[1]:+.1f} dB)")
            lo, hi = sorted(abs(v) for v in pair["db"])
            for k in targets:
                if not above_high_pass(k, sweet_hz):
                    plans[k].notes.append(f"no pocket at {sweet_hz:.0f} Hz: under its high-pass")
                    continue
                overlap = specs[k].prominence(specs[k].bands_in(sweet_hz, sweet_hz)[0]) if k in specs else 0.0
                cut = clamp(lo + 0.5 * max(0.0, overlap), lo, hi)
                plans[k].moves.append(Move("bell", round(sweet_hz), -round(cut, 1), pair.get("q", 1.4),
                                           f"{pair['why']} ({plans[anchor].name})", 70))

        elif kind == "pocket":
            if anchor is None:
                continue
            rng = pair["hz"]
            hz = geo_mid(rng)
            if anchor in specs:
                peak_hz, prom, _ = specs[anchor].peak(rng[0], rng[1])
                if prom >= settings.get("peak_db", 1.0):
                    hz = peak_hz
            plans[anchor].notes.append(f"{pair['name']}: {hz:.0f} Hz")
            lo, hi = sorted(abs(v) for v in pair["db"])
            for k in targets:
                if not above_high_pass(k, hz):
                    continue
                prom = specs[k].prominence(specs[k].bands_in(hz, hz)[0]) if k in specs else 0.0
                cut = clamp(lo + 0.5 * max(0.0, prom), lo, hi)
                plans[k].moves.append(Move("bell", round(hz), -round(cut, 1), pair.get("q", 1.0),
                                           f"{pair['why']} ({plans[anchor].name})", 65))

        elif kind == "make-room":
            # The targets dip where the anchor is strongest in hz (the kick's
            # own punch, wherever this kick is tuned).
            if anchor is None or anchor not in specs:
                continue
            rng = pair["hz"]
            hz, prom, _ = specs[anchor].peak(rng[0], rng[1])
            plans[anchor].notes.append(f"{pair['name']}: {hz:.0f} Hz")
            for k in targets:
                if above_high_pass(k, hz):
                    plans[k].moves.append(Move("bell", round(hz), float(pair["db"]), pair.get("q", 1.4),
                                               f"{pair['why']} ({plans[anchor].name}, {hz:.0f} Hz)", 75))

        elif kind == "keep-clear":
            # The targets' high-pass goes just above where the anchors (the
            # kick's punch, the bass's weight) are strongest in hz, so they
            # don't cover that low end; capped so the target keeps its body.
            peaks = []
            for role in pair["anchor"]:
                for k in by_role.get(role, []):
                    if k in specs:
                        peaks.append((specs[k].peak(pair["hz"][0], pair["hz"][1])[0], plans[k].name))
            if not peaks:
                continue
            top, who = max(peaks)
            want = min(round(top * pair.get("factor", 1.25)), pair.get("max_hz", 180))
            for k in targets:
                cut = next((m for m in plans[k].moves if m.shape.startswith("low-cut")), None)
                if cut is None:
                    plans[k].moves.append(Move("low-cut-12", want, 0, 0.71, f"{pair['why']} ({who} at {top:.0f} Hz)", 100))
                elif cut.hz < want:
                    cut.hz = want
                    cut.why = f"{pair['why']} ({who} at {top:.0f} Hz)"

        elif kind == "together":
            # Both roles present: each gets its listed moves.
            if not all(by_role.get(r) for r in pair["roles"]):
                continue
            for role, moves in pair["moves"].items():
                for k in by_role.get(role, []):
                    if k not in targetable:
                        continue
                    for m in moves:
                        mv = plan_move(m, specs.get(k), settings)
                        if mv:
                            mv.priority = max(mv.priority, 75)
                            plans[k].moves.append(mv)

        elif kind == "front":
            # One percussive instrument to the front: a shelf above the
            # lead vocal's sweet spot, and a little less level.
            pick = next((k for r in pair["targets"] for k in by_role.get(r, []) if k in targetable), None)
            if pick is None:
                continue
            hz = max(pair.get("min_hz", 5000), (sweet_hz or 0) * pair.get("above", 1.4))
            plans[pick].moves.append(Move("high-shelf", round(hz), float(pair["db"]), 0.71,
                                          pair["why"], 60))
            plans[pick].output_db += pair.get("output_db", 0.0)


# ---------------------------------------------------------------- master tonal balance

def band_response_db(shape: str, hz: float, q: float, gain: float, at_hz: list[float],
                     rate: float = 48000.0) -> list[float]:
    """|H| in dB of one cookbook band (src/dsp/biquad.hpp) at each frequency."""
    a = 10 ** (gain / 40)
    w0 = 2 * math.pi * hz / rate
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2 * q)
    if shape == "bell":
        b = [1 + alpha * a, -2 * cw, 1 - alpha * a]
        d = [1 + alpha / a, -2 * cw, 1 - alpha / a]
    else:
        s = 2 * math.sqrt(a) * alpha
        if shape == "low-shelf":
            b = [a * ((a + 1) - (a - 1) * cw + s), 2 * a * ((a - 1) - (a + 1) * cw), a * ((a + 1) - (a - 1) * cw - s)]
            d = [(a + 1) + (a - 1) * cw + s, -2 * ((a - 1) + (a + 1) * cw), (a + 1) + (a - 1) * cw - s]
        else:
            b = [a * ((a + 1) + (a - 1) * cw + s), -2 * a * ((a - 1) + (a + 1) * cw), a * ((a + 1) + (a - 1) * cw - s)]
            d = [(a + 1) - (a - 1) * cw + s, 2 * ((a - 1) - (a + 1) * cw), (a + 1) - (a - 1) * cw - s]
    out = []
    for f in at_hz:
        z1 = complex(math.cos(-2 * math.pi * f / rate), math.sin(-2 * math.pi * f / rate))
        z2 = z1 * z1
        h = (b[0] + b[1] * z1 + b[2] * z2) / (d[0] + d[1] * z1 + d[2] * z2)
        out.append(20 * math.log10(max(abs(h), 1e-9)))
    return out


def interp_curve(points: list[list[float]], hz: float) -> float:
    """The target curve (dB at Hz points, joined on a log-frequency scale)."""
    pts = sorted(points)
    if hz <= pts[0][0]:
        return pts[0][1]
    if hz >= pts[-1][0]:
        return pts[-1][1]
    for (f0, v0), (f1, v1) in zip(pts, pts[1:]):
        if f0 <= hz <= f1:
            t = math.log(hz / f0) / math.log(f1 / f0)
            return v0 + t * (v1 - v0)
    return 0.0


# ---------------------------------------------------------------- corridors: the two lines

CORRIDOR = {"mid_db": 3.0, "edge_db": 4.5}  # half-widths: 100 Hz-8 kHz, and outside


def corridor_half_width(hz: float, cfg: dict | None = None) -> float:
    c = {**CORRIDOR, **(cfg or {})}
    return c["mid_db"] if 100 <= hz <= 8000 else c["edge_db"]


def into_corridor(own_rel: list[float], target_rel: list[float], freqs: list[float],
                  cfg: dict | None) -> list[float]:
    """The correction each band needs to sit between the lower line (target
    minus the half-width) and the upper line (target plus it): 0 inside."""
    out = []
    for d, t, f in zip(own_rel, target_rel, freqs):
        w = corridor_half_width(f, cfg)
        out.append(min(max(d, t - w), t + w) - d)
    return out


def plan_master(spec: Spectrum, master: dict) -> tuple[list[Move], float]:
    """Master EQ gains that pull the mix's spectrum toward
    the target curve: least squares over 40 Hz-16 kHz, within the limits,
    refined twice against the real band shapes. Returns the bands and the
    remaining error (dB rms)."""
    sel = [i for i, f in enumerate(spec.hz) if 40 <= f <= 16000]
    freqs = [spec.hz[i] for i in sel]
    # Both aligned on their mean over 100 Hz-10 kHz (not on one band, which
    # may sit in a dip): only the shape counts, not the level.
    mid = [i for i, f in zip(sel, freqs) if 100 <= f <= 10000]
    ref = sum(spec.db[i] for i in mid) / len(mid)
    tgt_ref = sum(interp_curve(master["target_curve"], spec.hz[i]) for i in mid) / len(mid)
    want = [interp_curve(master["target_curve"], f) - tgt_ref - (spec.db[i] - ref) for i, f in zip(sel, freqs)]
    if master.get("corridor"):
        want = into_corridor([spec.db[i] - ref for i in sel],
                             [interp_curve(master["target_curve"], f) - tgt_ref for f in freqs], freqs,
                             master["corridor"] if isinstance(master["corridor"], dict) else None)
    lo_all, hi_all = -master.get("max_cut_db", 5.0), master.get("max_boost_db", 4.0)
    # [shape, Hz, Q] or [shape, Hz, Q, most cut, most boost] per band.
    limits = [(b[3], b[4]) if len(b) >= 5 else (lo_all, hi_all) for b in master["bands"]]
    bands = [tuple(b[:3]) for b in master["bands"]]
    # Each band's shape per dB of gain (close to linear for these gains).
    unit = [band_response_db(sh, hz, q, 1.0, freqs) for sh, hz, q in bands]
    gains = [0.0] * len(bands)
    for _ in range(3):
        current = [sum(r) for r in zip(*[band_response_db(sh, hz, q, g, freqs)
                                         for (sh, hz, q), g in zip(bands, gains)])] if any(gains) else [0.0] * len(freqs)
        resid = [w - c for w, c in zip(want, current)]
        # Normal equations, solved by Gauss-Jordan (6 unknowns).
        n = len(bands)
        a = [[sum(unit[r][k] * unit[c][k] for k in range(len(freqs))) + (0.01 if r == c else 0.0)
              for c in range(n)] for r in range(n)]
        y = [sum(unit[r][k] * resid[k] for k in range(len(freqs))) for r in range(n)]
        for col in range(n):
            piv = max(range(col, n), key=lambda r: abs(a[r][col]))
            a[col], a[piv], y[col], y[piv] = a[piv], a[col], y[piv], y[col]
            for r in range(n):
                if r != col and a[col][col]:
                    f = a[r][col] / a[col][col]
                    a[r] = [x - f * z for x, z in zip(a[r], a[col])]
                    y[r] -= f * y[col]
        step = [y[r] / a[r][r] if a[r][r] else 0.0 for r in range(n)]
        gains = [clamp(g + s, lim[0], lim[1]) for g, s, lim in zip(gains, step, limits)]
    final = [sum(r) for r in zip(*[band_response_db(sh, hz, q, g, freqs) for (sh, hz, q), g in zip(bands, gains)])]
    err = math.sqrt(sum((w - c) ** 2 for w, c in zip(want, final)) / len(freqs))
    moves = [Move(sh, hz, round(g, 1), q, "tonal balance toward the target curve", 90)
             for (sh, hz, q), g in zip(bands, gains) if abs(g) >= 0.3]
    return moves, err


# ---------------------------------------------------------------- matching a learned target

MATCH_BANDS = [("low-shelf", 100, 0.71), ("bell", 250, 1.0), ("bell", 500, 1.0), ("bell", 1000, 1.0),
               ("bell", 2000, 1.0), ("bell", 4000, 1.0), ("high-shelf", 8000, 0.71)]


def cut_response_db(hz: float, at_hz: list[float], rate: float = 48000.0) -> list[float]:
    """|H| in dB of the 12 dB/octave low cut (cookbook high-pass, Q 0.71)."""
    w0 = 2 * math.pi * hz / rate
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2 * 0.7071)
    b = [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2]
    d = [1 + alpha, -2 * cw, 1 - alpha]
    out = []
    for f in at_hz:
        z1 = complex(math.cos(-2 * math.pi * f / rate), math.sin(-2 * math.pi * f / rate))
        z2 = z1 * z1
        h = (b[0] + b[1] * z1 + b[2] * z2) / (d[0] + d[1] * z1 + d[2] * z2)
        out.append(20 * math.log10(max(abs(h), 1e-9)))
    return out


def _solve(a: list[list[float]], y: list[float]) -> list[float]:
    """Gauss-Jordan for the small normal equations."""
    n = len(y)
    a = [row[:] for row in a]
    y = y[:]
    for col in range(n):
        piv = max(range(col, n), key=lambda r: abs(a[r][col]))
        a[col], a[piv], y[col], y[piv] = a[piv], a[col], y[piv], y[col]
        for r in range(n):
            if r != col and a[col][col]:
                f = a[r][col] / a[col][col]
                a[r] = [x - f * z for x, z in zip(a[r], a[col])]
                y[r] -= f * y[col]
    return [y[r] / a[r][r] if a[r][r] else 0.0 for r in range(n)]


def lowcut48_response_db(hz: float, at_hz: list[float], rate: float = 48000.0) -> list[float]:
    """|H| in dB of the 48 dB/octave low cut: four Butterworth sections, as
    simulate.eq_sections() and the plugin's bandSection() build it."""
    total = [0.0] * len(at_hz)
    for i in range(4):
        q = 1 / (2 * math.cos((2 * i + 1) * math.pi / 16))
        w0 = 2 * math.pi * hz / rate
        cw, sw = math.cos(w0), math.sin(w0)
        alpha = sw / (2 * q)
        b = [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2]
        d = [1 + alpha, -2 * cw, 1 - alpha]
        for k, f in enumerate(at_hz):
            z1 = complex(math.cos(-2 * math.pi * f / rate), math.sin(-2 * math.pi * f / rate))
            z2 = z1 * z1
            h = (b[0] + b[1] * z1 + b[2] * z2) / (d[0] + d[1] * z1 + d[2] * z2)
            total[k] += 20 * math.log10(max(abs(h), 1e-9))
    return total


def floor_for(role: str, rules: dict | None = None) -> dict | None:
    """The low floor for this role (mixprofile.LOW_FLOOR), or None for the drums."""
    from mixprofile import LOW_FLOOR
    floor = {**LOW_FLOOR, **((rules or {}).get("low_floor") or {})}
    if not floor.get("hz") or role in floor.get("exempt", ()):
        return None
    hz = (floor.get("per_role") or {}).get(role)
    return {**floor, "hz": float(hz)} if hz else floor


def enforce_floor(plan: Plan, floor: dict) -> None:
    """Nothing under the floor: lower low cuts go, a 48 dB cut at the floor
    comes in (unless one is there already); a higher 12 dB cut stays on top.
    A band is freed for it if all 8 are used (the smallest move goes)."""
    hz = floor["hz"]
    plan.moves = [m for m in plan.moves if not (m.shape.startswith("low-cut") and m.hz < hz)]
    if not any(m.shape == floor["shape"] and m.hz >= hz for m in plan.moves):
        plan.moves.insert(0, Move(floor["shape"], hz, 0.0, 0.71, f"nothing under {hz:.0f} Hz (owner's rule)", 1000))
    full = over_budget(plan.moves)
    if full:
        drop = min((m for m in full if m.shape != floor["shape"]), key=lambda m: (m.priority, abs(m.gain)))
        plan.moves.remove(drop)
        plan.notes.append(f"left out for the low floor (no band free): {drop.why}")
    plan.moves.sort(key=lambda m: m.hz)


REGISTER_MISMATCH_SEMITONES = 3.0
REGISTER_UNMATCHED_X_PITCH = 2.5
REGISTER_LOW_CUT_DB = 3.0
REGISTER_RUMBLE_HPF_HZ = 120.0   # beyond a rumble high-pass at about 100 Hz nothing is cut off the chest


def register_corridor(pitch_hz: float | None, ref_pitch_hz: float | None) -> dict | None:
    """T10's corridor, from the singer's pitch and the reference's, at run time: None when they are within 3
    semitones (or either is unknown), else the low end that is not matched and the deepest low cut."""
    if not pitch_hz or not ref_pitch_hz or pitch_hz <= 0 or ref_pitch_hz <= 0:
        return None
    if abs(12 * math.log2(ref_pitch_hz / pitch_hz)) <= REGISTER_MISMATCH_SEMITONES:
        return None
    return {"unmatched_below_hz": REGISTER_UNMATCHED_X_PITCH * pitch_hz, "low_cut_db": REGISTER_LOW_CUT_DB,
            "rumble_hpf_max_hz": REGISTER_RUMBLE_HPF_HZ}


def fit_to_target(spec: Spectrum, shape: list[float], limit_db: float = 9.0,
                  why: str = "toward your mix", corridor: dict | None = None,
                  floor_hz: float | None = None, max_notches: int = 2,
                  notch_min_db: float = 3.0, prefer_cuts: bool = True, pitch_hz: float | None = None,
                  ref_pitch_hz: float | None = None, vocal: bool = False) -> tuple[list[Move], float]:
    """The EQ that takes this track's measured sound to a learned shape (how
    the track sounded in a mix made by ear): a low cut found by search, then
    seven broad bands by least squares, within +-limit_db. Bands where the
    track has nothing (35 dB under its loudest) are left out: no boosting
    noise. Returns the bands and the remaining error (dB rms).

    Register (rule T10, "match a reference's colour, never its register"): with the singer's own median pitch
    (`pitch_hz`, measured at run time, never stored in a target) and the reference's (`ref_pitch_hz`), a reference
    more than 3 semitones away has its lean low end left unmatched (below 2.5 x the singer's pitch) and no band
    at or under 300 Hz cuts deeper than 3 dB (the rumble high-pass aside). A vocal (`vocal`) or a register
    mismatch never gets a boost between 1.2 and 5 kHz (T4): heavy compression doesn't excuse a presence boost."""
    register = register_corridor(pitch_hz, ref_pitch_hz)
    presence_flat = vocal or register is not None
    # Under a floor nothing is kept, so nothing there is matched either.
    sel = [i for i, f in enumerate(spec.hz) if max(30, floor_hz or 0) <= f <= 16000 and spec.has_content(i, 35.0)]
    if len(sel) < 8:
        return [], 99.0
    freqs = [spec.hz[i] for i in sel]
    mid = [k for k, f in enumerate(freqs) if 100 <= f <= 10000] or list(range(len(freqs)))
    own = [spec.db[i] for i in sel]
    tgt = [shape[i] for i in sel]
    own_m = sum(own[k] for k in mid) / len(mid)
    tgt_m = sum(tgt[k] for k in mid) / len(mid)
    want = [(t - tgt_m) - (o - own_m) for t, o in zip(tgt, own)]
    if corridor is not None:
        # Only what leaves the corridor (between the two lines) is corrected.
        want = into_corridor([o - own_m for o in own], [t - tgt_m for t in tgt], freqs, corridor)
    if register is not None:
        want = [0.0 if f < register["unmatched_below_hz"] else w for f, w in zip(freqs, want)]
    if corridor is not None and max(abs(w) for w in want) < 0.3:
        return [], 0.0
    unit = [band_response_db(sh, hz, q, 1.0, freqs) for sh, hz, q in MATCH_BANDS]
    n = len(MATCH_BANDS)
    # Cuts, not boosts (the owner's way: clarity by cutting what's too much;
    # air from a high shelf, up to +3 dB). A free flat term takes the level
    # the cuts remove: the fader makes it up, so it is never applied here.
    hi_gain = [(3.0 if sh == "high-shelf" else 0.0) if prefer_cuts else limit_db for sh, _, _ in MATCH_BANDS]
    if prefer_cuts and not vocal:
        # Cut first, then a little presence where the reference clearly has more (2026-11-28: a dark piano mic stayed
        # 10 dB duller than its benchmark at 4-8 kHz, cuts alone reach 9 dB): instruments' bells from 2 kHz up may
        # lift INSTRUMENT_PRESENCE_DB. Vocals keep T4/T10.
        hi_gain = [INSTRUMENT_PRESENCE_DB if (sh == "bell" and hz >= 2000) else hg
                   for (sh, hz, _), hg in zip(MATCH_BANDS, hi_gain)]
    if presence_flat:  # T4/T10: nothing lifted between 1.2 and 5 kHz (the 1 kHz bell reaches 1.2 kHz)
        hi_gain = [0.0 if (sh == "bell" and 1000 <= hz <= 5000) else hg for (sh, hz, _), hg in zip(MATCH_BANDS, hi_gain)]
    lo_gain = [-limit_db] * len(MATCH_BANDS)
    if register is not None:  # T10: no cut deeper than 3 dB at or under 300 Hz
        lo_gain = [-min(limit_db, register["low_cut_db"]) if hz <= 300 else -limit_db for _, hz, _ in MATCH_BANDS]
    unit.append([1.0] * len(freqs))
    m = n + 1
    gram = [[sum(unit[r][k] * unit[c][k] for k in range(len(freqs))) + (0.05 if r == c else 0.0)
             for c in range(m)] for r in range(m)]
    best = None
    # With a floor, its 48 dB cut is always there: the fit works on top of it,
    # and a 12 dB cut is only searched above it.
    fixed = lowcut48_response_db(floor_hz, freqs) if floor_hz else [0.0] * len(freqs)
    for cut in [0] + [round(25 * 2 ** (k / 6)) for k in range(0, 22) if (not floor_hz or 25 * 2 ** (k / 6) > floor_hz)
                      and (register is None or 25 * 2 ** (k / 6) <= register["rumble_hpf_max_hz"])]:
        base = cut_response_db(cut, freqs) if cut else [0.0] * len(freqs)
        base = [b + f for b, f in zip(base, fixed)]
        resid0 = [w - b for w, b in zip(want, base)]
        gains = [0.0] * n
        flat = 0.0
        for _ in range(8 if prefer_cuts else 3):
            cur = [flat] * len(freqs)
            for (sh, hz, q), g in zip(MATCH_BANDS, gains):
                if g:
                    cur = [c + r for c, r in zip(cur, band_response_db(sh, hz, q, g, freqs))]
            resid = [r - c for r, c in zip(resid0, cur)]
            y = [sum(unit[r][k] * resid[k] for k in range(len(freqs))) for r in range(m)]
            step = _solve(gram, y)
            gains = [clamp(g + s, lg, hg) for g, s, lg, hg in zip(gains, step[:n], lo_gain, hi_gain)]
            flat += step[n]
        final = [b + flat for b in base]  # includes the floor's cut
        for (sh, hz, q), g in zip(MATCH_BANDS, gains):
            final = [c + r for c, r in zip(final, band_response_db(sh, hz, q, g, freqs))]
        err = math.sqrt(sum((w - f) ** 2 for w, f in zip(want, final)) / len(freqs))
        if best is None or err < best[0] - 0.05:
            best = (err, cut, gains, flat)
    err, cut, gains, flat = best
    moves = []
    if cut:
        moves.append(Move("low-cut-12", cut, 0, 0.71, f"high-pass {why}", 100))
    for (sh, hz, q), g in zip(MATCH_BANDS, gains):
        if abs(g) >= 0.3:
            moves.append(Move(sh, hz, round(g, 1), q, why, 80))
    # Resonances (the owner's way: clarity by cutting what rings, not by
    # boosting): after the broad bands, a narrow excess left over the target,
    # standing above both neighbours, gets a tight cut. Up to max_notches.
    if max_notches > 0 and len(freqs) >= 5:
        final = cut_response_db(cut, freqs) if cut else [0.0] * len(freqs)
        final = [f + x + flat for f, x in zip(final, fixed)]
        for (sh, hz, q), g in zip(MATCH_BANDS, gains):
            final = [c + r for c, r in zip(final, band_response_db(sh, hz, q, g, freqs))]
        # What the track will sound like against the target (> 0: too much there).
        excess = [(o - own_m) + f - (t - tgt_m) for o, f, t in zip(own, final, tgt)]
        found = []
        for k in range(1, len(freqs) - 1):
            e = excess[k]
            if e >= notch_min_db and e - max(excess[k - 1], excess[k + 1]) >= 1.5 and 150 <= freqs[k] <= 8000:
                # T10 holds for the notches too: nothing in the singer's own low end that the broad bands leave
                # unmatched is notched (rig, 2026-11-27: -8 dB at 157 Hz on a 187 Hz lead against a 298 Hz reference).
                if register is not None and freqs[k] < register["unmatched_below_hz"]:
                    continue
                found.append((e, freqs[k]))
        for e, hz in sorted(found, reverse=True)[:max_notches]:
            depth = min(e, 8.0)
            if register is not None and hz <= 300:
                depth = min(depth, register["low_cut_db"])   # and none deeper than 3 dB at or under 300 Hz
            moves.append(Move("bell", round(hz), -round(depth, 1), 4.0, f"resonance {why}", 85))
    return moves, err


# ---------------------------------------------------------------- space: every part heard

SPACE_PRIORITY = {"lead-vocal": 10, "speech": 10, "kick": 8, "bass-guitar": 8, "cajon": 8, "snare": 7, "bgv": 6, "choir": 6,
                  "acoustic-guitar": 5, "piano": 5, "sax": 5, "electric-guitar": 4, "tom": 4, "organ": 3,
                  "keys": 3, "playback": 3, "overheads": 2, "hihat": 2}
# Where the groove lives: never cut there to make room for others (punch).
SPACE_PROTECT = {"kick": [40, 200], "cajon": [40, 200], "bass-guitar": [40, 150], "snare": [150, 300], "tom": [80, 250]}


def move_response_db(m: Move, freqs: list[float]) -> list[float]:
    if m.shape.startswith("low-cut"):
        return cut_response_db(m.hz, freqs)
    if m.shape.startswith("high-cut"):
        w0 = 2 * math.pi * m.hz / 48000.0
        cw, sw = math.cos(w0), math.sin(w0)
        alpha = sw / (2 * 0.7071)
        b = [(1 - cw) / 2, 1 - cw, (1 - cw) / 2]
        d = [1 + alpha, -2 * cw, 1 - alpha]
        out = []
        for f in freqs:
            z1 = complex(math.cos(-2 * math.pi * f / 48000.0), math.sin(-2 * math.pi * f / 48000.0))
            z2 = z1 * z1
            h = (b[0] + b[1] * z1 + b[2] * z2) / (d[0] + d[1] * z1 + d[2] * z2)
            out.append(20 * math.log10(max(abs(h), 1e-9)))
        return out
    if m.shape in ("bell", "low-shelf", "high-shelf"):
        return band_response_db(m.shape, m.hz, m.q, m.gain, freqs)
    return [0.0] * len(freqs)


def output_levels(plan: Plan, spec: Spectrum, gain_db: float) -> list[float]:
    """The track's band levels after its EQ and its fader (and output trim)."""
    lv = [d + gain_db + plan.output_db for d in spec.db]
    for m in plan.moves:
        lv = [a + b for a, b in zip(lv, move_response_db(m, spec.hz))]
    return lv


def side_gains_db(pan: float) -> tuple[float, float]:
    """Constant-power pan, 0 dB in the centre (as the desk)."""
    a = (pan + 1) * math.pi / 4
    return (20 * math.log10(max(math.cos(a) * math.sqrt(2), 1e-6)),
            20 * math.log10(max(math.sin(a) * math.sqrt(2), 1e-6)))


def covered_db(lv: dict, pans: dict, k: int, b: int, margin: float) -> float:
    """How far the others come closer than margin to track k in band b, on
    its better side (heard if clear on either side)."""
    best = None
    for side in (0, 1):
        own = lv[k][b] + side_gains_db(pans.get(k, 0.0))[side]
        others = sum(10 ** ((lv[j][b] + side_gains_db(pans.get(j, 0.0))[side]) / 10) for j in lv if j != k)
        m = 10 * math.log10(others) if others > 0 else -200.0
        c = max(0.0, m - (own - margin))
        best = c if best is None else min(best, c)
    return best


def home_bands(levels: list[float], hz: list[float], within_db: float, count: int) -> list[int]:
    """Where a track is most itself: its loudest bands (60 Hz-12 kHz), within
    within_db of its top, at least 2/3 octave apart, up to count of them."""
    cand = [i for i, f in enumerate(hz) if 60 <= f <= 12000]
    top = max(levels[i] for i in cand)
    picked: list[int] = []
    for i in sorted(cand, key=lambda i: levels[i], reverse=True):
        if levels[i] < top - within_db or len(picked) >= count:
            break
        if all(abs(math.log2(hz[i] / hz[j])) >= 2 / 3 for j in picked):
            picked.append(i)
    return picked


def clash_scores(plans: list[Plan], specs: dict[int, Spectrum], gains: dict[int, float],
                 cfg: dict, pans: dict[int, float] | None = None) -> dict[int, float]:
    """Per track: how far the rest of the mix covers it in its home bands:
    dB by which the others come closer than margin_db to its own level
    (about as loud already masks), averaged; 0 = clearly heard."""
    margin = cfg.get("margin_db", 3.0)
    lv = {k: output_levels(plans[k], specs[k], gains.get(k, 0.0)) for k in specs}
    out = {}
    for k in lv:
        homes = home_bands(lv[k], specs[k].hz, cfg.get("home_within_db", 10), cfg.get("homes", 3))
        over = [covered_db(lv, pans or {}, k, b, margin) for b in homes]
        out[k] = sum(over) / len(over) if over else 0.0
    return out


def make_space(plans: list[Plan], specs: dict[int, Spectrum], gains: dict[int, float], rules: dict,
               pans: dict[int, float] | None = None) -> list[str]:
    """Every part gets room to be heard: in each track's home bands, a
    lower-priority track that covers it there (on the side it's heard best)
    gets a gentle cut, never a boost, and never in its own home. Priority:
    lead vocal and speech first (the song's centre), then the low end, then
    the rest. Returns what it did."""
    pans = pans or {}
    cfg = rules.get("mix", {}).get("space", {})
    prio = {**SPACE_PRIORITY, **cfg.get("priority", {})}
    margin, most = cfg.get("margin_db", 3.0), cfg.get("max_cut_db", 3.0)
    per_track = cfg.get("max_cuts_per_track", 2)
    report: list[str] = []
    lv = {k: output_levels(plans[k], specs[k], gains.get(k, 0.0)) for k in specs if not plans[k].skipped}
    homes = {k: home_bands(lv[k], specs[k].hz, cfg.get("home_within_db", 10), cfg.get("homes", 3)) for k in lv}
    wanted: dict[int, list[tuple[float, int, int]]] = {}  # masker -> [(cut, band, owner)]
    for k in sorted(lv, key=lambda k: prio.get(plans[k].role, 1), reverse=True):
        pk = prio.get(plans[k].role, 1)
        for b in homes[k]:
            if covered_db(lv, pans, k, b, margin) <= 0:
                continue  # heard clearly there (on at least one side)
            for j in lv:
                if j == k or prio.get(plans[j].role, 1) >= pk:
                    continue
                if any(abs(math.log2(specs[j].hz[h] / specs[j].hz[b])) < 1 / 3 for h in homes[j]):
                    continue  # its own home: protected
                guard = {**SPACE_PROTECT, **cfg.get("protect", {})}.get(plans[j].role)
                if guard and guard[0] <= specs[j].hz[b] <= guard[1]:
                    continue  # its punch: protected
                # How much j itself covers k there, on k's better side.
                side = 0 if side_gains_db(pans.get(k, 0.0))[0] >= side_gains_db(pans.get(k, 0.0))[1] else 1
                gj = side_gains_db(pans.get(j, 0.0))[side]
                gk = side_gains_db(pans.get(k, 0.0))[side]
                excess = (lv[j][b] + gj) - (lv[k][b] + gk - margin)
                if excess <= 0:
                    continue
                wanted.setdefault(j, []).append((clamp(excess * 0.5, 1.0, most), b, k))
    for j, cuts in wanted.items():
        # Per track, the biggest needs first, one per 1/3 octave, a few at most.
        chosen: list[tuple[float, int, int]] = []
        for cut, b, k in sorted(cuts, reverse=True):
            if len(chosen) >= per_track:
                break
            if all(abs(math.log2(specs[j].hz[b] / specs[j].hz[c[1]])) >= 1 / 3 for c in chosen):
                chosen.append((cut, b, k))
        for cut, b, k in chosen:
            hz = round(specs[j].hz[b])
            plans[j].moves.append(Move("bell", hz, -round(cut, 1), 1.4,
                                       f"space for {plans[k].name} ({plans[k].role}) at {hz} Hz", 85))
            report.append(f"{plans[j].name}: -{cut:.1f} dB at {hz} Hz, room for {plans[k].name}")
    for p in plans:
        if not p.skipped:
            p.moves = fit_bands(p.moves, p.notes)
    return report
