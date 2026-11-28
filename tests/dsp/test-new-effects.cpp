/*
Studio Mixer: offline checks for the Gate, Imager and Resonance devices.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/gate.hpp"
#include "../../src/dsp/imager.hpp"
#include "../../src/dsp/resonance.hpp"

#include <algorithm>
#include <array>
#include <random>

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

} // namespace

int test_new_effects()
{
	const double fs = kRate;
	int fails = 0;
	auto chk = [&](bool ok, const std::string &what, double v) { fails += check(ok, what, v); };
	std::mt19937 rng(1);
	std::normal_distribution<double> nd(0, 1);
	auto sz = [](double x) { return static_cast<size_t>(x); };

	/* ---------- Gate ---------- */
	{
		Gate g;
		g.prepare(fs);
		setp(g, "threshold", -40);
		setp(g, "floor", -60);
		setp(g, "hold", 30);
		setp(g, "release", 50);
		const size_t n = sz(fs * 0.6);
		std::vector<float> l(n), r(n);
		for (size_t i = 0; i < n; ++i) {
			const double amp = (static_cast<double>(i) < fs * 0.2) ? 0.1 : 0.001; /* -20 dBFS then -60 dBFS */
			l[i] = r[i] = static_cast<float>(amp * std::sin(2 * kPi * 1000 * static_cast<double>(i) / fs));
		}
		auto in = l;
		run(g, l, r);
		chk(std::abs(rmsDb(l, 4800, 9600) - rmsDb(in, 4800, 9600)) < 0.1, "gate open: level unchanged (dB)",
		    rmsDb(l, 4800, 9600) - rmsDb(in, 4800, 9600));
		const double closed = rmsDb(l, sz(fs * 0.45), n) - rmsDb(in, sz(fs * 0.45), n);
		chk(closed < -55, "gate closed: quiet part down to floor (dB)", closed);
		const double during = rmsDb(l, sz(fs * 0.2) + 48, sz(fs * 0.2) + 1200) -
				      rmsDb(in, sz(fs * 0.2) + 48, sz(fs * 0.2) + 1200);
		chk(during > -1, "hold keeps the first 25 ms after the fall (dB)", during);

		/* Hysteresis: a level wobbling +-1 dB around threshold doesn't chatter. */
		for (const double ret : {3.0, 0.0}) {
			Gate h;
			h.prepare(fs);
			setp(h, "threshold", -30);
			setp(h, "return", ret);
			setp(h, "hold", 0);
			std::vector<float> a(n), b(n);
			int flips = 0;
			bool last = false;
			for (size_t i = 0; i < n; ++i) {
				const double t = static_cast<double>(i);
				const double db = -30 + std::sin(2 * kPi * 8 * t / fs) * 1.0;
				a[i] = b[i] = static_cast<float>(dbToGain(db) * std::sin(2 * kPi * 200 * t / fs));
			}
			for (size_t i = 0; i + 48 <= n; i += 48) {
				h.process(&a[i], &b[i], 48);
				if (h.isOpen() != last)
					++flips, last = h.isOpen();
			}
			if (ret > 0)
				chk(flips <= 1, "hysteresis 3 dB: open/close changes on a +-1 dB wobble", flips);
			else
				chk(flips > 4, "(control) return 0 dB does chatter", flips);
		}

		/* Lookahead: a hit from silence keeps its first peak. */
		for (const double look : {0.0, 2.0}) {
			Gate k;
			k.prepare(fs);
			setp(k, "threshold", -30);
			setp(k, "floor", -80);
			setp(k, "attack", 0.5);
			setp(k, "lookahead", look);
			std::vector<float> x(9600, 0.0f), y(9600, 0.0f);
			for (size_t i = 4800; i < 4800 + 480; ++i) {
				const double t = static_cast<double>(i - 4800);
				x[i] = y[i] = static_cast<float>(0.5 * std::exp(-t / 100.0) * std::sin(2 * kPi * 2000 * t / fs + 1.0));
			}
			auto ref = x;
			run(k, x, y);
			const int lat = k.latency();
			double e0 = 0, e1 = 0;
			for (size_t i = 4800; i < 4800 + 96; ++i) {
				e0 += static_cast<double>(ref[i]) * ref[i];
				e1 += static_cast<double>(x[i + static_cast<size_t>(lat)]) * x[i + static_cast<size_t>(lat)];
			}
			const double loss = 10 * std::log10(e1 / e0);
			if (look == 0)
				chk(loss < -1.0, "no lookahead: first 2 ms of a hit lost (dB)", loss);
			else
				chk(loss > -0.5 && lat == 96, "2 ms lookahead: first 2 ms kept, latency 96 (dB)", loss);
		}
		/* Key low cut: a 60 Hz hum at -30 dB doesn't open it with key low cut 300 Hz. */
		Gate s;
		s.prepare(fs);
		setp(s, "threshold", -36);
		setp(s, "sclowcut", 300);
		std::vector<float> x(n), y(n);
		for (size_t i = 0; i < n; ++i)
			x[i] = y[i] = static_cast<float>(0.03 * std::sin(2 * kPi * 60 * static_cast<double>(i) / fs));
		run(s, x, y);
		chk(!s.isOpen(), "key low cut 300 Hz: 60 Hz hum keeps it shut", s.isOpen());
	}

	/* ---------- Imager ---------- */
	{
		const size_t n = sz(fs);
		std::vector<float> l(n), r(n);
		double lp = 0;
		for (size_t i = 0; i < n; ++i) {
			const double c = nd(rng), u = nd(rng);
			lp = 0.9 * lp + 0.1 * c;
			l[i] = static_cast<float>(0.1 * (c + 0.5 * u));
			r[i] = static_cast<float>(0.1 * (c - 0.5 * u) + 0.05 * lp);
		}
		for (const auto &cfg : std::vector<std::array<double, 3>>{{150, 1, 80}, {0, 0, 0}, {100, 1, 100}, {200, 0, 50}}) {
			Imager im;
			im.prepare(fs);
			setp(im, "width", cfg[0]);
			setp(im, "bassmono", cfg[1]);
			setp(im, "widen", cfg[2]);
			auto a = l, b = r;
			run(im, a, b);
			double worst = 0;
			for (size_t i = 0; i < n; ++i)
				worst = std::max(worst, static_cast<double>(std::abs((a[i] + b[i]) - (l[i] + r[i]))));
			char what[96];
			std::snprintf(what, sizeof what, "imager w%.0f bass%.0f widen%.0f: mono sum unchanged (max err)", cfg[0],
				      cfg[1], cfg[2]);
			chk(worst < 1e-5, what, worst);
			if (cfg[0] == 0 && cfg[2] == 0) {
				double d = 0;
				for (size_t i = 1000; i < n; ++i)
					d = std::max(d, static_cast<double>(std::abs(a[i] - b[i])));
				chk(d < 1e-6, "imager width 0: L == R", d);
			}
		}
		/* Widen on a mono source: correlation falls below 1. */
		Imager im;
		im.prepare(fs);
		setp(im, "widen", 100);
		std::vector<float> a(n), b(n);
		for (size_t i = 0; i < n; ++i)
			a[i] = b[i] = static_cast<float>(0.1 * nd(rng));
		run(im, a, b);
		chk(im.meter[0].load() < 0.6, "imager widen 100 on mono noise: correlation", im.meter[0].load());
		/* Bass mono: side below 120 Hz removed. */
		Imager bm;
		bm.prepare(fs);
		setp(bm, "bassmono", 1);
		std::vector<float> x(n), y(n);
		for (size_t i = 0; i < n; ++i) {
			x[i] = static_cast<float>(0.1 * std::sin(2 * kPi * 40 * static_cast<double>(i) / fs));
			y[i] = -x[i];
		}
		run(bm, x, y);
		std::vector<float> side(n);
		for (size_t i = 0; i < n; ++i)
			side[i] = 0.5f * (x[i] - y[i]);
		const double cut = rmsDb(side, n / 2, n) - (-23.01);
		chk(cut < -24, "imager bass mono: 40 Hz side cut (dB)", cut);
		/* and a 1 kHz side passes */
		Imager bp;
		bp.prepare(fs);
		setp(bp, "bassmono", 1);
		for (size_t i = 0; i < n; ++i) {
			x[i] = static_cast<float>(0.1 * std::sin(2 * kPi * 1000 * static_cast<double>(i) / fs));
			y[i] = -x[i];
		}
		run(bp, x, y);
		for (size_t i = 0; i < n; ++i)
			side[i] = 0.5f * (x[i] - y[i]);
		const double pass = rmsDb(side, n / 2, n) - (-23.01);
		chk(std::abs(pass) < 0.1, "imager bass mono: 1 kHz side kept (dB)", pass);
	}

	/* ---------- Resonance ---------- */
	{
		const size_t n = sz(fs * 3);
		std::vector<float> l(n), r(n);
		/* Pink-ish noise (filtered white) plus a ringing 2.5 kHz tone. */
		double b0 = 0, b1 = 0, b2 = 0;
		std::vector<float> noise(n), tone(n);
		for (size_t i = 0; i < n; ++i) {
			const double w = nd(rng);
			b0 = 0.99765 * b0 + w * 0.0990460;
			b1 = 0.96300 * b1 + w * 0.2965164;
			b2 = 0.57000 * b2 + w * 1.0526913;
			noise[i] = static_cast<float>(0.03 * (b0 + b1 + b2 + w * 0.1848));
			tone[i] = static_cast<float>(0.1 * std::sin(2 * kPi * 2500 * static_cast<double>(i) / fs));
			l[i] = r[i] = noise[i] + tone[i];
		}
		/* Null test: depth 0 rebuilds the input exactly, latency samples late. */
		{
			Resonance z;
			z.prepare(fs);
			setp(z, "depth", 0);
			auto a = l, b = r;
			run(z, a, b);
			const size_t lat = static_cast<size_t>(z.latency());
			double err = 0, sig = 0;
			for (size_t i = lat + 4096; i < n; ++i) {
				err += std::pow(static_cast<double>(a[i]) - l[i - lat], 2);
				sig += static_cast<double>(l[i - lat]) * l[i - lat];
			}
			chk(10 * std::log10(err / sig) < -100 && lat == 1024, "resonance depth 0: null vs input (dB), latency 1024",
			    10 * std::log10(err / sig + 1e-30));
		}
		/* Cut the tone, leave the noise. */
		Resonance s;
		s.prepare(fs);
		setp(s, "depth", 12);
		setp(s, "sensitivity", 60);
		auto a = l, b = r;
		run(s, a, b);
		const size_t lat = static_cast<size_t>(s.latency());
		/* Measure tone vs noise via correlation projection on the last 2 s. */
		auto project = [&](const std::vector<float> &y, const std::vector<float> &ref) {
			double num = 0, den = 0;
			for (size_t i = n / 3; i < n - lat; ++i) {
				num += static_cast<double>(y[i + lat]) * ref[i];
				den += static_cast<double>(ref[i]) * ref[i];
			}
			return num / den;
		};
		const double toneGain = project(a, tone);
		chk(gainToDb(toneGain) < -8, "resonance: 2.5 kHz ringing tone cut (dB)", gainToDb(toneGain));
		/* Noise elsewhere: residual after removing the tone, against the noise. */
		std::vector<float> resid(n, 0.0f);
		for (size_t i = 0; i + lat < n; ++i)
			resid[i] = static_cast<float>(a[i + lat] - toneGain * tone[i]);
		const double nl = rmsDb(resid, n / 3, n - 2048) - rmsDb(noise, n / 3, n - 2048);
		chk(std::abs(nl) < 1.0, "resonance: the noise around it within 1 dB", nl);
		chk(s.meter[0].load() > 6, "resonance: meter shows the cut (dB)", s.meter[0].load());
		/* Delta: plays roughly the tone it took out. */
		Resonance dlt;
		dlt.prepare(fs);
		setp(dlt, "depth", 12);
		setp(dlt, "sensitivity", 60);
		setp(dlt, "delta", 1);
		auto c = l, d = r;
		run(dlt, c, d);
		const double dt = project(c, tone);
		chk(std::abs(dt + toneGain - 1) < 0.02, "resonance delta + output = input (tone part)", dt + toneGain);
		/* Stereo kept apart: L only signal stays in L. */
		Resonance st;
		st.prepare(fs);
		auto e = l;
		std::vector<float> f(n, 0.0f);
		run(st, e, f);
		chk(rmsDb(f, 4096, n) < -100, "resonance: silent right stays silent (dB)", rmsDb(f, 4096, n));
	}
	return fails;
}

DSPTEST_REGISTER(new_effects);
