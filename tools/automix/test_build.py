"""Autopilot Build (buildmix.py) on made-up tracks: the anchor, the headroom,
making room for the lead, the audibility lift and the kept learned levels.

  python test_build.py
"""

import math
import unittest

import numpy as np

import buildmix as bm

RATE = 48000
N = RATE * 6
rng = np.random.default_rng(1)


def tone(hz: float, db: float, noise_db: float | None = None) -> np.ndarray:
    t = np.arange(N) / RATE
    x = np.sin(2 * math.pi * hz * t) * 10 ** (db / 20)
    if noise_db is not None:
        x = x + rng.standard_normal(N) * 10 ** (noise_db / 20)
    return np.vstack([x, x])


def kick() -> np.ndarray:
    x = np.zeros(N)
    t = np.arange(int(0.12 * RATE)) / RATE
    hit = np.sin(2 * math.pi * 60 * t) * np.exp(-t * 30) * 0.5
    for at in range(0, N - hit.size, RATE // 2):
        x[at:at + hit.size] += hit
    return np.vstack([x, x])


def band_noise(lo: float, hi: float, db: float) -> np.ndarray:
    from scipy.signal import butter, sosfilt
    sos = butter(4, [lo, hi], btype="band", fs=RATE, output="sos")
    x = sosfilt(sos, rng.standard_normal(N))
    x = x / np.sqrt(np.mean(x ** 2)) * 10 ** (db / 20)
    return np.vstack([x, x])


class Build(unittest.TestCase):
    def tracks(self):
        return {
            "Kick": {"x": kick(), "role": "kick"},
            "Bass": {"x": tone(60, -18), "role": "bass-guitar"},
            "Guitar": {"x": band_noise(800, 5000, -20), "role": "electric-guitar"},
            "Lead": {"x": band_noise(300, 4000, -20), "role": "lead-vocal"},
        }

    def test_kick_and_bass_to_minus_6(self):
        tr = self.tracks()
        tr = {k: v for k, v in tr.items() if k in ("Kick", "Bass")}
        b = bm.build(tr, RATE, {"Kick": -6.0, "Bass": -6.0})
        self.assertAlmostEqual(b.peak_db, -6.0, delta=0.6)  # the anchor sets the mix's level

    def test_bus_stays_under_the_ceiling(self):
        tr = self.tracks()
        b = bm.build(tr, RATE, {"Kick": -6.0, "Bass": -6.0, "Guitar": 2.0, "Lead": 0.0})
        self.assertLessEqual(b.peak_db, -3.0 + 0.05)

    def test_room_for_the_lead_and_the_kick(self):
        b = bm.build(self.tracks(), RATE, {"Kick": -6.0, "Bass": -6.0, "Guitar": -2.0, "Lead": 0.0})
        self.assertIn("Guitar", b.carves)  # it covers the lead's 1-5 kHz
        f, g, q, why = b.carves["Guitar"][0]
        self.assertTrue(1000 <= f <= 5000 and -3.0 <= g < 0, (f, g))
        self.assertIn("Bass", b.carves)  # it sits on the kick's 60 Hz
        self.assertLess(abs(b.carves["Bass"][0][0] - 60), 15)

    def test_buried_part_comes_up_unless_learned(self):
        tr = self.tracks()  # the piano comes in after the guitar, in the same range, far under it
        tr["Piano"] = {"x": band_noise(800, 5000, -20), "role": "piano"}
        place = {"Kick": -6.0, "Bass": -6.0, "Guitar": -2.0, "Piano": -14.0, "Lead": 0.0}
        rule = bm.build(tr, RATE, place)
        kept = bm.build(tr, RATE, place, learned={"Piano"})
        self.assertGreater(rule.places["Piano"], kept.places["Piano"] + 0.5)
        self.assertLessEqual(rule.places["Piano"] - kept.places["Piano"], 3.05)  # at most 3 dB

    def test_bgvs_blend_never_lifted(self):
        # Owner's rule L2 sets the BGV group's level; BGVs share the lead's bands by design (2026-11-27).
        tr = self.tracks()
        tr["BGV"] = {"x": band_noise(300, 4000, -20), "role": "bgv"}
        b = bm.build(tr, RATE, {"Kick": -6.0, "Bass": -6.0, "Guitar": -6.0, "Lead": 0.0, "BGV": -12.0})
        self.assertAlmostEqual(b.places["BGV"], -12.0, delta=0.6)

    def test_faders_set_on_the_loud_part(self):
        # Owner, 2026-11-27 (live perspective): the recording caught the lead in a quiet verse, 10 dB under
        # its chorus; the faders must not be pushed up for that, or the chorus comes in 10 dB hot.
        loud = {n: {**t, "x": np.tile(t["x"], 2)} for n, t in self.tracks().items()}  # 12 s: a level needs 8 s
        quiet = {n: dict(t) for n, t in loud.items()}
        quiet["Lead"]["x"] = quiet["Lead"]["x"] * 10 ** (-10 / 20)
        lufs = __import__("livechain").loud_loudness(bm.momentary(loud["Lead"]["x"], RATE))
        story = bm.at_loud_part(quiet, RATE, {"Lead": lufs})
        self.assertTrue(story and "Lead" in story[0])
        place = {"Kick": -6.0, "Bass": -6.0, "Guitar": -6.0, "Lead": 0.0}
        a = bm.build(loud, RATE, place, {"Guitar"})
        b = bm.build(quiet, RATE, place, {"Guitar"})
        self.assertAlmostEqual(a.fader["Lead"], b.fader["Lead"], delta=0.5)  # not +10 dB
        self.assertEqual(bm.at_loud_part(dict(loud), RATE, {"Lead": lufs}), [])  # already loud: unchanged

    def test_places_are_against_the_lead(self):
        b = bm.build(self.tracks(), RATE, {"Kick": -6.0, "Bass": -6.0, "Guitar": -8.0, "Lead": 0.0},
                     learned={"Guitar"})
        self.assertAlmostEqual(b.places["Lead"], 0.0, delta=0.05)
        self.assertAlmostEqual(b.places["Guitar"], -8.0, delta=1.0)


if __name__ == "__main__":
    unittest.main()
