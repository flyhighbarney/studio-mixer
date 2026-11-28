/*
Studio Mixer: offline checks for the Denoise device (null test, learned and
automatic noise reduction, delta, saved prints, left/right separation).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/biquad.hpp"
#include "../../src/dsp/denoise.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

using namespace studiomixer::dsp;
using dsptest::check;
using dsptest::kRate;
using dsptest::rmsDb;
using dsptest::run;

namespace {

void setp(Device &d, const char *id, double v)
{
	dsptest::set(d, id, v);
}

size_t sz(double x)
{
	return static_cast<size_t>(x);
}

struct Stereo {
	std::vector<float> l, r;
};

Stereo noise(std::mt19937 &rng, double sigma, size_t n, bool sameBoth = false)
{
	std::normal_distribution<double> nd(0, 1);
	Stereo s{std::vector<float>(n), std::vector<float>(n)};
	for (size_t i = 0; i < n; ++i) {
		s.l[i] = static_cast<float>(sigma * nd(rng));
		s.r[i] = sameBoth ? s.l[i] : static_cast<float>(sigma * nd(rng));
	}
	return s;
}

void addTone(Stereo &s, double hz, double amp, double rate = kRate, bool left = true, bool right = true)
{
	for (size_t i = 0; i < s.l.size(); ++i) {
		const float t = static_cast<float>(amp * std::sin(2.0 * kPi * hz * static_cast<double>(i) / rate));
		if (left)
			s.l[i] += t;
		if (right)
			s.r[i] += t;
	}
}

Stereo process(Device &d, Stereo in, int block = 480)
{
	run(d, in.l, in.r, block);
	return in;
}

/* Amplitude and phase of a sine in x[a, b) by least squares. */
void tone(const std::vector<float> &x, double hz, size_t a, size_t b, double &amp, double &ac, double &as,
	  double rate = kRate)
{
	double sc = 0, ss = 0;
	for (size_t i = a; i < b; ++i) {
		const double ph = 2.0 * kPi * hz * static_cast<double>(i) / rate;
		sc += x[i] * std::cos(ph);
		ss += x[i] * std::sin(ph);
	}
	const double n = static_cast<double>(b - a);
	ac = 2.0 * sc / n, as = 2.0 * ss / n;
	amp = std::sqrt(ac * ac + as * as);
}

double toneAmp(const std::vector<float> &x, double hz, size_t a, size_t b, double rate = kRate)
{
	double amp, ac, as;
	tone(x, hz, a, b, amp, ac, as, rate);
	return amp;
}

/* RMS (dB) of x[a, b) after taking the sine at `hz` out. */
double restDb(const std::vector<float> &x, double hz, size_t a, size_t b, double rate = kRate)
{
	double amp, ac, as;
	tone(x, hz, a, b, amp, ac, as, rate);
	double s = 0;
	for (size_t i = a; i < b; ++i) {
		const double ph = 2.0 * kPi * hz * static_cast<double>(i) / rate;
		const double d = x[i] - ac * std::cos(ph) - as * std::sin(ph);
		s += d * d;
	}
	return 10.0 * std::log10(s / static_cast<double>(b - a) + 1e-30);
}

double ampDb(double a)
{
	return 20.0 * std::log10(a + 1e-12);
}

/* Level (dB rms) of x[a, b) through a band-pass around hz. */
double bandDb(const std::vector<float> &x, double hz, size_t a, size_t b, double q = 1.0)
{
	Section s;
	s.c = cookbook(Shape::BandPass, hz, q, 0, kRate);
	double sum = 0;
	for (size_t i = 0; i < b; ++i) {
		const double y = s.run(x[i]);
		if (i >= a)
			sum += y * y;
	}
	return 10.0 * std::log10(sum / static_cast<double>(b - a) + 1e-30);
}

/* Teaches a device the noise: Learn on while it plays, then off. */
void learn(Device &d, const Stereo &noiseSignal)
{
	setp(d, "learn", 1);
	Stereo s = noiseSignal;
	run(d, s.l, s.r);
	setp(d, "learn", 0);
	std::vector<float> l(960, 0.0f), r(960, 0.0f);
	run(d, l, r); /* lets the change land */
}

} // namespace

int test_denoise()
{
	const double fs = kRate;
	int fails = 0;
	auto chk = [&](bool ok, const std::string &what, double v) { fails += check(ok, what, v); };
	std::mt19937 rng(11);
	const double sigma = 0.02;

	/* ---------- null test at Reduction 0 ---------- */
	{
		for (int variant = 0; variant < 3; ++variant) {
			Denoise d;
			d.prepare(fs);
			setp(d, "reduction", 0);
			if (variant == 1)
				setp(d, "auto", 1);
			if (variant == 2) {
				setp(d, "threshold", 12);
				setp(d, "smoothing", 100);
			}
			Stereo in = noise(rng, 0.1, sz(fs * 1.5));
			addTone(in, 440, 0.2);
			const Stereo out = process(d, in);
			const size_t L = static_cast<size_t>(d.latency());
			double err = 0, ref = 0;
			for (size_t i = L; i < in.l.size(); ++i) {
				const double e1 = static_cast<double>(out.l[i]) - in.l[i - L], e2 = static_cast<double>(out.r[i]) - in.r[i - L];
				err += e1 * e1 + e2 * e2;
				ref += static_cast<double>(in.l[i - L]) * in.l[i - L] + static_cast<double>(in.r[i - L]) * in.r[i - L];
			}
			const double null = 10.0 * std::log10(err / ref + 1e-30);
			chk(null < -100, std::string("Reduction 0 = input delayed by latency (null dB), variant ") + std::to_string(variant),
			    null);
		}
		Denoise d;
		d.prepare(fs);
		chk(d.latency() == 2048, "latency = FFT size at 48 kHz", d.latency());
		Denoise d2;
		d2.prepare(96000);
		chk(d2.latency() == 4096, "latency = FFT size at 96 kHz", d2.latency());
	}

	/* ---------- Learn passes the sound while it listens ---------- */
	{
		Denoise d;
		d.prepare(fs);
		setp(d, "learn", 1);
		const Stereo in = noise(rng, 0.1, sz(fs));
		const Stereo out = process(d, in);
		const size_t L = static_cast<size_t>(d.latency());
		double err = 0, ref = 0;
		for (size_t i = L; i < in.l.size(); ++i) {
			const double e = static_cast<double>(out.l[i]) - in.l[i - L];
			err += e * e;
			ref += static_cast<double>(in.l[i - L]) * in.l[i - L];
		}
		chk(10.0 * std::log10(err / ref + 1e-30) < -100, "while Learn is on the sound passes unchanged (null dB)",
		    10.0 * std::log10(err / ref + 1e-30));
	}

	/* ---------- learned white noise plus a tone ---------- */
	const Stereo trainer = noise(rng, sigma, sz(fs * 3));
	Stereo mixed = noise(rng, sigma, sz(fs * 4));
	addTone(mixed, 1000, 0.1);
	const size_t a4 = sz(fs * 1.5), b4 = sz(fs * 4);
	{
		Denoise d;
		d.prepare(fs);
		setp(d, "reduction", 20);
		learn(d, trainer);
		const Stereo out = process(d, mixed);
		const double inRest = restDb(mixed.l, 1000, a4, b4);
		const double outRest = restDb(out.l, 1000, a4, b4);
		const double toneDelta = ampDb(toneAmp(out.l, 1000, a4, b4)) - ampDb(0.1);
		chk(inRest - outRest >= 10.0, "learned noise: reduced by at least 10 dB (Reduction 20, dB)", inRest - outRest);
		chk(std::abs(toneDelta) < 1.0, "learned noise: 1 kHz tone within 1 dB (dB)", toneDelta);
		chk(d.meter[0].load() > 5.0f, "meter shows the average reduction (dB)", static_cast<double>(d.meter[0].load()));
		const double rightRest = restDb(out.r, 1000, a4, b4);
		chk(inRest - rightRest >= 10.0, "right channel reduced the same (dB)", inRest - rightRest);

		/* default Reduction (12) still takes most of the noise */
		Denoise e;
		e.prepare(fs);
		learn(e, trainer);
		const Stereo out12 = process(e, mixed);
		const double r12 = inRest - restDb(out12.l, 1000, a4, b4);
		chk(r12 >= 9.0 && r12 <= 15.0, "default Reduction 12: noise down about 12 dB (dB)", r12);
		chk(std::abs(ampDb(toneAmp(out12.l, 1000, a4, b4)) - ampDb(0.1)) < 1.0, "default: tone within 1 dB (dB)",
		    ampDb(toneAmp(out12.l, 1000, a4, b4)) - ampDb(0.1));

		/* more Reduction removes more */
		double prev = -1;
		bool monotonic = true;
		for (double red : {3.0, 6.0, 12.0, 24.0}) {
			Denoise f;
			f.prepare(fs);
			setp(f, "reduction", red);
			learn(f, trainer);
			const Stereo o = process(f, mixed);
			const double r = inRest - restDb(o.l, 1000, a4, b4);
			if (r < prev + 0.5)
				monotonic = false;
			prev = r;
		}
		chk(monotonic, "more Reduction removes more noise (last dB)", prev);
	}

	/* ---------- Delta ---------- */
	{
		Denoise d1, d2;
		for (Denoise *d : {&d1, &d2}) {
			d->prepare(fs);
			setp(*d, "reduction", 20);
			learn(*d, trainer);
		}
		setp(d2, "delta", 1);
		const Stereo y = process(d1, mixed), r = process(d2, mixed);
		const size_t L = static_cast<size_t>(d1.latency());
		double err = 0, ref = 0, removed = 0;
		for (size_t i = std::max(L, a4); i < mixed.l.size(); ++i) {
			const double sum = static_cast<double>(y.l[i]) + r.l[i];
			const double e = sum - mixed.l[i - L];
			err += e * e;
			ref += static_cast<double>(mixed.l[i - L]) * mixed.l[i - L];
			removed += static_cast<double>(r.l[i]) * r.l[i];
		}
		const double nullDb = 10.0 * std::log10(err / ref + 1e-30);
		chk(nullDb < -90.0, "output + delta = input (null dB)", nullDb);
		chk(toneAmp(r.l, 1000, a4, b4) < 0.1 * 0.12, "delta holds almost none of the tone (amplitude)",
		    toneAmp(r.l, 1000, a4, b4));
		chk(10.0 * std::log10(removed / static_cast<double>(mixed.l.size() - a4)) > -50.0,
		    "delta holds the noise (rms dB)", 10.0 * std::log10(removed / static_cast<double>(mixed.l.size() - a4)));
	}

	/* ---------- saving and loading the print ---------- */
	{
		Denoise a;
		a.prepare(fs);
		setp(a, "reduction", 20);
		learn(a, trainer);
		const std::string text = a.saveExtra();
		chk(text.compare(0, 4, "NP1,") == 0 && text.size() > 100, "saveExtra writes a print (characters)",
		    static_cast<double>(text.size()));
		chk(text.size() < 4000, "the print is compact (characters under 4000)", static_cast<double>(text.size()));
		const Stereo outA = process(a, mixed);

		for (int order = 0; order < 2; ++order) {
			Denoise b;
			if (order == 0)
				b.loadExtra(text); /* before prepare */
			b.prepare(fs);
			if (order == 1)
				b.loadExtra(text); /* after prepare */
			setp(b, "reduction", 20);
			const Stereo outB = process(b, mixed);
			double err = 0, ref = 0;
			for (size_t i = a4; i < b4; ++i) {
				const double e = static_cast<double>(outA.l[i]) - outB.l[i];
				err += e * e;
				ref += static_cast<double>(outA.l[i]) * outA.l[i];
			}
			const double diff = 10.0 * std::log10(err / ref + 1e-30);
			chk(diff < -40.0,
			    std::string("loaded print reproduces the output (diff dB), loaded ") + (order == 0 ? "before" : "after") +
				    " prepare",
			    diff);
			chk(b.saveExtra() == text, "a loaded print saves back the same text", order);
		}

		/* another FFT size and sample rate: the print is resampled; same analog noise, so a different variance */
		for (double rate : {44100.0, 96000.0}) {
			Denoise c;
			c.prepare(rate);
			c.loadExtra(text);
			setp(c, "reduction", 20);
			const double sg = sigma * std::sqrt(rate / 48000.0);
			Stereo n2 = noise(rng, sg, sz(rate * 4));
			addTone(n2, 1000, 0.1, rate);
			const Stereo out = process(c, n2);
			const size_t a2 = sz(rate * 1.5), b2 = sz(rate * 4);
			const double red = restDb(n2.l, 1000, a2, b2, rate) - restDb(out.l, 1000, a2, b2, rate);
			chk(red >= 9.0, std::string("print from 48 kHz works at ") + std::to_string(static_cast<int>(rate)) +
						" Hz (noise reduced dB)",
			    red);
			chk(std::abs(ampDb(toneAmp(out.l, 1000, a2, b2, rate)) - ampDb(0.1)) < 1.0, "  and the tone stays (dB)",
			    ampDb(toneAmp(out.l, 1000, a2, b2, rate)) - ampDb(0.1));
		}

		/* bad text is ignored */
		Denoise g;
		g.prepare(fs);
		g.loadExtra("hello");
		g.loadExtra("NP1,48000,2048,AAAA");
		g.loadExtra("NP1,x,y,z");
		g.loadExtra("");
		chk(g.saveExtra().empty(), "bad print text is ignored", 0);
	}

	/* ---------- Auto ---------- */
	{
		Denoise d;
		d.prepare(fs);
		setp(d, "auto", 1);
		setp(d, "reduction", 20);
		/* Speech comes and goes: a 1 kHz tone, 0.3 s on and 0.3 s off. (A tone that never stops counts as noise.) */
		Stereo in = noise(rng, sigma, sz(fs * 8));
		Stereo gated = in;
		addTone(gated, 1000, 0.1);
		const size_t period = sz(fs * 0.6);
		auto isOn = [&](size_t i) { return (i % period) < sz(fs * 0.3); };
		for (size_t i = 0; i < in.l.size(); ++i)
			if (!isOn(i))
				gated.l[i] = in.l[i], gated.r[i] = in.r[i];
		in = gated;
		const Stereo out = process(d, in);
		const size_t a = sz(fs * 5), b = sz(fs * 8);
		/* noise in the gaps (the off halves) */
		double inGap = 0, outGap = 0;
		size_t gapN = 0;
		const size_t L = static_cast<size_t>(d.latency());
		for (size_t i = a; i < b; ++i) {
			const size_t j = i - L; /* the input this output sample belongs to */
			if (!isOn(j) && (j % period) > sz(fs * 0.4) && (j % period) < sz(fs * 0.58)) {
				inGap += static_cast<double>(in.l[j]) * in.l[j];
				outGap += static_cast<double>(out.l[i]) * out.l[i];
				++gapN;
			}
		}
		const double red = 10.0 * std::log10(inGap / outGap);
		chk(gapN > 1000 && red >= 6.0, "Auto: noise between the words reduced without a print (dB)", red);
		/* tone level over the on halves, away from the edges */
		double sInput = 0, sOutput = 0;
		size_t toneN = 0;
		for (size_t i = a; i < b; ++i) {
			const size_t j = i - L;
			const size_t ph = j % period;
			if (isOn(j) && ph > sz(fs * 0.08) && ph < sz(fs * 0.25)) {
				sInput += static_cast<double>(in.l[j]) * in.l[j];
				sOutput += static_cast<double>(out.l[i]) * out.l[i];
				++toneN;
			}
		}
		chk(toneN > 1000 && std::abs(10.0 * std::log10(sOutput / sInput)) < 1.5, "Auto: the tone bursts stay within 1.5 dB (dB)",
		    10.0 * std::log10(sOutput / sInput));
		/* Auto is the default behaviour with no print too */
		Denoise e;
		e.prepare(fs);
		setp(e, "reduction", 20);
		const Stereo out2 = process(e, in);
		double gapOut2 = 0;
		for (size_t i = a; i < b; ++i) {
			const size_t j = i - L;
			if (!isOn(j) && (j % period) > sz(fs * 0.4) && (j % period) < sz(fs * 0.58))
				gapOut2 += static_cast<double>(out2.l[i]) * out2.l[i];
		}
		chk(10.0 * std::log10(inGap / gapOut2) >= 6.0, "no print: falls back to Auto (dB)", 10.0 * std::log10(inGap / gapOut2));
	}

	/* ---------- hum ---------- */
	{
		Stereo hum = noise(rng, sigma, sz(fs * 3));
		addTone(hum, 100, 0.05);
		addTone(hum, 200, 0.03);
		Denoise d;
		d.prepare(fs);
		setp(d, "reduction", 30);
		learn(d, hum);
		Stereo in = noise(rng, sigma, sz(fs * 4));
		addTone(in, 100, 0.05);
		addTone(in, 200, 0.03);
		addTone(in, 1000, 0.1);
		const Stereo out = process(d, in);
		const double hum100 = ampDb(toneAmp(out.l, 100, a4, b4)) - ampDb(toneAmp(in.l, 100, a4, b4));
		const double hum200 = ampDb(toneAmp(out.l, 200, a4, b4)) - ampDb(toneAmp(in.l, 200, a4, b4));
		chk(hum100 < -15.0 && hum200 < -15.0, "learned hum lines come down at least 15 dB (100 Hz dB)", hum100);
		chk(std::abs(ampDb(toneAmp(out.l, 1000, a4, b4)) - ampDb(0.1)) < 1.0, "hum case: 1 kHz tone within 1 dB (dB)",
		    ampDb(toneAmp(out.l, 1000, a4, b4)) - ampDb(0.1));
	}

	/* ---------- left and right stay apart ---------- */
	{
		Denoise d;
		d.prepare(fs);
		setp(d, "reduction", 20);
		learn(d, trainer);
		Stereo in = noise(rng, sigma, sz(fs * 3));
		std::fill(in.r.begin(), in.r.end(), 0.0f);
		addTone(in, 1000, 0.1, kRate, true, false);
		const Stereo out = process(d, in);
		float maxR = 0;
		for (size_t i = 4096; i < out.r.size(); ++i) /* the first frames hold the learning sound */
			maxR = std::max(maxR, std::abs(out.r[i]));
		chk(maxR < 1e-9f, "L has sound, R is silent: R stays silent (max)", static_cast<double>(maxR));
		chk(restDb(in.l, 1000, sz(fs), sz(fs * 3)) - restDb(out.l, 1000, sz(fs), sz(fs * 3)) > 8.0,
		    "  and L is still cleaned (dB)", restDb(in.l, 1000, sz(fs), sz(fs * 3)) - restDb(out.l, 1000, sz(fs), sz(fs * 3)));

		Denoise e;
		e.prepare(fs);
		setp(e, "reduction", 20);
		learn(e, trainer);
		Stereo in2 = noise(rng, sigma, sz(fs * 3));
		std::fill(in2.l.begin(), in2.l.end(), 0.0f);
		addTone(in2, 1000, 0.1, kRate, false, true);
		const Stereo out2 = process(e, in2);
		float maxL = 0;
		for (size_t i = 4096; i < out2.l.size(); ++i)
			maxL = std::max(maxL, std::abs(out2.l[i]));
		chk(maxL < 1e-9f, "R has sound, L is silent: L stays silent (max)", static_cast<double>(maxL));
		/* a tone only on the left does not leak onto the right, where noise plays */
		Denoise f;
		f.prepare(fs);
		setp(f, "reduction", 20);
		learn(f, trainer);
		Stereo in3 = noise(rng, sigma, sz(fs * 3));
		addTone(in3, 3000, 0.2, kRate, true, false);
		const Stereo out3 = process(f, in3);
		chk(ampDb(toneAmp(out3.r, 3000, sz(fs), sz(fs * 3))) < -70.0, "a tone on L does not appear on R (dB)",
		    ampDb(toneAmp(out3.r, 3000, sz(fs), sz(fs * 3))));
	}

	/* ---------- Low and High limit where it works ---------- */
	{
		Denoise d;
		d.prepare(fs);
		setp(d, "reduction", 20);
		setp(d, "low", 3000);
		learn(d, trainer);
		const Stereo out = process(d, Stereo{noise(rng, sigma, sz(fs * 4)).l, std::vector<float>(sz(fs * 4), 0.0f)});
		Stereo in{std::vector<float>(sz(fs * 4)), std::vector<float>(sz(fs * 4), 0.0f)};
		/* regenerate the same input to compare */
		std::mt19937 again(99);
		in = noise(again, sigma, sz(fs * 4));
		Denoise e;
		e.prepare(fs);
		setp(e, "reduction", 20);
		setp(e, "low", 3000);
		learn(e, trainer);
		const Stereo o2 = process(e, in);
		const double below = bandDb(o2.l, 500, sz(fs * 1.5), sz(fs * 4)) - bandDb(in.l, 500, sz(fs * 1.5), sz(fs * 4));
		const double above = bandDb(o2.l, 6000, sz(fs * 1.5), sz(fs * 4)) - bandDb(in.l, 6000, sz(fs * 1.5), sz(fs * 4));
		chk(std::abs(below) < 1.0, "Low 3 kHz: noise at 500 Hz untouched (dB)", below);
		chk(above < -8.0, "Low 3 kHz: noise at 6 kHz reduced (dB)", above);
		(void)out;
	}

	/* ---------- Smoothing calms the residual (no musical noise) ---------- */
	{
		auto flutter = [&](double smoothing) {
			Denoise d;
			d.prepare(fs);
			setp(d, "reduction", 20);
			setp(d, "smoothing", smoothing);
			learn(d, trainer);
			std::mt19937 r2(5);
			const Stereo in = noise(r2, sigma, sz(fs * 6));
			const Stereo out = process(d, in);
			/* std of the level (dB) of 2-6 kHz noise in 20 ms blocks */
			Section bp;
			bp.c = cookbook(Shape::BandPass, 3500, 0.7, 0, fs);
			std::vector<double> levels;
			double sum = 0;
			size_t count = 0;
			for (size_t i = 0; i < out.l.size(); ++i) {
				const double y = bp.run(out.l[i]);
				if (i < sz(fs * 2))
					continue;
				sum += y * y;
				if (++count == 960) {
					levels.push_back(10.0 * std::log10(sum / 960.0 + 1e-30));
					sum = 0, count = 0;
				}
			}
			double m = 0;
			for (double v : levels)
				m += v;
			m /= static_cast<double>(levels.size());
			double var = 0;
			for (double v : levels)
				var += (v - m) * (v - m);
			return std::sqrt(var / static_cast<double>(levels.size()));
		};
		const double rough = flutter(0), smooth = flutter(95);
		chk(smooth < rough, "more Smoothing, steadier residual (std of block level dB; 95 % vs 0 %)", smooth);
		chk(smooth < 3.0, "smoothed residual is steady (std dB)", smooth);
	}

	/* ---------- no NaN, no runaway ---------- */
	{
		bool finite = true;
		double peak = 0;
		int cases = 0;
		for (double red : {0.0, 12.0, 40.0})
			for (double thr : {-12.0, 12.0})
				for (double smooth : {0.0, 100.0})
					for (double ar : {1.0, 1000.0})
						for (int mode = 0; mode < 4; ++mode) {
							Denoise d;
							d.prepare(fs);
							setp(d, "reduction", red);
							setp(d, "threshold", thr);
							setp(d, "smoothing", smooth);
							setp(d, "attack", ar > 100 ? 100 : ar);
							setp(d, "release", ar < 2 ? 10 : 1000);
							setp(d, "floor", smooth > 50 ? -40 : -10);
							setp(d, "auto", mode == 1 || mode == 3);
							setp(d, "delta", mode >= 2);
							setp(d, "low", mode == 3 ? 20000 : 20);
							setp(d, "high", mode == 3 ? 20 : 20000);
							setp(d, "mix", mode == 2 ? 50 : 100);
							const size_t n = sz(fs * 0.5);
							Stereo s{std::vector<float>(n), std::vector<float>(n)};
							std::uniform_real_distribution<double> u(-1, 1);
							for (size_t i = 0; i < n; ++i) {
								const double v = i < n / 4 ? 0.0 : (i < n / 2 ? u(rng) : (i % 997 == 0 ? 1.0 : 0.001 * u(rng)));
								s.l[i] = static_cast<float>(v);
								s.r[i] = static_cast<float>(-v);
							}
							if (mode == 0)
								setp(d, "learn", 1);
							run(d, s.l, s.r, 123);
							++cases;
							for (size_t i = 0; i < n; ++i) {
								if (!std::isfinite(s.l[i]) || !std::isfinite(s.r[i]))
									finite = false;
								peak = std::max({peak, static_cast<double>(std::abs(s.l[i])), static_cast<double>(std::abs(s.r[i]))});
							}
						}
		chk(finite, "no NaN or inf at any setting (cases)", cases);
		chk(peak < 4.0, "no runaway at any setting (peak)", peak);
		Denoise d;
		d.prepare(fs);
		std::vector<float> l(sz(fs), 0.0f), r = l;
		run(d, l, r);
		chk(rmsDb(l, 0, l.size()) < -250, "silence in, silence out", rmsDb(l, 0, l.size()));
	}

	return fails;
}

DSPTEST_REGISTER(denoise);
