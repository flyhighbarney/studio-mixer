/*
Studio Mixer: offline checks for the Tape device (response by speed, harmonics,
aliasing, auto gain, wow and flutter, hiss, null test).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/tape.hpp"

#include <algorithm>
#include <cmath>
#include <random>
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

/* A tape that does nothing but delay: sat off, no wobble, flat head, no loss, no hiss. */
void makeFlat(Tape &t)
{
	setp(t, "drive", 0);
	setp(t, "wow", 0);
	setp(t, "flutter", 0);
	setp(t, "hiss", -90);
	setp(t, "bump", 0);
	setp(t, "loss", 0);
	setp(t, "mix", 100);
}

/* Both channels the same; returns the left output. */
std::vector<float> render(Tape &t, const std::vector<float> &in)
{
	std::vector<float> l = in, r = in;
	run(t, l, r);
	return l;
}

/* Amplitude of a sine of the given frequency in x[a, b) (least squares on sin and cos). */
double toneAmp(const std::vector<float> &x, double hz, size_t a, size_t b, double fs = kRate)
{
	double sc = 0, ss = 0;
	for (size_t i = a; i < b; ++i) {
		const double ph = 2.0 * kPi * hz * static_cast<double>(i) / fs;
		sc += x[i] * std::cos(ph);
		ss += x[i] * std::sin(ph);
	}
	const double n = static_cast<double>(b - a);
	return 2.0 * std::sqrt(sc * sc + ss * ss) / n;
}

double ampDb(double a)
{
	return 20.0 * std::log10(a + 1e-12);
}

/* Steady-state gain in dB of the tape at one frequency (tone at -20 dBFS, last second of three). */
double gainAt(Tape &t, double hz)
{
	const size_t n = sz(kRate * 3);
	std::vector<float> in = dsptest::sine(hz, 0.1, n);
	const std::vector<float> out = render(t, in);
	return ampDb(toneAmp(out, hz, sz(kRate * 2), n)) - ampDb(0.1);
}

/* Level of everything except the fundamental, relative to it (dB), in the last second. */
double residualDb(const std::vector<float> &x, double hz, size_t a, size_t b)
{
	double sc = 0, ss = 0;
	for (size_t i = a; i < b; ++i) {
		const double ph = 2.0 * kPi * hz * static_cast<double>(i) / kRate;
		sc += x[i] * std::cos(ph);
		ss += x[i] * std::sin(ph);
	}
	const double n = static_cast<double>(b - a);
	const double ac = 2.0 * sc / n, as = 2.0 * ss / n;
	double res = 0;
	for (size_t i = a; i < b; ++i) {
		const double ph = 2.0 * kPi * hz * static_cast<double>(i) / kRate;
		const double d = x[i] - ac * std::cos(ph) - as * std::sin(ph);
		res += d * d;
	}
	const double fund = 0.5 * (ac * ac + as * as);
	return 10.0 * std::log10(res / n / fund + 1e-30);
}

/* Instantaneous frequency by the spacing of rising zero crossings (linear interpolation); returns the
   min and max over the span, smoothed over 4 cycles. */
void freqSpan(const std::vector<float> &x, size_t a, size_t b, double &lo, double &hi)
{
	std::vector<double> cross;
	for (size_t i = a + 1; i < b; ++i)
		if (x[i - 1] < 0.0f && x[i] >= 0.0f)
			cross.push_back(static_cast<double>(i - 1) + static_cast<double>(-x[i - 1]) / static_cast<double>(x[i] - x[i - 1]));
	lo = 1e9, hi = -1e9;
	const size_t k = 4;
	for (size_t i = k; i < cross.size(); ++i) {
		const double f = kRate * static_cast<double>(k) / (cross[i] - cross[i - k]);
		lo = std::min(lo, f), hi = std::max(hi, f);
	}
}

} // namespace

int test_tape()
{
	const double fs = kRate;
	int fails = 0;
	auto chk = [&](bool ok, const std::string &what, double v) { fails += check(ok, what, v); };
	std::mt19937 rng(7);
	std::normal_distribution<double> nd(0, 1);

	/* ---------- latency and the pure-delay null test ---------- */
	{
		Tape t;
		t.prepare(fs);
		makeFlat(t);
		const int lat = t.latency();
		chk(lat == Tape::oversamplingDelay() + static_cast<int>(std::lround(0.003 * fs)), "latency = oversampling + 3 ms",
		    lat);
		const size_t n = sz(fs * 1.5);
		std::vector<float> in(n);
		for (size_t i = 0; i < n; ++i)
			in[i] = static_cast<float>(0.2 * nd(rng));
		const auto out = render(t, in);
		double err = 0, ref = 0;
		const size_t L = static_cast<size_t>(lat);
		for (size_t i = L; i < n; ++i) {
			const double d = static_cast<double>(out[i]) - static_cast<double>(in[i - L]);
			err += d * d;
			ref += static_cast<double>(in[i - L]) * in[i - L];
		}
		const double null = 10.0 * std::log10(err / ref + 1e-30);
		chk(null < -100, "flat tape = input delayed by latency (null dB)", null);

		/* Mix 0 is the same, whatever the other settings do. */
		Tape u;
		u.prepare(fs);
		setp(u, "drive", 24);
		setp(u, "wow", 100);
		setp(u, "flutter", 100);
		setp(u, "hiss", -30);
		setp(u, "mix", 0);
		const auto out2 = render(u, in);
		err = 0;
		for (size_t i = L; i < n; ++i) {
			const double d = static_cast<double>(out2[i]) - static_cast<double>(in[i - L]);
			err += d * d;
		}
		const double null2 = 10.0 * std::log10(err / ref + 1e-30);
		chk(null2 < -100, "mix 0 = dry delayed by latency (null dB)", null2);

		Tape o;
		o.prepare(fs);
		makeFlat(o);
		setp(o, "output", 6.0);
		const auto out3 = render(o, dsptest::sine(1000, 0.1, sz(fs)));
		chk(std::abs(rmsDb(out3, sz(fs * 0.5), sz(fs)) - rmsDb(dsptest::sine(1000, 0.1, sz(fs)), sz(fs * 0.5), sz(fs)) - 6.0) < 0.01,
		    "output +6 dB (dB error)", rmsDb(out3, sz(fs * 0.5), sz(fs)) - rmsDb(dsptest::sine(1000, 0.1, sz(fs)), sz(fs * 0.5), sz(fs)) - 6.0);
	}

	/* ---------- no NaN, no runaway at any setting ---------- */
	{
		bool finite = true;
		double peak = 0;
		for (int speed = 0; speed < 3; ++speed)
			for (double drive : {0.0, 12.0, 24.0})
				for (double bias : {0.0, 50.0, 100.0})
					for (double wf : {0.0, 100.0}) {
						Tape t;
						t.prepare(fs);
						setp(t, "speed", speed);
						setp(t, "drive", drive);
						setp(t, "bias", bias);
						setp(t, "wow", wf);
						setp(t, "flutter", wf);
						setp(t, "hiss", wf > 0 ? -30 : -90);
						setp(t, "auto_gain", speed == 1 ? 0 : 1);
						setp(t, "bump", 200);
						setp(t, "wow_rate", wf > 0 ? 2 : 0.5);
						setp(t, "flutter_rate", wf > 0 ? 20 : 5);
						const size_t n = sz(fs * 0.7);
						std::vector<float> l(n), r(n);
						for (size_t i = 0; i < n; ++i) {
							const double s = (i < n / 3) ? 0.0 : (i < 2 * n / 3 ? 1.5 * nd(rng) : 0.9 * std::sin(0.3 * static_cast<double>(i)));
							l[i] = static_cast<float>(s);
							r[i] = static_cast<float>(-s);
						}
						run(t, l, r, 137);
						for (size_t i = 0; i < n; ++i) {
							if (!std::isfinite(l[i]) || !std::isfinite(r[i]))
								finite = false;
							peak = std::max({peak, static_cast<double>(std::abs(l[i])), static_cast<double>(std::abs(r[i]))});
						}
					}
		chk(finite, "no NaN or inf at any setting", 0);
		chk(peak < 12.0, "no runaway at any setting (peak)", peak);
		/* silence in, silence out with hiss off */
		Tape s;
		s.prepare(fs);
		std::vector<float> l(sz(fs * 0.3), 0.0f), r = l;
		run(s, l, r);
		chk(rmsDb(l, 0, l.size()) < -250, "silence in, silence out (hiss off)", rmsDb(l, 0, l.size()));
	}

	/* ---------- head bump and gap loss by speed ---------- */
	{
		double lossAt12k[3] = {0, 0, 0};
		for (int speed = 0; speed < 3; ++speed) {
			Tape t;
			t.prepare(fs);
			setp(t, "speed", speed);
			setp(t, "drive", 0);
			const double fb = Tape::bumpHz(speed), want = Tape::bumpDb(speed);
			const double ref = gainAt(t, 1000.0);
			const double atBump = gainAt(t, fb) - ref;
			const std::string tag = std::string(speed == 0 ? "7.5" : speed == 1 ? "15" : "30") + " ips";
			chk(std::abs(atBump - want) < 0.4, "head bump at its frequency, " + tag + " (dB, designed " +
			                                      std::to_string(want).substr(0, 3) + ")",
			    atBump);
			const double below = gainAt(t, fb / 3.0) - ref;
			const double above = gainAt(t, fb * 3.0) - ref;
			chk(atBump - below > 0.5 * want && atBump - above > 0.5 * want, "bump is a bell: lower either side, " + tag,
			    std::min(atBump - below, atBump - above));
			const double dipAt = gainAt(t, fb * 2.6) - ref;
			chk(dipAt < 0.5 * want, "dip above the bump, " + tag + " (dB)", dipAt);
			lossAt12k[speed] = gainAt(t, 12000.0) - ref;
			chk(std::abs(ref) < 0.1, "1 kHz is flat to 0.1 dB, " + tag, ref);
		}
		chk(lossAt12k[0] < lossAt12k[1] - 1.0 && lossAt12k[1] < lossAt12k[2] - 0.5, "HF loss falls with speed (12 kHz dB)",
		    lossAt12k[0]);
		chk(lossAt12k[0] < -2.0 && lossAt12k[2] > -1.5, "12 kHz: 7.5 ips down >2 dB, 30 ips within 1.5 dB",
		    lossAt12k[2]);

		/* Bias darker; Loss 0 leaves the highs alone; Bump 0 leaves the lows alone. */
		Tape b0, b1, flat;
		for (Tape *t : {&b0, &b1, &flat}) {
			t->prepare(fs);
			setp(*t, "drive", 0);
		}
		setp(b0, "bias", 0);
		setp(b1, "bias", 100);
		const double hi0 = gainAt(b0, 12000), hi1 = gainAt(b1, 12000);
		chk(hi0 > hi1 + 1.0, "more bias is darker (12 kHz dB, low bias minus high bias)", hi0 - hi1);
		setp(flat, "loss", 0);
		setp(flat, "bump", 0);
		const double ref = gainAt(flat, 1000);
		chk(std::abs(gainAt(flat, 12000) - ref) < 0.05 && std::abs(gainAt(flat, 55) - ref) < 0.05,
		    "Bump 0 and Loss 0 are flat (dB)", gainAt(flat, 12000) - ref);
	}

	/* ---------- harmonics rise with drive ---------- */
	{
		auto harmonics = [&](double drive, double bias, double &h2, double &h3) {
			Tape t;
			t.prepare(fs);
			setp(t, "drive", drive);
			setp(t, "bias", bias);
			setp(t, "auto_gain", 0);
			const size_t n = sz(fs * 2);
			const auto out = render(t, dsptest::sine(1000, 0.3, n));
			const double f = toneAmp(out, 1000, sz(fs), n);
			h2 = ampDb(toneAmp(out, 2000, sz(fs), n)) - ampDb(f);
			h3 = ampDb(toneAmp(out, 3000, sz(fs), n)) - ampDb(f);
		};
		double h2a, h3a, h2b, h3b, h2c, h3c, h2z, h3z;
		harmonics(0, 50, h2z, h3z);
		harmonics(6, 50, h2a, h3a);
		harmonics(12, 50, h2b, h3b);
		harmonics(18, 50, h2c, h3c);
		chk(h3z < -90 && h2z < -90, "drive 0: no harmonics (H3 dB)", h3z);
		chk(h3b > h3a + 3.0 && h3c > h3b + 1.0, "H3 grows with drive (6/12/18 dB drive: H3 dB at 18)", h3c);
		chk(h2c > -45.0 && h2c < -6.0, "H2 present at high drive (asymmetric curve, dB)", h2c);
		chk(h2b > h2a + 2.0, "H2 grows with drive (dB, 12 minus 6)", h2b - h2a);
		double lowH2, lowH3, highH2, highH3;
		harmonics(12, 0, lowH2, lowH3);
		harmonics(12, 100, highH2, highH3);
		chk(lowH3 > highH3 + 2.0, "less bias is dirtier (H3 dB difference)", lowH3 - highH3);
		/* Highs saturate earlier (pre-emphasis): the same level at 8 kHz makes more distortion than at 200 Hz.
		   Compare compression of a loud tone: gain drop relative to a quiet one. */
		auto compression = [&](double hz) {
			Tape t;
			t.prepare(fs);
			setp(t, "drive", 24);
			setp(t, "auto_gain", 0);
			setp(t, "loss", 0);
			setp(t, "bump", 0);
			const size_t n = sz(fs * 2);
			const auto loud = render(t, dsptest::sine(hz, 0.3, n));
			Tape q;
			q.prepare(fs);
			setp(q, "drive", 24);
			setp(q, "auto_gain", 0);
			setp(q, "loss", 0);
			setp(q, "bump", 0);
			const auto quiet = render(q, dsptest::sine(hz, 0.01, n));
			return ampDb(toneAmp(quiet, hz, sz(fs), n) / 0.01) - ampDb(toneAmp(loud, hz, sz(fs), n) / 0.3);
		};
		const double cLow = compression(200), cHigh = compression(6000);
		chk(cHigh > cLow + 1.0, "highs compress earlier than lows (dB more at 6 kHz)", cHigh - cLow);
		/* small signals at unity gain even at high drive */
		Tape t;
		t.prepare(fs);
		setp(t, "drive", 24);
		setp(t, "auto_gain", 0);
		setp(t, "loss", 0);
		setp(t, "bump", 0);
		const auto out = render(t, dsptest::sine(1000, 0.002, sz(fs * 2)));
		const double small = ampDb(toneAmp(out, 1000, sz(fs), sz(fs * 2)) / 0.002);
		chk(std::abs(small) < 0.3, "small-signal gain is unity at drive 24 (dB)", small);
	}

	/* ---------- aliasing ---------- */
	{
		double worst = -200;
		for (double amp : {0.1, 0.3, 0.5, 0.7}) {
			Tape t;
			t.prepare(fs);
			setp(t, "drive", 24);
			setp(t, "bias", 0);
			setp(t, "auto_gain", 0);
			const size_t n = sz(fs * 2);
			const auto out = render(t, dsptest::sine(15000, amp, n));
			worst = std::max(worst, residualDb(out, 15000, sz(fs), n));
		}
		chk(worst < -60.0, "aliasing of 15 kHz at max drive, levels to -3 dBFS (dB re fundamental)", worst);
		Tape t;
		t.prepare(fs);
		setp(t, "drive", 24);
		setp(t, "auto_gain", 0);
		const size_t n = sz(fs * 2);
		const auto out = render(t, dsptest::sine(9000, 0.7, n));
		const double r9 = residualDb(out, 9000, sz(fs), n);
		/* 9 kHz: the 3rd harmonic (27 kHz) folds to 21 kHz unless filtered, the 2nd (18 kHz) is real; so only
		   check the folded ones with a loose limit */
		chk(r9 < -3.0, "9 kHz at max drive: harmonics present but finite (residual dB)", r9);
	}

	/* ---------- auto gain ---------- */
	{
		double lo = 1e9, hi = -1e9;
		for (double drive : {0.0, 3.0, 6.0, 12.0, 18.0, 24.0}) {
			Tape t;
			t.prepare(fs);
			setp(t, "drive", drive);
			setp(t, "auto_gain", 1);
			setp(t, "loss", 0);
			setp(t, "bump", 0);
			const size_t n = sz(fs * 4);
			const auto in = dsptest::sine(1000, 0.25, n);
			const auto out = render(t, in);
			const double d = rmsDb(out, sz(fs * 2), n) - rmsDb(in, sz(fs * 2), n);
			lo = std::min(lo, d), hi = std::max(hi, d);
		}
		chk(lo > -1.0 && hi < 1.0, "auto gain keeps level within 1 dB across drive 0-24 (worst dB)",
		    std::abs(lo) > std::abs(hi) ? lo : hi);
		/* and with it off, level does move */
		Tape t;
		t.prepare(fs);
		setp(t, "drive", 24);
		setp(t, "auto_gain", 0);
		const auto in = dsptest::sine(1000, 0.25, sz(fs * 2));
		const auto out = render(t, in);
		chk(std::abs(rmsDb(out, sz(fs), sz(fs * 2)) - rmsDb(in, sz(fs), sz(fs * 2))) > 0.5,
		    "auto gain off: level (dB re input)", rmsDb(out, sz(fs), sz(fs * 2)) - rmsDb(in, sz(fs), sz(fs * 2)));
	}

	/* ---------- wow and flutter ---------- */
	{
		const size_t n = sz(fs * 6);
		const auto in = dsptest::sine(3150, 0.3, n);
		double lo, hi;
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "loss", 0);
			freqSpan(render(t, in), sz(fs), n, lo, hi);
			chk(hi - lo < 0.5, "wow 0, flutter 0: steady 3.15 kHz (Hz spread)", hi - lo);
		}
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "wow", 100);
			freqSpan(render(t, in), sz(fs), n, lo, hi);
			chk(hi - lo > 8.0 && hi - lo < 60.0, "wow 100 %: 3.15 kHz wanders (Hz peak to peak)", hi - lo);
			const double mid = 0.5 * (hi + lo);
			chk(std::abs(mid - 3150) < 5.0, "wow keeps the mean pitch (Hz)", mid);
		}
		double wowHalf;
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "wow", 50);
			freqSpan(render(t, in), sz(fs), n, lo, hi);
			wowHalf = hi - lo;
			chk(wowHalf > 3.0, "wow 50 %: smaller but measurable (Hz peak to peak)", wowHalf);
		}
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "flutter", 100);
			freqSpan(render(t, in), sz(fs), n, lo, hi);
			chk(hi - lo > 8.0 && hi - lo < 80.0, "flutter 100 %: 3.15 kHz wobbles (Hz peak to peak)", hi - lo);
		}
		/* wow is shared: identical channels stay identical; flutter differs a little */
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "wow", 100);
			std::vector<float> l = in, r = in;
			run(t, l, r);
			double d = 0;
			for (size_t i = sz(fs); i < n; ++i)
				d = std::max(d, static_cast<double>(std::abs(l[i] - r[i])));
			chk(d < 1e-6, "wow is shared by both channels (max L-R)", d);
		}
		{
			Tape t;
			t.prepare(fs);
			makeFlat(t);
			setp(t, "flutter", 100);
			std::vector<float> l = in, r = in;
			run(t, l, r);
			double e = 0, ref = 0;
			for (size_t i = sz(fs); i < n; ++i) {
				const double d = static_cast<double>(l[i]) - r[i];
				e += d * d;
				ref += static_cast<double>(l[i]) * l[i];
			}
			const double diff = 10.0 * std::log10(e / ref + 1e-30);
			chk(diff > -60.0 && diff < -5.0, "flutter slightly different L/R (L-R dB re signal)", diff);
		}
	}

	/* ---------- hiss ---------- */
	{
		Tape t;
		t.prepare(fs);
		makeFlat(t);
		setp(t, "hiss", -60);
		std::vector<float> l(sz(fs * 3), 0.0f), r = l;
		run(t, l, r);
		const double hiss = rmsDb(l, sz(fs), l.size());
		chk(std::abs(hiss + 60.0) < 1.0, "hiss at -60 dB: level (dB)", hiss);
		double cross = 0, a = 0, b = 0;
		for (size_t i = sz(fs); i < l.size(); ++i) {
			cross += static_cast<double>(l[i]) * r[i];
			a += static_cast<double>(l[i]) * l[i];
			b += static_cast<double>(r[i]) * r[i];
		}
		chk(std::abs(cross / std::sqrt(a * b)) < 0.2, "hiss is independent left/right (correlation)", cross / std::sqrt(a * b));
		/* pink-ish: more energy below 1 kHz than above, per octave similar */
		double lowE = 0, highE = 0;
		for (size_t i = sz(fs); i < l.size(); ++i) {
			const double x = l[i];
			static double z = 0;
			z += 0.2 * (x - z);
			lowE += z * z;
			highE += (x - z) * (x - z);
		}
		chk(lowE > highE * 0.3 && lowE < highE * 30.0, "hiss spectrum is pink-ish (low/high energy ratio)", lowE / highE);
	}

	/* ---------- switching Drive on and off does not click ---------- */
	{
		Tape t;
		t.prepare(fs);
		makeFlat(t);
		setp(t, "loss", 0);
		const size_t n = sz(fs * 1.0);
		std::vector<float> l = dsptest::sine(1000, 0.3, n), r = l;
		const int block = 480;
		double worst = 0;
		float prev = 0;
		for (size_t i = 0; i < n; i += static_cast<size_t>(block)) {
			if (i == sz(fs * 0.3))
				setp(t, "drive", 12);
			if (i == sz(fs * 0.6))
				setp(t, "drive", 0);
			t.process(&l[i], &r[i], std::min<int>(block, static_cast<int>(n - i)));
			if (i > sz(fs * 0.1))
				for (size_t j = i; j < std::min(n, i + static_cast<size_t>(block)); ++j) {
					worst = std::max(worst, static_cast<double>(std::abs(l[j] - prev)));
					prev = l[j];
				}
			else
				prev = l[std::min(n, i + static_cast<size_t>(block)) - 1];
		}
		chk(worst < 0.12, "turning Drive on and off: no click (max step; sine's own is 0.039)", worst);
	}

	return fails;
}

DSPTEST_REGISTER(tape);
