/*
Studio Mixer: regression checks for the code-review findings of 2026-11-25:
Tape-mode Freeze with several taps stays bounded; the Drum reverb keeps its
tail with a long Predelay; the Gate with lookahead holds until the delayed
note ends; a long, modulated delay never reads past its buffer.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/delay.hpp"
#include "../../src/dsp/gate.hpp"
#include "../../src/dsp/reverb.hpp"
#include "../../src/dsp/tape.hpp"

#include <algorithm>
#include <cmath>

using namespace studiomixer::dsp;
using dsptest::check;
using dsptest::kRate;

namespace {

double peakOf(const std::vector<float> &x, size_t a, size_t b)
{
	double p = 0;
	for (size_t i = a; i < b; ++i) {
		if (!std::isfinite(x[i]))
			return 1e30;
		p = std::max(p, static_cast<double>(std::abs(x[i])));
	}
	return p;
}

int tapeFreezeBounded()
{
	Delay d;
	d.prepare(kRate);
	dsptest::set(d, "mode", 1);
	dsptest::set(d, "taps", 4);
	dsptest::set(d, "time_l", 200);
	dsptest::set(d, "feedback", 80);
	dsptest::set(d, "dry_wet", 100);
	const size_t n = static_cast<size_t>(8 * kRate);
	auto l = dsptest::sine(440, 0.3, n), r = l;
	/* Play 1 s, then freeze for 7 s. */
	size_t i = 0;
	for (; i < static_cast<size_t>(kRate); i += 480)
		d.process(&l[i], &r[i], 480);
	dsptest::set(d, "freeze", 1);
	for (; i < n; i += 480)
		d.process(&l[i], &r[i], 480);
	const double p = peakOf(l, static_cast<size_t>(6 * kRate), n);
	return check(p < 4.0, "delay Tape freeze with 4 taps stays bounded (peak, last 2 s)", p);
}

int drumTailWithPredelay()
{
	Reverb v;
	v.prepare(kRate);
	dsptest::set(v, "type", 5); /* Drum */
	dsptest::set(v, "predelay", 150);
	dsptest::set(v, "dry_wet", 100);
	const size_t n = static_cast<size_t>(kRate);
	std::vector<float> l(n, 0.0f), r(n, 0.0f);
	for (size_t i = 0; i < static_cast<size_t>(0.03 * kRate); ++i) /* a 30 ms hit */
		l[i] = r[i] = static_cast<float>(0.5 * std::sin(2 * kPi * 200 * i / kRate));
	dsptest::run(v, l, r);
	const double tail = dsptest::rmsDb(l, static_cast<size_t>(0.16 * kRate), static_cast<size_t>(0.22 * kRate));
	return check(tail > -50.0, "reverb Drum with 150 ms predelay still has a tail (dB rms 160-220 ms)", tail);
}

int gateLookaheadHolds()
{
	Gate g;
	g.prepare(kRate);
	dsptest::set(g, "threshold", -30);
	dsptest::set(g, "hold", 0);
	dsptest::set(g, "release", 5);
	dsptest::set(g, "floor", -80);
	dsptest::set(g, "lookahead", 5);
	const size_t n = static_cast<size_t>(0.5 * kRate), end = static_cast<size_t>(0.2 * kRate);
	auto l = dsptest::sine(1000, 0.3, n);
	for (size_t i = end; i < n; ++i)
		l[i] = 0.0f;
	auto r = l, ref = l;
	dsptest::run(g, l, r);
	const size_t lat = static_cast<size_t>(g.latency());
	/* The note's last 3 ms, in the delayed output, must not be faded. */
	double e0 = 0, e1 = 0;
	for (size_t i = end - static_cast<size_t>(0.003 * kRate); i < end; ++i) {
		e0 += static_cast<double>(ref[i]) * ref[i];
		e1 += static_cast<double>(l[i + lat]) * l[i + lat];
	}
	const double loss = 10 * std::log10(e1 / e0);
	return check(loss > -0.5, "gate lookahead 5 ms, hold 0: the note's last 3 ms kept (dB)", loss);
}

int longModulatedDelayInBounds()
{
	Delay d;
	d.prepare(96000.0);
	dsptest::set(d, "mode", 1);
	dsptest::set(d, "time_l", 5000);
	dsptest::set(d, "time_r", 5000);
	dsptest::set(d, "lfo_time", 100);
	dsptest::set(d, "wobble", 100);
	dsptest::set(d, "feedback", 0);
	dsptest::set(d, "dry_wet", 100);
	/* An impulse, then silence: a read that wrapped onto new audio would
	   echo it far too early. */
	const size_t n = static_cast<size_t>(2.5 * 96000);
	std::vector<float> l(n, 0.0f), r(n, 0.0f);
	l[0] = r[0] = 1.0f;
	for (size_t i = 0; i < n; i += 480)
		d.process(&l[i], &r[i], static_cast<int>(std::min<size_t>(480, n - i)));
	const double early = peakOf(l, 1, n);
	return check(early < 1e-3, "delay 5 s at 96 kHz, LFO + wobble 100: no early echo from a wrapped read (peak)", early);
}

/* Tape: a Speed change mid-play glides the head EQ, so the output never
   clicks: the head EQ glides instead of jumping. */
int tapeSpeedGlide()
{
	Tape t;
	t.prepare(kRate);
	dsptest::set(t, "drive", 0);
	dsptest::set(t, "bump", 200);
	const size_t n = static_cast<size_t>(kRate);
	auto l = dsptest::sine(60, 0.5, n), r = l;
	size_t i = 0;
	for (; i < n / 2; i += 480)
		t.process(&l[i], &r[i], 480);
	dsptest::set(t, "speed", 2); /* 15 -> 30 ips */
	for (; i < n; i += 480)
		t.process(&l[i], &r[i], 480);
	/* Click energy: the second difference (a strong high-pass) in the 50 ms
	   after the change. A 60 Hz tone alone gives about -89 dB; an instant
	   coefficient switch about -24 dB; the glide about -53 dB. */
	double e = 0;
	const size_t a = n / 2, b = n / 2 + static_cast<size_t>(0.05 * kRate);
	for (size_t k = a + 1; k + 1 < b; ++k) {
		const double d = static_cast<double>(l[k + 1]) - 2.0 * l[k] + l[k - 1];
		e += d * d;
	}
	const double clickDb = 10.0 * std::log10(e / static_cast<double>(b - a) + 1e-30);
	return check(clickDb < -40.0, "tape Speed 15 -> 30 ips mid-play: no click (dB, instant switch is about -24)", clickDb);
}

} // namespace

int test_review_fixes()
{
	int fails = 0;
	fails += tapeFreezeBounded();
	fails += drumTailWithPredelay();
	fails += gateLookaheadHolds();
	fails += longModulatedDelayInBounds();
	fails += tapeSpeedGlide();
	return fails;
}

DSPTEST_REGISTER(review_fixes);
