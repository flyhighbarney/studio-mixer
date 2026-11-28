/*
Studio Mixer: offline tests for the EQ's Character parameter (Clean / Analog).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include <algorithm>
#include <complex>

#include "check.hpp"
#include "registry.hpp"
#include "../../src/dsp/eq8.hpp"

using namespace studiomixer::dsp;
using dsptest::check;

namespace {

using dsptest::kRate;

/* Same noise every run. */
struct Lcg {
	uint32_t s = 12345;
	float next()
	{
		s = s * 1664525u + 1013904223u;
		return static_cast<float>((s >> 8) & 0xFFFF) / 32768.0f - 1.0f;
	}
};

/* A few sums of an output: tolerant of last-bit differences between compilers. */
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

bool sameSums(const Sums &a, const Sums &b)
{
	auto close = [](double x, double y) { return std::abs(x - y) <= 1e-7 * (1.0 + std::abs(y)); };
	return close(a.sum, b.sum) && close(a.power, b.power) && close(a.weighted, b.weighted);
}

/* Scenarios of the default (Clean) character. The reference sums below were
   made by the EQ as it was before the Character parameter existed. */
Sums scenario(int which)
{
	Eq8 e;
	e.prepare(kRate);
	if (which == 0) {
		dsptest::set(e, "a3_gain", 9);
		dsptest::set(e, "a3_q", 2);
		dsptest::set(e, "a1_on", 1);
		dsptest::set(e, "a1_type", 0);
		dsptest::set(e, "a8_on", 1);
		dsptest::set(e, "a8_type", 7);
		dsptest::set(e, "a7_on", 1);
		dsptest::set(e, "a7_gain", -7);
		dsptest::set(e, "a2_on", 1);
		dsptest::set(e, "a2_gain", 6);
	} else {
		dsptest::set(e, "adaptive_q", 1);
		dsptest::set(e, "a3_gain", 12);
		dsptest::set(e, "a4_gain", -10);
		dsptest::set(e, "a5_gain", 8);
		dsptest::set(e, "a6_gain", 5);
		dsptest::set(e, "a6_freq", 16000);
		dsptest::set(e, "scale", 150);
	}
	const size_t n = 48000;
	std::vector<float> l(n), r(n);
	Lcg g;
	for (size_t i = 0; i < n; ++i)
		l[i] = 0.3f * g.next(), r[i] = 0.3f * g.next();
	for (size_t i = 0; i < n; i += 480) {
		if (i == 24000)
			dsptest::set(e, "a3_gain", -8);
		e.process(&l[i], &r[i], 480);
	}
	return sums(l, r);
}

/* The analog prototype (the cookbook's s-domain filters), in dB at hz. */
double prototypeDb(Shape shape, double f0, double q, double gainDb, double hz)
{
	const double A = std::pow(10.0, gainDb / 40.0), rA = std::sqrt(A);
	const std::complex<double> s(0.0, hz / f0);
	std::complex<double> h;
	if (shape == Shape::Bell)
		h = (s * s + s * (A / q) + 1.0) / (s * s + s / (A * q) + 1.0);
	else if (shape == Shape::LowShelf)
		h = A * (s * s + s * (rA / q) + A) / (A * s * s + s * (rA / q) + 1.0);
	else
		h = A * (A * s * s + s * (rA / q) + 1.0) / (s * s + s * (rA / q) + A);
	return gainToDb(std::abs(h));
}

void setBand(Eq8 &e, int band, int type, double hz, double gain, double q)
{
	e.set(Eq8::index(0, band, Eq8::On), 1);
	e.set(Eq8::index(0, band, Eq8::Type), type);
	e.set(Eq8::index(0, band, Eq8::Freq), hz);
	e.set(Eq8::index(0, band, Eq8::Gain), gain);
	e.set(Eq8::index(0, band, Eq8::Q), q);
}

void onlyBand(Eq8 &e, int band)
{
	for (int b = 0; b < Eq8::kBands; ++b)
		if (b != band)
			e.set(Eq8::index(0, b, Eq8::On), 0);
}

/* Bandwidth, in octaves, between the two crossings of `level` dB either side of the centre (from the curve):
   a boost (level above 0) is above it at the centre, a cut below. */
double bandwidth(const Eq8 &e, double level, double centre)
{
	const bool boost = level > 0.0 || e.responseDb(0, centre) > 0.0;
	auto inside = [&](double hz) { return boost ? e.responseDb(0, hz) > level : e.responseDb(0, hz) < level; };
	double lo = centre, hi = centre;
	const double step = std::pow(2.0, 1.0 / 400.0);
	for (int i = 0; i < 6000 && inside(lo); ++i)
		lo /= step;
	for (int i = 0; i < 6000 && inside(hi); ++i)
		hi *= step;
	return std::log2(hi / lo);
}

/* Steady-state gain of the audio path at one frequency, in dB. */
double measureDb(Eq8 &e, double hz)
{
	const size_t n = static_cast<size_t>(1.0 * kRate);
	std::vector<float> l = dsptest::sine(hz, 0.1, n), r = l;
	const std::vector<float> in = l;
	dsptest::run(e, l, r);
	const size_t a = n - static_cast<size_t>(0.3 * kRate);
	return dsptest::rmsDb(l, a, n) - dsptest::rmsDb(in, a, n);
}

} // namespace

int test_eq_character()
{
	int fails = 0;
	Eq8 probe;
	probe.prepare(kRate);

	/* The parameter: last, an enum, Clean by default. */
	{
		const auto &p = probe.params();
		fails += check(p.back().id == "character" && p.size() - 1 == Eq8::kCharacterIndex,
			       "character is the last parameter", static_cast<double>(p.size()));
		fails += check(p.back().def == 0.0 && p.back().choices.size() == 2, "character defaults to Clean", p.back().def);
	}

	/* Clean is what it always was (sums from the EQ before Character existed). */
	{
		const Sums ref[2] = {
			{4.790099409184e-01, 6.872959043281e+02, -2.025665546620e+01},
			{-5.713110698972e+00, 4.080723400767e+03, 3.544722823122e-01},
		};
		for (int i = 0; i < 2; ++i) {
			const Sums s = scenario(i);
			fails += check(sameSums(s, ref[i]), "Clean output equals the pre-Character render " + std::to_string(i),
				       s.power);
		}
	}

	/* Analog: proportional Q. */
	{
		auto widths = [&](int character, double gain) {
			Eq8 e;
			e.prepare(kRate);
			onlyBand(e, 3);
			setBand(e, 3, static_cast<int>(Shape::Bell), 1000, gain, 1.0);
			e.set(Eq8::kCharacterIndex, character);
			return std::pair<double, double>(bandwidth(e, gain / 2.0, 1000), bandwidth(e, gain - 3.0, 1000));
		};
		const auto an12 = widths(Eq8::Analog, 12), an3 = widths(Eq8::Analog, 3);
		const auto cl12 = widths(Eq8::Clean, 12), cl3 = widths(Eq8::Clean, 3);
		/* Half-gain width: the cookbook's own definition of bell bandwidth. A +3 dB bell never falls 3 dB
		   below its peak, so that measure is only used at +12 dB. */
		fails += check(an12.first < 0.6 * an3.first, "Analog +12 dB bell narrower than +3 dB (ratio of half-gain widths)",
			       an12.first / an3.first);
		fails += check(cl12.first > 0.85 * cl3.first && cl12.first < 1.15 * cl3.first,
			       "Clean width does not change with gain (ratio)", cl12.first / cl3.first);
		fails += check(an12.second < 0.8 * cl12.second, "Analog +12 dB bell narrower than Clean (-3 dB from peak, ratio)",
			       an12.second / cl12.second);
		fails += check(an12.first < 0.8 * cl12.first, "Analog +12 dB bell narrower than Clean (half-gain, ratio)",
			       an12.first / cl12.first);
		/* The same for a cut: as narrow as the boost. */
		Eq8 e;
		e.prepare(kRate);
		onlyBand(e, 3);
		setBand(e, 3, static_cast<int>(Shape::Bell), 1000, -12, 1.0);
		e.set(Eq8::kCharacterIndex, Eq8::Analog);
		const double cutW = bandwidth(e, -6.0, 1000);
		fails += check(std::abs(cutW / an12.first - 1.0) < 0.05, "Analog -12 dB cut as wide as the +12 dB boost (ratio)",
			       cutW / an12.first);
	}

	/* Analog: not cramped near Nyquist. */
	{
		auto worst = [&](int character, int type, double hz, double gain, double q, double qEff) {
			Eq8 e;
			e.prepare(kRate);
			onlyBand(e, 3);
			setBand(e, 3, type, hz, gain, q);
			e.set(Eq8::kCharacterIndex, character);
			double w = 0;
			for (double f = 500; f <= 20000; f += 250)
				w = std::max(w, std::abs(e.responseDb(0, f) -
							 prototypeDb(static_cast<Shape>(type), hz, qEff, gain, f)));
			return w;
		};
		/* Analog +6 dB at Q 1 has Q_eff = 1 * (0.5 + 6/12) = 1. */
		const double bellAn = worst(Eq8::Analog, static_cast<int>(Shape::Bell), 16000, 6, 1.0, 1.0);
		const double bellCl = worst(Eq8::Clean, static_cast<int>(Shape::Bell), 16000, 6, 1.0, 1.0);
		fails += check(bellAn < 1.0, "Analog 16 kHz +6 dB bell within 1 dB of the analog prototype to 20 kHz", bellAn);
		fails += check(bellCl > 1.0, "(Clean cookbook is cramped there: the test can tell)", bellCl);
		const double hsAn = worst(Eq8::Analog, static_cast<int>(Shape::HighShelf), 10000, 9, 0.71, 0.71);
		const double hsCl = worst(Eq8::Clean, static_cast<int>(Shape::HighShelf), 10000, 9, 0.71, 0.71);
		fails += check(hsAn < 1.0, "Analog 10 kHz +9 dB high shelf within 1 dB of the prototype to 20 kHz", hsAn);
		fails += check(hsCl > hsAn, "(Clean high shelf is further from it)", hsCl);
		const double lsAn = worst(Eq8::Analog, static_cast<int>(Shape::LowShelf), 8000, 8, 0.71, 0.71);
		fails += check(lsAn < 1.0, "Analog 8 kHz +8 dB low shelf within 1 dB of the prototype to 20 kHz", lsAn);
		/* Where the cookbook is fine (a low bell) the two characters agree closely, bar the proportional Q. */
		Eq8 a, c;
		a.prepare(kRate), c.prepare(kRate);
		for (Eq8 *e : {&a, &c}) {
			onlyBand(*e, 3);
			setBand(*e, 3, static_cast<int>(Shape::Bell), 300, 6, 1.0);
		}
		a.set(Eq8::kCharacterIndex, Eq8::Analog);
		double d = 0;
		for (double f = 30; f <= 3000; f *= 1.1)
			d = std::max(d, std::abs(a.responseDb(0, f) - c.responseDb(0, f)));
		fails += check(d < 0.05, "Analog and Clean agree for a low bell at +6 dB (Q the same there)", d);
	}

	/* The drawn curve equals the audio, for both characters. */
	for (int character = 0; character < 2; ++character) {
		Eq8 e;
		e.prepare(kRate);
		setBand(e, 0, static_cast<int>(Shape::LowShelf), 100, -5, 0.8);
		setBand(e, 1, static_cast<int>(Shape::Bell), 1000, 9, 2.0);
		setBand(e, 2, static_cast<int>(Shape::HighShelf), 8000, 6, 0.9);
		setBand(e, 3, static_cast<int>(Shape::Bell), 16000, 6, 1.0);
		setBand(e, 4, static_cast<int>(Shape::Bell), 3000, -7, 1.5);
		setBand(e, 5, static_cast<int>(Shape::Notch), 5000, 0, 4);
		e.set(Eq8::kCharacterIndex, character);
		e.set(Eq8::Output, 1.5);
		double worstDiff = 0;
		for (double hz : {60.0, 150.0, 500.0, 1000.0, 2500.0, 6000.0, 10000.0, 16000.0, 20000.0})
			worstDiff = std::max(worstDiff, std::abs(measureDb(e, hz) - e.responseDb(0, hz)));
		fails += check(worstDiff < 0.1, std::string("responseDb equals the measured sweep, ") +
							(character ? "Analog" : "Clean"),
			       worstDiff);
	}

	/* Switching Character while playing, and extremes: finite and bounded. */
	{
		Eq8 e;
		e.prepare(kRate);
		setBand(e, 1, static_cast<int>(Shape::Bell), 1000, 12, 1.0);
		setBand(e, 2, static_cast<int>(Shape::HighShelf), 12000, 12, 2.0);
		setBand(e, 3, static_cast<int>(Shape::Bell), 21000, 15, 18.0);
		const size_t n = static_cast<size_t>(2.0 * kRate);
		std::vector<float> l = dsptest::sine(1000, 0.3, n), r = l;
		bool finite = true;
		float peak = 0;
		for (size_t i = 0; i < n; i += 480) {
			if (i % 9600 == 0)
				e.set(Eq8::kCharacterIndex, (i / 9600) % 2);
			e.process(&l[i], &r[i], 480);
		}
		for (size_t i = 0; i < n; ++i) {
			finite = finite && std::isfinite(l[i]) && std::isfinite(r[i]);
			peak = std::max(peak, std::abs(l[i]));
		}
		fails += check(finite && peak < 6.0, "Character switched while playing: finite, bounded", peak);
	}
	return fails;
}

DSPTEST_REGISTER(eq_character);
