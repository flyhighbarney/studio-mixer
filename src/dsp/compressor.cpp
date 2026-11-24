/*
Studio Mixer: compressor / expander.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "compressor.hpp"

#include <algorithm>

namespace studiomixer::dsp {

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

} // namespace studiomixer::dsp
