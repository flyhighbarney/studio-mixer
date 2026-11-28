/*
Studio Mixer: Saturation. One Drive knob for warmth and density: a soft
saturator, Tape (odd harmonics, symmetric) or Tube (adds even harmonics,
asymmetric), a Tone control (a gentle high cut after the saturation, to
keep it smooth) and Mix for parallel saturation. Auto gain keeps the
loudness where it was, so turning Drive up changes the character, not the
level. 2x oversampled with steep filters, so the added harmonics don't fold
back down. Original design from published waveshaping methods.

Distortion meter: a second copy of the same chain (the same filters, the same
oversampling, tone, mix and its own auto gain) runs with the curve left out. What the
real path adds to it is the harmonics the curve made, and its level against
the output is published as distortionDb(). Comparing against the same chain,
not against a plain input, keeps the filters' phase shift from reading as
distortion. The meter is the guard the console's watchdog reads: drive alone
can't say how much distortion there is (tanh(g*x) depends on the input level).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace studiomixer::dsp {

class Saturation : public Device {
public:
	enum P { Drive, Character, Tone, Mix, AutoGain, Output, kCount };
	enum CharacterValue { Tape, Tube };

	const char *type() const override { return "saturation"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"drive", "Drive", 0, 30, 0, "dB", Scale::Linear, {}, true},
			{"character", "Character", 0, 1, 0, "", Scale::Enum, {"Tape", "Tube"}, true},
			{"tone", "Tone", 2000, 20000, 20000, "Hz", Scale::Log},
			{"mix", "Mix", 0, 100, 100, "%", Scale::Linear, {}, true},
			{"auto_gain", "Auto gain", 0, 1, 1, "", Scale::Toggle},
			{"output", "Output", -12, 12, 0, "dB", Scale::Linear},
		};
		return list;
	}

	/* Added harmonics against the output, dB (-120 = none, or off). */
	float distortionDb() const override { return on() ? dist_.load(std::memory_order_relaxed) : -120.0f; }

protected:
	void update(const std::vector<double> &v) override
	{
		/* Drive 0 is nearly clean (the curve barely bends); 30 dB is heavy. */
		gain_ = 0.2 * dbToGain(v[Drive]);
		tube_ = static_cast<int>(v[Character]) == Tube;
		mix_ = v[Mix] / 100.0;
		auto_ = v[AutoGain] > 0.5;
		out_ = dbToGain(v[Output]);
		if (!seenUpdate_) { /* the first values are where it starts, not a glide from the defaults */
			seenUpdate_ = true;
			sGain_ = gain_, sMix_ = mix_, sOut_ = out_;
		}
		const Coeffs tone = cookbook(Shape::LowPass, v[Tone], 0.7071, 0, sampleRate_);
		for (int ch = 0; ch < 2; ++ch)
			tone_[ch].c = toneRef_[ch].c = tone;
		/* At 2x the rate: four Butterworth sections (48 dB/octave) under the
		   original Nyquist, for the zero-stuffing and before decimating. */
		for (int k = 0; k < 4; ++k) {
			const double q = 1.0 / (2.0 * std::cos((2 * k + 1) * kPi / 16.0));
			const Coeffs aa = cookbook(Shape::LowPass, 0.44 * sampleRate_, q, 0, 2 * sampleRate_);
			for (int ch = 0; ch < 2; ++ch)
				up_[ch][k].c = aa, down_[ch][k].c = aa, upRef_[ch][k].c = aa, downRef_[ch][k].c = aa;
		}
	}

	void onPrepare() override
	{
		for (int ch = 0; ch < 2; ++ch) {
			tone_[ch].z1 = tone_[ch].z2 = 0;
			toneRef_[ch].z1 = toneRef_[ch].z2 = 0;
			for (auto &s : up_[ch])
				s.z1 = s.z2 = 0;
			for (auto &s : down_[ch])
				s.z1 = s.z2 = 0;
			for (auto &s : upRef_[ch])
				s.z1 = s.z2 = 0;
			for (auto &s : downRef_[ch])
				s.z1 = s.z2 = 0;
			dc_[ch] = dcIn_[ch] = dcRef_[ch] = dcInRef_[ch] = dcInX_[ch] = dcOutX_[ch] = 0;
		}
		msIn_ = msOut_ = 1e-9;
		msAc_ = 0.0;
		acPrimed_ = false;
		acLevel_ = onePole(0.02, sampleRate_);
		msDist_ = 1e-12, msFinal_ = 1e-9, msRef_ = 1e-9, compRef_ = 1.0;
		dist_.store(-120.0f, std::memory_order_relaxed);
		comp_ = 1.0;
		level_ = onePole(0.300, sampleRate_);
		glide_ = 1.0 - onePole(0.02, sampleRate_);
		sGain_ = gain_, sMix_ = mix_, sOut_ = out_;
	}

	void onReset() override { onPrepare(); }

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		for (int i = 0; i < frames; ++i) {
			sGain_ += (gain_ - sGain_) * glide_, sMix_ += (mix_ - sMix_) * glide_, sOut_ += (out_ - sOut_) * glide_;
			double inSq = 0, outSq = 0, refSq = 0, acSq = 0;
			double wetCh[2], refCh[2];
			for (int ch = 0; ch < 2; ++ch) {
				const double x = io[ch][i];
				double y = 0, yRef = 0;
				for (int k = 0; k < 2; ++k) { /* 2x: the sample (doubled) and a zero */
					const double in = k == 0 ? 2.0 * x : 0.0;
					double u = in, uRef = in;
					for (auto &s : up_[ch])
						u = s.run(u);
					for (auto &s : upRef_[ch])
						uRef = s.run(uRef);
					u = shape(u); /* the reference leaves the curve out */
					for (auto &s : down_[ch])
						u = s.run(u);
					for (auto &s : downRef_[ch])
						uRef = s.run(uRef);
					if (k == 0)
						y = u, yRef = uRef;
				}
				/* Tube's bias leaves a DC offset: a 5 Hz blocker takes it out. */
				const double blocked = y - dcIn_[ch] + 0.9993 * dc_[ch];
				dcIn_[ch] = y, dc_[ch] = blocked;
				wetCh[ch] = tone_[ch].run(blocked);
				const double blockedRef = yRef - dcInRef_[ch] + 0.9993 * dcRef_[ch];
				dcInRef_[ch] = yRef, dcRef_[ch] = blockedRef;
				refCh[ch] = toneRef_[ch].run(blockedRef);
				/* The input's AC level (no DC): the meter says nothing about a
				   signal that is only DC (the oversampler's ripple on it is not
				   something anyone hears). */
				if (!acPrimed_)
					dcInX_[ch] = x; /* the first sample is the blocker's start, not a step */
				const double acIn = x - dcInX_[ch] + 0.9993 * dcOutX_[ch];
				dcInX_[ch] = x, dcOutX_[ch] = acIn;
				acSq += acIn * acIn;
				inSq += x * x, outSq += wetCh[ch] * wetCh[ch], refSq += refCh[ch] * refCh[ch];
			}
			/* Auto gain: the wet path at the input's loudness (300 ms). */
			msIn_ = level_ * msIn_ + (1 - level_) * inSq;
			msOut_ = level_ * msOut_ + (1 - level_) * outSq;
			if (auto_ && msIn_ > 1e-10)
				comp_ = std::clamp(std::sqrt(msIn_ / std::max(msOut_, 1e-12)), 0.25, 4.0);
			else if (!auto_)
				comp_ = 1.0;
			/* The reference's auto gain, the same rule: it makes up what the tone filter takes. */
			msRef_ = level_ * msRef_ + (1 - level_) * refSq;
			if (auto_ && msIn_ > 1e-10)
				compRef_ = std::clamp(std::sqrt(msIn_ / std::max(msRef_, 1e-12)), 0.25, 4.0);
			else if (!auto_)
				compRef_ = 1.0;
			double distSq = 0, finalSq = 0;
			for (int ch = 0; ch < 2; ++ch) {
				const double x = io[ch][i];
				const double pre = x + (wetCh[ch] * comp_ - x) * sMix_;
				/* What the curve added at the output, same level as the wet path. */
				const double added = (wetCh[ch] * comp_ - refCh[ch] * compRef_) * sMix_;
				distSq += added * added, finalSq += pre * pre;
				io[ch][i] = static_cast<float>(pre * sOut_);
			}
			acPrimed_ = true;
			msAc_ = acLevel_ * msAc_ + (1 - acLevel_) * acSq; /* a quick average: a DC step is forgotten within 0.4 s */
			msDist_ = level_ * msDist_ + (1 - level_) * distSq;
			msFinal_ = level_ * msFinal_ + (1 - level_) * finalSq;
		}
		/* Published once a block for the UI thread's watchdog. */
		double db = msFinal_ > 1e-10 ? 10.0 * std::log10(std::max(msDist_, 1e-20) / msFinal_) : -120.0;
		/* Nothing but DC (or nothing) coming in: nothing to measure. */
		if (msAc_ < 1e-10)
			db = -120.0;
		/* A meter that isn't a number fails closed: high, so the guard turns the drive down. */
		dist_.store(std::isfinite(db) ? static_cast<float>(std::clamp(db, -120.0, 20.0)) : 20.0f,
			    std::memory_order_relaxed);
	}

private:
	/* Unity gain at small levels in both modes. */
	double shape(double x) const
	{
		const double g = std::max(sGain_, 1e-3);
		if (!tube_)
			return std::tanh(g * x) / g;
		constexpr double b = 0.25; /* the bias that makes it asymmetric (even harmonics) */
		const double t = std::tanh(b);
		return (std::tanh(g * x + b) - t) / (g * (1.0 - t * t));
	}

	double gain_ = 0.2, mix_ = 1, out_ = 1;
	double sGain_ = 0.2, sMix_ = 1, sOut_ = 1, glide_ = 0;
	bool tube_ = false, auto_ = true, seenUpdate_ = false;
	double msIn_ = 1e-9, msOut_ = 1e-9, comp_ = 1.0, level_ = 0;
	std::array<Section, 2> tone_;
	std::array<std::array<Section, 4>, 2> up_, down_;
	double dc_[2] = {0, 0}, dcIn_[2] = {0, 0};
	/* The reference chain (no curve) for the distortion meter. */
	std::array<Section, 2> toneRef_;
	std::array<std::array<Section, 4>, 2> upRef_, downRef_;
	double dcRef_[2] = {0, 0}, dcInRef_[2] = {0, 0};
	double dcInX_[2] = {0, 0}, dcOutX_[2] = {0, 0}, msAc_ = 0.0, acLevel_ = 0.0; /* the input without DC, for the meter */
	bool acPrimed_ = false;
	double msDist_ = 1e-12, msFinal_ = 1e-9, msRef_ = 1e-9, compRef_ = 1.0;
	std::atomic<float> dist_{-120.0f};
};

} // namespace studiomixer::dsp
