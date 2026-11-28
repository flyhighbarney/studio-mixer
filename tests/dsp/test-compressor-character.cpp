/*
Studio Mixer: offline test of the compressor's Character and Color: the default
(Clean) stays bit-identical to the version before Character existed (a frozen
copy of that code is below), each character's static curve, timing
(program-dependent release, attack), harmonics, aliasing, latency and
robustness. Built by dsp-test.cpp; no OBS, no Qt.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/dsp/compressor.hpp"

#include <algorithm>
#include <complex>
#include <cstring>
#include <memory>

/* ---- frozen copy of the pre-character compressor (HEAD before this change), for the bit-identity tests ---- */
namespace studiomixer::dsp::legacy {





class Compressor : public Device {
public:
	enum P { Model, Threshold, Ratio, ExpRatio, Attack, Release, AutoRelease, Knee, Lookahead, Envelope, Makeup,
		 Output, DryWet, ScHpf, ScFreq, kCount };
	enum ModelValue { Peak, Rms, Expand };

	const char *type() const override { return "compressor"; }
	const std::vector<ParamInfo> &params() const override;

	/* Output level for an input level, both dB, from the UI's values (for
	   the transfer-curve display). Includes makeup, not Output. */
	double transfer(double inDb) const;

	/* meter[0]: gain reduction in dB (>= 0); meter[1]: detector level in dB. */

	static double staticCurve(double xDb, double thr, double ratio, double knee, bool expand);
	static double autoMakeup(double thr, double ratio, double knee);

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	int model_ = Peak;
	double thr_ = -20, ratio_ = 4, expRatio_ = 2, knee_ = 6;
	double attackCoef_ = 0, releaseCoef_ = 0;
	bool autoRelease_ = false, logEnv_ = true;
	double makeupDb_ = 0, outTarget_ = 1, out_ = 1, wet_ = 1, wetTarget_ = 1;
	bool scHpf_ = false;
	Section hpf_[2];
	int look_ = 0;

	double peakEnv_ = 0, meanSq_ = 0;
	double peakRel_ = 0, rmsCoef_ = 0;
	double gFast_ = 0, gSlow_ = 0; /* smoothed gain: dB (Log) or linear (Lin) */
	double slowAttack_ = 0, slowRelease_ = 0, fastRelease_ = 0;

	std::vector<float> delay_[2];
	size_t pos_ = 0;
	float grPeak_ = 0, levelPeak_ = -120;
};








namespace {
constexpr double kInfRatio = 100.0; /* the top of the Ratio knob means ∞:1 */
constexpr double kLookaheadMs[] = {0.0, 1.0, 10.0};
constexpr size_t kDelaySize = 1 << 12; /* > 10 ms at 192 kHz would need more; OBS runs 44.1/48 kHz */
} // namespace

const std::vector<ParamInfo> &Compressor::params() const
{
	static const std::vector<ParamInfo> list = {
		{"model", "Model", 0, 2, 0, "", Scale::Enum, {"Peak", "RMS", "Expand"}},
		{"threshold", "Threshold", -70, 6, -20, "dB", Scale::Linear, {}, true},
		{"ratio", "Ratio", 1, kInfRatio, 4, ":1", Scale::Log, {}, true},
		{"exp_ratio", "Expand ratio", 1, 4, 2, ":1", Scale::Linear},
		{"attack", "Attack", 0.01, 1000, 2, "ms", Scale::Log, {}, true},
		{"release", "Release", 1, 3000, 100, "ms", Scale::Log, {}, true},
		{"auto_release", "Auto release", 0, 1, 0, "", Scale::Toggle},
		{"knee", "Knee", 0, 18, 6, "dB", Scale::Linear},
		{"lookahead", "Lookahead", 0, 2, 0, "", Scale::Enum, {"0 ms", "1 ms", "10 ms"}},
		{"envelope", "Envelope", 0, 1, 1, "", Scale::Enum, {"Lin", "Log"}},
		{"makeup", "Makeup", 0, 1, 0, "", Scale::Toggle},
		{"output", "Output", -36, 36, 0, "dB", Scale::Linear, {}, true},
		{"dry_wet", "Dry/Wet", 0, 100, 100, "%", Scale::Linear},
		{"sc_hpf", "Sidechain high-pass", 0, 1, 0, "", Scale::Toggle},
		{"sc_freq", "Sidechain freq", 20, 500, 100, "Hz", Scale::Log},
	};
	return list;
}

double Compressor::staticCurve(double x, double thr, double ratio, double knee, bool expand)
{
	if (expand) {
		/* Downward expander, with the same knee shape mirrored below the threshold. */
		if (knee > 0 && std::abs(2 * (x - thr)) <= knee)
			return x - (ratio - 1) * (x - thr - knee / 2) * (x - thr - knee / 2) / (2 * knee);
		return x < thr ? thr + (x - thr) * ratio : x;
	}
	const double slope = ratio >= kInfRatio ? 0.0 : 1.0 / ratio;
	const double over = 2 * (x - thr);
	if (over < -knee)
		return x;
	if (knee > 0 && over <= knee)
		return x + (slope - 1) * (x - thr + knee / 2) * (x - thr + knee / 2) / (2 * knee);
	return thr + (x - thr) * slope;
}

double Compressor::autoMakeup(double thr, double ratio, double knee)
{
	const double slope = ratio >= kInfRatio ? 0.0 : 1.0 / ratio;
	return std::max(0.0, -(thr + knee / 2) * (1 - slope) / 2);
}

double Compressor::transfer(double inDb) const
{
	const bool expand = static_cast<int>(get(Model)) == Expand;
	const double ratio = expand ? get(ExpRatio) : get(Ratio);
	double y = staticCurve(inDb, get(Threshold), ratio, get(Knee), expand);
	if (get(Makeup) > 0.5 && !expand)
		y += autoMakeup(get(Threshold), ratio, get(Knee));
	return y;
}

void Compressor::onPrepare()
{
	for (auto &d : delay_)
		d.assign(kDelaySize, 0.0f);
	pos_ = 0;
	peakEnv_ = meanSq_ = 0;
	gFast_ = gSlow_ = logEnv_ ? 0.0 : 1.0;
	hpf_[0].reset(), hpf_[1].reset();
	peakRel_ = onePole(0.010, sampleRate_);
	rmsCoef_ = onePole(0.010, sampleRate_);
	fastRelease_ = onePole(0.040, sampleRate_);
	slowAttack_ = onePole(0.400, sampleRate_);
	slowRelease_ = onePole(1.500, sampleRate_);
}

void Compressor::onReset()
{
	for (auto &d : delay_)
		std::fill(d.begin(), d.end(), 0.0f);
	peakEnv_ = meanSq_ = 0;
	gFast_ = gSlow_ = logEnv_ ? 0.0 : 1.0;
	hpf_[0].reset(), hpf_[1].reset();
}

void Compressor::update(const std::vector<double> &v)
{
	model_ = static_cast<int>(v[Model]);
	thr_ = v[Threshold];
	ratio_ = v[Ratio];
	expRatio_ = v[ExpRatio];
	knee_ = v[Knee];
	attackCoef_ = onePole(v[Attack] / 1000.0, sampleRate_);
	releaseCoef_ = onePole(v[Release] / 1000.0, sampleRate_);
	autoRelease_ = v[AutoRelease] > 0.5;
	const bool logEnv = v[Envelope] > 0.5;
	if (logEnv != logEnv_) {
		/* Carry the current gain over to the other domain. */
		gFast_ = logEnv ? gainToDb(gFast_) : dbToGain(gFast_);
		gSlow_ = logEnv ? gainToDb(gSlow_) : dbToGain(gSlow_);
		logEnv_ = logEnv;
	}
	const bool expand = model_ == Expand;
	makeupDb_ = (v[Makeup] > 0.5 && !expand) ? autoMakeup(thr_, ratio_, knee_) : 0.0;
	outTarget_ = dbToGain(v[Output] + makeupDb_);
	wetTarget_ = v[DryWet] / 100.0;
	scHpf_ = v[ScHpf] > 0.5;
	const Coeffs hp = cookbook(Shape::HighPass, v[ScFreq], 0.7071, 0, sampleRate_);
	hpf_[0].c = hp, hpf_[1].c = hp;
	look_ = static_cast<int>(std::round(kLookaheadMs[std::clamp(static_cast<int>(v[Lookahead]), 0, 2)] *
					    sampleRate_ / 1000.0));
	look_ = std::min(look_, static_cast<int>(kDelaySize) - 1);
	setLatency(look_);
}

void Compressor::render(float *left, float *right, int frames)
{
	const bool expand = model_ == Expand;
	const double ratio = expand ? expRatio_ : ratio_;
	const double glide = 1.0 - onePole(0.02, sampleRate_);
	float grPeak = 0.0f, levelPeak = -120.0f;

	for (int i = 0; i < frames; ++i) {
		double l = left[i], r = right[i];
		/* Detector */
		double dl = l, dr = r;
		if (scHpf_)
			dl = hpf_[0].run(dl), dr = hpf_[1].run(dr);
		const double d = std::max(std::abs(dl), std::abs(dr));
		double level;
		if (model_ == Rms) {
			meanSq_ = rmsCoef_ * meanSq_ + (1 - rmsCoef_) * d * d;
			level = std::sqrt(2.0 * meanSq_); /* a sine reads its peak in both modes */
		} else {
			peakEnv_ = d > peakEnv_ ? d : peakRel_ * peakEnv_ + (1 - peakRel_) * d;
			level = peakEnv_;
		}
		const double xg = gainToDb(level);
		const double gc = staticCurve(xg, thr_, ratio, knee_, expand) - xg; /* <= 0 dB */

		/* Smoothing: attack while the gain falls, release while it rises. */
		const double target = logEnv_ ? gc : dbToGain(gc);
		const double rel = autoRelease_ ? fastRelease_ : releaseCoef_;
		gFast_ = target < gFast_ ? attackCoef_ * gFast_ + (1 - attackCoef_) * target
					 : rel * gFast_ + (1 - rel) * target;
		double g = gFast_;
		if (autoRelease_) {
			/* Programme-dependent: a slow follower holds back the release after
			   long compression; short peaks recover at the fast rate. */
			gSlow_ = target < gSlow_ ? slowAttack_ * gSlow_ + (1 - slowAttack_) * target
						 : slowRelease_ * gSlow_ + (1 - slowRelease_) * target;
			g = std::min(gFast_, gSlow_);
		}
		const double gain = logEnv_ ? dbToGain(g) : g;

		/* Audio path, delayed by the lookahead. */
		double yl = l, yr = r;
		if (look_ > 0) {
			delay_[0][pos_] = static_cast<float>(l);
			delay_[1][pos_] = static_cast<float>(r);
			const size_t read = (pos_ + kDelaySize - static_cast<size_t>(look_)) % kDelaySize;
			yl = delay_[0][read], yr = delay_[1][read];
			pos_ = (pos_ + 1) % kDelaySize;
		}
		out_ += (outTarget_ - out_) * glide;
		wet_ += (wetTarget_ - wet_) * glide;
		const double mix = wet_ * gain * out_ + (1 - wet_);
		left[i] = static_cast<float>(yl * mix);
		right[i] = static_cast<float>(yr * mix);

		grPeak = std::max(grPeak, static_cast<float>(-gainToDb(gain)));
		levelPeak = std::max(levelPeak, static_cast<float>(xg));
	}
	if (std::abs(meanSq_) < 1e-30)
		meanSq_ = 0;
	meter[0].store(grPeak);
	meter[1].store(levelPeak);
}



} // namespace studiomixer::dsp::legacy

/* ---------------------------------------------------------------- helpers */

namespace {

using studiomixer::dsp::Compressor;
using studiomixer::dsp::Device;
using namespace dsptest;

using Setting = std::pair<const char *, double>;

void applyAll(Device &d, const std::vector<Setting> &settings)
{
	for (const auto &s : settings)
		set(d, s.first, s.second);
}

/* Noise from a fixed generator, so every run sees the same signal. */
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

/* Programme-like: a swelling tone, a noise burst and a quiet part, stereo. */
void programme(std::vector<float> &l, std::vector<float> &r, size_t n)
{
	l = sine(220.0, 0.5, n);
	r = sine(330.0, 0.4, n);
	const auto nl = noise(0.4, n, 1), nr = noise(0.4, n, 2);
	for (size_t i = 0; i < n; ++i) {
		const double env = 0.5 + 0.5 * std::sin(2.0 * studiomixer::dsp::kPi * 0.7 * static_cast<double>(i) / kRate);
		const double burst = (i / 4800) % 7 == 3 ? 1.0 : 0.05;
		l[i] = static_cast<float>(l[i] * env + nl[i] * burst);
		r[i] = static_cast<float>(r[i] * (1.2 - env) + nr[i] * burst);
	}
}

/* Amplitude of one frequency over n samples from start (whole cycles give an exact bin). */
double toneAmp(const std::vector<float> &x, size_t start, size_t n, double hz)
{
	double re = 0, im = 0;
	for (size_t i = 0; i < n; ++i) {
		const double w = 2.0 * studiomixer::dsp::kPi * hz * static_cast<double>(i) / kRate;
		re += x[start + i] * std::cos(w);
		im += x[start + i] * std::sin(w);
	}
	return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(n);
}

double toDb(double v)
{
	return 20.0 * std::log10(v + 1e-12);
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

std::unique_ptr<Compressor> make(const std::vector<Setting> &settings)
{
	auto c = std::make_unique<Compressor>();
	c->prepare(kRate);
	applyAll(*c, settings);
	return c;
}

/* A tone with a quiet tail; the gain reduction meter read every `block` frames. */
std::vector<double> grTrace(Compressor &c, const std::vector<float> &in, int block)
{
	std::vector<float> l = in, r = in;
	std::vector<double> gr;
	for (size_t i = 0; i + static_cast<size_t>(block) <= l.size(); i += static_cast<size_t>(block)) {
		c.process(&l[i], &r[i], block);
		gr.push_back(c.meter[0].load());
	}
	return gr;
}

/* Milliseconds after `from` (a block index) until the trace has fallen to half of its value there. */
double halfRecoveryMs(const std::vector<double> &gr, size_t from, int block)
{
	const double start = gr[from];
	for (size_t i = from; i < gr.size(); ++i)
		if (gr[i] <= 0.5 * start)
			return static_cast<double>(i - from) * block * 1000.0 / kRate;
	return 1e9;
}

/* A burst of `burstMs` of a loud tone, then a tone far below the threshold. */
std::vector<float> burstThenQuiet(double burstMs, double seconds)
{
	const size_t n = static_cast<size_t>(seconds * kRate);
	const size_t b = static_cast<size_t>(0.1 * kRate), e = b + static_cast<size_t>(burstMs * kRate / 1000.0);
	std::vector<float> x(n);
	for (size_t i = 0; i < n; ++i)
		x[i] = static_cast<float>((i >= b && i < e ? 0.5 : 0.0003) *
					  std::sin(2.0 * studiomixer::dsp::kPi * 1000.0 * static_cast<double>(i) / kRate));
	return x;
}

constexpr int kBlock = 48;

/* ---- the legacy-identity part */

int testBitIdentity()
{
	int fails = 0;
	std::vector<float> l0, r0;
	programme(l0, r0, static_cast<size_t>(3 * kRate));
	struct Config {
		const char *name;
		std::vector<Setting> v;
	};
	const std::vector<Config> configs = {
		{"defaults", {}},
		{"peak, auto release", {{"auto_release", 1}, {"threshold", -30}, {"ratio", 8}}},
		{"rms, lookahead 10 ms, lin", {{"model", 1}, {"lookahead", 2}, {"envelope", 0}, {"threshold", -25}}},
		{"makeup, dry/wet, sc hpf", {{"makeup", 1}, {"dry_wet", 60}, {"sc_hpf", 1}, {"sc_freq", 200}, {"output", 3}}},
		{"expand", {{"model", 2}, {"threshold", -30}, {"exp_ratio", 3}}},
		{"hard, fast", {{"ratio", 100}, {"attack", 0.05}, {"release", 10}, {"knee", 0}, {"threshold", -40}}},
	};
	for (const auto &cfg : configs) {
		Compressor now;
		studiomixer::dsp::legacy::Compressor old;
		now.prepare(kRate), old.prepare(kRate);
		applyAll(now, cfg.v), applyAll(old, cfg.v);
		std::vector<float> a0 = l0, a1 = r0, b0 = l0, b1 = r0;
		run(now, a0, a1);
		run(old, b0, b1);
		size_t bad = 0;
		for (size_t i = 0; i < a0.size(); ++i)
			bad += (std::memcmp(&a0[i], &b0[i], 4) != 0) + (std::memcmp(&a1[i], &b1[i], 4) != 0);
		fails += check(bad == 0 && now.latency() == old.latency(), std::string("compressor Clean bit-identical: ") + cfg.name,
			       static_cast<double>(bad));
	}
	return fails;
}

/* ---- static curves */

const char *kNames[] = {"Clean", "VCA bus", "FET", "Opto", "Vari-mu"};

int testStaticCurves()
{
	int fails = 0;
	for (int ch = 1; ch <= 4; ++ch) {
		const std::vector<Setting> cfg = {{"character", ch}, {"threshold", -30}, {"ratio", 4}, {"knee", 6}, {"color", 0}};
		auto c = make(cfg);
		bool monotone = true, belowOk = true;
		double prev = -1;
		for (double x = -70; x <= 6; x += 0.5) {
			const double gr = x - c->transfer(x);
			if (gr < prev - 1e-9)
				monotone = false;
			prev = gr;
			if (x <= -45 && gr > 0.05)
				belowOk = false;
		}
		const double gr20 = -10 - c->transfer(-10);
		fails += check(monotone, std::string(kNames[ch]) + " gain reduction never falls as level rises", prev);
		fails += check(belowOk, std::string(kNames[ch]) + " no reduction 15 dB under the threshold", 0);
		fails += check(gr20 > 3.0 && gr20 < 20.0, std::string(kNames[ch]) + " reduces 20 dB over threshold (dB)", gr20);

		/* The device's real steady state agrees with the curve the UI draws. */
		double worst = 0;
		for (double x : {-40.0, -25.0, -12.0, -3.0}) {
			auto d = make(cfg);
			const double amp = std::pow(10.0, x / 20.0);
			auto l = sine(1000.0, amp, static_cast<size_t>(4 * kRate)), r = l;
			run(*d, l, r);
			const double out = toDb(toneAmp(l, static_cast<size_t>(3 * kRate), 48000, 1000.0));
			worst = std::max(worst, std::abs(out - d->transfer(x)));
		}
		fails += check(worst < 0.8, std::string(kNames[ch]) + " steady state matches transfer() (max error dB)", worst);
	}

	/* Effective ratio rises with level for Opto and Vari-mu. */
	for (int ch : {3, 4}) {
		auto c = make({{"character", ch}, {"threshold", -40}, {"ratio", 8}, {"knee", 6}});
		auto eff = [&](double x) { return 2.0 / (c->transfer(x + 1.0) - c->transfer(x - 1.0)); };
		const double r1 = eff(-36), r2 = eff(-26), r3 = eff(-10);
		fails += check(r1 < r2 && r2 < r3 && r3 > 3.0, std::string(kNames[ch]) + " effective ratio rises with level (at -10 dB)", r3);
	}
	/* FET: a higher ratio makes the knee harder. */
	{
		auto lo = make({{"character", 2}, {"threshold", -30}, {"ratio", 2}, {"knee", 12}});
		auto hi = make({{"character", 2}, {"threshold", -30}, {"ratio", 20}, {"knee", 12}});
		const double a = -32 - lo->transfer(-32), b = -32 - hi->transfer(-32);
		fails += check(a > b + 0.1, "FET knee hardens with ratio (reduction 2 dB under thr, ratio 2 vs 20)", a - b);
	}
	/* Expand ignores the character, so the curve stays Clean's. */
	{
		auto e = make({{"model", 2}, {"character", 2}});
		auto k = make({{"model", 2}, {"character", 0}});
		fails += check(e->transfer(-50) == k->transfer(-50) && e->latency() == 0, "Expand ignores Character", 0);
	}
	return fails;
}

/* ---- timing */

int testTiming()
{
	int fails = 0;
	/* Opto: the release after a 2 s burst is slower than after a 50 ms burst. */
	{
		auto cfg = std::vector<Setting>{{"character", 3}, {"threshold", -30}, {"ratio", 6}, {"release", 100}, {"color", 0}};
		auto a = make(cfg), b = make(cfg);
		const auto shortGr = grTrace(*a, burstThenQuiet(50, 12), kBlock);
		const auto longGr = grTrace(*b, burstThenQuiet(2000, 12), kBlock);
		const size_t endShort = static_cast<size_t>((0.1 + 0.05) * kRate / kBlock) - 1;
		const size_t endLong = static_cast<size_t>((0.1 + 2.0) * kRate / kBlock) - 1;
		const double tShort = halfRecoveryMs(shortGr, endShort, kBlock);
		const double tLong = halfRecoveryMs(longGr, endLong, kBlock);
		std::printf("     Opto release to half: after 50 ms burst %.0f ms (GR %.1f dB), after 2 s burst %.0f ms (GR %.1f dB)\n", tShort,
			    shortGr[endShort], tLong, longGr[endLong]);
		fails += check(shortGr[endShort] > 2.0 && longGr[endLong] > 2.0, "Opto both bursts compress (dB)", shortGr[endShort]);
		fails += check(tLong > 1.8 * tShort, "Opto release slower after a long burst (ratio long/short)", tLong / tShort);
	}
	/* VCA bus with auto release: fast after a transient, slow after sustained compression. */
	{
		auto cfg = std::vector<Setting>{{"character", 1}, {"threshold", -30}, {"ratio", 6}, {"attack", 5}, {"auto_release", 1}, {"color", 0}};
		auto a = make(cfg), b = make(cfg);
		const auto shortGr = grTrace(*a, burstThenQuiet(50, 12), kBlock);
		const auto longGr = grTrace(*b, burstThenQuiet(2000, 12), kBlock);
		const size_t endShort = static_cast<size_t>((0.1 + 0.05) * kRate / kBlock) - 1;
		const size_t endLong = static_cast<size_t>((0.1 + 2.0) * kRate / kBlock) - 1;
		const double tShort = halfRecoveryMs(shortGr, endShort, kBlock);
		const double tLong = halfRecoveryMs(longGr, endLong, kBlock);
		std::printf("     VCA auto release to half: after 50 ms burst %.0f ms, after 2 s burst %.0f ms\n", tShort, tLong);
		fails += check(tLong > 2.0 * tShort, "VCA bus auto release slower after sustained compression (ratio)", tLong / tShort);
	}
	/* FET attack is faster than Opto's with the same knob. */
	{
		auto attackMs = [&](int ch) {
			auto c = make({{"character", ch}, {"threshold", -30}, {"ratio", 8}, {"attack", 1}, {"release", 200}, {"color", 0}});
			const size_t n = static_cast<size_t>(1.0 * kRate);
			std::vector<float> x(n);
			for (size_t i = 0; i < n; ++i)
				x[i] = static_cast<float>((i < 4800 ? 0.0003 : 0.5) *
							  std::sin(2.0 * studiomixer::dsp::kPi * 1000.0 * static_cast<double>(i) / kRate));
			const auto gr = grTrace(*c, x, 12);
			const double final = gr[gr.size() - 1];
			for (size_t i = 4800 / 12; i < gr.size(); ++i)
				if (gr[i] >= 0.63 * final)
					return static_cast<double>(i - 4800 / 12) * 12 * 1000.0 / kRate;
			return 1e9;
		};
		const double fet = attackMs(2), opto = attackMs(3);
		std::printf("     time to 63%% of the reduction: FET %.2f ms, Opto %.2f ms (attack knob 1 ms)\n", fet, opto);
		fails += check(fet < 1.5 && opto > 4.0 && fet < opto / 3.0, "FET attacks faster than Opto (opto ms / fet ms)", opto / std::max(fet, 0.01));
	}
	return fails;
}

/* ---- colour: harmonics, aliasing, latency */

double harmonicsDb(const std::vector<Setting> &cfg, double amp = 0.5)
{
	auto c = make(cfg);
	auto l = sine(1000.0, amp, static_cast<size_t>(2 * kRate)), r = l;
	run(*c, l, r);
	const size_t start = static_cast<size_t>(kRate);
	const double f = toneAmp(l, start, 48000, 1000.0);
	double worst = 0;
	for (double h : {2000.0, 3000.0, 4000.0, 5000.0})
		worst = std::max(worst, toneAmp(l, start, 48000, h));
	return toDb(worst / f);
}

int testColour()
{
	int fails = 0;
	const std::vector<Setting> base = {{"threshold", -30}, {"ratio", 4}, {"attack", 30}, {"release", 400}};
	for (int ch = 0; ch <= 4; ++ch) {
		auto cfg = base;
		cfg.push_back({"character", ch});
		cfg.push_back({"color", 100});
		const double full = harmonicsDb(cfg);
		cfg.back() = {"color", 0};
		const double none = harmonicsDb(cfg);
		std::printf("     %-8s harmonics: color 100 %.1f dB, color 0 %.1f dB\n", kNames[ch], full, none);
		if (ch == 0) {
			fails += check(full < -90.0, "Clean adds no harmonics (< -90 dB, color has no effect)", full);
			continue;
		}
		fails += check(none < -90.0, std::string(kNames[ch]) + " color 0 adds no harmonics (< -90 dB)", none);
		if (ch == 2 || ch == 4) {
			fails += check(full > -70.0 && full < -20.0, std::string(kNames[ch]) + " color 100 adds harmonics (dB)", full);
			auto more = base;
			more[0] = {"threshold", -45};
			more.push_back({"character", ch});
			more.push_back({"color", 100});
			auto less = base;
			less[0] = {"threshold", -12};
			less.push_back({"character", ch});
			less.push_back({"color", 100});
			const double hMore = harmonicsDb(more), hLess = harmonicsDb(less);
			std::printf("     %-8s harmonics with more GR %.1f dB, with little GR %.1f dB\n", kNames[ch], hMore, hLess);
			fails += check(hMore > hLess + 3.0, std::string(kNames[ch]) + " harmonics grow with gain reduction (dB)", hMore - hLess);
		}
	}
	/* Vari-mu is mostly even harmonics, FET leans less so. */
	{
		auto cfg = base;
		cfg.push_back({"character", 4});
		cfg.push_back({"color", 100});
		auto c = make(cfg);
		auto l = sine(1000.0, 0.5, static_cast<size_t>(2 * kRate)), r = l;
		run(*c, l, r);
		const double h2 = toneAmp(l, 48000, 48000, 2000.0), h3 = toneAmp(l, 48000, 48000, 3000.0);
		fails += check(h2 > h3, "Vari-mu second harmonic stronger than third (dB)", toDb(h2) - toDb(h3));
	}

	/* Aliasing: 11 kHz through heavy colour; the third harmonic (33 kHz) would fold to 15 kHz. */
	for (int ch : {2, 4}) {
		auto c = make({{"character", ch}, {"threshold", -50}, {"ratio", 10}, {"attack", 30}, {"release", 400}, {"color", 100}});
		auto l = sine(11000.0, 0.7, static_cast<size_t>(2 * kRate)), r = l;
		run(*c, l, r);
		const double f = toneAmp(l, 48000, 48000, 11000.0);
		double worst = 0;
		for (double hz : {15000.0, 7000.0, 4000.0, 1000.0, 3000.0, 19000.0, 21000.0})
			worst = std::max(worst, toneAmp(l, 48000, 48000, hz));
		fails += check(toDb(worst / f) < -60.0, std::string(kNames[ch]) + " aliasing under -60 dB (11 kHz in, dB)", toDb(worst / f));
	}

	/* Latency: the colour filters delay by a fixed amount, reported as latency; color 0 is a clean delay. */
	for (int ch = 0; ch <= 4; ++ch) {
		auto c = make({{"character", ch}, {"threshold", 6}, {"color", 0}, {"lookahead", 1}});
		std::vector<float> l(4800, 0.0f), r(4800, 0.0f);
		l[100] = 0.8f, r[100] = 0.8f;
		run(*c, l, r);
		size_t peak = 0;
		for (size_t i = 0; i < l.size(); ++i)
			if (std::abs(l[i]) > std::abs(l[peak]))
				peak = i;
		const int expect = ch == 0 ? 48 : 48 + studiomixer::dsp::HalfbandOs2x::kLatency;
		fails += check(c->latency() == expect && static_cast<int>(peak) == 100 + expect && std::abs(l[peak] - 0.8f) < 1e-4,
			       std::string(kNames[ch]) + " latency() equals the impulse delay (samples)", static_cast<double>(c->latency()));
	}
	{
		/* With colour on, the delay is the same. */
		auto c = make({{"character", 2}, {"threshold", 6}, {"color", 100}});
		std::vector<float> l(4800, 0.0f), r(4800, 0.0f);
		l[100] = 0.2f, r[100] = 0.2f;
		run(*c, l, r);
		size_t peak = 0;
		for (size_t i = 0; i < l.size(); ++i)
			if (std::abs(l[i]) > std::abs(l[peak]))
				peak = i;
		fails += check(static_cast<int>(peak) == 100 + c->latency(), "FET with colour keeps the same delay (peak at latency)", static_cast<double>(peak));
	}
	return fails;
}

/* ---- aliasing on a stepped signal (the audio lab's case) */

/* In-place radix-2 FFT of n (a power of two) complex values. */
void fft(std::vector<std::complex<double>> &a)
{
	const size_t n = a.size();
	for (size_t i = 1, j = 0; i < n; ++i) {
		size_t bit = n >> 1;
		for (; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if (i < j)
			std::swap(a[i], a[j]);
	}
	for (size_t len = 2; len <= n; len <<= 1) {
		const std::complex<double> w = std::polar(1.0, -2.0 * studiomixer::dsp::kPi / static_cast<double>(len));
		for (size_t i = 0; i < n; i += len) {
			std::complex<double> f = 1;
			for (size_t k = 0; k < len / 2; ++k, f *= w) {
				const auto u = a[i + k], v = a[i + k + len / 2] * f;
				a[i + k] = u + v, a[i + k + len / 2] = u - v;
			}
		}
	}
}

/* Worst component in dB below the fundamental that is not a harmonic of f0 (Blackman-Harris window, so a
   harmonic's skirt stays 7 bins wide). Looks at the 8192 samples ending at `end`. */
double worstAliasDb(const std::vector<float> &x, size_t end, double f0)
{
	constexpr size_t n = 8192;
	std::vector<std::complex<double>> a(n);
	for (size_t i = 0; i < n; ++i) {
		const double t = 2.0 * studiomixer::dsp::kPi * static_cast<double>(i) / (n - 1);
		const double w = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
		a[i] = x[end - n + i] * w;
	}
	fft(a);
	const double binHz = kRate / n;
	double fund = 0, worst = 0;
	for (size_t k = 1; k < n / 2; ++k) {
		const double h = static_cast<double>(k) * binHz / f0;
		const bool harmonic = std::abs(h - std::round(h)) * f0 < 7.0 * binHz;
		const double m = std::abs(a[k]);
		if (std::abs(h - 1.0) * f0 < 7.0 * binHz)
			fund = std::max(fund, m);
		else if (!harmonic)
			worst = std::max(worst, m);
	}
	return toDb(worst) - toDb(fund);
}

int testAliasStepped()
{
	int fails = 0;
	for (int ch : {2, 3, 4}) {
		auto c = make({{"character", ch}, {"threshold", -30}, {"ratio", 8}, {"color", 100}});
		const size_t step = static_cast<size_t>(0.5 * kRate);
		double worst = -200;
		std::printf("     %-8s alias (dBc) at -30 .. 0 dBFS:", kNames[ch]);
		for (int s = 0; s < 6; ++s) {
			const double amp = std::pow(10.0, (-30.0 + 6.0 * s) / 20.0);
			std::vector<float> l(step), r;
			/* The phase carries on from the previous step, so the level steps without a click. */
			for (size_t i = 0; i < step; ++i)
				l[i] = static_cast<float>(amp * std::sin(2.0 * studiomixer::dsp::kPi * 5000.0 *
									 static_cast<double>(i + step * static_cast<size_t>(s)) / kRate));
			r = l;
			run(*c, l, r);
			const double alias = worstAliasDb(l, step, 5000.0);
			std::printf(" %.1f", alias);
			worst = std::max(worst, alias);
		}
		std::printf("\n");
		fails += check(worst < -60.0, std::string(kNames[ch]) + " stepped 5 kHz: worst alias at every step under -60 dBc", worst);
	}
	return fails;
}

/* ---- no NaN, bounded, everywhere */

int testRobust()
{
	int fails = 0;
	const std::vector<std::vector<Setting>> extremes = {
		{{"threshold", -70}, {"ratio", 100}, {"attack", 0.01}, {"release", 1}, {"knee", 0}, {"color", 100}, {"output", 36}},
		{{"threshold", 6}, {"ratio", 1}, {"attack", 1000}, {"release", 3000}, {"knee", 18}, {"color", 100}},
		{{"threshold", -40}, {"ratio", 20}, {"attack", 0.01}, {"release", 3000}, {"auto_release", 1}, {"lookahead", 2}, {"sc_hpf", 1}},
	};
	for (int ch = 0; ch <= 4; ++ch) {
		int idx = 0;
		for (auto cfg : extremes) {
			cfg.push_back({"character", ch});
			auto c = make(cfg);
			auto l = noise(1.0, static_cast<size_t>(3 * kRate), 7u + static_cast<uint32_t>(ch)), r = noise(1.0, l.size(), 99);
			run(*c, l, r);
			/* A silent stretch and a rate change of the settings mid-stream. */
			std::vector<float> z(48000, 0.0f), z2(48000, 0.0f);
			set(*c, "ratio", 2);
			run(*c, z, z2);
			double peak = 0, peak2 = 0;
			const bool ok = finiteBounded(l, 200.0, &peak) && finiteBounded(r, 200.0, &peak2) && finiteBounded(z, 2.0, &peak2) && rmsDb(z, 24000, 48000) < -120.0;
			fails += check(ok, std::string(kNames[ch]) + " extreme setting " + std::to_string(idx++) + " finite and bounded (peak)", peak);
		}
	}
	return fails;
}

} // namespace

int test_compressor_character()
{
	std::printf("-- compressor character\n");
	int fails = 0;
	fails += testBitIdentity();
	fails += testStaticCurves();
	fails += testTiming();
	fails += testColour();
	fails += testAliasStepped();
	fails += testRobust();
	return fails;
}

DSPTEST_REGISTER(compressor_character);
