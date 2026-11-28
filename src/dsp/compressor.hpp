/*
Studio Mixer: a feed-forward compressor and expander after Giannoulis,
Massberg and Reiss, "Digital Dynamic Range Compressor Design" (JAES 2012):
Peak / RMS / Expand, soft knee, lookahead, Lin or Log envelope, auto release,
makeup, dry/wet and a sidechain high-pass. Design notes:
the clean-room design notes (published DSP only).

Character picks how the same controls behave. Clean is the plain design above.
The others are original designs from the same paper (feed-forward and feed-back
detectors, log-domain gain smoothing, branching smooth peak detector) plus
published ideas about the circuits they imitate:
  VCA bus  feed-forward, log-domain, RMS-ish detector, program-dependent release.
  FET      fast feed-back detector (zero-delay solve), very fast attack, a knee
           that hardens as the ratio goes up, class-A-like colour.
  Opto     a photocell: ~10 ms attack, two-stage release whose slow stage slows
           the longer and harder it has compressed, a soft knee, a ratio that
           rises with level.
  Vari-mu  a ratio that grows with gain reduction, slow and smooth, tube-like
           (even-harmonic) colour.
Colour is a gentle waveshaper in front of the gain stage (as in a gain element
that sees the whole input and distorts more the further it is turned down), run
at 2x with a linear-phase filters; its strength grows with the gain
reduction. The signal passes unchanged through a fixed delay (reported as
latency) and only the distortion products go through the filters.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

#include <array>

namespace studiomixer::dsp {

/* A 2x oversampler for the colour stage. Up: a 31-tap linear-phase half-band FIR (Kaiser). Down: a 71-tap
   linear-phase low-pass (Kaiser, 80 dB) that passes to 17 kHz and is fully down by 24 kHz (at a 48 kHz base
   rate), so harmonics above the original Nyquist cannot fold back into the band. Only distortion products go
   through it, so its roll-off above 17 kHz does not touch the signal. Up then down is a pure delay of
   kLatency samples at the original rate. */
class HalfbandOs2x {
public:
	static constexpr int kUpTaps = 31, kDownTaps = 71;
	static constexpr int kLatency = ((kUpTaps - 1) / 2 + (kDownTaps - 1) / 2) / 2; /* 25, in original-rate samples */

	void reset()
	{
		upHist_.fill(0.0);
		downHist_.fill(0.0);
		upPos_ = downPos_ = 0;
	}

	/* The filters are designed for 48 kHz; at other rates the cut-off scales with the rate. */
	void setRate(double sampleRate)
	{
		if (sampleRate == rate_)
			return;
		rate_ = sampleRate;
		down_ = designDown(sampleRate);
	}

	/* One input sample in, the two samples at the doubled rate out. */
	void up(double x, double out[2])
	{
		upPos_ = (upPos_ + 1) & 31;
		upHist_[upPos_] = x;
		const auto &h = upCoeffs();
		double a = 0, b = 0;
		for (int k = 0; k < 16; ++k)
			a += h[2 * k] * upHist_[(upPos_ - k) & 31];
		for (int k = 0; k < 15; ++k)
			b += h[2 * k + 1] * upHist_[(upPos_ - k) & 31];
		out[0] = 2.0 * a, out[1] = 2.0 * b; /* x2 for the zero-stuffing */
	}

	/* The two doubled-rate samples in, one sample at the original rate out. */
	double down(double first, double second)
	{
		downPos_ = (downPos_ + 1) & 127;
		downHist_[downPos_] = first;
		double y = 0;
		for (int j = 0; j < kDownTaps; ++j)
			y += down_[static_cast<size_t>(j)] * downHist_[(downPos_ - j) & 127];
		downPos_ = (downPos_ + 1) & 127;
		downHist_[downPos_] = second;
		return y;
	}

private:
	static double i0(double x)
	{
		double sum = 1, term = 1;
		for (int k = 1; k < 40; ++k) {
			term *= (x / (2.0 * k)) * (x / (2.0 * k));
			sum += term;
		}
		return sum;
	}

	static const std::array<double, kUpTaps> &upCoeffs()
	{
		static const std::array<double, kUpTaps> h = [] {
			std::array<double, kUpTaps> t{};
			const double beta = 7.0;
			double total = 0;
			for (int n = 0; n < kUpTaps; ++n) {
				const double k = n - (kUpTaps - 1) / 2.0;
				const double sinc = k == 0 ? 1.0 : std::sin(kPi * k / 2.0) / (kPi * k / 2.0);
				const double r = k / ((kUpTaps - 1) / 2.0);
				const double win = i0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0(beta);
				t[static_cast<size_t>(n)] = 0.5 * sinc * win;
				total += t[static_cast<size_t>(n)];
			}
			for (auto &v : t)
				v /= total;
			return t;
		}();
		return h;
	}

	/* Cut-off in the middle of the 17 to 24 kHz transition band (scaled with the rate), DC gain 1. */
	static std::array<double, kDownTaps> designDown(double sampleRate)
	{
		std::array<double, kDownTaps> t{};
		const double fc = std::min(20500.0 * sampleRate / 48000.0, 0.45 * sampleRate) / (2.0 * sampleRate); /* cycles per 2x sample */
		const double beta = 7.86;
		double total = 0;
		for (int n = 0; n < kDownTaps; ++n) {
			const double k = n - (kDownTaps - 1) / 2.0;
			const double sinc = k == 0 ? 2.0 * fc : std::sin(2.0 * kPi * fc * k) / (kPi * k);
			const double r = k / ((kDownTaps - 1) / 2.0);
			const double win = i0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0(beta);
			t[static_cast<size_t>(n)] = sinc * win;
			total += t[static_cast<size_t>(n)];
		}
		for (auto &v : t)
			v /= total;
		return t;
	}

	double rate_ = 48000.0;
	std::array<double, kDownTaps> down_ = designDown(48000.0);
	std::array<double, 32> upHist_{};
	std::array<double, 128> downHist_{};
	int upPos_ = 0, downPos_ = 0;
};

class Compressor : public Device {
public:
	/* New parameters are only ever added at the end (saved desks). */
	enum P { Model, Threshold, Ratio, ExpRatio, Attack, Release, AutoRelease, Knee, Lookahead, Envelope, Makeup,
		 Output, DryWet, ScHpf, ScFreq, Character, Color, kCount };
	enum ModelValue { Peak, Rms, Expand };
	enum CharacterValue { Clean, Vca, Fet, Opto, VariMu };

	const char *type() const override { return "compressor"; }
	const std::vector<ParamInfo> &params() const override;

	/* Output level for an input level, both dB, from the UI's values (for
	   the transfer-curve display). Includes makeup, not Output. Follows the
	   chosen character's static curve (Expand always uses Clean's). */
	double transfer(double inDb) const;

	/* meter[0]: gain reduction in dB (>= 0); meter[1]: detector level in dB. */

	static double staticCurve(double xDb, double thr, double ratio, double knee, bool expand);
	static double autoMakeup(double thr, double ratio, double knee);
	/* Static output level (dB) of a compressing character for a steady input
	   level: Clean and VCA bus use staticCurve; FET is the settled state of its
	   feed-back loop; Opto and Vari-mu have a soft, level-dependent ratio. */
	static double characterCurve(int character, double xDb, double thr, double ratio, double knee);

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	void renderCharacter(float *left, float *right, int frames);
	void resetCharacter();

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

	/* Characters (everything below is unused by Clean). */
	int character_ = Clean; /* what is in effect: Expand forces Clean */
	double attackMs_ = 2, releaseMs_ = 100, colorTarget_ = 0, color_ = 0;
	double cSq_ = 0, cPeak_ = 0;                  /* detector states */
	double cGain_ = 0;                            /* smoothed gain, dB (<= 0) */
	double cStage1_ = 0, cStage2_ = 0, cMem_ = 0; /* Opto: the two stages and the photocell memory */
	double cAvg_ = 0;                             /* VCA: how long and hard it has been compressing */
	double cSmooth_ = 0;                          /* Vari-mu: the second smoothing pole */
	Section bright_[2];                           /* FET: the slight lift in the highs */
	HalfbandOs2x os_[2];
	double gxRing_[2][32] = {};
	int ringPos_ = 0;
	double rIn_[2] = {0, 0}, rOut_[2] = {0, 0}; /* DC blocker on the distortion products */
};

} // namespace studiomixer::dsp
