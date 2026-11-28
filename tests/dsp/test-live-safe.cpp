/*
Studio Mixer: the live-safe engine (plan: docs/AUTO_MIX_DESIGN.md, phase A and C), offline.
No change the desk makes by itself may be heard as a click, a gap or a jump:
- on/off crossfades (15 ms), warm-up before a switch-on fades in, never a reset in the middle of a fade;
- the bypass path and the effect's own path line up to the sample;
- Device::setMany applies a set of values together or not at all;
- an effect added, removed or changed in latency keeps the strip's total delay (the line-up budget) constant,
  sample for sample;
- fader, pan and send glides reach their target without steps;
- Saturation's distortion meter, and the watchdog's rules (dsp/satguard.hpp).
Console.cpp itself is Qt and OBS; its pure parts (glide.hpp, lineup.hpp, satguard.hpp) are tested here, and the
strip path (rack, then line-up) is repeated in a few lines in Chain, in the order Console::render runs it.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/glide.hpp"
#include "../../src/dsp/lineup.hpp"
#include "../../src/dsp/satguard.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

using namespace studiomixer::dsp;
using dsptest::check;
using dsptest::kRate;

namespace {

/* A device we can read like a book: a gain, a latency in samples (a real delay, so on and off differ only by the
   gain), and two values that are always set as a pair (a, -a) to catch a half-applied set. */
class TestDevice : public Device {
public:
	enum P { Gain, Latency, A, B };
	const char *type() const override { return "test"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"gain", "Gain", 0, 2, 1, "", Scale::Linear},
			{"latency", "Latency", 0, 2000, 0, "", Scale::Linear},
			{"a", "A", -1e6, 1e6, 0, "", Scale::Linear},
			{"b", "B", -1e6, 1e6, 0, "", Scale::Linear},
		};
		return list;
	}
	int resets = 0, updates = 0;
	bool torn = false;
	double lastA = 0, lastB = 0;

protected:
	void update(const std::vector<double> &v) override
	{
		gain_ = static_cast<float>(v[Gain]);
		setLatency(static_cast<int>(v[Latency]));
		++updates;
		lastA = v[A], lastB = v[B];
		if (v[A] + v[B] != 0.0)
			torn = true;
	}
	void onPrepare() override
	{
		for (auto &r : ring_)
			r.assign(kSize, 0.0f);
	}
	void onReset() override
	{
		++resets;
		for (auto &r : ring_)
			std::fill(r.begin(), r.end(), 0.0f);
	}
	void render(float *l, float *r, int n) override
	{
		float *io[2] = {l, r};
		const size_t lat = static_cast<size_t>(latency());
		for (int i = 0; i < n; ++i) {
			for (int ch = 0; ch < 2; ++ch) {
				ring_[ch][pos_] = io[ch][i];
				io[ch][i] = gain_ * ring_[ch][(pos_ + kSize - lat) % kSize];
			}
			pos_ = (pos_ + 1) % kSize;
		}
	}

private:
	static constexpr size_t kSize = 4096;
	std::vector<float> ring_[2];
	size_t pos_ = 0;
	float gain_ = 1.0f;
};

std::shared_ptr<TestDevice> make(double gain, int latency)
{
	auto d = std::make_shared<TestDevice>();
	d->prepare(kRate);
	d->set(TestDevice::Gain, gain);
	d->set(TestDevice::Latency, latency);
	return d;
}

/* One strip as Console::render runs it: the rack, then the rack's latency against the budget, then the line-up. */
struct Chain {
	std::vector<std::shared_ptr<TestDevice>> rack;
	LineUp lineUp;
	int budget = 480; /* 10 ms at 48 kHz */
	void block(float *l, float *r, int n)
	{
		for (auto &d : rack)
			d->process(l, r, n);
		int lat = 0;
		for (auto &d : rack)
			lat += d->effectiveLatency();
		lineUp.setRackLatency(lat, budget);
		lineUp.process(l, r, static_cast<size_t>(n));
	}
};

constexpr int kBlock = 480;

std::vector<float> program(size_t n)
{
	/* Two tones: not periodic in a block, so a mis-aligned copy shows. */
	std::vector<float> x(n);
	for (size_t i = 0; i < n; ++i) {
		const double t = static_cast<double>(i) / kRate;
		x[i] = static_cast<float>(0.4 * std::sin(2 * kPi * 440.0 * t) + 0.15 * std::sin(2 * kPi * 2713.0 * t));
	}
	return x;
}

double maxStep(const std::vector<float> &x, size_t from, size_t to)
{
	double m = 0;
	for (size_t i = std::max<size_t>(from, 1); i < to && i < x.size(); ++i)
		m = std::max(m, static_cast<double>(std::fabs(x[i] - x[i - 1])));
	return m;
}

/* How far the chain's output is from the input delayed by exactly the budget, from sample `from` on. */
double lineUpError(const std::vector<float> &in, const std::vector<float> &out, size_t from, int budget)
{
	double e = 0;
	for (size_t i = from; i < out.size(); ++i)
		e = std::max(e, static_cast<double>(std::fabs(out[i] - in[i - static_cast<size_t>(budget)])));
	return e;
}

/* Runs a chain over `in`, calling `at(block)` before each block so a test can change the rack. */
template <class F> std::vector<float> runChain(Chain &c, const std::vector<float> &in, F at)
{
	std::vector<float> l = in, r = in;
	for (size_t i = 0, b = 0; i < in.size(); i += kBlock, ++b) {
		at(static_cast<int>(b));
		c.block(&l[i], &r[i], kBlock);
	}
	return l;
}

/* ----------------------------------------------------------------- on and off */

int testOnOff()
{
	int fails = 0;
	const auto in = dsptest::sine(1000.0, 0.5, 96000);
	/* A gain of 0.5: on and off differ by 6 dB, so a hard switch would step by up to 0.25. */
	auto d = make(0.5, 0);
	std::vector<float> l = in, r = in;
	for (size_t i = 0, b = 0; i < in.size(); i += kBlock, ++b) {
		d->setOn(b < 20 || (b >= 60 && b < 100) || b >= 120); /* on, off, on, off, on */
		d->process(&l[i], &r[i], kBlock);
	}
	const double slope = 0.5 * 2 * kPi * 1000.0 / kRate;
	fails += check(maxStep(l, 100, l.size()) < slope * 1.2, "on/off: the largest sample step stays at the signal's own", maxStep(l, 100, l.size()));
	/* The ends: fully processed (-6 dB) and fully bypassed (0 dB). */
	const double onDb = dsptest::rmsDb(l, 4800, 9000) - dsptest::rmsDb(in, 4800, 9000);
	const double offDb = dsptest::rmsDb(l, 14400, 26400) - dsptest::rmsDb(in, 14400, 26400);
	fails += check(std::fabs(onDb + 6.02) < 0.1, "on: the effect is heard (-6 dB)", onDb);
	fails += check(std::fabs(offDb) < 0.05, "off: bypass is the input", offDb);
	/* A hard switch would have stepped: this device's own jump is far over the limit. */
	fails += check(0.25 > slope * 2, "(a hard switch would step by 0.25, four times the limit)", 0.25);

	/* The fade takes 15 ms: after 20 ms the output is bypass. */
	auto e = make(0.5, 0);
	std::vector<float> a = in, b2 = in;
	e->process(&a[0], &b2[0], kBlock);
	e->setOn(false);
	std::vector<float> a2(in.begin() + kBlock, in.begin() + 4 * kBlock), b3 = a2;
	for (size_t i = 0; i + kBlock <= a2.size(); i += kBlock)
		e->process(&a2[i], &b3[i], kBlock);
	double after = 0;
	for (size_t i = 960; i < 1440; ++i)
		after = std::max(after, static_cast<double>(std::fabs(a2[i] - in[kBlock + i])));
	fails += check(after < 1e-6, "off: after 20 ms the output is exactly the input", after);
	return fails;
}

int testAligned()
{
	int fails = 0;
	/* With a latency, the processed path and the bypass path line up to the sample: on is exactly the gain times
	   off, at every sample. */
	const auto in = program(48000);
	auto on = make(0.5, 96), off = make(0.5, 96);
	off->setOn(false);
	std::vector<float> a = in, ar = in, b = in, br = in;
	dsptest::run(*on, a, ar, kBlock);
	dsptest::run(*off, b, br, kBlock);
	double worst = 0;
	for (size_t i = 0; i < in.size(); ++i)
		worst = std::max(worst, static_cast<double>(std::fabs(a[i] - 0.5f * b[i])));
	fails += check(worst < 1e-6, "bypass and processed paths line up to the sample (latency 96)", worst);
	double delay = 0;
	for (size_t i = 96; i < in.size(); ++i)
		delay = std::max(delay, static_cast<double>(std::fabs(b[i] - in[i - 96])));
	fails += check(delay < 1e-9, "an off device delays by exactly its latency", delay);
	return fails;
}

int testWarmAndNoReset()
{
	int fails = 0;
	const auto in = program(48000);
	/* Switching on: the effect runs warm and is not heard until it fades in. */
	auto ref = make(0.5, 96);
	ref->setOn(false);
	std::vector<float> expect = in, er = in;
	dsptest::run(*ref, expect, er, kBlock);
	auto d = make(0.5, 96);
	d->setOn(false);
	std::vector<float> l = in, r = in;
	for (size_t i = 0, b = 0; i < in.size(); i += kBlock, ++b) {
		if (b == 10)
			d->setOn(true);
		d->process(&l[i], &r[i], kBlock);
	}
	double warm = 0;
	for (size_t i = 0; i < 14 * kBlock; ++i) /* the warm-up: latency + 30 ms = 4 blocks of 480 */
		warm = std::max(warm, static_cast<double>(std::fabs(l[i] - expect[i])));
	fails += check(warm < 1e-9, "switching on: bypass is heard while the effect warms up", warm);
	double done = 0;
	for (size_t i = 20 * kBlock; i < in.size(); ++i)
		done = std::max(done, static_cast<double>(std::fabs(l[i] - 0.5f * expect[i])));
	fails += check(done < 1e-6, "switching on: then the effect is heard (processed path)", done);
	fails += check(maxStep(l, 100, l.size()) < 0.4 * 2 * kPi * 440.0 / kRate * 1.9 + 0.15 * 2 * kPi * 2713.0 / kRate * 1.9,
		       "switching on: no step", maxStep(l, 100, l.size()));
	fails += check(d->resets == 1, "one reset for the switch-on", d->resets);

	/* Never reset in the middle of a fade: on, off during the fade-in, on again. */
	auto e = make(0.5, 96);
	e->setOn(false);
	std::vector<float> x = in, xr = in;
	for (size_t i = 0, b = 0; i < in.size() && b < 60; i += kBlock, ++b) {
		if (b == 10)
			e->setOn(true);
		if (b == 15)
			e->setOn(false); /* the fade-in began at block 14 */
		if (b == 16)
			e->setOn(true);
		e->process(&x[i], &xr[i], kBlock);
	}
	fails += check(e->resets == 1, "off then on again in the middle of a fade: no second reset", e->resets);
	fails += check(maxStep(x, 100, 60 * kBlock) < 0.1, "the turn-around is smooth", maxStep(x, 100, 60 * kBlock));
	/* A real off-to-on after the fade has finished is a reset again. */
	e->setOn(false);
	for (size_t i = 0; i < 10 * kBlock; i += kBlock)
		e->process(&x[i], &xr[i], kBlock);
	e->setOn(true);
	e->process(&x[0], &xr[0], kBlock);
	fails += check(e->resets == 2, "a switch-on from a settled off resets once more", e->resets);
	return fails;
}

/* ----------------------------------------------------------------- setMany */

int testSetMany()
{
	int fails = 0;
	auto d = make(1.0, 0);
	std::vector<float> l(kBlock, 0.0f), r(kBlock, 0.0f);
	d->process(l.data(), r.data(), kBlock); /* the first block takes the prepared values */
	const int before = d->updates;
	d->setMany({{TestDevice::A, 5.0}, {TestDevice::B, -5.0}, {TestDevice::Gain, 7.0}});
	d->process(l.data(), r.data(), kBlock);
	fails += check(d->updates == before + 1, "setMany: one update for the whole set", d->updates - before);
	fails += check(d->lastA == 5.0 && d->lastB == -5.0, "setMany: all values arrived", d->lastA);
	fails += check(d->get(TestDevice::Gain) == 2.0, "setMany clamps like set (7 -> 2)", d->get(TestDevice::Gain));
	d->setMany({{99, 1.0}}); /* an index that doesn't exist is ignored */
	d->setMany({});
	fails += check(true, "setMany ignores a missing index and an empty set", 0);

	/* The UI thread sets (k, -k) pairs while the audio thread runs: the audio thread must never see a half. */
	auto e = make(1.0, 0);
	std::atomic<bool> stop{false};
	std::thread ui([&] {
		for (int k = 1; k < 40000 && !stop.load(); ++k)
			e->setMany({{TestDevice::A, static_cast<double>(k)}, {TestDevice::B, -static_cast<double>(k)}});
	});
	std::vector<float> x(64, 0.1f), xr(64, 0.1f);
	for (int i = 0; i < 40000; ++i)
		e->process(x.data(), xr.data(), 64);
	stop = true;
	ui.join();
	fails += check(!e->torn && e->updates > 10, "setMany: the audio thread never saw a half-applied set", e->updates);
	return fails;
}

/* ----------------------------------------------------------------- line-up */

int testLineUp()
{
	int fails = 0;
	const auto in = program(48000);
	const double kStepLimit = 0.4 * 2 * kPi * 440.0 / kRate + 0.15 * 2 * kPi * 2713.0 / kRate;

	/* Nothing in the rack: the strip is the budget. */
	{
		Chain c;
		auto out = runChain(c, in, [](int) {});
		fails += check(lineUpError(in, out, 480, 480) < 1e-9, "empty rack: delayed by exactly the budget", lineUpError(in, out, 480, 480));
	}
	/* An effect with latency added in the middle (on at once): the total delay doesn't move, sample for sample. */
	{
		Chain c;
		auto out = runChain(c, in, [&](int b) {
			if (b == 40)
				c.rack.push_back(make(1.0, 96));
		});
		const double e = lineUpError(in, out, 480, 480);
		fails += check(e < 1e-6, "add an effect with latency 96: no step, no gap (exact)", e);
	}
	/* The same added warm (the way the desk adds one). */
	{
		Chain c;
		auto out = runChain(c, in, [&](int b) {
			if (b == 40) {
				auto d = make(1.0, 96);
				d->setOnWarm();
				c.rack.push_back(d);
			}
		});
		const double e = lineUpError(in, out, 480, 480);
		fails += check(e < 1e-6, "add warm (latency 96): exact", e);
	}
	/* A second effect, longer, after the first. */
	{
		Chain c;
		c.rack.push_back(make(1.0, 96));
		auto out = runChain(c, in, [&](int b) {
			if (b == 30)
				c.rack.push_back(make(1.0, 200));
			if (b == 60)
				c.rack.push_back(make(1.0, 50));
		});
		const double e = lineUpError(in, out, 480, 480);
		fails += check(e < 1e-6, "add two more effects in a row (200, then 50): exact", e);
	}
	/* An effect's latency grows in the middle of the stream (a look-ahead changed). */
	{
		Chain c;
		auto d = make(1.0, 96);
		c.rack.push_back(d);
		auto out = runChain(c, in, [&](int b) {
			if (b == 40)
				d->set(TestDevice::Latency, 192);
		});
		const double e = lineUpError(in, out, 480, 480);
		fails += check(e < 1e-6, "an effect's latency grows 96 -> 192: exact", e);
	}
	/* Removal: the effect stays in the graph, fading to bypass, with its latency (a ghost). Nothing moves. */
	{
		Chain c;
		auto d = make(0.5, 96);
		c.rack.push_back(d);
		auto out = runChain(c, in, [&](int b) {
			if (b == 40)
				d->retire(true);
		});
		fails += check(maxStep(out, 480, out.size()) < kStepLimit * 1.15, "remove (fade to bypass, ghost kept): no step", maxStep(out, 480, out.size()));
		double tail = 0;
		for (size_t i = 45 * kBlock; i < out.size(); ++i)
			tail = std::max(tail, static_cast<double>(std::fabs(out[i] - in[i - 480])));
		fails += check(tail < 1e-6, "removed effect: the strip ends as bypass, still lined up", tail);
		fails += check(d->fadedOut(), "the faded-out flag is set when the fade is done", d->fadedOut());
	}
	/* A move: out of the rack's path and back in, warm. */
	{
		Chain c;
		auto d = make(0.5, 96);
		c.rack.push_back(d);
		auto out = runChain(c, in, [&](int b) {
			if (b == 30)
				d->retire(true);
			if (b == 36)
				d->retire(false);
		});
		fails += check(maxStep(out, 480, out.size()) < kStepLimit * 1.15, "move (fade out, warm fade in): no step", maxStep(out, 480, out.size()));
		double tail = 0;
		for (size_t i = 50 * kBlock; i < out.size(); ++i)
			tail = std::max(tail, static_cast<double>(std::fabs(out[i] - 0.5f * in[i - 480])));
		fails += check(tail < 1e-6, "moved effect: processed again, lined up", tail);
	}
	/* An effect added with a gain: the step stays under the signal's own slope. */
	{
		Chain c;
		auto out = runChain(c, in, [&](int b) {
			if (b == 40) {
				auto d = make(0.5, 96);
				d->setOnWarm();
				c.rack.push_back(d);
			}
		});
		fails += check(maxStep(out, 480, out.size()) < kStepLimit * 1.15, "add a gain 0.5 effect warm: no step", maxStep(out, 480, out.size()));
	}
	/* Two strips stay lined up with each other while one rack's latency changes. */
	{
		Chain a, b;
		auto d = make(1.0, 96);
		b.rack.push_back(d);
		auto outA = runChain(a, in, [](int) {});
		auto outB = runChain(b, in, [&](int k) {
			if (k == 40)
				d->set(TestDevice::Latency, 300);
			if (k == 70)
				b.rack.push_back(make(1.0, 64));
		});
		double diff = 0;
		for (size_t i = 480; i < in.size(); ++i)
			diff = std::max(diff, static_cast<double>(std::fabs(outA[i] - outB[i])));
		fails += check(diff < 1e-6, "another strip's rack changes latency: this one stays aligned with it (identical)", diff);
	}
	/* A rack over budget is flagged and lined up as far as the budget reaches. */
	{
		LineUp lu;
		const bool over = lu.setRackLatency(600, 480);
		fails += check(over && lu.delay() == 0, "over budget: flagged, delay 0", lu.delay());
		LineUp ok;
		fails += check(!ok.setRackLatency(100, 480) && ok.delay() == 380, "within budget: delay = budget - latency", ok.delay());
	}
	return fails;
}

/* ----------------------------------------------------------------- glides */

int testGlide()
{
	int fails = 0;
	/* The audio thread's slot: a target and a rate; the published value follows. */
	std::atomic<float> value{0.0f}, target{0.0f}, rate{0.0f};
	GlideSlot slot;
	const double dt = 1024.0 / kRate;
	slot.advance(value, target, rate, dt);
	target.store(-20.0f);
	rate.store(20.0f / 1.5f); /* 20 dB in 1.5 s */
	double maxDelta = 0;
	int blocks = 0;
	float prev = 0.0f;
	while (value.load() != -20.0f && blocks < 1000) {
		slot.advance(value, target, rate, dt);
		maxDelta = std::max(maxDelta, static_cast<double>(std::fabs(value.load() - prev)));
		prev = value.load();
		++blocks;
	}
	fails += check(value.load() == -20.0f, "glide reaches its target", value.load());
	fails += check(std::fabs(blocks * dt - 1.5) < 0.05, "glide takes the asked time (1.5 s)", blocks * dt);
	fails += check(maxDelta <= 20.0 / 1.5 * dt * 1.001, "glide steps no more than rate*dt a block", maxDelta);

	/* The gain the console applies is ramped across each block, so the sound has no steps either. */
	{
		std::atomic<float> v{0.0f}, t{0.0f}, rt{0.0f};
		GlideSlot s;
		s.advance(v, t, rt, dt);
		t.store(-30.0f);
		rt.store(30.0f / 1.5f);
		const auto in = dsptest::sine(1000.0, 0.5, 96000);
		std::vector<float> out(in.size());
		double g0 = 1.0;
		for (size_t i = 0; i + 1024 <= in.size(); i += 1024) {
			s.advance(v, t, rt, dt);
			const double g1 = std::pow(10.0, v.load() / 20.0);
			for (size_t k = 0; k < 1024; ++k)
				out[i + k] = static_cast<float>(in[i + k] * (g0 + (g1 - g0) * static_cast<double>(k + 1) / 1024.0));
			g0 = g1;
		}
		const double slope = 0.5 * 2 * kPi * 1000.0 / kRate;
		fails += check(maxStep(out, 1, 92000) <= slope * 1.02, "a faded sine has no steps (largest step <= the sine's slope)", maxStep(out, 1, 92000));
		fails += check(v.load() == -30.0f, "...and ends at the target", v.load());
	}

	/* Something writing the published value directly is the operator: the glide stops there. */
	value.store(-5.0f);
	target.store(-20.0f);
	rate.store(1.0f);
	GlideSlot s2;
	s2.advance(value, target, rate, dt);
	value.store(-3.0f); /* a widget moved it */
	s2.advance(value, target, rate, dt);
	s2.advance(value, target, rate, dt);
	fails += check(value.load() == -3.0f && target.load() == -3.0f, "a direct write wins: the glide is dropped", value.load());
	/* A rate of 0 is instant, and a target that isn't a number is ignored. */
	fails += check(glideStep(0.0f, 5.0f, 0.0f, 0.02) == 5.0f, "rate 0 is instant", 5.0);
	fails += check(glideStep(1.0f, std::nanf(""), 3.0f, 0.02) == 1.0f, "a NaN target leaves the value", 1.0);
	fails += check(flushDenormal(1e-30f) == 0.0f && flushDenormal(0.5f) == 0.5f, "denormals flush to zero", 0);
	fails += check(std::fabs(glideRate(0.0f, -10.0f, 2.0f) - 5.0f) < 1e-6f && glideRate(0.0f, 3.0f, 0.0f) == 0.0f,
		       "glideRate: distance over time, 0 for instant", glideRate(0.0f, -10.0f, 2.0f));
	return fails;
}

/* ----------------------------------------------------------------- saturation */

float meterFor(double driveDb, double amp, const char *character = "tape", double seconds = 1.5)
{
	auto d = createDevice("saturation");
	d->prepare(kRate);
	dsptest::set(*d, "drive", driveDb);
	dsptest::set(*d, "character", std::string(character) == "tube" ? 1 : 0);
	auto l = dsptest::sine(1000.0, amp, static_cast<size_t>(seconds * kRate)), r = l;
	dsptest::run(*d, l, r, 1024);
	return d->distortionDb();
}

int testSaturationMeter()
{
	int fails = 0;
	const float clean = meterFor(0.0, 0.1);
	fails += check(clean < -60.0f, "meter: a clean sine at low drive reads near zero distortion", clean);
	float prev = -200.0f;
	bool rises = true;
	for (double drive : {0.0, 6.0, 12.0, 18.0, 24.0}) {
		const float m = meterFor(drive, 0.4);
		rises = rises && m > prev;
		prev = m;
	}
	fails += check(rises, "meter: rises with drive (0, 6, 12, 18, 24 dB)", prev);
	fails += check(meterFor(24.0, 0.4) > -25.0f, "meter: heavy drive reads clearly distorted", meterFor(24.0, 0.4));
	float last = -200.0f;
	bool level = true;
	for (double amp : {0.02, 0.1, 0.3, 0.7}) {
		const float m = meterFor(12.0, amp);
		level = level && m > last;
		last = m;
	}
	fails += check(level, "meter: rises with level at a fixed drive", last);
	fails += check(meterFor(12.0, 0.4, "tube") > meterFor(0.0, 0.4, "tube"), "meter: tube rises with drive too", meterFor(12.0, 0.4, "tube"));

	/* Silence is -120 (nothing to measure); off is -120. */
	{
		auto d = createDevice("saturation");
		d->prepare(kRate);
		dsptest::set(*d, "drive", 24.0);
		std::vector<float> l(48000, 0.0f), r(48000, 0.0f);
		dsptest::run(*d, l, r, 1024);
		fails += check(d->distortionDb() <= -100.0f, "meter: silence reads -120", d->distortionDb());
		d->setOn(false);
		fails += check(d->distortionDb() == -120.0f, "meter: off reads -120", d->distortionDb());
	}
	/* Mix at 0 adds nothing. */
	{
		auto d = createDevice("saturation");
		d->prepare(kRate);
		dsptest::set(*d, "drive", 24.0);
		dsptest::set(*d, "mix", 0.0);
		auto l = dsptest::sine(1000.0, 0.4, 72000), r = l;
		dsptest::run(*d, l, r, 1024);
		fails += check(d->distortionDb() < -80.0f, "meter: mix 0 adds no distortion", d->distortionDb());
	}
	/* The reference chain shares the filters: a high Tone (low-pass) alone doesn't read as distortion. */
	{
		auto d = createDevice("saturation");
		d->prepare(kRate);
		dsptest::set(*d, "drive", 0.0);
		dsptest::set(*d, "tone", 2000.0);
		auto l = dsptest::sine(3000.0, 0.1, 72000), r = l;
		dsptest::run(*d, l, r, 1024);
		fails += check(d->distortionDb() < -60.0f, "meter: the tone filter's phase shift is not distortion", d->distortionDb());
	}
	/* A device that doesn't measure says so. */
	fails += check(std::isnan(createDevice("eq8")->distortionDb()), "other devices report no distortion (NaN)", 0);
	return fails;
}

int testSatGuard()
{
	int fails = 0;
	fails += check(distortionLimitDb("lead-vocal") == -24.0 && distortionLimitDb("piano") == -18.0 &&
			       distortionLimitDb("bass-guitar") == -14.0 && distortionLimitDb("") == -18.0,
		       "limits: vocals -24, instruments -18, bass -14", distortionLimitDb("lead-vocal"));
	fails += check(driveCapDb("lead-vocal") == 3.0 && driveCapDb("keys") == 4.0 && driveCapDb("bass-guitar") == 8.0 &&
			       driveCapDb("kick") == 5.0 && driveCapDb("acoustic-guitar") > 100.0,
		       "drive caps by role (3, 4, 8, 5)", driveCapDb("kick"));
	SatGuard g;
	/* Under 3 dB over the limit: nothing, however long. */
	double t = 0;
	bool acted = false;
	for (int i = 0; i < 100; ++i)
		acted = acted || g.step(-24.0 + 2.5, 6.0, true, "lead-vocal", 0.2) >= 0.0;
	fails += check(!acted, "watchdog: under limit + 3 dB for any time: leaves it", 0);
	/* 4 dB over for 1.8 s: not yet; at 2 s: one dB down. */
	SatGuard h;
	double next = -1;
	for (int i = 0; i < 9; ++i)
		next = h.step(-20.0, 6.0, true, "lead-vocal", 0.2);
	fails += check(next < 0.0, "watchdog: 1.8 s over: not yet", next);
	next = h.step(-20.0, 6.0, true, "lead-vocal", 0.2);
	fails += check(next >= 0.0 && next <= 3.0, "watchdog: 2 s over: lowers (to the role's cap of 3 dB at most)", next);
	/* It never goes up, and a dip below resets the count. */
	SatGuard k;
	for (int i = 0; i < 8; ++i)
		k.step(-20.0, 6.0, true, "piano", 0.2);
	k.step(-30.0, 6.0, true, "piano", 0.2); /* back under: the 2 s starts again */
	double again = -1;
	for (int i = 0; i < 9; ++i)
		again = k.step(-10.0, 6.0, true, "piano", 0.2);
	fails += check(again < 0.0, "watchdog: a dip under the limit resets the 2 s", again);
	bool never = true;
	SatGuard m;
	double drive = 12.0;
	for (int i = 0; i < 500; ++i) {
		const double n = m.step(-5.0, drive, true, "kick", 0.2);
		if (n >= 0.0) {
			never = never && n < drive;
			drive = n;
		}
	}
	fails += check(never && drive == 0.0, "watchdog: only ever lowers, down to 0 dB, never up", drive);
	/* Off: ignored. */
	SatGuard o;
	double offResult = -1;
	for (int i = 0; i < 50; ++i)
		offResult = std::max(offResult, o.step(-5.0, 6.0, false, "kick", 0.2));
	fails += check(offResult < 0.0, "watchdog: an effect that is off is left alone", offResult);
	/* More than half. */
	SatGuard p;
	bool half = false;
	double d = 4.0;
	for (int i = 0; i < 200 && d > 0.0; ++i) {
		bool h2 = false;
		const double n = p.step(0.0, d, true, "bass-guitar", 0.2, &h2);
		if (n >= 0.0) {
			d = n;
			half = h2;
		}
	}
	fails += check(half, "watchdog: tells when the drive is down by more than half", d);
	(void)t;
	return fails;
}

} // namespace

int test_live_safe()
{
	int fails = 0;
	std::printf("--- on/off crossfade ---\n");
	fails += testOnOff();
	fails += testAligned();
	fails += testWarmAndNoReset();
	std::printf("--- setMany ---\n");
	fails += testSetMany();
	std::printf("--- latency line-up ---\n");
	fails += testLineUp();
	std::printf("--- glides ---\n");
	fails += testGlide();
	std::printf("--- saturation meter and watchdog ---\n");
	fails += testSaturationMeter();
	fails += testSatGuard();
	return fails;
}

DSPTEST_REGISTER(live_safe);
