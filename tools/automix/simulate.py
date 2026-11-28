"""Auto EQ without OBS: the Sound Desk faked on audio files.

Reads one WAV per track, measures each the way the plugin's Analyzer does
(src/analysis/analyzer.cpp: BS.1770 loudness in 100 ms blocks, a Hann 8192
FFT every 200 ms, 1/6-octave band power, the long average while the
momentary loudness is above -50 LUFS), runs Auto EQ's rules (engine.py,
rules.json), then filters the audio through the planned EQ with the same
cookbook sections as the plugin's EQ Eight (src/dsp/biquad.hpp) and
measures it again: before and after, per track.

  python simulate.py <folder of WAVs> --roles roles.json [--render <out folder>]

roles.json: {"<track name>": "<role>" or {"role": "lead-vocal", "voice": "female"}}.
A track's name is its file name (after a recorder's "hh-mm-ss_" stamp, if any).

Needs numpy and scipy. Copyright (C) 2026 Glad Tidings Media.
GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
import wave
from pathlib import Path

import numpy as np
from scipy.signal import sosfilt

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from engine import SHAPES, Move, Plan, make_plans  # noqa: E402

FFT = 8192
GATE = -50.0
FLOOR = -120.0
CENTRES = [1000.0 * 2 ** (k / 6) for k in range(-32, 26)]


# ---------------------------------------------------------------- audio

def read_riff(path: Path) -> tuple[int, int, int, int, bytes]:
    """fmt and data of a WAV file, any format (Python's wave module refuses
    32-bit float, which recorders often write): (format tag, channels,
    rate, bits, data)."""
    import struct
    with open(path, "rb") as f:
        head = f.read(12)
        if head[:4] != b"RIFF" or head[8:12] != b"WAVE":
            raise ValueError(f"{path.name}: not a WAV file")
        fmt = None
        while True:
            chunk = f.read(8)
            if len(chunk) < 8:
                raise ValueError(f"{path.name}: no audio data")
            cid, n = chunk[:4], struct.unpack("<I", chunk[4:])[0]
            if cid == b"fmt ":
                body = f.read(n + (n & 1))
                tag, ch, rate, _, _, bits = struct.unpack("<HHIIHH", body[:16])
                if tag == 0xFFFE and len(body) >= 26:  # WAVE_FORMAT_EXTENSIBLE: the real tag is in the GUID
                    tag = struct.unpack("<H", body[24:26])[0]
                fmt = (tag, ch, rate, bits)
            elif cid == b"data":
                if fmt is None:
                    raise ValueError(f"{path.name}: data before fmt")
                return (*fmt, f.read(n))
            else:
                f.seek(n + (n & 1), 1)


def read_wav(path: Path) -> tuple[np.ndarray, int]:
    tag, ch, rate, bits, raw = read_riff(path)
    width = bits // 8
    if tag == 3 and width == 4:
        x = np.frombuffer(raw[: len(raw) // 4 * 4], dtype="<f4").astype(np.float32)
    elif tag == 3 and width == 8:
        x = np.frombuffer(raw[: len(raw) // 8 * 8], dtype="<f8").astype(np.float32)
    elif tag != 1:
        raise ValueError(f"{path.name}: WAV format {tag} not supported")
    elif width == 2:
        x = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
    elif width == 3:
        b = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
        v = (b[:, 0].astype(np.int32) | (b[:, 1].astype(np.int32) << 8) | (b[:, 2].astype(np.int32) << 16))
        v = np.where(v & 0x800000, v - 0x1000000, v)
        x = v.astype(np.float32) / 8388608.0
    elif width == 4:
        x = np.frombuffer(raw, dtype="<i4").astype(np.float32) / 2147483648.0
    else:
        raise ValueError(f"{path.name}: {8 * width}-bit WAV not supported")
    x = x[: x.size // ch * ch].reshape(-1, ch)
    if ch == 1:
        x = np.repeat(x, 2, axis=1)
    return x[:, :2].T.copy(), rate  # (2, n), as the desk's two channels


def write_wav(path: Path, x: np.ndarray, rate: int) -> None:
    pcm = (np.clip(x.T, -1, 1) * 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm.tobytes())


# ---------------------------------------------------------------- the Analyzer

def k_weighting(rate: float) -> np.ndarray:
    """The two BS.1770 stages as second-order sections (analyzer.cpp kWeighting)."""
    f0, g, q = 1681.974450955533, 3.999843853973347, 0.7071752369554196
    k = math.tan(math.pi * f0 / rate)
    vh = 10 ** (g / 20)
    vb = vh ** 0.4996667741545416
    a0 = 1 + k / q + k * k
    shelf = [(vh + vb * k / q + k * k) / a0, 2 * (k * k - vh) / a0, (vh - vb * k / q + k * k) / a0,
             1.0, 2 * (k * k - 1) / a0, (1 - k / q + k * k) / a0]
    f0, q = 38.13547087602444, 0.5003270373238773
    k = math.tan(math.pi * f0 / rate)
    a0 = 1 + k / q + k * k
    hp = [1.0, -2.0, 1.0, 1.0, 2 * (k * k - 1) / a0, (1 - k / q + k * k) / a0]
    return np.array([shelf, hp])


def analyse(x: np.ndarray, rate: int) -> dict:
    """What GetAnalysis reports for one track after it played all of x."""
    kw = sosfilt(k_weighting(rate), x, axis=1)
    block = rate // 10
    nb = x.shape[1] // block
    energy = (kw[:, :nb * block] ** 2).reshape(2, nb, block).mean(axis=2).sum(axis=0)  # per 100 ms block

    def lufs(ms):
        return -0.691 + 10 * np.log10(ms) if ms > 1e-12 else FLOOR

    window = 0.5 - 0.5 * np.cos(2 * np.pi * np.arange(FFT) / FFT)
    scale = 1.0 / (rate * np.sum(window ** 2))
    bin_hz = rate / FFT
    half = 2 ** (1 / 12)
    bands = []
    for c in CENTRES:
        lo, hi = c / half, c * half
        k0, k1 = max(1, math.ceil(lo / bin_hz)), min(FFT // 2, math.floor(hi / bin_hz))
        bands.append((k0, k1, c / bin_hz, hi - lo))

    long_sum = np.zeros(len(CENTRES))
    seconds = 0.0
    active_blocks = 0
    # The Analyzer: loudness every block, a spectrum every second block.
    for b in range(nb):
        mom = lufs(energy[max(0, b - 3):b + 1].mean())
        active = mom > GATE
        active_blocks += active
        end = (b + 1) * block
        if b % 2 == 1 and end >= FFT and active:
            seg = x[:, end - FFT:end] * window
            spec = np.fft.rfft(seg, axis=1)
            psd = scale * 0.5 * (np.abs(spec[0]) ** 2 + np.abs(spec[1]) ** 2)
            psd[1:-1] *= 2
            power = np.empty(len(CENTRES))
            for i, (k0, k1, pos, width) in enumerate(bands):
                if k1 >= k0:
                    d = psd[k0:k1 + 1].mean()
                else:
                    j = min(int(pos), FFT // 2 - 1)
                    f = pos - j
                    d = psd[j] * (1 - f) + psd[j + 1] * f
                power[i] = d * width
            long_sum += power * 0.2
            seconds += 0.2
    avg = long_sum / seconds if seconds else long_sum
    db = [10 * math.log10(p) if p > 1e-12 else FLOOR for p in avg]
    integrated = energy[energy > 10 ** ((GATE + 0.691) / 10)]
    return {"long": [{"db": v} for v in db], "long_seconds": seconds,
            "active_share": active_blocks / max(1, nb),
            "loudness_lufs": lufs(integrated.mean()) if integrated.size else FLOOR,
            "peak_db": 20 * math.log10(max(1e-9, float(np.abs(x).max())))}


# ---------------------------------------------------------------- EQ Eight

def cookbook(shape: str, hz: float, q: float, gain: float, rate: float) -> list[float]:
    """src/dsp/biquad.hpp cookbook(), as one second-order section."""
    hz = min(max(hz, 1.0), 0.499 * rate)
    q = max(q, 0.025)
    A = 10 ** (gain / 40)
    w0 = 2 * math.pi * hz / rate
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2 * q)
    if shape == "bell":
        b, a = [1 + alpha * A, -2 * cw, 1 - alpha * A], [1 + alpha / A, -2 * cw, 1 - alpha / A]
    elif shape in ("low-shelf", "high-shelf"):
        s = 2 * math.sqrt(A) * alpha
        if shape == "low-shelf":
            b = [A * ((A + 1) - (A - 1) * cw + s), 2 * A * ((A - 1) - (A + 1) * cw), A * ((A + 1) - (A - 1) * cw - s)]
            a = [(A + 1) + (A - 1) * cw + s, -2 * ((A - 1) + (A + 1) * cw), (A + 1) + (A - 1) * cw - s]
        else:
            b = [A * ((A + 1) + (A - 1) * cw + s), -2 * A * ((A - 1) + (A + 1) * cw), A * ((A + 1) + (A - 1) * cw - s)]
            a = [(A + 1) - (A - 1) * cw + s, 2 * ((A - 1) - (A + 1) * cw), (A + 1) - (A - 1) * cw - s]
    elif shape.startswith("high-cut"):
        b, a = [(1 - cw) / 2, 1 - cw, (1 - cw) / 2], [1 + alpha, -2 * cw, 1 - alpha]
    elif shape.startswith("low-cut"):
        b, a = [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2], [1 + alpha, -2 * cw, 1 - alpha]
    else:
        raise ValueError(shape)
    return [b[0] / a[0], b[1] / a[0], b[2] / a[0], 1.0, a[1] / a[0], a[2] / a[0]]


def eq_sections(plan: Plan, rate: float) -> np.ndarray:
    sos = []
    for m in plan.moves:
        if m.shape.endswith("-48"):
            for i in range(4):  # bandSection(): four Butterworth sections
                butter = 1 / (2 * math.cos((2 * i + 1) * math.pi / 16))
                qq = butter * m.q / 0.70710678 if i == 3 else butter
                sos.append(cookbook(m.shape, m.hz, qq, 0, rate))
        else:
            sos.append(cookbook(m.shape, m.hz, m.q, m.gain, rate))
    return np.array(sos) if sos else np.zeros((0, 6))


def run_eq(x: np.ndarray, plan: Plan, rate: float) -> np.ndarray:
    sos = eq_sections(plan, rate)
    y = sosfilt(sos, x, axis=1) if len(sos) else x.copy()
    return y * 10 ** (plan.output_db / 20)


# ---------------------------------------------------------------- the rest of the mix (faked)
# Stand-ins for the desk's faders, Compressor, reverb return and the
# Master's Limiter, in plain numpy: what Auto Mix would set, not the
# plugin's own devices.

def gated_loudness(x: np.ndarray, rate: int) -> float:
    """BS.1770 integrated loudness: 400 ms blocks every 100 ms, -70 LUFS and
    relative -10 LU gates (what a loudness meter calls 'integrated')."""
    # Two channels that are the same (a mono input on a stereo recording): filter one, its energy counts twice.
    same = x.shape[0] == 2 and (x[0] is x[1] or np.array_equal(x[0], x[1]))
    kw = sosfilt(k_weighting(rate), x[:1] if same else x, axis=1)
    block = rate // 10
    nb = x.shape[1] // block
    e = (kw[:, :nb * block] ** 2).reshape(kw.shape[0], nb, block).mean(axis=2).sum(axis=0) * (2.0 if same else 1.0)
    if nb < 4:
        return FLOOR
    m = np.convolve(e, np.ones(4) / 4, mode="valid")
    lk = -0.691 + 10 * np.log10(np.maximum(m, 1e-12))
    m = m[lk > -70]
    if not m.size:
        return FLOOR
    rel = -0.691 + 10 * np.log10(m.mean()) - 10
    m = m[-0.691 + 10 * np.log10(m) > rel]
    return float(-0.691 + 10 * np.log10(m.mean()))


def smooth_gain(target_db: np.ndarray, attack_blocks: float, release_blocks: float) -> np.ndarray:
    """Gain reduction (dB, <= 0) followed with attack and release, per 1 ms block."""
    a = math.exp(-1 / max(attack_blocks, 1e-3))
    r = math.exp(-1 / max(release_blocks, 1e-3))
    out = np.empty_like(target_db)
    g = 0.0
    for i, t in enumerate(target_db.tolist()):
        g = a * g + (1 - a) * t if t < g else r * g + (1 - r) * t
        out[i] = g
    return out


def per_sample(gain_db_blocks: np.ndarray, n: int, block: int) -> np.ndarray:
    centres = (np.arange(gain_db_blocks.size) + 0.5) * block
    return np.exp(np.interp(np.arange(n), centres, gain_db_blocks) * (math.log(10) / 20))


def compress(x: np.ndarray, rate: int, cfg: dict) -> tuple[np.ndarray, float]:
    """A feed-forward compressor whose threshold gives the loud parts
    (the 95th percentile of 50 ms levels while it plays) cfg['gr_db']."""
    block = rate // 1000
    nb = x.shape[1] // block
    p = (x[:, :nb * block] ** 2).reshape(2, nb, block).mean(axis=2).mean(axis=0)
    level = 10 * np.log10(np.maximum(np.convolve(p, np.ones(50) / 50, mode="same"), 1e-12))
    playing = level[level > level.max() - 40]
    if playing.size < 100:
        return x, 0.0
    ratio = cfg["ratio"]
    threshold = np.percentile(playing, 95) - cfg["gr_db"] / (1 - 1 / ratio)
    over = np.maximum(level - threshold, 0)
    gr = smooth_gain(-over * (1 - 1 / ratio), cfg["attack_ms"], cfg["release_ms"])
    g = per_sample(gr, x.shape[1], block)
    compress.last_threshold = float(threshold)  # RMS dBFS, for the mixer page
    return x * g, float(np.percentile(-gr[level > threshold], 50)) if (level > threshold).any() else 0.0


def reverb_ir(rate: int, decay_s: float, predelay_ms: float) -> np.ndarray:
    """A plain stereo hall: decorrelated noise falling 60 dB in decay_s."""
    rng = np.random.default_rng(7)
    n = int(rate * decay_s * 1.2)
    t = np.arange(n) / rate
    env = 10 ** (-3 * t / decay_s)
    ir = rng.standard_normal((2, n)) * env
    ir[:, : int(rate * 0.004)] *= np.linspace(0, 1, int(rate * 0.004))  # soft onset
    pre = np.zeros((2, int(rate * predelay_ms / 1000)))
    ir = np.concatenate([pre, ir], axis=1)
    return ir / math.sqrt((ir ** 2).sum() / 2)


def pan_gains(p: float) -> tuple[float, float]:
    """Constant power, 0 dB in the centre."""
    a = (p + 1) * math.pi / 4
    return math.cos(a) * math.sqrt(2), math.sin(a) * math.sqrt(2)


def limit(x: np.ndarray, rate: int, ceiling_db: float) -> np.ndarray:
    """A peak limiter: 5 ms look-ahead, 100 ms release, then a safety clip."""
    from scipy.ndimage import minimum_filter1d
    c = 10 ** (ceiling_db / 20)
    block = rate // 1000
    nb = -(-x.shape[1] // block)
    pad = np.zeros((2, nb * block))
    pad[:, : x.shape[1]] = x
    peak = np.abs(pad).reshape(2, nb, block).max(axis=2).max(axis=0)
    need = 20 * np.log10(np.minimum(1.0, c / np.maximum(peak, 1e-9)))
    need = minimum_filter1d(need, size=11, origin=-5)  # look ahead 5 ms
    gr = smooth_gain(need, 0.5, 100)
    gr = np.minimum(gr, need)
    y = x * per_sample(gr, x.shape[1], block)
    return np.clip(y, -c, c)


def hearing_weight_db(f: float) -> float:
    """B-weighting at f Hz: how loud each frequency sounds to the ear at a
    full listening level (about 70 phon, a church PA): 63 Hz -9 dB, 125 Hz -4,
    1 kHz 0, 4 kHz -0.7, 10 kHz -4. A-weighting (quiet listening) marks the
    low end down far more (63 Hz -26 dB) and would push a cajon too loud."""
    f2 = f * f
    rb = (12194.0 ** 2 * f2 * f) / ((f2 + 20.6 ** 2) * math.sqrt(f2 + 158.5 ** 2) * (f2 + 12194.0 ** 2))
    return 20 * math.log10(max(rb, 1e-12)) + 0.17


def band_calibration(shape: list[float], bands: list[tuple[float, float]], rate: int = 48000) -> float:
    """How far a part's own-band level sits under its loudness when it has
    the tonal shape of the owner's mix (a learned shape, dB per Analyzer
    band): K-weighted power over all bands minus hearing-weighted power in its
    own bands. Added to perceived_level, it puts every part on the loudness
    scale, so parts measured in different bands compare fairly; a part that
    is brighter or duller than the owner's mix in its own range reads louder
    or quieter."""
    from scipy.signal import sosfreqz
    c = np.array(CENTRES)
    pw = 10 ** (np.array(shape) / 10)
    _, h = sosfreqz(k_weighting(rate), worN=c, fs=rate)
    k_total = float(np.sum(pw * np.abs(h) ** 2))
    inside = np.zeros(len(c), dtype=bool)
    for lo, hi in bands:
        inside |= (c >= lo) & (c <= hi)
    w = np.array([10 ** (hearing_weight_db(f) / 10) for f in c])
    b_band = float(np.sum((pw * w)[inside]))
    return 10 * math.log10(k_total / b_band) if b_band > 0 and k_total > 0 else 0.0


def perceived_level(x: np.ndarray, rate: int, bands: list[tuple[float, float]], weighted: bool = True) -> float:
    """A signal's level in its own bands (dB; mixprofile.PERCEIVED_BANDS):
    4th-order Butterworth band-passes, each weighted by its mean hearing weight
    (so a low band counts as the ear hears it, not by its raw energy), summed
    in power, measured in 400 ms blocks, the quiet blocks left out the BS.1770
    way (absolute -70 dB, relative -10 dB), so a part is measured while it plays."""
    from scipy.signal import butter
    blk = int(0.4 * rate)
    nb = x.shape[1] // blk
    if nb < 1:
        return FLOOR
    e = np.zeros(nb)
    for lo, hi in bands:
        hi = min(hi, 0.45 * rate)
        y = sosfilt(butter(4, [lo, hi], btype="bandpass", fs=rate, output="sos"), x, axis=1)
        w = float(np.mean([10 ** (hearing_weight_db(f) / 10) for f in np.geomspace(lo, hi, 24)])) if weighted else 1.0
        e += w * (y[:, : nb * blk] ** 2).reshape(2, nb, blk).mean(axis=2).sum(axis=0)
    e = e[e > 1e-7]
    if not e.size:
        return FLOOR
    e = e[e > e.mean() * 0.1]
    return float(10 * np.log10(e.mean()))


def insert_reverb(x: np.ndarray, rate: int, p: dict) -> np.ndarray:
    """A part's own reverb (the owner's way: glue, width for a mono part, and
    depth by cutting the reverb's ends): a stand-in IR with the given decay
    and pre-delay, its low and high ends cut, mixed dry/wet (%)."""
    from scipy.signal import oaconvolve
    ir = reverb_ir(rate, max(p.get("decay", 1.2), 0.2), p.get("predelay", 20.0))
    ir = ir / np.sqrt((ir ** 2).sum(axis=1, keepdims=True))
    mono = x.mean(axis=0)
    wet = np.vstack([oaconvolve(mono, ir[c])[: mono.size] for c in range(2)])
    plan = Plan("out", 0, "reverb", "")
    if p.get("lo_cut"):
        plan.moves.append(Move("low-cut-12", p["lo_cut"], 0.0, 0.71))
    if p.get("hi_cut"):
        plan.moves.append(Move("high-cut-12", p["hi_cut"], 0.0, 0.71))
    if plan.moves:
        wet = run_eq(wet, plan, rate)
    w = p.get("dry_wet", 0.0) / 100.0
    return (1 - w) * x + w * wet


def faint_delay(x: np.ndarray, rate: int, cfg: dict) -> np.ndarray:
    """The lead's faint delay: what is returned (to add to the mix), a
    feedback delay fed send_db down, band-limited and darkened."""
    d = int(rate * cfg["time_ms"] / 1000)
    mono = x.mean(axis=0) * 10 ** (cfg["send_db"] / 20)
    out = np.zeros_like(mono)
    tap, g = d, 1.0
    while tap < mono.size and g > 0.01:
        out[tap:] += g * mono[: mono.size - tap]
        tap += d
        g *= cfg["feedback"]
    plan = Plan("out", 0, "delay", "")
    plan.moves = [Move("low-cut-12", cfg["low_cut"], 0.0, 0.71), Move("high-cut-12", cfg["high_cut"], 0.0, 0.71),
                  Move("high-shelf", cfg["shelf_hz"], cfg["shelf_db"], 0.71)]
    return run_eq(np.vstack([out, out]), plan, rate)


def bgv_group_process(ys: dict, names: list[str], leads: list[str], rate: int, n: int, cfg: dict) -> list[str]:
    """The backing vocals as one group (mixprofile.BGV_GROUP, after the BGV
    guide): each gets the group EQ; the group is compressed together, its
    sibilance tamed, and ducked at 1-4 kHz while the lead sings. Changes ys
    in place; returns report lines."""
    import mixrules as mr
    from scipy.signal import butter

    def pad(z):
        return z if z.shape[1] >= n else np.pad(z, ((0, 0), (0, n - z.shape[1])))

    def band_of(z, lo, hi):
        return sosfilt(butter(2, [lo, min(hi, 0.45 * rate)], btype="bandpass", fs=rate, output="sos"), z, axis=1)

    out = []
    sig = {nm: pad(ys[nm][1]) for nm in names}
    # 1. The group EQ on each: high-pass, room for the lead's words, darker top.
    plan = Plan("out", 0, "bgv", "")
    plan.moves = [Move(*m) for m in cfg["eq"]]
    sig = {nm: run_eq(z, plan, rate) for nm, z in sig.items()}
    out.append("  BGV group EQ: " + ", ".join(f"{m.shape} {m.hz:g} Hz" + (f" {m.gain:+.1f}" if m.gain else "") for m in plan.moves))
    # 2. One compressor on the group (the sum decides; every BGV gets the same gain).
    c = cfg["comp"]
    block = rate // 1000
    nb = n // block
    total = sum(sig.values())
    lvl = 20 * np.log10(np.maximum(np.abs(total[:, : nb * block]).max(axis=0).reshape(nb, block).max(axis=1), 1e-9))
    singing_lvl = lvl[lvl > np.percentile(lvl, 95) - 30]
    slope = 1 - 1 / max(c["ratio"], 1.0)
    thr = float(np.percentile(singing_lvl, 90)) - c["gr_db"] / slope
    gr = -np.maximum(0.0, lvl - thr) * slope
    g = smooth_gain(gr, c["attack_ms"], c["release_ms"])
    gain = per_sample(g, n, block)
    sig = {nm: z * gain for nm, z in sig.items()}
    out.append(f"  BGV group compressor: {c['ratio']:.0f}:1, attack {c['attack_ms']:.0f} ms, release {c['release_ms']:.0f} ms, "
               f"about {-np.percentile(g, 10):.1f} dB on the loud moments")
    # 3. A de-esser on the group: the stacked esses, 5-9 kHz, down by up to max_db.
    d = cfg["deess"]
    total = sum(sig.values())
    sb = band_of(total, *d["band"])
    blk5 = int(rate * 0.005)
    nb5 = n // blk5
    e = 10 * np.log10(np.maximum((sb[:, : nb5 * blk5] ** 2).mean(axis=0).reshape(nb5, blk5).mean(axis=1), 1e-12))
    ref = np.percentile(e[e > np.percentile(e, 50)], 80)
    red = -np.minimum(d["max_db"], np.maximum(0.0, (e - ref) * 0.5))
    red = smooth_gain(red, 1.0, 12.0)
    dg = per_sample(red, n, blk5)
    sig = {nm: z + (dg - 1.0) * band_of(z, *d["band"]) for nm, z in sig.items()}
    out.append(f"  BGV group de-esser {d['band'][0] / 1000:g}-{d['band'][1] / 1000:g} kHz: up to {d['max_db']:.0f} dB "
               f"(on {100 * float((red < -0.5).mean()):.0f}% of the time)")
    # 4. Out of the lead's way: 2 dB less at 1-4 kHz while the lead sings.
    k = cfg["duck"]
    if leads:
        lead = sum(pad(ys[nm][1]) for nm in leads)
        mask = mr.singing(lead, rate)["mask"].astype(float)
        steps = max(1.0, k["release_ms"] / 100.0)
        env = np.empty(mask.size)
        cur = 0.0
        for i, v in enumerate(mask):
            cur = v if v > cur else cur + (v - cur) / steps
            env[i] = cur
        dk = per_sample(-k["db"] * env, n, int(rate * 0.1))
        sig = {nm: z + (dk - 1.0) * band_of(z, *k["band"]) for nm, z in sig.items()}
        out.append(f"  BGV group ducked {k['db']:.0f} dB at {k['band'][0] / 1000:g}-{k['band'][1] / 1000:g} kHz while the lead sings "
                   f"({100 * float(mask.mean()):.0f}% of the time)")
    for nm in names:
        p_, _y, sdb_, f_, pan_, gr__ = ys[nm]
        ys[nm] = (p_, sig[nm], sdb_, f_, pan_, gr__)
    return out


def auto_mix(audio: dict, plans: list[Plan], rules: dict, rate: int, target: float,
             measured: dict | None = None) -> tuple[np.ndarray, list[str]]:
    mix = rules["mix"]
    lines = []
    auto_mix.params = {"tracks": {}, "master": []}
    processed, by_role_count = {}, {}
    learned = (rules.get("learned") or {}).get("targets", {})

    def learned_for(p):
        # The learned target of this part (its voice's, else its role's; a cajon is the kit's kick).
        voice = next((nt.split(": ", 1)[1] for nt in p.notes if nt.startswith("voice: ")), "")
        return learned.get(f"{p.role}:{voice}") or learned.get(p.role) or \
            (learned.get("kick") if p.role == "cajon" else None) or {}

    def process(p):
        x = audio[p.name] if p.skipped else run_eq(audio[p.name], p, rate)
        gr = 0.0
        comp = None
        if p.role in mix.get("compressor", {}):
            x, gr = compress(x, rate, mix["compressor"][p.role])
            comp = {**mix["compressor"][p.role], "threshold_rms_db": getattr(compress, "last_threshold", None)}
        # The part's own reverb, as the learned mix had it (instead of a send).
        # Vocals have none: they go to the shared vocal reverbs (VOCAL_REVERB).
        from mixprofile import vocal_bus_of
        rv = learned_for(p).get("insert_reverb") or []
        if rv and vocal_bus_of(p.role) is None:
            x = insert_reverb(x, rate, rv[0])
        processed[p.name] = (p, x, gr)
        auto_mix.params["tracks"][p.name] = {"role": p.role, "output_db": p.output_db, "comp": comp,
                                             "bands": [m.__dict__.copy() for m in p.moves]}

    found = rules.get("_foundation")
    if found:
        import mixrules as mr
        hierarchy = {**mr.HIERARCHY, **rules.get("hierarchy", {})}
        bus_lu: dict[str, float] = {}

    def level_target(p):
        if found:
            return None, bus_lu.get(p.name, hierarchy.get(p.role))
        voice = next((n.split(": ", 1)[1] for n in p.notes if n.startswith("voice: ")), "")
        lt = learned.get(f"{p.role}:{voice}") or learned.get(p.role)
        return lt, (lt["level_lu"] if lt else mix["levels_lu"].get(p.role))

    def calibration(p, pbands):
        # The part's learned shape (its voice's, else its role's; a cajon is
        # the kit's kick) puts its own-band level on the loudness scale.
        voice = next((nt.split(": ", 1)[1] for nt in p.notes if nt.startswith("voice: ")), "")
        lt = learned.get(f"{p.role}:{voice}") or learned.get(p.role) or \
            (learned.get("kick") if p.role == "cajon" else None)
        if not lt:
            return 0.0
        return band_calibration(lt["shape"], pbands.get(p.role, [(100.0, 10000.0)]), rate)

    def loudness_of(p, x):
        if found and p.role in mr.VOCAL_ROLES + ("speech",):
            return mr.vocal_loudness(x, rate)  # while singing, not the bleed
        return gated_loudness(x, rate)

    def fader_for(p, x, ref):
        _, offset = level_target(p)
        loud = loudness_of(p, x)
        return 0.0 if offset is None or loud <= FLOOR else max(-30.0, min(18.0, ref + offset - loud))

    for p in plans:
        if p.kind == "track" and p.name in audio:
            process(p)
    if found:
        from mixprofile import track_levels
        bus_lu.update(track_levels({n: pp.role for n, (pp, _x, _g) in processed.items()}, found["leads"],
                                   rules.get("levels")))

    # Pans: the learned or rule pan per role; backing vocals and choir
    # alternate left and right (as wide as the learned mix had them).
    pan_of: dict[str, float] = {}
    side_count: dict[str, int] = {}
    for name, (p, _x, _g) in processed.items():
        lt, _ = level_target(p)
        if p.role in ("bgv", "choir"):
            src = [abs(v) for key, t in learned.items() if key.split(":")[0] == p.role for v in t.get("pans", [])]
            rule = mix.get("pan", {}).get(p.role, 0.35)
            w = sum(src) / len(src) if src else (sum(abs(v) for v in rule) / len(rule) if isinstance(rule, list) else abs(rule))
            n = side_count.get(p.role, 0)
            side_count[p.role] = n + 1
            pan_of[name] = round((-1 if n % 2 == 0 else 1) * w * (1.0 if n < 2 else 0.6), 2)
        else:
            pan = lt["pans"] if lt else mix.get("pan", {}).get(p.role, 0.0)
            if isinstance(pan, list):
                n = side_count.get(p.role, 0)
                side_count[p.role] = n + 1
                pan = pan[n % len(pan)]
            pan_of[name] = float(pan)
    if found:
        pan_of = mr.decide_pans({n: p.role for n, (p, _x, _g) in processed.items()}, found["leads"],
                                set(found.get("stereo", [])))
        leads = [n for n in found["leads"] if n in processed] or \
                [n for n, (p, _, _) in processed.items() if p.role == "speech"]
        lvls = [loudness_of(processed[n][0], processed[n][1]) for n in leads]
        ref = -0.691 + 10 * math.log10(np.mean([10 ** ((v + 0.691) / 10) for v in lvls])) if lvls else -23.0
    else:
        lead = next((n for n, (p, _, _) in processed.items() if p.role == "lead-vocal"), None)
        ref = gated_loudness(processed[lead][1], rate) if lead else -23.0

    # Space: every part heard. Each track's home bands, measured after its EQ
    # and fader; lower-priority tracks that cover them get a gentle cut.
    if measured and mix.get("space", {}).get("on", True):
        from engine import Spectrum, make_space, clash_scores
        idx = {p.name: k for k, p in enumerate(plans) if p.kind == "track"}
        specs, gains = {}, {}
        for name, (p, x, gr) in processed.items():
            if p.skipped or name not in measured:
                continue
            k = idx[name]
            specs[k] = Spectrum(CENTRES, [b["db"] for b in measured[name]["long"]])
            gains[k] = fader_for(p, x, ref) - gr
        pans = {idx[name]: pan_of[name] for name in processed if idx[name] in specs}
        before = clash_scores(plans, specs, gains, mix.get("space", {}), pans)
        moves_before = {k: [m.__dict__.copy() for m in plans[k].moves] for k in specs}
        report = make_space(plans, specs, gains, rules, pans)
        after = clash_scores(plans, specs, gains, mix.get("space", {}), pans)
        for k in specs:
            if [m.__dict__ for m in plans[k].moves] != moves_before[k]:
                process(plans[k])
        lines.append("  Space (every part heard): " + (f"{len(report)} cuts" if report else "nothing needed"))
        lines.extend("    " + r for r in report)
        lines.append("  Covered in its home bands (dB of masking, before -> after): " + ", ".join(
            f"{plans[k].name} {before[k]:.1f}->{after[k]:.1f}" for k in sorted(specs, key=lambda k: -before[k])))
        auto_mix.params["space"] = {"cuts": report,
                                    "covered_before": {plans[k].name: round(before[k], 2) for k in specs},
                                    "covered_after": {plans[k].name: round(after[k], 2) for k in specs}}
    n = max(x.shape[1] for _, x, _ in processed.values())
    bus = np.zeros((2, n))
    send = np.zeros((2, n))
    ys: dict[str, tuple] = {}
    for name, (p, x, gr) in processed.items():
        lt, offset = level_target(p)
        fader = fader_for(p, x, ref)
        pan = pan_of[name]
        gl, gr_ = pan_gains(float(pan))
        mono = x.mean(axis=0)  # these stems are mono in both channels
        if found and name in found.get("stereo", []):
            # A stereo source (keys on two inputs): left stays left, right stays right.
            bl, br = (1.0, 1.0 - pan) if pan > 0 else (1.0 + pan, 1.0)
            y = np.vstack([x[0] * bl, x[1] * br]) * 10 ** (fader / 20)
        elif found and p.role in mr.VOCAL_ROLES + ("speech",) and offset is not None:
            # Ridden: kept at its place (lead, or 6 under it) while singing.
            ridden, fader = mr.ride(np.vstack([mono, mono]), rate, ref + offset, fader)
            # Loud moments held to the owner's limits (BGVs +1.5 dB, the lead +3).
            from mixprofile import VOCAL_MAX_OVER_DB
            cap = {**VOCAL_MAX_OVER_DB, **rules.get("vocal_max_over_db", {})}.get(p.role)
            if cap is not None:
                ridden, over = mr.cap_loud(ridden, rate, cap)
                lines.append(f"  {name}: loud moments held to +{cap:.1f} dB over its level (now +{over:.1f})")
            y = np.vstack([ridden[0] * gl, ridden[1] * gr_])
        else:
            y = np.vstack([mono * gl, mono * gr_]) * 10 ** (fader / 20)
        sdb = mix.get("reverb_db", {}).get(p.role)
        if lt:
            sdb = lt["reverb_db"] if lt["reverb_db"] is not None and lt["reverb_db"] > -60 else None
        ys[name] = (p, y, sdb, fader, pan, gr)
    # The backing vocals as one group (the BGV guide): EQ, compressor,
    # de-esser, and out of the lead's way while it sings.
    if found:
        from mixprofile import BGV_GROUP
        bg_cfg = {**BGV_GROUP, **rules.get("bgv_group", {})}
        bgv_names = [nm for nm in ys if ys[nm][0].role in ("bgv", "choir")]
        if bgv_names and rules.get("bgv_group", True) is not False:
            lead_names_now = [nm for nm in ys if ys[nm][0].role == "lead-vocal"]
            lines.extend(bgv_group_process(ys, bgv_names, lead_names_now, rate, n, bg_cfg))
    # Tone first: the vocal bus and the music bus each kept between their two
    # lines; the levels are set after this, on the final sound.
    if found and rules.get("learned", {}).get("bus_shapes"):
        # The vocal bus and the music bus each kept between their two lines.
        from engine import Spectrum, fit_to_target
        for bus_name, roles_in in (("vocals", mr.VOCAL_ROLES + ("speech",)), ("music", mr.MUSIC_ROLES)):
            shape = rules["learned"]["bus_shapes"].get(bus_name)
            members = [nm for nm in ys if ys[nm][0].role in roles_in]
            if not shape or not members:
                continue
            bb = np.zeros((2, n))
            for nm in members:
                bb[:, : ys[nm][1].shape[1]] += ys[nm][1]
            spec = Spectrum(CENTRES, [b["db"] for b in analyse(bb, rate)["long"]])
            moves, err = fit_to_target(spec, shape, limit_db=3.0, why=f"{bus_name} bus corridor",
                                       corridor=rules.get("corridor") or {})
            if moves:
                bp = Plan("out", 0, bus_name, "")
                bp.moves = [m for m in moves if not m.shape.startswith("low-cut")]
                for nm in members:
                    p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
                    ys[nm] = (p_, run_eq(y_, bp, rate), sdb_, f_, pan_, gr__)
                lines.append(f"  {bus_name} bus corridor: " + ", ".join(f"{m.shape} {m.hz} Hz {m.gain:+.1f}" for m in bp.moves))
            else:
                lines.append(f"  {bus_name} bus: inside its corridor")
    if found:
        # Kick first, then the bass: the bass ducks on each kick (or cajon) hit.
        keys = [ys[nm][1] for nm in ys if ys[nm][0].role in ("kick", "cajon")]
        if keys:
            key = np.sum([k[:, :n] if k.shape[1] >= n else np.pad(k, ((0, 0), (0, n - k.shape[1]))) for k in keys], axis=0)
            for nm in list(ys):
                p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
                if p_.role == "bass-guitar":
                    ys[nm] = (p_, mr.duck(y_, key, rate), sdb_, f_, pan_, gr__)
                    lines.append(f"  {nm}: ducks 4 dB on each kick hit (2 ms in, 120 ms back)")
        # The buses (like DCAs), measured and set in order: the BGV bus against
        # the lead; the instrument buses against the drums (drums and bass
        # 2.5 over each other bus, the others level with each other); then the
        # whole instrument bus against the vocal bus.
        from mixprofile import BUSES, LEVELS, VOCAL_BUSES, INSTRUMENT_BUSES, bus_of
        lv_rules = {**LEVELS, **rules.get("levels", {})}
        user_limits = rules.get("user", {}).get("limits", {})

        def members(bus_names):
            return [nm for nm in ys if bus_of(ys[nm][0].role) in bus_names]

        # Every comparison on each part's own range (mixprofile.PERCEIVED_BANDS):
        # each track measured once in its bands, then followed through the moves.
        from mixprofile import PERCEIVED_BANDS
        pbands = {**PERCEIVED_BANDS, **{k: [tuple(b) for b in v] for k, v in rules.get("perceived_bands", {}).items()}}
        own = {nm: (perceived_level(ys[nm][1], rate, pbands.get(ys[nm][0].role, [(100.0, 10000.0)]))
                    + calibration(ys[nm][0], pbands), ys[nm][3]) for nm in ys}

        def measure(names, vocal=False):
            # Power sum of each track's level in its own bands, at its current fader.
            e = sum(10 ** ((own[nm][0] + ys[nm][3] - own[nm][1]) / 10) for nm in names if own[nm][0] > FLOOR)
            return 10 * math.log10(e) if e > 0 else FLOOR

        lead_names = members(("lead",))
        ref_lead = measure(lead_names) if lead_names else measure([nm for nm in ys if ys[nm][0].role in mr.VOCAL_ROLES])
        lines.append("  levels compared on each part's own range: " + ", ".join(
            f"{nm} {'+'.join(f'{lo:g}-{hi:g}' for lo, hi in pbands.get(ys[nm][0].role, [(100.0, 10000.0)]))} Hz" for nm in ys))

        def move(names, adj):
            for nm in names:
                p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
                ys[nm] = (p_, y_ * 10 ** (adj / 20), sdb_, f_ + adj, pan_, gr__)

        tol = rules.get("bus_tolerance_db", 0.5)
        bgv = members(("bgv",))
        if bgv:
            want = mr.user_cap(lv_rules["bgv_vs_lead"], "bgv", "bgv", user_limits)
            got = measure(bgv) - ref_lead
            if abs(got - want) > tol:
                move(bgv, want - got)
            lines.append(f"  BGV bus vs the lead: {got:+.1f} -> {want:+.1f} LU")
        inst = {b: members((b,)) for b in INSTRUMENT_BUSES if members((b,))}
        if inst:
            got = {b: measure(v, False) for b, v in inst.items()}
            hi = [b for b in inst if b in ("drums", "bass")]
            top = max(got[b] for b in hi) if hi else max(got.values())
            for b, names in inst.items():
                want = top if (b in hi or not hi) else top - lv_rules["drums_bass_over_others"]
                if abs(got[b] - want) > tol:
                    move(names, want - got[b])
            # Fixed steps between buses (mixprofile.BUS_OFFSETS): the guitars
            # 17 dB under the keyboard in their own bands.
            from mixprofile import BUS_OFFSETS
            for b, off in {**BUS_OFFSETS, **rules.get("bus_offsets", {})}.items():
                if b in inst and off["vs"] in inst:
                    have = measure(inst[b]) - measure(inst[off["vs"]])
                    move(inst[b], off["db"] - have)
                    lines.append(f"  {b} vs {off['vs']} (own bands, heard): {have:+.1f} -> {off['db']:+.1f} dB")
            vocal_bus = measure(members(VOCAL_BUSES))
            all_inst = [nm for v in inst.values() for nm in v]
            want_total = vocal_bus - lv_rules["vocals_over_instruments"]
            got_total = measure(all_inst)
            want_total = ref_lead + mr.user_cap(want_total - ref_lead, "instruments", "music", user_limits)
            if abs(got_total - want_total) > tol:
                move(all_inst, want_total - got_total)
            lines.append(f"  instrument bus: set {lv_rules['vocals_over_instruments']:.1f} under the vocal bus; "
                         f"drums and bass {lv_rules['drums_bass_over_others']:.1f} over each other bus")
        # The low end (mixprofile.LOW_END): the kick, cajon and bass always
        # give the mix a good 50-100 Hz. Short of it: a boost at 70 Hz on them,
        # then more level, each within its limit.
        from mixprofile import LOW_END
        le = {**LOW_END, **rules.get("low_end", {})}
        carriers = [nm for nm in ys if ys[nm][0].role in le["carriers"]]
        if carriers:
            def low_end_db():
                mixd = np.zeros((2, n))
                for nm in ys:
                    mixd[:, : ys[nm][1].shape[1]] += ys[nm][1]
                db = np.array([b["db"] for b in analyse(mixd, rate)["long"]])
                c = np.array(CENTRES)
                pw = 10 ** (db / 10)
                lo_b = pw[(c >= le["band"][0]) & (c <= le["band"][1])].mean()
                mid_b = pw[(c >= 100) & (c <= 10000)].mean()
                return 10 * math.log10(lo_b / mid_b)
            start = got_le = low_end_db()
            boost = level_up = 0.0
            for _ in range(4):
                short = le["target_db"] - got_le
                if short <= 0.5:
                    break
                step_b = min(short, le["max_boost_db"] - boost)
                if step_b > 0.05:
                    bp = Plan("out", 0, "low end", "")
                    bp.moves = [Move("bell", le["boost_hz"], round(step_b, 2), le["boost_q"])]
                    for nm in carriers:
                        p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
                        ys[nm] = (p_, run_eq(y_, bp, rate), sdb_, f_, pan_, gr__)
                    boost += step_b
                else:
                    step_l = min(short / 2, le["max_level_db"] - level_up)
                    if step_l <= 0.05:
                        break
                    move(carriers, step_l)
                    level_up += step_l
                got_le = low_end_db()
            lines.append(f"  low end 50-100 Hz vs 100 Hz-10 kHz: {start:+.1f} -> {got_le:+.1f} dB (target {le['target_db']:+.1f}; "
                         f"{', '.join(carriers)}: +{boost:.1f} dB at {le['boost_hz']:g} Hz, +{level_up:.1f} dB level)")
            if got_le < le["target_db"] - 1.0:
                lines.append(f"  low end short by {le['target_db'] - got_le:.1f} dB: the recording lacks it (no more level, "
                             f"so the band stays under the voices)")
            # The band again, after the low end changed the kick and bass: their
            # heard levels measured anew (the boost moved no fader), the other
            # buses set against them, then the band against the voices.
            if (boost > 0 or level_up > 0) and inst:
                for nm in carriers:
                    own[nm] = (perceived_level(ys[nm][1], rate, pbands.get(ys[nm][0].role, [(100.0, 10000.0)]))
                               + calibration(ys[nm][0], pbands), ys[nm][3])
                got = {b: measure(v) for b, v in inst.items()}
                hi = [b for b in inst if b in ("drums", "bass")]
                if hi:
                    top = max(got[b] for b in hi)
                    for b, names in inst.items():
                        if b not in hi and abs(got[b] - (top - lv_rules["drums_bass_over_others"])) > tol:
                            move(names, top - lv_rules["drums_bass_over_others"] - got[b])
                all_inst = [nm for v in inst.values() for nm in v]
                want_total = measure(members(VOCAL_BUSES)) - lv_rules["vocals_over_instruments"]
                got_total = measure(all_inst)
                if abs(got_total - want_total) > tol:
                    move(all_inst, want_total - got_total)
        # The lead a little over everything, once the buses are set (owner).
        lift = lv_rules.get("lead_lift_db", 0.0)
        if lift and lead_names:
            move(lead_names, lift)
            lines.append(f"  the lead {lift:+.1f} dB over everything (owner)")
            auto_mix.params["low_end"] = {"before_db": round(start, 2), "after_db": round(got_le, 2),
                                          "boost_db": round(boost, 2), "level_db": round(level_up, 2)}
    if found:
        vocal_names = [nm for nm in ys if ys[nm][0].role in mr.VOCAL_ROLES + ("speech",)]
        if len(vocal_names) > 1:
            masks = {nm: mr.singing(ys[nm][1], rate)["mask"] for nm in vocal_names}
            alone = mr.solo_voice(masks)
            for nm in vocal_names:
                p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
                if p_.role == "lead-vocal" or not alone[nm].any():
                    continue
                level = ref + mr.user_cap(0.0, nm, "bgv" if p_.role in ("bgv", "choir") else nm, user_limits)
                y2, secs = mr.promote(y_, rate, alone[nm], level)
                if secs > 0:
                    ys[nm] = (p_, y2, sdb_, f_, pan_, gr__)
                    lines.append(f"  {nm}: the only voice for {secs:.0f} s (a speaker or a solo): brought up to the lead's level then")
        for nm in list(ys):
            p_, y_, sdb_, f_, pan_, gr__ = ys[nm]
            cap = user_limits.get(nm, {}).get("max_lu")
            if cap is not None:
                lv = loudness_of(p_, y_) - ref
                if lv > cap:
                    ys[nm] = (p_, y_ * 10 ** ((cap - lv) / 20), sdb_, f_ + cap - lv, pan_, gr__)
                    lines.append(f"  {nm}: your limit {cap:+.1f} LU holds (was {lv:+.1f})")
    if found:
        # The comparisons, measured on the final signals: the BGV bus vs the
        # lead, the vocal bus vs the instrument bus, each instrument bus vs the
        # drums, and the tracks inside each bus.
        from mixprofile import BUSES, VOCAL_BUSES, INSTRUMENT_BUSES, PERCEIVED_BANDS, bus_of
        pb = {**PERCEIVED_BANDS, **{k: [tuple(b) for b in v] for k, v in rules.get("perceived_bands", {}).items()}}
        final = {nm: perceived_level(ys[nm][1], rate, pb.get(ys[nm][0].role, [(100.0, 10000.0)]))
                 + calibration(ys[nm][0], pb) for nm in ys}

        def level(names, vocal=False):
            # Measured again on the final signals, each track in its own range.
            e = sum(10 ** (final[nm] / 10) for nm in names if final[nm] > FLOOR)
            return 10 * math.log10(e) if e > 0 else FLOOR
        groups = {b: [nm for nm in ys if bus_of(ys[nm][0].role) == b] for b in BUSES}
        groups = {b: v for b, v in groups.items() if v}
        meas_bus = {b: level(v, b in VOCAL_BUSES) for b, v in groups.items()}
        vocals = level([nm for b in VOCAL_BUSES for nm in groups.get(b, [])], True)
        insts = [nm for b in INSTRUMENT_BUSES for nm in groups.get(b, [])]
        report = []
        if "bgv" in meas_bus and "lead" in meas_bus:
            report.append(f"BGV bus vs lead {meas_bus['bgv'] - meas_bus['lead']:+.1f}")
        if insts:
            report.append(f"vocal bus vs instrument bus {vocals - level(insts, False):+.1f}")
            if "drums" in meas_bus:
                for b in INSTRUMENT_BUSES:
                    if b in meas_bus and b != "drums":
                        report.append(f"{b} bus vs drums {meas_bus[b] - meas_bus['drums']:+.1f}")
        lines.append("  buses, LU: " + ", ".join(report))
        auto_mix.params["buses"] = {b: round(v - ref, 2) for b, v in meas_bus.items()}
        for b, v in groups.items():
            if len(v) > 1:
                lines.append(f"  inside the {b} bus: " + ", ".join(
                    f"{nm} {level([nm], b in VOCAL_BUSES) - meas_bus[b]:+.1f}" for nm in v))
    from mixprofile import LEAD_DELAY
    lead_delay = {**LEAD_DELAY, **rules.get("lead_delay", {})} if rules.get("lead_delay", True) is not False else None
    from mixprofile import VOCAL_REVERB, vocal_bus_of
    vsend = {b: np.zeros((2, n)) for b in VOCAL_REVERB}
    for name, (p, y, sdb, fader, pan, gr) in ys.items():
        vb = vocal_bus_of(p.role)
        if vb is not None:
            sdb = VOCAL_REVERB[vb]["send_db"]  # the shared room (lead) or hall (BGVs)
            vsend[vb][:, : y.shape[1]] += y * 10 ** (sdb / 20)
        elif learned_for(p).get("insert_reverb"):
            sdb = None  # it has its own reverb (the owner's way), not the send
        bus[:, : y.shape[1]] += y
        if sdb is not None and vb is None:
            send[:, : y.shape[1]] += y * 10 ** (sdb / 20)
        if lead_delay and p.role == "lead-vocal":
            bus[:, : y.shape[1]] += faint_delay(y, rate, lead_delay)
            lines.append(f"  {name}: a faint delay ({lead_delay['time_ms']:.0f} ms, {lead_delay['send_db']:.0f} dB)")
        auto_mix.params["tracks"][name].update({"fader": round(fader, 1), "pan": float(pan), "reverb_db": sdb})
        lines.append(f"  {name:<18} {p.role or '-':<16} fader {fader:+5.1f} dB  pan {pan:+.2f}  "
                     f"comp {gr:4.1f} dB" + (f"  reverb {sdb} dB" if sdb is not None else ""))
    # The reverb return, with its own rules (high-pass, low-pass, low-mid cut).
    from scipy.signal import oaconvolve
    rv = mix.get("reverb", {})
    ir = reverb_ir(rate, rv.get("decay_s", 1.8), rv.get("predelay_ms", 25))
    wet = np.vstack([oaconvolve(send[c], ir[c])[:n] for c in range(2)])
    ret = next((p for p in plans if p.kind == "return" and p.role == "fx-return"), None)
    if ret is not None:
        wet = run_eq(wet, ret, rate)
    master = bus + wet
    for b, v in VOCAL_REVERB.items():
        if not np.any(vsend[b]):
            continue
        vir = reverb_ir(rate, v["decay"], v["predelay"])
        vwet = np.vstack([oaconvolve(vsend[b][c], vir[c])[:n] for c in range(2)])
        vp = Plan("out", 0, v["name"], "")
        vp.moves = [Move("low-cut-12", v["lo_cut"], 0.0, 0.71), Move("high-cut-12", v["hi_cut"], 0.0, 0.71)]
        master = master + run_eq(vwet, vp, rate)
        lines.append(f"  return {v['name']}: {v['type'].lower()} reverb, decay {v['decay']} s, sends {v['send_db']:.0f} dB")
    # Master tonal balance: the analyser on the finished mix, a master EQ
    # pulling it toward the target curve (the reference's, with --target-from).
    if "target_curve" in mix.get("master", {}):
        from engine import Spectrum, plan_master
        an = analyse(master, rate)
        moves, err = plan_master(Spectrum(CENTRES, [b["db"] for b in an["long"]]), mix["master"])
        mp = Plan("out", 0, "Master", "")
        mp.moves = moves
        master = run_eq(master, mp, rate)
        auto_mix.params["master"] = [m.__dict__.copy() for m in moves]
        if ret is not None:
            auto_mix.params["reverb_return"] = [m.__dict__.copy() for m in ret.moves]
        lines.append("  Master EQ (tonal balance): " + ", ".join(
            f"{m.shape} {m.hz} Hz {m.gain:+.1f} dB" for m in moves) + f"  (left from the target: {err:.1f} dB rms)")
    # Master: up to the target loudness, the limiter catching the peaks.
    ceiling = mix.get("master", {}).get("ceiling_db", -1.0)
    g = 10 ** ((target - gated_loudness(master, rate)) / 20)
    out = limit(master * g, rate, ceiling)
    g2 = 10 ** ((target - gated_loudness(out, rate)) / 20)
    out = limit(master * g * g2, rate, ceiling)
    auto_mix.params["master_gain_db"] = round(20 * math.log10(g * g2), 2)
    return out, lines


def target_from(path: Path) -> list[list[float]]:
    """A reference mix's tonal balance as a target curve: its long spectrum,
    smoothed over 1/3 octave each side, in dB against 1 kHz, every 1/3 octave
    from 40 Hz to 16 kHz."""
    x, r = read_wav(path)
    a = analyse(x, r)
    db = [b["db"] for b in a["long"]]
    sm = [sum(db[max(0, i - 2):i + 3]) / len(db[max(0, i - 2):i + 3]) for i in range(len(db))]
    def at(hz):
        i = min(range(len(CENTRES)), key=lambda k: abs(math.log(CENTRES[k] / hz)))
        return sm[i]
    ref = at(1000)
    pts = [40 * 2 ** (k / 3) for k in range(0, 28) if 40 * 2 ** (k / 3) <= 16500]
    return [[round(f), round(at(f) - ref, 1)] for f in pts]


# ---------------------------------------------------------------- report

def track_name(path: Path) -> str:
    m = re.search(r"\d\d-\d\d-\d\d_(.+)$", path.stem)
    return (m.group(1) if m else path.stem).strip()


def band_db(an: dict, hz: float) -> float:
    i = min(range(len(CENTRES)), key=lambda k: abs(math.log(CENTRES[k] / hz)))
    return an["long"][i]["db"]


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(description="Auto EQ on audio files, without OBS.")
    p.add_argument("folder")
    p.add_argument("--roles", required=True, help="roles.json: track name -> role")
    p.add_argument("--rules", default=str(HERE / "rules.json"))
    p.add_argument("--only", metavar="TEXT", help="only the WAVs whose names contain TEXT (one song of several)")
    p.add_argument("--render", metavar="FOLDER", help="write the mix before and after Auto EQ there")
    p.add_argument("--json", metavar="FILE", help="write the measurements and plans as JSON")
    p.add_argument("--targets", metavar="JSON",
                   help="targets learned from a mix made by ear (learn.py): each track matched to how it sounded there")
    p.add_argument("--target-from", metavar="WAV",
                   help="a finished mix you like: its tonal balance becomes the master's target curve")
    p.add_argument("--style", default="church-acoustic",
                   choices=("church-acoustic", "church-rock", "modern-worship", "rock", "gospel-acoustic", "pop", "indie"),
                   help="the mix style: its levels, compression, reverbs, saturation, air and EQ direction "
                        "(styles.py; church-acoustic = the owner's own rules)")
    p.add_argument("--foundation", action="store_true",
                   help="the owner's rule foundation: loudest singer leads, the level hierarchy, corridors, "
                        "kick-bass ducking, pans by instrument count (mixrules.py)")
    p.add_argument("--auto-mix", action="store_true",
                   help="with --render, also the whole automated mix (rules.json 'mix': faders, "
                        "compressor, reverb, pan, a Master limiter; faked in numpy)")
    args = p.parse_args(argv)
    import styles
    styles.apply(args.style)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")

    roles_in = json.loads(Path(args.roles).read_text(encoding="utf-8"))
    rules = json.loads(Path(args.rules).read_text(encoding="utf-8"))
    if args.target_from:
        curve = target_from(Path(args.target_from))
        rules.setdefault("mix", {}).setdefault("master", {})["target_curve"] = curve
        print(f"  target curve from {Path(args.target_from).name}: " +
              "  ".join(f"{f}:{v:+.1f}" for f, v in curve))
    files = sorted(f for f in Path(args.folder).glob("*.wav") if not args.only or args.only in f.name)
    if not files:
        print("No .wav files there.", file=sys.stderr)
        return 2

    # The reverb the auto mix sends to, as a return with its own rules.
    desk = {"tracks": [], "returns": [{"id": "r0", "name": "Reverb", "role": "fx-return", "devices": []}]}
    analysis = {"bands": [{"hz": c} for c in CENTRES], "tracks": []}
    audio, voices = {}, {}
    rate = None
    for i, f in enumerate(files):
        name = track_name(f)
        spec = roles_in.get(name, "")
        role = spec.get("role", "") if isinstance(spec, dict) else spec
        if isinstance(spec, dict) and spec.get("voice"):
            voices[name] = spec["voice"]
        x, r = read_wav(f)
        if rate is None:
            rate = r
        elif r != rate:
            print(f"{name}: {r} Hz, the others are {rate} Hz; left out", file=sys.stderr)
            continue
        audio[name] = x
        an = analyse(x, r)
        tid = f"t{i}"
        desk["tracks"].append({"id": tid, "name": name, "role": role, "devices": [],
                               **({"sound": spec["sound"]} if isinstance(spec, dict) and spec.get("sound") else {})})
        analysis["tracks"].append({"id": tid, "name": name, "role": role, "active": True, **an})
        print(f"  measured {name:<20} {role or '(no role)':<16} {an['loudness_lufs']:6.1f} LUFS  "
              f"playing {100 * an['active_share']:3.0f}% of the time", flush=True)

    learned = json.loads(Path(args.targets).read_text(encoding="utf-8")) if args.targets else None
    if learned:
        rules["learned"] = learned
        # The master aims at the learned mix's overall shape, free to cut and boost.
        m = rules.setdefault("mix", {}).setdefault("master", {})
        m["target_curve"] = [[hz, db] for hz, db in zip(learned["bands"], learned["master_shape"]) if 30 <= hz <= 18000]
        m["bands"] = [["low-shelf", 80, 0.71, -6, 6], ["bell", 200, 0.9, -6, 6], ["bell", 450, 0.9, -6, 6],
                      ["bell", 1000, 0.9, -6, 6], ["bell", 3000, 0.8, -6, 6], ["bell", 5500, 1.0, -6, 6],
                      ["high-shelf", 10000, 0.71, -6, 6]]
    if learned:
        # The learned mix's low end came from instruments this song may not
        # have (a bass guitar, a kick drum): then the master only polishes it.
        here = {t["role"] for t in desk["tracks"]}
        # Another song than the one the targets were learned on (none of its
        # tracks here): keep this song's own character, the master only polishes.
        names = {t["name"] for t in desk["tracks"]}
        learned_from = {n for t in learned["targets"].values() for n in t.get("from", [])}
        if learned_from and not learned_from <= names:
            for band in rules["mix"]["master"]["bands"]:
                band[3], band[4] = max(band[3], -3.0), min(band[4], 3.0)
                if band[1] <= 200:
                    band[3] = max(band[3], -1.0)  # and keeps its own low end (its punch)
            print("  another song than the learned one: the master moves at most 3 dB (this song keeps its character)")
        # A cajon is this song's kick (the owner: all percussion is drums).
        missing = [r for r in ("bass-guitar", "kick") if r in learned["targets"] and r not in here
                   and not (r == "kick" and "cajon" in here)]
        if missing:
            for band in rules["mix"]["master"]["bands"]:
                if band[1] <= 200:
                    band[4] = min(band[4], 1.5)
            print(f"  this song has no {', '.join(missing)}: the master adds at most 1.5 dB of low end")
    if args.foundation:
        import mixrules as mr
        vocal = [t for t in desk["tracks"] if t["role"] in mr.VOCAL_ROLES]
        stats = {t["name"]: mr.singing(audio[t["name"]], rate) for t in vocal}
        leads = mr.detect_leads(stats) if stats else []
        # The owner's word wins: a singer marked "lead": true in roles.json leads.
        forced = [n for n, spec in roles_in.items() if isinstance(spec, dict) and spec.get("lead")]
        if forced:
            print(f"  loudest by the audio: {', '.join(leads)}; lead set in roles.json: {', '.join(forced)} (wins)")
            leads = [n for n in forced if n in stats]
        for t in vocal:
            t["role"] = "lead-vocal" if t["name"] in leads else "bgv"
        for t in analysis["tracks"]:
            t["role"] = next(d["role"] for d in desk["tracks"] if d["id"] == t["id"])
        print("  who sings loudest (while singing): " + ", ".join(
            f"{n} {s['lufs']:.1f} LUFS ({100 * s['share']:.0f}% singing)" for n, s in
            sorted(stats.items(), key=lambda kv: -kv[1]["lufs"])))
        print(f"  lead: {', '.join(leads) if leads else 'none'}" + ("  (two leads, both centred)" if len(leads) > 1 else ""))
        stereo = []
        for t in desk["tracks"]:
            x = audio[t["name"]]
            seg = x[:, : min(x.shape[1], rate * 60)]
            if np.std(seg[0]) > 1e-5 and np.std(seg[1]) > 1e-5 and np.corrcoef(seg[0], seg[1])[0, 1] < 0.98:
                stereo.append(t["name"])
        if stereo:
            print(f"  stereo sources (kept left/right): {', '.join(stereo)}")
        rules["_foundation"] = {"leads": leads, "stereo": stereo}
        # Your limits (co-pilot): "max_lu" on a track, or "_limits": {"bgv": -5} for a group.
        limits = {g: {"max_lu": v} for g, v in roles_in.get("_limits", {}).items()}
        for n, spec in roles_in.items():
            if isinstance(spec, dict) and spec.get("max_lu") is not None:
                limits[n] = {"max_lu": spec["max_lu"]}
        rules.setdefault("user", {})["limits"] = limits
        if limits:
            print("  your limits (Auto never goes louder): " + ", ".join(f"{k} {v['max_lu']:+.1f} LU" for k, v in limits.items()))
        rules["corridor"] = rules.get("corridor") or {}
        rules.setdefault("mix", {}).setdefault("master", {})["corridor"] = True
    plans = make_plans(desk, analysis, rules, voices, targets=(learned or {}).get("targets"))
    import styles
    styles.add_eq(plans)
    measured = {t["name"]: t for t in analysis["tracks"]}
    out = []
    print()
    for plan in plans:
        if plan.kind != "track":
            continue
        before = measured[plan.name]
        print(f"{plan.name}  [{plan.role or 'no role'}]")
        if plan.skipped:
            print(f"    -- {plan.skipped}\n")
            continue
        after = analyse(run_eq(audio[plan.name], plan, rate), rate)
        for m in plan.moves:
            if m.shape.startswith("low-cut") or m.shape.startswith("high-cut"):
                at = m.hz / 2 if m.shape.startswith("low-cut") else m.hz * 1.5
                print(f"    {m.shape:<11} {m.hz:>6.0f} Hz                  "
                      f"{band_db(before, at):6.1f} -> {band_db(after, at):6.1f} dB at {at:.0f} Hz   {m.why}")
            else:
                print(f"    {m.shape:<11} {m.hz:>6.0f} Hz {m.gain:+5.1f} dB Q {m.q:4.2f}  "
                      f"{band_db(before, m.hz):6.1f} -> {band_db(after, m.hz):6.1f} dB   {m.why}")
        if plan.output_db:
            print(f"    output {plan.output_db:+.1f} dB")
        for n in plan.notes:
            print(f"    - {n}")
        print(f"    loudness {before['loudness_lufs']:.1f} -> {after['loudness_lufs']:.1f} LUFS\n")
        out.append({"name": plan.name, "role": plan.role, "notes": plan.notes, "output_db": plan.output_db,
                    "bands": [m.__dict__ for m in plan.moves],
                    "before": before["long"], "after": after["long"],
                    "loudness_before": before["loudness_lufs"], "loudness_after": after["loudness_lufs"]})

    if args.json:
        Path(args.json).write_text(json.dumps({"bands": CENTRES, "tracks": out}, indent=1), encoding="utf-8")
        print(f"Wrote {args.json}")

    if args.render:
        # Every fader at 0 dB, as the desk starts. Both mixes at the same
        # loudness (louder always sounds better), the louder peak at -1 dBFS
        # at most, so they compare fairly.
        n = max(x.shape[1] for x in audio.values())
        dry, wet = np.zeros((2, n)), np.zeros((2, n))
        by_name = {p.name: p for p in plans}
        for name, x in audio.items():
            dry[:, :x.shape[1]] += x
            p = by_name[name]
            wet[:, :x.shape[1]] += x if p.skipped else run_eq(x, p, rate)
        target = -18.0
        g_dry = 10 ** ((target - analyse(dry, rate)["loudness_lufs"]) / 20)
        g_wet = 10 ** ((target - analyse(wet, rate)["loudness_lufs"]) / 20)
        peak = max(np.abs(dry).max() * g_dry, np.abs(wet).max() * g_wet)
        safe = min(1.0, 0.89 / peak)
        folder = Path(args.render)
        folder.mkdir(parents=True, exist_ok=True)
        write_wav(folder / "mix-before.wav", dry * g_dry * safe, rate)
        write_wav(folder / "mix-after-auto-eq.wav", wet * g_wet * safe, rate)
        level = target + 20 * math.log10(safe)
        print(f"Wrote mix-before.wav and mix-after-auto-eq.wav to {folder} (both {level:.1f} LUFS)")
        if args.auto_mix:
            print("Auto mix:")
            out, lines = auto_mix(audio, plans, rules, rate, level, measured)
            print("\n".join(lines))
            write_wav(folder / "mix-auto-mix.wav", out, rate)
            st = rules.get("mix", {}).get("master", {}).get("stream", {"lufs": -14.0, "ceiling_db": -3.0})
            stream = out
            for _ in range(3):
                stream = limit(stream * 10 ** ((st["lufs"] - gated_loudness(stream, rate)) / 20), rate, st["ceiling_db"])
            write_wav(folder / "mix-stream.wav", stream, rate)
            print(f"Wrote mix-stream.wav (for the live stream: {gated_loudness(stream, rate):.1f} LUFS, "
                  f"peaks at {20 * math.log10(np.abs(stream).max()):.1f} dBFS, ceiling {st['ceiling_db']:.0f})")
            (folder / "auto-mix-settings.json").write_text(json.dumps(auto_mix.params, indent=1), encoding="utf-8")
            print(f"Wrote mix-auto-mix.wav ({gated_loudness(out, rate):.1f} LUFS, "
                  f"peak {20 * math.log10(np.abs(out).max()):.1f} dBFS)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
