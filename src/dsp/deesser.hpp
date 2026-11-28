/*
Studio Mixer: De-esser. Turns down sibilance ("s", "sh", "t") only when it
sticks out: it compares the level above Freq with the voice's whole level,
so it works the same whether the singer is loud or quiet. When the band's
share of the energy rises over Threshold (vowels keep it 20-30 dB under,
an "s" brings it near 0 dB), it reduces by up to Range: in Split mode
only the top (a high shelf at Freq), in Wideband mode the whole signal.
Listen plays only what it hears (the band above Freq). Fast attack (0.5 ms)
and a short release (60 ms), so it catches each ess and lets go at once.
An original design from published de-essing methods (split-band dynamic
reduction keyed by the sibilance band's level against the broadband level).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace studiomixer::dsp {

class DeEsser : public Device {
public:
	enum P { Freq, Threshold, Range, Mode, Listen, kCount };
	enum ModeValue { Split, Wideband };

	const char *type() const override { return "deesser"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"freq", "Freq", 3000, 12000, 6500, "Hz", Scale::Log, {}, true},
			{"threshold", "Threshold", -40, 0, -15, "dB", Scale::Linear, {}, true},
			{"range", "Range", 0, 18, 6, "dB", Scale::Linear, {}, true},
			{"mode", "Mode", 0, 1, 0, "", Scale::Enum, {"Split", "Wideband"}},
			{"listen", "Listen", 0, 1, 0, "", Scale::Toggle},
		};
		return list;
	}

protected:
	void update(const std::vector<double> &v) override
	{
		freq_ = v[Freq];
		thr_ = v[Threshold];
		range_ = v[Range];
		wide_ = static_cast<int>(v[Mode]) == Wideband;
		listen_ = v[Listen] > 0.5;
		const Coeffs hp = cookbook(Shape::HighPass, freq_, 0.7071, 0, sampleRate_);
		for (int ch = 0; ch < 2; ++ch)
			det_[ch][0].c = det_[ch][1].c = hp;
	}

	void onPrepare() override
	{
		for (int ch = 0; ch < 2; ++ch) {
			for (Section *s : {&det_[ch][0], &det_[ch][1], &shelf_[ch]})
				s->z1 = s->z2 = 0;
		}
		envBand_ = envAll_ = 0;
		redDb_ = 0;
		attack_ = onePole(0.0005, sampleRate_);
		release_ = onePole(0.060, sampleRate_);
		allRelease_ = onePole(0.200, sampleRate_);
		setShelf(0);
	}

	void onReset() override { onPrepare(); }

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		float most = 0;
		for (int start = 0; start < frames; start += kSub) {
			const int count = std::min(kSub, frames - start);
			double band[2][kSub];
			for (int i = 0; i < count; ++i) {
				double b = 0, a = 0;
				for (int ch = 0; ch < 2; ++ch) {
					const double x = io[ch][start + i];
					band[ch][i] = det_[ch][1].run(det_[ch][0].run(x));
					b += band[ch][i] * band[ch][i];
					a += x * x;
				}
				/* Energy of the sibilance band and of the whole voice. */
				envBand_ = b > envBand_ ? attack_ * envBand_ + (1 - attack_) * b : release_ * envBand_ + (1 - release_) * b;
				envAll_ = a > envAll_ ? attack_ * envAll_ + (1 - attack_) * a : release_ * envAll_ + (1 - release_) * a;
			}
			/* How much of the voice's energy is sibilance, past the threshold:
			   vowels keep the band 20-30 dB under, an "s" brings it near 0. */
			const double share = 10.0 * std::log10(std::max(envBand_, 1e-20) / std::max(envAll_, 1e-20));
			redDb_ = envAll_ > 1e-10 ? std::clamp(share - thr_, 0.0, range_) : 0.0;
			most = std::max(most, static_cast<float>(redDb_));
			if (!wide_)
				setShelf(-redDb_);
			const double g = wide_ ? dbToGain(-redDb_) : 1.0;
			for (int i = 0; i < count; ++i)
				for (int ch = 0; ch < 2; ++ch) {
					const double x = io[ch][start + i];
					double y;
					if (listen_)
						y = band[ch][i];
					else if (wide_)
						y = x * g;
					else
						y = shelf_[ch].run(x);
					io[ch][start + i] = static_cast<float>(y);
				}
		}
		meter[0].store(most);
	}

private:
	static constexpr int kSub = 16;

	void setShelf(double db)
	{
		const Coeffs c = cookbook(Shape::HighShelf, freq_, 0.7071, db, sampleRate_);
		for (int ch = 0; ch < 2; ++ch)
			shelf_[ch].c = c;
	}

	double freq_ = 6500, thr_ = -15, range_ = 6, redDb_ = 0;
	bool wide_ = false, listen_ = false;
	double envBand_ = 0, envAll_ = 0, attack_ = 0, release_ = 0, allRelease_ = 0;
	std::array<std::array<Section, 2>, 2> det_;
	std::array<Section, 2> shelf_;
};

} // namespace studiomixer::dsp
