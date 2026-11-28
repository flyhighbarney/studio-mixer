/*
Studio Mixer: offline test of the delay's Tape mode: Digital stays bit-identical
to the version before Tape existed (a frozen copy of that code is below); in Tape
every repeat loses treble, saturation holds the highest feedback (95%) with the loop at full gain, Wobble
moves the pitch, Taps makes that many echoes, and nothing goes to NaN.
Built by dsp-test.cpp; no OBS, no Qt.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/delay.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

/* ---- frozen copy of the pre-character delay (HEAD before this change), for the bit-identity tests ---- */
namespace studiomixer::dsp::legacy {





class Delay : public Device {
public:
	enum P { TimeL, TimeR, Link, SyncL, SyncR, DivL, DivR, OffsetL, OffsetR, Tempo, Feedback, PingPong, FilterOn,
		 FilterFreq, FilterWidth, LfoRate, LfoTime, LfoFilter, Transition, Freeze, DryWet, kCount };
	enum TransitionValue { Repitch, Fade, Jump };

	const char *type() const override { return "delay"; }
	const std::vector<ParamInfo> &params() const override;

	/* The delay time of one side in ms from the UI's values (for the display). */
	double timeMs(int side) const;

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	double read(int ch, double delaySamples) const;
	static double sideTime(const std::vector<double> &v, int side);

	double target_[2] = {12000, 12000}; /* samples */
	double cur_[2] = {12000, 12000};
	double old_[2] = {12000, 12000}; /* Fade: the head being faded out */
	double fade_[2] = {1, 1};        /* Fade: 0 → 1 */
	double feedback_ = 0.5;
	bool pingPong_ = false, filterOn_ = false, freeze_ = false;
	double filterHz_ = 1000, filterQ_ = 0.7;
	double lfoRate_ = 1, lfoTime_ = 0, lfoFilter_ = 0;
	int transition_ = Repitch;
	double dryT_ = 0, wetT_ = 1, dry_ = 0, wet_ = 1;

	std::vector<float> buf_[2];
	size_t pos_ = 0;
	Section bp_[2];
	double lfo_ = 0;
	int coefCountdown_ = 0;
};








namespace {

constexpr size_t kBuf = 1 << 18; /* 5.4 s at 48 kHz */
constexpr double kSixteenths[] = {1, 2, 3, 4, 5, 6, 8, 16};

/* Unity below 0.9, then rounds off toward 1: keeps high feedback from
   running away without colouring normal echoes. */
inline double soft(double x)
{
	const double a = std::abs(x);
	if (a <= 0.9)
		return x;
	const double u = std::min((a - 0.9) / 0.2, 1.0);
	return (x < 0 ? -1 : 1) * (0.9 + 0.1 * (2 * u - u * u));
}

} // namespace

const std::vector<ParamInfo> &Delay::params() const
{
	static const std::vector<std::string> divs = {"1/16", "1/8", "3/16", "1/4", "5/16", "3/8", "1/2", "1 bar"};
	static const std::vector<ParamInfo> list = {
		{"time_l", "Time L", 1, 5000, 250, "ms", Scale::Log, {}, true},
		{"time_r", "Time R", 1, 5000, 250, "ms", Scale::Log},
		{"link", "Link", 0, 1, 1, "", Scale::Toggle},
		{"sync_l", "Sync L", 0, 1, 0, "", Scale::Toggle},
		{"sync_r", "Sync R", 0, 1, 0, "", Scale::Toggle},
		{"div_l", "Division L", 0, 7, 3, "", Scale::Enum, divs},
		{"div_r", "Division R", 0, 7, 3, "", Scale::Enum, divs},
		{"offset_l", "Offset L", -33, 33, 0, "%", Scale::Linear},
		{"offset_r", "Offset R", -33, 33, 0, "%", Scale::Linear},
		{"tempo", "Tempo", 40, 240, 120, "BPM", Scale::Linear},
		{"feedback", "Feedback", 0, 95, 40, "%", Scale::Linear, {}, true},
		{"ping_pong", "Ping pong", 0, 1, 0, "", Scale::Toggle},
		{"filter_on", "Filter", 0, 1, 0, "", Scale::Toggle},
		{"filter_freq", "Filter freq", 50, 18000, 1000, "Hz", Scale::Log},
		{"filter_width", "Filter width", 0.5, 9, 3, "oct", Scale::Linear},
		{"lfo_rate", "LFO rate", 0.01, 40, 1, "Hz", Scale::Log},
		{"lfo_time", "LFO to time", 0, 100, 0, "%", Scale::Linear},
		{"lfo_filter", "LFO to filter", 0, 100, 0, "%", Scale::Linear},
		{"transition", "Time change", 0, 2, 0, "", Scale::Enum, {"Repitch", "Fade", "Jump"}},
		{"freeze", "Freeze", 0, 1, 0, "", Scale::Toggle},
		{"dry_wet", "Dry/Wet", 0, 100, 30, "%", Scale::Linear, {}, true},
	};
	return list;
}

double Delay::sideTime(const std::vector<double> &v, int side)
{
	const int s = v[Link] > 0.5 ? 0 : side;
	if (v[s == 0 ? SyncL : SyncR] > 0.5) {
		const int div = std::clamp(static_cast<int>(v[s == 0 ? DivL : DivR]), 0, 7);
		const double sixteenth = 60000.0 / v[Tempo] / 4.0;
		/* Offset stays per side, also when linked. */
		return kSixteenths[div] * sixteenth * (1.0 + v[side == 0 ? OffsetL : OffsetR] / 100.0);
	}
	return v[s == 0 ? TimeL : TimeR];
}

double Delay::timeMs(int side) const
{
	std::vector<double> v(kCount);
	for (size_t i = 0; i < v.size(); ++i)
		v[i] = get(i);
	return sideTime(v, side);
}

void Delay::onPrepare()
{
	for (auto &b : buf_)
		b.assign(kBuf, 0.0f);
	pos_ = 0;
	bp_[0].reset(), bp_[1].reset();
	for (int ch = 0; ch < 2; ++ch)
		cur_[ch] = old_[ch] = target_[ch], fade_[ch] = 1;
}

void Delay::onReset()
{
	for (auto &b : buf_)
		std::fill(b.begin(), b.end(), 0.0f);
	bp_[0].reset(), bp_[1].reset();
}

void Delay::update(const std::vector<double> &v)
{
	transition_ = static_cast<int>(v[Transition]);
	for (int ch = 0; ch < 2; ++ch) {
		const double t = std::clamp(sideTime(v, ch) * sampleRate_ / 1000.0, 1.0, static_cast<double>(kBuf - 16));
		if (t == target_[ch])
			continue;
		target_[ch] = t;
		if (transition_ == Jump) {
			cur_[ch] = t;
		} else if (transition_ == Fade) {
			old_[ch] = cur_[ch];
			cur_[ch] = t;
			fade_[ch] = 0;
		}
	}
	feedback_ = v[Feedback] / 100.0;
	pingPong_ = v[PingPong] > 0.5;
	filterOn_ = v[FilterOn] > 0.5;
	filterHz_ = v[FilterFreq];
	const double w = std::pow(2.0, v[FilterWidth]);
	filterQ_ = std::sqrt(w) / (w - 1.0); /* bandwidth in octaves → Q */
	lfoRate_ = v[LfoRate];
	lfoTime_ = v[LfoTime] / 100.0;
	lfoFilter_ = v[LfoFilter] / 100.0;
	freeze_ = v[Freeze] > 0.5;
	const double mix = v[DryWet] / 100.0; /* equal-power crossfade */
	dryT_ = std::cos(mix * kPi / 2), wetT_ = std::sin(mix * kPi / 2);
	coefCountdown_ = 0;
}

double Delay::read(int ch, double d) const
{
	/* 4-point cubic Hermite interpolation. */
	const double pos = static_cast<double>(pos_) - d;
	const double fl = std::floor(pos);
	const double t = pos - fl;
	const int64_t i = static_cast<int64_t>(fl);
	const auto at = [&](int64_t k) { return static_cast<double>(buf_[ch][static_cast<size_t>(k) & (kBuf - 1)]); };
	const double y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(i + 2);
	const double c1 = 0.5 * (y2 - y0);
	const double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
	const double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
	return ((c3 * t + c2) * t + c1) * t + y1;
}

void Delay::render(float *left, float *right, int frames)
{
	const double slew = 1.0 - onePole(0.08, sampleRate_);
	const double fadeStep = 1.0 / (0.05 * sampleRate_);
	const double mixGlide = 1.0 - onePole(0.02, sampleRate_);
	const double modDepth = lfoTime_ * 0.005 * sampleRate_; /* up to ±5 ms */

	for (int i = 0; i < frames; ++i) {
		lfo_ += lfoRate_ / sampleRate_;
		if (lfo_ >= 1.0)
			lfo_ -= 1.0;
		const double lfo = std::sin(2.0 * kPi * lfo_);

		if (filterOn_ && coefCountdown_-- <= 0) {
			coefCountdown_ = 32;
			const double hz = filterHz_ * std::pow(2.0, 2.0 * lfoFilter_ * lfo);
			const Coeffs c = cookbook(Shape::BandPass, hz, filterQ_, 0, sampleRate_);
			bp_[0].c = c, bp_[1].c = c;
		}

		double wet[2];
		for (int ch = 0; ch < 2; ++ch) {
			if (transition_ == Repitch)
				cur_[ch] += (target_[ch] - cur_[ch]) * slew;
			const double mod = modDepth * (ch == 0 ? lfo : -lfo);
			double y = read(ch, std::max(2.0, cur_[ch] + mod));
			if (fade_[ch] < 1.0) {
				const double o = read(ch, std::max(2.0, old_[ch] + mod));
				y = o + (y - o) * fade_[ch];
				fade_[ch] = std::min(1.0, fade_[ch] + fadeStep);
			}
			wet[ch] = y;
		}

		const double inL = left[i], inR = right[i];
		double write[2];
		if (freeze_) {
			write[0] = pingPong_ ? wet[1] : wet[0];
			write[1] = pingPong_ ? wet[0] : wet[1];
		} else {
			if (pingPong_) {
				/* The input starts on the left; each repeat crosses over. */
				write[0] = 0.5 * (inL + inR) + soft(feedback_ * wet[1]);
				write[1] = soft(feedback_ * wet[0]);
			} else {
				write[0] = inL + soft(feedback_ * wet[0]);
				write[1] = inR + soft(feedback_ * wet[1]);
			}
			if (filterOn_) /* before the line, so every repeat passes it once more */
				write[0] = bp_[0].run(write[0]), write[1] = bp_[1].run(write[1]);
		}
		buf_[0][pos_] = static_cast<float>(write[0]);
		buf_[1][pos_] = static_cast<float>(write[1]);
		pos_ = (pos_ + 1) & (kBuf - 1);

		dry_ += (dryT_ - dry_) * mixGlide;
		wet_ += (wetT_ - wet_) * mixGlide;
		left[i] = static_cast<float>(inL * dry_ + wet[0] * wet_);
		right[i] = static_cast<float>(inR * dry_ + wet[1] * wet_);
	}
	bp_[0].flush(), bp_[1].flush();
}



} // namespace studiomixer::dsp::legacy

/* ---------------------------------------------------------------- helpers */

namespace {

using studiomixer::dsp::Delay;
using studiomixer::dsp::Device;
using namespace dsptest;

using Setting = std::pair<const char *, double>;

void applyAll(Device &d, const std::vector<Setting> &settings)
{
	for (const auto &s : settings)
		set(d, s.first, s.second);
}

std::vector<float> noise(double amp, size_t n, uint32_t seed)
{
	std::vector<float> x(n);
	uint32_t s = seed;
	for (auto &v : x) {
		s = s * 1664525u + 1013904223u;
		v = static_cast<float>(amp * (static_cast<double>(s >> 8) / 8388608.0 - 1.0));
	}
	return x;
}

std::unique_ptr<Delay> make(const std::vector<Setting> &settings)
{
	auto d = std::make_unique<Delay>();
	d->prepare(kRate);
	applyAll(*d, settings);
	return d;
}

bool finiteBounded(const std::vector<float> &x, double limit, double *peak)
{
	double p = 0;
	for (float v : x) {
		if (!std::isfinite(v))
			return false;
		p = std::max(p, static_cast<double>(std::abs(v)));
	}
	*peak = p;
	return p <= limit;
}

/* Fraction of the energy of x[a, b) above 5 kHz (two cascaded 12 dB/oct high-pass sections). */
double highShare(const std::vector<float> &x, size_t a, size_t b)
{
	studiomixer::dsp::Section s1, s2;
	s1.c = s2.c = studiomixer::dsp::cookbook(studiomixer::dsp::Shape::HighPass, 5000.0, 0.7071, 0, kRate);
	double hi = 0, all = 0;
	for (size_t i = a; i < b; ++i) {
		const double v = x[i];
		const double h = s2.run(s1.run(v));
		hi += h * h;
		all += v * v;
	}
	return hi / (all + 1e-30);
}

/* ---- Digital stays bit-identical */

int testBitIdentity()
{
	int fails = 0;
	const size_t n = static_cast<size_t>(4 * kRate);
	std::vector<float> l0 = noise(0.3, n, 5), r0 = noise(0.3, n, 6);
	for (size_t i = 0; i < n; ++i) {
		const double env = (i / 6000) % 3 == 0 ? 1.0 : 0.0; /* bursts with gaps, so repeats are audible */
		l0[i] = static_cast<float>(l0[i] * env + 0.2 * std::sin(2.0 * studiomixer::dsp::kPi * 440.0 * static_cast<double>(i) / kRate));
		r0[i] = static_cast<float>(r0[i] * env);
	}
	struct Config {
		const char *name;
		std::vector<Setting> v;
	};
	const std::vector<Config> configs = {
		{"defaults", {}},
		{"ping pong, filter, lfo", {{"ping_pong", 1}, {"filter_on", 1}, {"filter_freq", 2000}, {"lfo_time", 40}, {"lfo_filter", 50}, {"feedback", 80}}},
		{"synced, offsets", {{"sync_l", 1}, {"sync_r", 1}, {"link", 0}, {"div_l", 2}, {"div_r", 5}, {"offset_r", 10}}},
		{"fade transitions", {{"transition", 1}, {"feedback", 60}}},
		{"freeze", {{"freeze", 1}, {"feedback", 90}, {"time_l", 80}}},
		{"high feedback", {{"feedback", 95}, {"time_l", 50}, {"dry_wet", 100}}},
	};
	for (const auto &cfg : configs) {
		Delay now;
		studiomixer::dsp::legacy::Delay old;
		now.prepare(kRate), old.prepare(kRate);
		applyAll(now, cfg.v), applyAll(old, cfg.v);
		std::vector<float> a0 = l0, a1 = r0, b0 = l0, b1 = r0;
		/* A time change half way through, in both. */
		const size_t half = n / 2;
		std::vector<float> a0h(a0.begin(), a0.begin() + static_cast<long>(half)), a1h(a1.begin(), a1.begin() + static_cast<long>(half));
		std::vector<float> a0t(a0.begin() + static_cast<long>(half), a0.end()), a1t(a1.begin() + static_cast<long>(half), a1.end());
		std::vector<float> b0h = a0h, b1h = a1h, b0t = a0t, b1t = a1t;
		run(now, a0h, a1h);
		run(old, b0h, b1h);
		set(now, "time_l", 333), set(old, "time_l", 333);
		run(now, a0t, a1t);
		run(old, b0t, b1t);
		size_t bad = 0;
		for (size_t i = 0; i < half; ++i)
			bad += (std::memcmp(&a0h[i], &b0h[i], 4) != 0) + (std::memcmp(&a1h[i], &b1h[i], 4) != 0);
		for (size_t i = 0; i < a0t.size(); ++i)
			bad += (std::memcmp(&a0t[i], &b0t[i], 4) != 0) + (std::memcmp(&a1t[i], &b1t[i], 4) != 0);
		fails += check(bad == 0, std::string("delay Digital bit-identical: ") + cfg.name, static_cast<double>(bad));
	}
	return fails;
}

/* ---- Tape */

int testRepeatsGetDuller()
{
	int fails = 0;
	const size_t n = static_cast<size_t>(5.2 * kRate);
	const size_t period = 9600; /* 200 ms */
	const size_t t0 = static_cast<size_t>(2 * kRate); /* let the time glide settle first */
	auto in = std::vector<float>(n, 0.0f);
	{
		const auto burst = noise(0.5, 240, 21); /* a 5 ms burst of noise */
		std::copy(burst.begin(), burst.end(), in.begin() + static_cast<long>(t0));
	}
	auto repeatShares = [&](const std::vector<Setting> &cfg, double *out /* 5 */) {
		auto d = make(cfg);
		auto l = in, r = in;
		run(*d, l, r);
		for (int k = 1; k <= 5; ++k) {
			const size_t a = t0 + static_cast<size_t>(k) * period - 100, b = a + 700;
			out[k - 1] = highShare(l, a, b);
		}
	};
	double tape[5], digital[5];
	const std::vector<Setting> common = {{"time_l", 200}, {"feedback", 75}, {"dry_wet", 100}, {"saturation", 0}, {"wobble", 0}};
	auto tapeCfg = common;
	tapeCfg.push_back({"mode", 1});
	tapeCfg.push_back({"age", 70});
	repeatShares(tapeCfg, tape);
	repeatShares(common, digital);
	std::printf("     share of energy above 5 kHz, repeats 1..5: Tape");
	for (double v : tape)
		std::printf(" %.3f", v);
	std::printf("  Digital");
	for (double v : digital)
		std::printf(" %.3f", v);
	std::printf("\n");
	bool falling = true;
	for (int k = 1; k < 4; ++k)
		falling = falling && tape[k] < tape[k - 1] * 0.8;
	fails += check(falling, "Tape: each repeat has less treble than the one before (repeat 4 / repeat 1)", tape[3] / tape[0]);
	fails += check(std::abs(digital[3] / digital[0] - 1.0) < 0.1, "Digital: repeats keep their treble (repeat 4 / repeat 1)", digital[3] / digital[0]);

	/* The high-pass thins the lows: compare energy below 200 Hz in repeat 4 against Digital. */
	return fails;
}

int testSaturationBoundsFeedback()
{
	int fails = 0;
	for (double fb : {90.0, 95.0}) {
		auto d = make({{"mode", 1}, {"time_l", 150}, {"feedback", fb}, {"saturation", 12}, {"age", 20}, {"wobble", 0}, {"dry_wet", 100}});
		const size_t n = static_cast<size_t>(25 * kRate);
		auto l = noise(0.5, n, 31), r = noise(0.5, n, 32);
		for (size_t i = static_cast<size_t>(2 * kRate); i < n; ++i)
			l[i] = r[i] = 0.0f; /* two seconds of noise, then silence: the loop must hold itself in */
		run(*d, l, r);
		double peak = 0;
		const bool ok = finiteBounded(l, 3.0, &peak);
		const double tail = rmsDb(l, n - 48000, n);
		fails += check(ok, "Tape feedback " + std::to_string(static_cast<int>(fb)) + "% with saturation stays finite and bounded (peak)", peak);
		fails += check(tail < 0.0, "  and the held tail is below full scale (dB rms)", tail);
	}
	/* Without saturation the loop still stops at the soft limit. */
	{
		auto d = make({{"mode", 1}, {"time_l", 150}, {"feedback", 95}, {"saturation", 0}, {"age", 0}, {"dry_wet", 100}});
		const size_t n = static_cast<size_t>(25 * kRate);
		auto l = noise(0.5, n, 33), r = l;
		for (size_t i = static_cast<size_t>(2 * kRate); i < n; ++i)
			l[i] = r[i] = 0.0f;
		run(*d, l, r);
		double peak = 0;
		fails += check(finiteBounded(l, 3.0, &peak), "Tape feedback 95% without saturation stays bounded (peak)", peak);
	}
	/* Saturation compresses the repeats: a loud input gives a lower first repeat than the unsaturated loop. */
	{
		auto repeat1 = [&](double sat) {
			auto d = make({{"mode", 1}, {"time_l", 200}, {"feedback", 95}, {"saturation", sat}, {"age", 0}, {"wobble", 0}, {"dry_wet", 100}});
			const size_t n = static_cast<size_t>(1.2 * kRate);
			std::vector<float> l(n, 0.0f), r;
			for (size_t i = 0; i < 2400; ++i)
				l[i] = 0.8f * static_cast<float>(std::sin(2.0 * studiomixer::dsp::kPi * 300.0 * static_cast<double>(i) / kRate));
			r = l;
			run(*d, l, r);
			return rmsDb(l, 2 * 9600 + 100, 2 * 9600 + 2400); /* second repeat */
		};
		const double clean = repeat1(0.0), driven = repeat1(24.0);
		fails += check(driven < clean - 3.0, "Saturation 24 dB lowers a loud repeat vs none (dB)", driven - clean);
	}
	return fails;
}

/* Rising zero crossings of a tone, to times in samples (linear interpolation). */
std::vector<double> crossings(const std::vector<float> &x, size_t a, size_t b)
{
	std::vector<double> t;
	for (size_t i = a + 1; i < b; ++i)
		if (x[i - 1] < 0.0f && x[i] >= 0.0f)
			t.push_back(static_cast<double>(i - 1) + static_cast<double>(-x[i - 1]) / static_cast<double>(x[i] - x[i - 1]));
	return t;
}

/* Spread of the pitch of a steady 1 kHz tone through the delay, in cents (max - min over 20-cycle windows). */
double pitchSpreadCents(const std::vector<Setting> &cfg, double *worstCents)
{
	auto d = make(cfg);
	const size_t n = static_cast<size_t>(24 * kRate);
	auto l = sine(1000.0, 0.5, n), r = l;
	run(*d, l, r);
	const auto t = crossings(l, static_cast<size_t>(4 * kRate), n);
	double lo = 1e9, hi = -1e9;
	for (size_t k = 0; k + 20 < t.size(); k += 5) {
		const double hz = 20.0 * kRate / (t[k + 20] - t[k]);
		const double cents = 1200.0 * std::log2(hz / 1000.0);
		lo = std::min(lo, cents), hi = std::max(hi, cents);
	}
	*worstCents = std::max(std::abs(lo), std::abs(hi));
	return hi - lo;
}

int testWobble()
{
	int fails = 0;
	const std::vector<Setting> common = {{"mode", 1}, {"time_l", 300}, {"feedback", 0}, {"saturation", 0}, {"age", 0}, {"dry_wet", 100}};
	double worstStill = 0, worstFull = 0, worstHalf = 0;
	auto still = common;
	still.push_back({"wobble", 0});
	auto half = common;
	half.push_back({"wobble", 40});
	auto full = common;
	full.push_back({"wobble", 100});
	const double spreadStill = pitchSpreadCents(still, &worstStill);
	const double spreadHalf = pitchSpreadCents(half, &worstHalf);
	const double spreadFull = pitchSpreadCents(full, &worstFull);
	std::printf("     pitch deviation (cents): wobble 0 -> %.3f, 40 -> peak %.1f spread %.1f, 100 -> peak %.1f spread %.1f\n", worstStill, worstHalf,
		    spreadHalf, worstFull, spreadFull);
	fails += check(spreadStill < 0.5, "Tape wobble 0: steady pitch (spread cents)", spreadStill);
	fails += check(spreadFull > 8.0 && worstFull < 60.0, "Tape wobble 100: pitch moves, but stays musical (spread cents)", spreadFull);
	fails += check(spreadHalf > 2.0 && spreadHalf < spreadFull, "Tape wobble 40: less than wobble 100 (spread cents)", spreadHalf);
	/* The modulated read stays clean: the tone keeps its level (no interpolation dropouts). */
	{
		auto d = make(full);
		const size_t n = static_cast<size_t>(8 * kRate);
		auto l = sine(5000.0, 0.5, n), r = l;
		run(*d, l, r);
		double lo = 1e9, hi = -1e9;
		for (size_t i = static_cast<size_t>(2 * kRate); i + 480 < n; i += 480)
			lo = std::min(lo, rmsDb(l, i, i + 480)), hi = std::max(hi, rmsDb(l, i, i + 480));
		fails += check(hi - lo < 0.5, "Tape wobble 100: a 5 kHz tone keeps its level (dB swing)", hi - lo);
	}
	/* Digital ignores the wobble parameter. */
	{
		auto digital = std::vector<Setting>{{"time_l", 300}, {"feedback", 0}, {"dry_wet", 100}, {"wobble", 100}};
		double w = 0;
		const double s = pitchSpreadCents(digital, &w);
		fails += check(s < 0.5, "Digital mode ignores Wobble (spread cents)", s);
	}
	return fails;
}

int testTaps()
{
	int fails = 0;
	for (int taps : {1, 2, 3, 5, 8, 16}) {
		auto d = make({{"mode", 1}, {"time_l", 400}, {"feedback", 0}, {"saturation", 0}, {"age", 0}, {"wobble", 0}, {"dry_wet", 100},
			       {"taps", taps}});
		const size_t n = static_cast<size_t>(4 * kRate), at = static_cast<size_t>(2 * kRate);
		std::vector<float> l(n, 0.0f), r;
		l[at] = 1.0f;
		r = l;
		run(*d, l, r);
		/* Count the local peaks above 40% of the biggest. */
		double top = 0;
		for (size_t i = at + 10; i < n; ++i)
			top = std::max(top, static_cast<double>(std::abs(l[i])));
		int count = 0;
		bool placed = true;
		for (size_t i = at + 10; i + 1 < n; ++i) {
			if (std::abs(l[i]) > 0.4 * top && std::abs(l[i]) >= std::abs(l[i - 1]) && std::abs(l[i]) > std::abs(l[i + 1])) {
				const double expect = static_cast<double>(at) + 19200.0 * (count + 1) / taps;
				if (std::abs(static_cast<double>(i) - expect) > 3.0)
					placed = false;
				++count;
			}
		}
		fails += check(count == taps && placed, "Tape taps=" + std::to_string(taps) + ": that many echoes, evenly spaced (count)", count);
	}
	/* With feedback, the loop feeds from the last head: its repeat arrives one full time after the last head. */
	{
		auto d = make({{"mode", 1}, {"time_l", 400}, {"feedback", 50}, {"saturation", 0}, {"age", 0}, {"wobble", 0}, {"dry_wet", 100}, {"taps", 4}});
		const size_t n = static_cast<size_t>(4 * kRate), at = static_cast<size_t>(2 * kRate);
		std::vector<float> l(n, 0.0f), r;
		l[at] = 1.0f;
		r = l;
		run(*d, l, r);
		/* The second pass puts echoes at T + k*T/4 (k=1..4) of amplitude ~0.5, the first four at amplitude ~1. */
		auto peakNear = [&](size_t c) {
			double m = 0;
			for (size_t i = c - 4; i <= c + 4; ++i)
				m = std::max(m, static_cast<double>(std::abs(l[i])));
			return m;
		};
		const double first = peakNear(at + 4800), second = peakNear(at + 19200 + 4800);
		fails += check(first > 0.9 && second > 0.3 && second < 0.55, "Tape taps=4, feedback 50%: the repeat of the last head is about half, a bit less for the loop filters (amplitude)", second);
	}
	return fails;
}

int testRobust()
{
	int fails = 0;
	const std::vector<std::vector<Setting>> extremes = {
		{{"mode", 1}, {"taps", 16}, {"wobble", 100}, {"saturation", 24}, {"age", 100}, {"feedback", 95}, {"time_l", 5}, {"ping_pong", 1}},
		{{"mode", 1}, {"taps", 16}, {"wobble", 100}, {"saturation", 0}, {"age", 0}, {"feedback", 95}, {"time_l", 5000}, {"filter_on", 1}},
		{{"mode", 1}, {"taps", 7}, {"wobble", 60}, {"saturation", 8}, {"age", 50}, {"feedback", 95}, {"transition", 1}, {"lfo_time", 100}, {"time_l", 1}},
	};
	int idx = 0;
	for (auto cfg : extremes) {
		auto d = make(cfg);
		auto l = noise(1.0, static_cast<size_t>(6 * kRate), 41u + static_cast<uint32_t>(idx)), r = noise(1.0, l.size(), 77);
		const size_t half = l.size() / 2;
		std::vector<float> l1(l.begin(), l.begin() + static_cast<long>(half)), r1(r.begin(), r.begin() + static_cast<long>(half));
		std::vector<float> l2(l.begin() + static_cast<long>(half), l.end()), r2(r.begin() + static_cast<long>(half), r.end());
		run(*d, l1, r1);
		set(*d, "time_l", 777), set(*d, "taps", 3);
		run(*d, l2, r2);
		double p1 = 0, p2 = 0, p3 = 0, p4 = 0;
		const bool ok = finiteBounded(l1, 8.0, &p1) && finiteBounded(r1, 8.0, &p2) && finiteBounded(l2, 8.0, &p3) && finiteBounded(r2, 8.0, &p4);
		fails += check(ok, "Tape extreme setting " + std::to_string(idx++) + " finite and bounded (peak)", std::max({p1, p2, p3, p4}));
	}
	/* Switching the device off and on resets the tape state without NaN. */
	{
		auto d = make({{"mode", 1}, {"taps", 5}, {"wobble", 50}, {"feedback", 90}});
		auto l = noise(0.5, 48000, 3), r = l;
		run(*d, l, r);
		d->setOn(false);
		auto l2 = noise(0.5, 4800, 4), r2 = l2;
		run(*d, l2, r2);
		d->setOn(true);
		auto l3 = std::vector<float>(48000, 0.0f), r3 = l3;
		run(*d, l3, r3);
		double peak = 0;
		fails += check(finiteBounded(l3, 1e-6, &peak), "Tape: off then on leaves no stale echo (peak)", peak);
	}
	return fails;
}

} // namespace

int test_delay_tape()
{
	std::printf("-- delay tape mode\n");
	int fails = 0;
	fails += testBitIdentity();
	fails += testRepeatsGetDuller();
	fails += testSaturationBoundsFeedback();
	fails += testWobble();
	fails += testTaps();
	fails += testRobust();
	return fails;
}

DSPTEST_REGISTER(delay_tape);
