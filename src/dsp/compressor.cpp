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

/* Overshoot above the threshold in dB, with a quadratic soft knee of the given width. */
double overshoot(double x, double thr, double knee)
{
	const double d = x - thr;
	if (knee <= 0)
		return d > 0 ? d : 0.0;
	if (d <= -knee / 2)
		return 0.0;
	if (d >= knee / 2)
		return d;
	return (d + knee / 2) * (d + knee / 2) / (2 * knee);
}

/* The slope of overshoot() (0 below the knee, 1 above). */
double overshootSlope(double x, double thr, double knee)
{
	const double d = x - thr;
	if (knee <= 0)
		return d > 0 ? 1.0 : 0.0;
	if (d <= -knee / 2)
		return 0.0;
	if (d >= knee / 2)
		return 1.0;
	return (d + knee / 2) / knee;
}

/* FET: the knee hardens as the ratio goes up (all-buttons-in is nearly hard). */
double fetKnee(double ratio, double knee)
{
	const double r = std::min(ratio, 20.0);
	return knee * (1.0 - 0.85 * std::clamp((r - 1.0) / 19.0, 0.0, 1.0));
}

/* Opto: gain reduction for an input level. The ratio starts near 1 in a wide soft knee and rises
   with the level toward the set ratio (reduction = a*o^2/(o+6) for overshoot o). */
double optoReduction(double x, double thr, double ratio, double knee)
{
	const double a = ratio >= kInfRatio ? 1.0 : 1.0 - 1.0 / ratio;
	const double o = overshoot(x, thr, 2.0 * (knee + 6.0));
	return a * o * o / (o + 6.0);
}

/* Vari-mu: the ratio grows with the gain reduction itself (slope = a*(1 - e^(-o/8))). */
double variMuReduction(double x, double thr, double ratio, double knee)
{
	const double a = ratio >= kInfRatio ? 1.0 : 1.0 - 1.0 / ratio;
	const double o = overshoot(x, thr, knee + 4.0);
	return a * (o - 8.0 * (1.0 - std::exp(-o / 8.0)));
}

/* Colour: how hard the waveshaper is driven (base + perDb per dB of gain reduction; it sits in front of the gain
   stage, like a gain element that sees the whole input and distorts more the more it is turned down), its bias
   (even harmonics) and the lift in the highs at full colour, per character. */
struct Colour {
	double base, perDb, bias, shelfDb;
};
Colour colourOf(int character)
{
	switch (character) {
	case Compressor::Vca:
		return {0.10, 0.010, 0.05, 0.0};
	case Compressor::Fet:
		return {0.12, 0.030, 0.08, 1.5};
	case Compressor::Opto:
		return {0.10, 0.015, 0.12, 0.0};
	default: /* Vari-mu: a tube, mostly even harmonics */
		return {0.15, 0.030, 0.25, 0.0};
	}
}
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
		{"character", "Character", 0, 4, 0, "", Scale::Enum, {"Clean", "VCA bus", "FET", "Opto", "Vari-mu"}},
		{"color", "Color", 0, 100, 50, "%", Scale::Linear},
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

double Compressor::characterCurve(int character, double x, double thr, double ratio, double knee)
{
	switch (character) {
	case Fet: {
		/* Settled feed-back loop: g = -(R-1)*over(x+g), the detector sees the output. Monotone, so bisect. */
		const double k = fetKnee(ratio, knee);
		const double loop = std::min(ratio, kInfRatio) - 1.0;
		if (overshoot(x, thr, k) <= 0.0)
			return x;
		double lo = -(std::max(x - thr, 0.0) + k + 1.0), hi = 0.0;
		for (int i = 0; i < 48; ++i) {
			const double mid = 0.5 * (lo + hi);
			if (mid + loop * overshoot(x + mid, thr, k) > 0.0)
				hi = mid;
			else
				lo = mid;
		}
		return x + 0.5 * (lo + hi);
	}
	case Opto:
		return x - optoReduction(x, thr, ratio, knee);
	case VariMu:
		return x - variMuReduction(x, thr, ratio, knee);
	default: /* Clean, VCA bus */
		return staticCurve(x, thr, ratio, knee, false);
	}
}

double Compressor::transfer(double inDb) const
{
	const bool expand = static_cast<int>(get(Model)) == Expand;
	const double ratio = expand ? get(ExpRatio) : get(Ratio);
	const int character = expand ? static_cast<int>(Clean) : static_cast<int>(get(Character));
	double y = character == Clean ? staticCurve(inDb, get(Threshold), ratio, get(Knee), expand)
				      : characterCurve(character, inDb, get(Threshold), ratio, get(Knee));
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
	resetCharacter();
}

void Compressor::resetCharacter()
{
	cSq_ = cPeak_ = 0;
	cGain_ = cStage1_ = cStage2_ = cMem_ = cAvg_ = cSmooth_ = 0;
	bright_[0].reset(), bright_[1].reset();
	for (auto &o : os_)
		o.setRate(sampleRate_), o.reset();
	for (auto &r : gxRing_)
		std::fill(std::begin(r), std::end(r), 0.0);
	ringPos_ = 0;
	rIn_[0] = rIn_[1] = rOut_[0] = rOut_[1] = 0;
	color_ = colorTarget_;
}

void Compressor::onReset()
{
	for (auto &d : delay_)
		std::fill(d.begin(), d.end(), 0.0f);
	peakEnv_ = meanSq_ = 0;
	gFast_ = gSlow_ = logEnv_ ? 0.0 : 1.0;
	hpf_[0].reset(), hpf_[1].reset();
	resetCharacter();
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
	look_ = std::min(look_, static_cast<int>(kDelaySize) - 1 - HalfbandOs2x::kLatency);

	/* Character (Expand has none). */
	const int character = expand ? static_cast<int>(Clean) : std::clamp(static_cast<int>(v[Character]), 0, 4);
	if (character != character_) {
		character_ = character;
		cGain_ = cStage1_ = cStage2_ = cMem_ = cAvg_ = cSmooth_ = 0;
	}
	attackMs_ = v[Attack];
	releaseMs_ = v[Release];
	colorTarget_ = v[Color] / 100.0;
	if (character_ != Clean) {
		const Colour col = colourOf(character_);
		const Coeffs shelf = cookbook(Shape::HighShelf, 5000.0, 0.7071, col.shelfDb * colorTarget_, sampleRate_);
		bright_[0].c = shelf, bright_[1].c = shelf;
	}
	/* The colour stage's linear-phase filters delay the wet signal by a fixed amount. */
	setLatency(look_ + (character_ != Clean ? HalfbandOs2x::kLatency : 0));
}

void Compressor::render(float *left, float *right, int frames)
{
	if (character_ != Clean) {
		renderCharacter(left, right, frames);
		return;
	}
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

void Compressor::renderCharacter(float *left, float *right, int frames)
{
	const double glide = 1.0 - onePole(0.02, sampleRate_);
	const Colour col = colourOf(character_);
	const double thr = thr_, knee = knee_, ratio = ratio_;
	const double attackSec = attackMs_ / 1000.0, releaseSec = releaseMs_ / 1000.0;
	float grPeak = 0.0f, levelPeak = -120.0f;

	/* Per-character constants, once per block. */
	double detCoef = 0, atk = 0, rel = 0;
	switch (character_) {
	case Vca:
		detCoef = onePole(model_ == Rms ? 0.010 : 0.003, sampleRate_);
		atk = attackCoef_, rel = releaseCoef_;
		break;
	case Fet:
		detCoef = onePole(0.005, sampleRate_); /* fast peak release */
		atk = onePole(std::max(0.00002, attackSec * 0.25), sampleRate_);
		rel = releaseCoef_;
		break;
	case Opto:
		detCoef = onePole(0.015, sampleRate_);
		/* About 10 ms whatever the knob says: the knob leans on it only a little (4 to 30 ms). */
		atk = onePole(std::clamp(0.010 * std::pow(std::max(attackMs_, 0.01) / 2.0, 0.15), 0.004, 0.030), sampleRate_);
		break;
	default: /* Vari-mu */
		detCoef = onePole(model_ == Rms ? 0.012 : 0.006, sampleRate_);
		atk = onePole(std::max(0.003, attackSec) * 1.5, sampleRate_);
		break;
	}
	const double pole2 = onePole(0.002, sampleRate_);
	const double memRise = onePole(1.0, sampleRate_), memFall = onePole(3.0, sampleRate_);
	const double avgCoef = onePole(0.5, sampleRate_);
	const double rel1 = onePole(0.6 * releaseSec, sampleRate_);
	const double tb = std::tanh(col.bias);
	float *io[2] = {left, right};

	for (int i = 0; i < frames; ++i) {
		const double l = left[i], r = right[i];
		double dl = l, dr = r;
		if (scHpf_)
			dl = hpf_[0].run(dl), dr = hpf_[1].run(dr);
		const double d = std::max(std::abs(dl), std::abs(dr));

		/* Detector, in dB. */
		double level;
		if (character_ == Fet) {
			cPeak_ = d > cPeak_ ? d : detCoef * cPeak_ + (1 - detCoef) * d;
			level = cPeak_;
		} else {
			cSq_ = detCoef * cSq_ + (1 - detCoef) * d * d;
			level = std::sqrt(2.0 * cSq_); /* a sine reads its peak */
		}
		const double xg = gainToDb(level);

		/* Gain computer and smoothing, all in the log domain (gain in dB, <= 0). */
		double g = 0;
		switch (character_) {
		case Vca: {
			const double target = staticCurve(xg, thr, ratio, knee, false) - xg;
			double relCoef = rel;
			if (autoRelease_) {
				/* Dual time constant: fast after a transient, slow after sustained compression. */
				const double sustained = std::clamp(cAvg_ / 6.0, 0.0, 1.0);
				relCoef = onePole(0.040 + (1.200 - 0.040) * sustained * sustained, sampleRate_);
			}
			cGain_ = target < cGain_ ? atk * cGain_ + (1 - atk) * target
						 : relCoef * cGain_ + (1 - relCoef) * target;
			/* What the signal has been asking for, not what the gain did, or a slow release would feed itself. */
			cAvg_ = avgCoef * cAvg_ + (1 - avgCoef) * (-target);
			g = cGain_;
			break;
		}
		case Fet: {
			/* Feed-back: the detector reads the output, so the loop gain is (R-1) times the overshoot.
			   Solved with no delay (Newton on the implicit one-pole step), stable at any speed. */
			const double k = fetKnee(ratio, knee);
			const double loop = std::min(ratio, kInfRatio) - 1.0;
			const double f0 = -loop * overshoot(xg + cGain_, thr, k);
			const double c = f0 < cGain_ ? atk : rel;
			double gn = cGain_;
			for (int it = 0; it < 3; ++it) {
				const double fn = -loop * overshoot(xg + gn, thr, k);
				const double h = gn - c * cGain_ - (1 - c) * fn;
				gn -= h / (1.0 + (1 - c) * loop * overshootSlope(xg + gn, thr, k));
			}
			cGain_ = std::min(gn, 0.0);
			g = cGain_;
			break;
		}
		case Opto: {
			const double target = -optoReduction(xg, thr, ratio, knee);
			/* Harder compression lights the cell more: a faster attack. */
			const double aCoef = target < std::min(cStage1_, cStage2_)
						     ? std::pow(atk, 1.0 + 0.5 * std::min(-target / 10.0, 3.0))
						     : atk;
			/* Stage 1 lets go quickly; stage 2 slows with the photocell memory (how long and how hard). */
			const double rel2 = onePole(std::min(releaseSec * (4.0 + 16.0 * cMem_), 60.0), sampleRate_);
			cStage1_ = target < cStage1_ ? aCoef * cStage1_ + (1 - aCoef) * target
						     : rel1 * cStage1_ + (1 - rel1) * target;
			cStage2_ = target < cStage2_ ? aCoef * cStage2_ + (1 - aCoef) * target
						     : rel2 * cStage2_ + (1 - rel2) * target;
			g = 0.35 * cStage1_ + 0.65 * cStage2_;
			const double memTarget = std::clamp(-g / 15.0, 0.0, 1.0);
			const double mc = memTarget > cMem_ ? memRise : memFall;
			cMem_ = mc * cMem_ + (1 - mc) * memTarget;
			break;
		}
		default: { /* Vari-mu */
			const double target = -variMuReduction(xg, thr, ratio, knee);
			/* Slow and smooth: the release stretches with the gain reduction already applied. */
			const double relCoef = onePole(releaseSec * (1.0 + std::min(-cGain_, 20.0) / 10.0), sampleRate_);
			cGain_ = target < cGain_ ? atk * cGain_ + (1 - atk) * target
						 : relCoef * cGain_ + (1 - relCoef) * target;
			cSmooth_ = pole2 * cSmooth_ + (1 - pole2) * cGain_;
			g = cSmooth_;
			break;
		}
		}
		if (g > 0.0)
			g = 0.0;
		const double gain = dbToGain(g);

		/* Audio path: lookahead, the colour, then the gain. The dry path waits for the colour filters too. */
		delay_[0][pos_] = static_cast<float>(l);
		delay_[1][pos_] = static_cast<float>(r);
		const size_t readWet = (pos_ + kDelaySize - static_cast<size_t>(look_)) % kDelaySize;
		const size_t readDry =
			(pos_ + kDelaySize - static_cast<size_t>(look_ + HalfbandOs2x::kLatency)) % kDelaySize;
		pos_ = (pos_ + 1) % kDelaySize;

		/* Colour: the drive grows with the gain reduction. */
		color_ += (colorTarget_ - color_) * glide;
		const double drive = color_ > 1e-4 ? color_ * (col.base + col.perDb * -g) : 0.0;
		const double dr0 = std::max(drive, 1e-3);
		const double norm = 1.0 / (dr0 * (1.0 - tb * tb));
		ringPos_ = (ringPos_ + 1) & 31;
		out_ += (outTarget_ - out_) * glide;
		wet_ += (wetTarget_ - wet_) * glide;
		for (int ch = 0; ch < 2; ++ch) {
			const double x = static_cast<double>(delay_[ch][readWet]);
			gxRing_[ch][ringPos_] = x;
			const double main = gxRing_[ch][(ringPos_ - HalfbandOs2x::kLatency) & 31]; /* x, kLatency samples ago */
			double u[2];
			os_[ch].up(x, u);
			double z0 = 0, z1 = 0;
			if (drive > 0.0) {
				/* Only what the waveshaper adds goes through the filters (u is at unity gain). */
				if (col.bias > 0.0) {
					z0 = (std::tanh(dr0 * u[0] + col.bias) - tb) * norm - u[0];
					z1 = (std::tanh(dr0 * u[1] + col.bias) - tb) * norm - u[1];
				} else {
					z0 = std::tanh(dr0 * u[0]) / dr0 - u[0];
					z1 = std::tanh(dr0 * u[1]) / dr0 - u[1];
				}
			}
			const double add = os_[ch].down(z0, z1);
			/* A 5 Hz blocker takes the DC the bias leaves. */
			const double blocked = add - rIn_[ch] + 0.9993 * rOut_[ch];
			rIn_[ch] = add, rOut_[ch] = std::abs(blocked) < 1e-25 ? 0.0 : blocked;
			double wet = (main + blocked) * gain;
			if (character_ == Fet)
				wet = bright_[ch].run(wet);
			const double dry = static_cast<double>(delay_[ch][readDry]);
			io[ch][i] = static_cast<float>(wet * out_ * wet_ + dry * (1 - wet_));
		}

		grPeak = std::max(grPeak, static_cast<float>(-g));
		levelPeak = std::max(levelPeak, static_cast<float>(xg));
	}
	bright_[0].flush(), bright_[1].flush();
	if (std::abs(cSq_) < 1e-30)
		cSq_ = 0;
	meter[0].store(grPeak);
	meter[1].store(levelPeak);
}

} // namespace studiomixer::dsp
