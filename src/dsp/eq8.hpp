/*
Studio Mixer: an eight-band EQ. Stereo, Left/Right or Mid/Side; each band
any of eight shapes; Adaptive Q and Scale. Design notes:
audio-lab/devices/eq-eight/README.md.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

#include <array>
#include <complex>

namespace studiomixer::dsp {

class Eq8 : public Device {
public:
	static constexpr int kBands = 8;
	/* Parameter layout: 4 globals, then for each set (A = Stereo / Left /
	   Mid, B = Right / Side) and band: on, type, freq, gain, q. */
	enum Global { Mode, Adaptive, ScalePct, Output, kGlobals };
	enum BandParam { On, Type, Freq, Gain, Q, kBandParams };
	enum ModeValue { Stereo, LeftRight, MidSide };

	static size_t index(int set, int band, BandParam p) { return kGlobals + (set * kBands + band) * kBandParams + p; }

	const char *type() const override { return "eq8"; }
	const std::vector<ParamInfo> &params() const override;

	/* The response of one set from the UI's values, for drawing. */
	std::complex<double> curve(int set, double hz) const;
	/* One band alone (for the selected band's shading). */
	std::complex<double> bandCurve(int set, int band, double hz) const;

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	struct Band {
		/* targets */
		bool on = false;
		Shape shape = Shape::Bell;
		double logF = 0, gain = 0, logQ = 0;
		/* smoothed */
		Shape curShape = Shape::Bell;
		double sLogF = 0, sGain = 0, sLogQ = 0;
		double amount = 0; /* 0 = bypassed, 1 = fully in */
		bool fresh = true;
		std::array<Coeffs, 4> coeffs;
		std::array<std::array<Section, 4>, 2> state; /* per channel */
	};

	void recompute(Band &band) const;
	static double effectiveQ(Shape shape, double q, double gain, bool adaptive);

	std::array<std::array<Band, kBands>, 2> sets_;
	int mode_ = Stereo, curMode_ = Stereo;
	double modeGain_ = 1.0;
	bool adaptive_ = false;
	double scale_ = 1.0;
	double outTarget_ = 1.0, out_ = 1.0;
};

} // namespace studiomixer::dsp
