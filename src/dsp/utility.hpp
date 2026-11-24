/*
Studio Mixer: Utility: gain, pan, width, mono and phase flips.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "device.hpp"

namespace studiomixer::dsp {

class Utility : public Device {
public:
	enum P { Gain, Pan, Width, Mono, InvertL, InvertR, kCount };

	const char *type() const override { return "utility"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"gain", "Gain", -36, 36, 0, "dB", Scale::Linear, {}, true},
			{"pan", "Pan", -100, 100, 0, "", Scale::Linear, {}, true},
			{"width", "Width", 0, 200, 100, "%", Scale::Linear, {}, true},
			{"mono", "Mono", 0, 1, 0, "", Scale::Toggle},
			{"invert_l", "Invert L", 0, 1, 0, "", Scale::Toggle},
			{"invert_r", "Invert R", 0, 1, 0, "", Scale::Toggle},
		};
		return list;
	}

protected:
	void update(const std::vector<double> &v) override
	{
		const double g = dbToGain(v[Gain]);
		/* Constant-power pan law, -3 dB at centre normalised back to unity. */
		const double angle = (v[Pan] / 100.0 + 1.0) * kPi / 4.0;
		gl_ = g * std::cos(angle) * std::sqrt(2.0) * (v[InvertL] > 0.5 ? -1 : 1);
		gr_ = g * std::sin(angle) * std::sqrt(2.0) * (v[InvertR] > 0.5 ? -1 : 1);
		width_ = v[Mono] > 0.5 ? 0.0 : v[Width] / 100.0;
	}

	void render(float *left, float *right, int frames) override
	{
		const double glide = 1.0 - onePole(0.02, sampleRate_);
		for (int i = 0; i < frames; ++i) {
			sl_ += (gl_ - sl_) * glide, sr_ += (gr_ - sr_) * glide, sw_ += (width_ - sw_) * glide;
			const double m = 0.5 * (left[i] + right[i]), s = 0.5 * (left[i] - right[i]) * sw_;
			left[i] = static_cast<float>((m + s) * sl_);
			right[i] = static_cast<float>((m - s) * sr_);
		}
	}

	void onPrepare() override { sl_ = gl_, sr_ = gr_, sw_ = width_; }

private:
	double gl_ = 1, gr_ = 1, width_ = 1;
	double sl_ = 1, sr_ = 1, sw_ = 1;
};

} // namespace studiomixer::dsp
