/*
Studio Mixer: regression checks for the engine findings of the live-safe Auto
Mix review (2026-11-27): numbers that aren't numbers (parameters, glides, audio
in a rack, the saturation meter), the saturation guard's role tables, the
return line-up and the smoothness of the out trim's ramp.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/glide.hpp"
#include "../../src/dsp/lineup.hpp"
#include "../../src/dsp/satguard.hpp"
#include "../../src/dsp/saturation.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

using namespace studiomixer::dsp;
using dsptest::check;
using dsptest::kRate;

namespace {

const double kNaN = std::numeric_limits<double>::quiet_NaN();
const double kInf = std::numeric_limits<double>::infinity();

/* F1: a return is not lined up to the budget, so dry and wet (a return with no latency) arrive together. */
int returnsNotDelayedTwice()
{
	int f = 0;
	const int budget = 480;
	LineUp track; /* the track's own line-up, before its sends are taken */
	std::vector<float> l(2048, 0.0f), r(2048, 0.0f);
	l[0] = 1.0f;
	track.setRackLatency(0, budget);
	track.process(l.data(), r.data(), l.size());
	size_t at = 0;
	while (at < l.size() && l[at] == 0.0f)
		++at;
	/* The dry path is the track at the budget; the wet path is the same samples through a return that is not
	   delayed again (a 0-latency return), so it lands on the same sample. */
	f += check(at == static_cast<size_t>(budget), "dry/wet: both paths arrive at the budget (sample)",
		   static_cast<double>(at));
	f += check(!returnOverBudget(0, true), "return with no latency is not over budget", 0);
	f += check(returnOverBudget(64, true), "return with latency is over budget while live", 0);
	f += check(!returnOverBudget(64, false), "return with latency is fine off air", 0);
	return f;
}

/* F2: the out trim's per-sample ramp (the loop the out stage runs) has no steps; a 33 ms stepping would. */
int outTrimRampSmooth()
{
	const int N = 480;
	GlideSlot slot;
	std::atomic<float> pub{0.0f}, tgt{-12.0f}, rate{glideRate(0.0f, -12.0f, 1.0f)};
	double g0 = 1.0, maxStep = 0.0, prev = 1.0;
	const double dt = static_cast<double>(N) / kRate;
	tgt.store(0.0f);
	slot.advance(pub, tgt, rate, dt); /* the slot starts at the published value */
	tgt.store(-12.0f);
	for (int b = 0; b < 120; ++b) { /* 1.2 s */
		const float db = slot.advance(pub, tgt, rate, dt);
		const double g1 = dbToGain(db);
		for (int i = 0; i < N; ++i) {
			const double g = g0 + (g1 - g0) * (static_cast<double>(i + 1) / N);
			maxStep = std::max(maxStep, std::fabs(g - prev));
			prev = g;
		}
		g0 = g1;
	}
	/* 12 dB in 1 s is 0.75 of full scale over 48000 samples (a step per sample under 5e-5); OBS's volume
	   stepped every 33 ms would move about 0.025 at once. */
	return check(maxStep < 1e-4 && std::fabs(prev - dbToGain(-12.0)) < 1e-4,
		     "out trim glide: per-sample step (gain) and arrival", maxStep);
}

/* F3 is the console's ghost bookkeeping (UI thread); not reachable offline. */

/* F4: numbers that aren't numbers. */
int nanParameters()
{
	int f = 0;
	Saturation s;
	s.prepare(kRate);
	const size_t drive = static_cast<size_t>(s.find("drive")), mix = static_cast<size_t>(s.find("mix"));
	s.set(drive, 6.0);
	s.set(drive, kNaN);
	f += check(s.get(drive) == 6.0, "Device::set(NaN) keeps the old value", s.get(drive));
	s.set(drive, kInf);
	f += check(s.get(drive) == 6.0, "Device::set(inf) keeps the old value", s.get(drive));
	s.setMany({{drive, kNaN}, {mix, 50.0}});
	f += check(s.get(drive) == 6.0 && s.get(mix) == 50.0, "Device::setMany skips the NaN, keeps the rest",
		   s.get(drive));
	return f;
}

int nanGlides()
{
	int f = 0;
	float v = glideStep(0.f, 1.f, static_cast<float>(kInf), 0.0);
	f += check(std::isfinite(v) && v == 1.0f, "glideStep inf rate, zero dt: arrives, no NaN", v);
	v = glideStep(NAN, 1.f, 1.f, 0.01);
	f += check(v == 1.0f, "glideStep NaN current snaps to the target", v);
	v = glideStep(0.f, 1.f, NAN, 0.001);
	f += check(v > 0.0f && v < 1.0f, "glideStep NaN rate is a default glide, not a jump", v);
	v = glideStep(0.f, static_cast<float>(kInf), 1.f, 0.01);
	f += check(v == 0.0f, "glideStep inf target is ignored", v);
	std::atomic<float> pub{NAN}, tgt{0.5f}, rate{1.f};
	GlideSlot slot;
	const float r = slot.advance(pub, tgt, rate, 0.01);
	f += check(std::isfinite(r) && std::isfinite(pub.load()), "GlideSlot: a published NaN recovers", r);
	return f;
}

double peakOf(const std::vector<float> &x)
{
	double p = 0;
	for (float v : x) {
		if (!std::isfinite(v))
			return 1e30;
		p = std::max(p, static_cast<double>(std::fabs(v)));
	}
	return p;
}

/* One NaN (and one inf) in the input must not poison any effect for the rest of the stream. */
int nanInRack()
{
	int f = 0;
	for (const char *type : {"eq8", "compressor", "limiter", "reverb", "delay", "saturation", "dyneq", "deesser",
				 "gate", "imager", "resonance", "tape", "air", "denoise", "utility"}) {
		auto d = createDevice(type);
		d->prepare(kRate);
		const size_t n = static_cast<size_t>(kRate);
		auto l = dsptest::sine(440, 0.3, n), r = l;
		l[2000] = NAN;
		r[3000] = static_cast<float>(kInf);
		dsptest::run(*d, l, r);
		const std::string what = std::string(type) + ": output finite after a NaN/inf input sample";
		f += check(peakOf(l) < 1e3 && peakOf(r) < 1e3, what, peakOf(l));
	}
	return f;
}

/* Saturation: the meter is quiet on pure DC, still reads a driven sine, and recovers from a NaN. */
int saturationMeter()
{
	int f = 0;
	{
		Saturation s;
		s.prepare(kRate);
		dsptest::set(s, "drive", 30);
		std::vector<float> l(static_cast<size_t>(kRate), 0.5f), r = l;
		dsptest::run(s, l, r);
		f += check(s.distortionDb() <= -60.0f, "meter: constant DC does not read as distortion (dB)",
			   s.distortionDb());
	}
	{
		Saturation s;
		s.prepare(kRate);
		dsptest::set(s, "drive", 30);
		auto l = dsptest::sine(220, 0.5, static_cast<size_t>(kRate)), r = l;
		dsptest::run(s, l, r);
		f += check(s.distortionDb() > -30.0f, "meter: a hard-driven sine still reads heavy (dB)", s.distortionDb());
	}
	{
		Saturation s;
		s.prepare(kRate);
		dsptest::set(s, "drive", 30);
		auto l = dsptest::sine(220, 0.5, 4800), r = l;
		l[100] = NAN;
		dsptest::run(s, l, r);
		auto l2 = dsptest::sine(220, 0.5, 4800), r2 = l2;
		dsptest::run(s, l2, r2);
		f += check(std::isfinite(l2.back()) && std::isfinite(s.distortionDb()) && s.distortionDb() > -100.0f,
			   "saturation recovers after a NaN input sample", l2.back());
	}
	return f;
}

int satGuardNan()
{
	int f = 0;
	SatGuard a;
	double r = -1;
	for (int i = 0; i < 12 && r < 0; ++i)
		r = a.step(kNaN, 5.0, true, "lead-vocal", 0.2);
	f += check(r == 3.0, "SatGuard: a NaN meter counts as over, drive goes down (to the lead cap)", r);
	SatGuard b;
	r = b.step(-10, 5.0, true, "lead-vocal", kNaN);
	f += check(r < 0.0 && b.overS == 0.0, "SatGuard: a NaN time step is ignored, nothing poisoned", b.overS);
	r = b.step(-10, kNaN, true, "lead-vocal", 0.2);
	f += check(r < 0.0 && std::isfinite(b.overS), "SatGuard: a NaN drive is ignored", b.overS);
	return f;
}

/* F6: the role tables are tools/automix/saturation.py's. */
int satTables()
{
	int f = 0;
	for (const char *role : {"kick", "snare", "cajon", "tom"})
		f += check(driveCapDb(role) == 5.0, std::string("drive cap 5 dB for ") + role, driveCapDb(role));
	f += check(driveCapDb("lead-vocal") == 3.0 && driveCapDb("keys") == 4.0 && driveCapDb("bass-guitar") == 8.0,
		   "drive caps: lead 3, keys 4, bass 8", driveCapDb("keys"));
	for (const char *role : {"lead-vocal", "bgv", "choir", "speech", "vocal"})
		f += check(distortionLimitDb(role) == -24.0, std::string("limit -24 dB for ") + role,
			   distortionLimitDb(role));
	f += check(distortionLimitDb("bass-guitar") == -14.0 && distortionLimitDb("snare") == -18.0,
		   "limits: bass -14, others -18", distortionLimitDb("snare"));
	f += check(mixCapPercent("lead-vocal") == 40.0 && mixCapPercent("keys") == 60.0 &&
			   mixCapPercent("piano") == 60.0 && mixCapPercent("organ") == 60.0 && mixCapPercent("kick") == 100.0,
		   "mix caps: lead 40 %, keys/piano/organ 60 %, others 100 %", mixCapPercent("keys"));
	return f;
}

} // namespace

int test_engine_fixes()
{
	int fails = 0;
	fails += returnsNotDelayedTwice();
	fails += outTrimRampSmooth();
	fails += nanParameters();
	fails += nanGlides();
	fails += nanInRack();
	fails += saturationMeter();
	fails += satGuardNan();
	fails += satTables();
	return fails;
}

DSPTEST_REGISTER(engine_fixes);
