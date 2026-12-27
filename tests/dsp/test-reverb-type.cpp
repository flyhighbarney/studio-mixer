/*
Studio Mixer: offline tests for the reverb's Type parameter (Custom, Room,
Hall, Plate, Chamber, Drum).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include <algorithm>

#include "check.hpp"
#include "registry.hpp"
#include "../../src/dsp/reverb.hpp"

using namespace studiomixer::dsp;
using dsptest::check;

namespace {

using dsptest::kRate;

const char *const kNames[Reverb::kTypes] = {"Custom", "Room", "Hall", "Plate", "Chamber", "Drum"};

struct Lcg {
	uint32_t s = 1;
	float next()
	{
		s = s * 1664525u + 1013904223u;
		return static_cast<float>((s >> 8) & 0xFFFF) / 32768.0f - 1.0f;
	}
};

struct Sums {
	double sum = 0, power = 0, weighted = 0;
};

Sums sums(const std::vector<float> &a, const std::vector<float> &b)
{
	Sums s;
	for (size_t i = 0; i < a.size(); ++i) {
		const double x = a[i] + 0.5 * static_cast<double>(b[i]);
		s.sum += x;
		s.power += x * x;
		s.weighted += x * std::cos(static_cast<double>(i));
	}
	return s;
}

/* The same but for rounding: another compiler or maths library moves these by about 1e-7 (fused multiply-add), a decay
   0.1 % longer by 5e-4. */
bool sameSums(const Sums &a, const Sums &b)
{
	auto close = [](double x, double y) { return std::abs(x - y) <= 1e-5 * (1.0 + std::abs(y)); };
	return close(a.sum, b.sum) && close(a.power, b.power) && close(a.weighted, b.weighted);
}

/* Custom (the default type) as it was before Type existed. The reference
   sums come from the reverb before the parameter existed. */
Sums scenario(int which)
{
	Reverb rv;
	rv.prepare(kRate);
	if (which == 0) {
		dsptest::set(rv, "dry_wet", 100);
		dsptest::set(rv, "decay", 3);
	} else {
		dsptest::set(rv, "size", 300);
		dsptest::set(rv, "decay", 6);
		dsptest::set(rv, "chorus", 50);
		dsptest::set(rv, "high_decay", 20);
		dsptest::set(rv, "quality", 0);
	}
	const size_t n = 96000;
	std::vector<float> l(n), r(n);
	Lcg g;
	for (size_t i = 0; i < n; ++i) {
		const bool on = (i % 48000) < 4000;
		l[i] = on ? 0.4f * g.next() : 0.0f;
		r[i] = on ? 0.4f * g.next() : 0.0f;
	}
	for (size_t i = 0; i < n; i += 480) {
		if (which == 1 && i == 60000)
			dsptest::set(rv, "size", 120);
		rv.process(&l[i], &r[i], 480);
	}
	return sums(l, r);
}

/* The wet-only response of a type to an impulse (mono), at default knobs unless set. */
std::vector<float> impulse(int type, double seconds, double rate = kRate)
{
	Reverb rv;
	rv.prepare(rate);
	dsptest::set(rv, "dry_wet", 100);
	dsptest::set(rv, "type", type);
	const size_t n = static_cast<size_t>(seconds * rate);
	std::vector<float> l(n, 0.0f), r(n, 0.0f);
	l[0] = r[0] = 1.0f;
	dsptest::run(rv, l, r);
	std::vector<float> m(n);
	for (size_t i = 0; i < n; ++i)
		m[i] = 0.5f * (l[i] + r[i]);
	return m;
}

/* RT60 by Schroeder backward integration (1965): the energy decay curve, a line
   fitted between `hi` and `lo` dB (T20: -5 to -25), extended to 60 dB. */
double rt60(const std::vector<float> &h, double hi, double lo)
{
	const size_t n = h.size();
	std::vector<double> edc(n);
	double acc = 0;
	for (size_t i = n; i-- > 0;) {
		acc += static_cast<double>(h[i]) * h[i];
		edc[i] = acc;
	}
	double sx = 0, sy = 0, sxx = 0, sxy = 0, count = 0;
	for (size_t i = 0; i < n; ++i) {
		const double db = 10.0 * std::log10(edc[i] / edc[0] + 1e-30);
		if (db <= hi && db >= lo) {
			const double t = static_cast<double>(i) / kRate;
			sx += t, sy += db, sxx += t * t, sxy += t * db, count += 1;
		}
	}
	if (count < 10)
		return -1.0;
	const double slope = (count * sxy - sx * sy) / (count * sxx - sx * sx);
	return -60.0 / slope;
}

/* Normalised echo density (Abel and Huang, 2006): the share of samples beyond
   one standard deviation in a window, over what Gaussian noise gives (0.3173).
   Returns ms from the first arrival until it first reaches `level`. */
double echoDensityTime(const std::vector<float> &h, double level)
{
	size_t first = 0;
	while (first < h.size() && std::abs(h[first]) < 1e-4f)
		++first;
	const size_t w = 1024;
	for (size_t at = first; at + w < h.size(); at += 48) {
		double p = 0;
		for (size_t i = at; i < at + w; ++i)
			p += static_cast<double>(h[i]) * h[i];
		const double sd = std::sqrt(p / static_cast<double>(w));
		size_t beyond = 0;
		for (size_t i = at; i < at + w; ++i)
			beyond += std::abs(h[i]) > sd ? 1 : 0;
		if (static_cast<double>(beyond) / static_cast<double>(w) / 0.3173 >= level)
			return static_cast<double>(at - first) / kRate * 1000.0;
	}
	return 1e9;
}

/* Energy (dB) between 300 and 400 ms after a 10 ms noise burst, wet only. */
double tailEnergyDb(int type)
{
	Reverb rv;
	rv.prepare(kRate);
	dsptest::set(rv, "dry_wet", 100);
	dsptest::set(rv, "type", type);
	const size_t n = static_cast<size_t>(1.0 * kRate);
	std::vector<float> l(n, 0.0f), r(n, 0.0f);
	Lcg g;
	for (size_t i = 0; i < 480; ++i)
		l[i] = r[i] = 0.4f * g.next();
	dsptest::run(rv, l, r);
	double e = 0;
	for (size_t i = static_cast<size_t>(0.3 * kRate); i < static_cast<size_t>(0.4 * kRate); ++i)
		e += static_cast<double>(l[i]) * l[i] + static_cast<double>(r[i]) * r[i];
	return 10.0 * std::log10(e + 1e-30);
}

} // namespace

int test_reverb_type()
{
	int fails = 0;
	Reverb probe;
	probe.prepare(kRate);

	/* The parameter: last, an enum, Custom by default. */
	{
		const auto &p = probe.params();
		fails += check(p.back().id == "type" && p.size() - 1 == Reverb::Type && p.size() == Reverb::kCount,
			       "type is the last parameter", static_cast<double>(p.size()));
		fails += check(p.back().def == 0.0 && p.back().choices.size() == Reverb::kTypes,
			       "type defaults to Custom, six choices", static_cast<double>(p.back().choices.size()));
	}

	/* Custom is what it always was. */
	{
		const Sums ref[2] = {
			{-4.066336418325e+01, 7.886844928277e+01, 1.881315564228e+00},
			{2.639296459115e+01, 3.772959031502e+02, 1.502279694734e+01},
		};
		for (int i = 0; i < 2; ++i) {
			const Sums s = scenario(i);
			fails += check(sameSums(s, ref[i]), "Custom output equals the pre-Type render " + std::to_string(i),
				       s.power);
		}
	}

	/* RT60 at default knobs, per type. */
	{
		struct Window {
			double lo, hi;
		};
		const Window win[Reverb::kTypes] = {{1.2, 2.6}, {0.3, 1.2}, {1.8, 3.0}, {1.2, 2.4}, {0.8, 1.8}, {0.05, 0.8}};
		for (int t = 0; t < Reverb::kTypes; ++t) {
			const std::vector<float> h = impulse(t, 8.0);
			const double rt = rt60(h, -5.0, -25.0);
			fails += check(rt >= win[t].lo && rt <= win[t].hi,
				       std::string(kNames[t]) + " RT60 (T20) in its window " + std::to_string(win[t].lo) + ".." +
					       std::to_string(win[t].hi) + " s",
				       rt);
		}
		/* The knobs stay meaningful: doubling Decay lengthens each (Room, Hall, Plate, Chamber). */
		for (int t = Reverb::Room; t <= Reverb::Chamber; ++t) {
			Reverb rv;
			rv.prepare(kRate);
			dsptest::set(rv, "dry_wet", 100);
			dsptest::set(rv, "type", t);
			dsptest::set(rv, "decay", 4.0);
			const size_t n = static_cast<size_t>(12.0 * kRate);
			std::vector<float> l(n, 0.0f), r(n, 0.0f);
			l[0] = r[0] = 1.0f;
			dsptest::run(rv, l, r);
			std::vector<float> m(n);
			for (size_t i = 0; i < n; ++i)
				m[i] = 0.5f * (l[i] + r[i]);
			const double rtDouble = rt60(m, -5.0, -25.0);
			const double rtDefault = rt60(impulse(t, 8.0), -5.0, -25.0);
			fails += check(rtDouble > 1.6 * rtDefault && rtDouble < 2.4 * rtDefault,
				       std::string(kNames[t]) + " follows Decay (RT60 at 4 s / at 2 s)", rtDouble / rtDefault);
		}
	}

	/* The plate builds echo density fastest (the drum type is a plate too, and left out). */
	{
		const double plate = echoDensityTime(impulse(Reverb::Plate, 2.0), 0.9);
		double others = 1e9;
		for (int t : {int(Reverb::Custom), int(Reverb::Room), int(Reverb::Hall), int(Reverb::Chamber)})
			others = std::min(others, echoDensityTime(impulse(t, 2.0), 0.9));
		fails += check(plate < others, "Plate reaches echo density 0.9 first (ms; others' best follows)", plate);
		fails += check(plate < others, "... the fastest of the others (ms)", others);
	}

	/* Drum: the tail is cut. */
	{
		const double room = tailEnergyDb(Reverb::Room), drum = tailEnergyDb(Reverb::Drum);
		fails += check(drum <= room - 30.0, "Drum tail 300 ms after a burst is 30 dB below Room's (dB)", drum - room);
	}

	/* No NaN, bounded, per type, loud noise then silence. */
	for (int t = 0; t < Reverb::kTypes; ++t) {
		Reverb rv;
		rv.prepare(kRate);
		dsptest::set(rv, "type", t);
		dsptest::set(rv, "dry_wet", 100);
		dsptest::set(rv, "decay", 8);
		const size_t n = static_cast<size_t>(5.0 * kRate);
		std::vector<float> l(n, 0.0f), r(n, 0.0f);
		Lcg g;
		for (size_t i = 0; i < static_cast<size_t>(2.0 * kRate); ++i)
			l[i] = 0.9f * g.next(), r[i] = 0.9f * g.next();
		dsptest::run(rv, l, r);
		bool finite = true;
		float peak = 0;
		for (size_t i = 0; i < n; ++i) {
			finite = finite && std::isfinite(l[i]) && std::isfinite(r[i]);
			peak = std::max({peak, std::abs(l[i]), std::abs(r[i])});
		}
		fails += check(finite && peak < 8.0, std::string(kNames[t]) + " finite and bounded on loud noise", peak);
	}

	/* Extremes: biggest Size and Decay at high sample rates never read out of the buffers (finite, bounded). */
	for (double rate : {96000.0, 192000.0}) {
		bool ok = true;
		float peak = 0;
		for (int t = 0; t < Reverb::kTypes; ++t) {
			Reverb rv;
			rv.prepare(rate);
			dsptest::set(rv, "type", t);
			dsptest::set(rv, "size", 500);
			dsptest::set(rv, "predelay", 250);
			dsptest::set(rv, "decay", 30);
			dsptest::set(rv, "dry_wet", 100);
			const size_t n = static_cast<size_t>(1.5 * rate);
			std::vector<float> l(n, 0.0f), r(n, 0.0f);
			Lcg g;
			for (size_t i = 0; i < static_cast<size_t>(0.2 * rate); ++i)
				l[i] = 0.5f * g.next(), r[i] = 0.5f * g.next();
			dsptest::run(rv, l, r);
			for (size_t i = 0; i < n; ++i) {
				ok = ok && std::isfinite(l[i]) && std::isfinite(r[i]);
				peak = std::max({peak, std::abs(l[i]), std::abs(r[i])});
			}
		}
		fails += check(ok && peak < 8.0, "Size 500 %, Predelay 250 ms, all types at " + std::to_string(int(rate)) + " Hz",
			       peak);
	}

	/* Switching type while playing: no click bigger than the input plus 12 dB, no NaN. */
	{
		Reverb rv;
		rv.prepare(kRate);
		dsptest::set(rv, "dry_wet", 50);
		const size_t n = static_cast<size_t>(8.0 * kRate);
		std::vector<float> l = dsptest::sine(220, 0.4, n), r = dsptest::sine(330, 0.4, n);
		Lcg g;
		for (size_t i = 0; i < n; ++i)
			l[i] += 0.05f * g.next();
		const float inPeak = 0.45f;
		bool finite = true;
		float peak = 0;
		int step = 0;
		for (size_t i = 0; i < n; i += 480) {
			if (i % 4800 == 0)
				dsptest::set(rv, "type", (step++ * 5 + 1) % Reverb::kTypes); /* a different type every 100 ms */
			if (i == static_cast<size_t>(4.0 * kRate))
				dsptest::set(rv, "size", 400);
			rv.process(&l[i], &r[i], 480);
			for (size_t k = i; k < i + 480; ++k) {
				finite = finite && std::isfinite(l[k]) && std::isfinite(r[k]);
				peak = std::max({peak, std::abs(l[k]), std::abs(r[k])});
			}
		}
		fails += check(finite && peak <= inPeak * 3.9811f, "type changed every 100 ms while playing: <= input + 12 dB", peak);
	}

	/* Switching is a fade, not a jump: with a steady tone in, the output steps stay small. */
	{
		Reverb rv;
		rv.prepare(kRate);
		dsptest::set(rv, "dry_wet", 100);
		dsptest::set(rv, "type", Reverb::Hall);
		const size_t n = static_cast<size_t>(3.0 * kRate);
		std::vector<float> l = dsptest::sine(300, 0.3, n), r = l;
		for (size_t i = 0; i < n; i += 480) {
			if (i == static_cast<size_t>(1.5 * kRate))
				dsptest::set(rv, "type", Reverb::Room);
			rv.process(&l[i], &r[i], 480);
		}
		double worstStep = 0, peakBefore = 0;
		for (size_t i = 1; i < n; ++i) {
			worstStep = std::max(worstStep, static_cast<double>(std::abs(l[i] - l[i - 1])));
			if (i < static_cast<size_t>(1.5 * kRate))
				peakBefore = std::max(peakBefore, static_cast<double>(std::abs(l[i])));
		}
		fails += check(worstStep < 0.5 * peakBefore + 0.05,
			       "Hall -> Room mid-tone: no sample-to-sample jump beyond the tone's own", worstStep);
	}
	return fails;
}

DSPTEST_REGISTER(reverb_type);
