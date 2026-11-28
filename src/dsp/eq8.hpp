/*
Studio Mixer: an eight-band EQ. Stereo, Left/Right or Mid/Side; each band
any of eight shapes; Adaptive Q and Scale. Design notes:
the clean-room design notes (published DSP only).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

#include <array>
#include <atomic>
#include <complex>
#include <vector>

namespace studiomixer::dsp {

class Eq8 : public Device {
public:
	static constexpr int kBands = 8;
	/* Parameter layout: 4 globals, then for each set (A = Stereo / Left /
	   Mid, B = Right / Side) and band: on, type, freq, gain, q. */
	enum Global { Mode, Adaptive, ScalePct, Output, kGlobals };
	enum BandParam { On, Type, Freq, Gain, Q, kBandParams };
	enum ModeValue { Stereo, LeftRight, MidSide };
	/* Character (the last parameter, after all band parameters). Clean: the
	   cookbook sections as they always were. Analog: proportional-Q bells and
	   analog-matched bells and shelves (see eq8.cpp). */
	enum CharacterValue { Clean, Analog };

	static size_t index(int set, int band, BandParam p) { return kGlobals + (set * kBands + band) * kBandParams + p; }
	static constexpr size_t kCharacterIndex = kGlobals + 2 * kBands * kBandParams;

	const char *type() const override { return "eq8"; }
	const std::vector<ParamInfo> &params() const override;

	/* The response of one set from the UI's values, for drawing. */
	std::complex<double> curve(int set, double hz) const;
	/* One band alone (for the selected band's shading). Both use the same
	   coefficient maker as the audio (makeSection), whatever the Character. */
	std::complex<double> bandCurve(int set, int band, double hz) const;
	/* Response of one set in dB at a frequency (curve(), as dB). */
	double responseDb(int set, double hz) const { return gainToDb(std::abs(curve(set, hz))); }

	/* The RTA's taps: what goes into the EQ and what comes out (mono, the
	   two sides averaged), written by the audio thread only while some view
	   watches. UI thread: watch(true/false) in pairs; latest() copies the
	   newest n samples of both (false until that many were written). */
	static constexpr size_t kTapSize = 8192;
	void watch(bool on) { watchers_.fetch_add(on ? 1 : -1); }
	bool latest(std::vector<float> &in, std::vector<float> &out, size_t n) const;
	double rate() const { return sampleRate_; }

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
		int curCharacter = Clean; /* the character the coefficients are made with */
		double sLogF = 0, sGain = 0, sLogQ = 0;
		double amount = 0; /* 0 = bypassed, 1 = fully in */
		bool fresh = true;
		std::array<Coeffs, 4> coeffs;
		std::array<std::array<Section, 4>, 2> state; /* per channel */
	};

	void renderBands(float *left, float *right, int frames);
	void recompute(Band &band) const;
	static double effectiveQ(Shape shape, double q, double gain, bool adaptive, int character);
	/* One section of a band for a character: the single place audio and drawing get coefficients from. */
	static Coeffs makeSection(Shape shape, int index, double hz, double q, double gainDb, double sampleRate,
				  int character);

	std::array<std::array<Band, kBands>, 2> sets_;
	int mode_ = Stereo, curMode_ = Stereo;
	double modeGain_ = 1.0;
	bool adaptive_ = false;
	int character_ = Clean;
	double scale_ = 1.0;
	double outTarget_ = 1.0, out_ = 1.0;

	std::atomic<int> watchers_{0};
	std::array<std::atomic<float>, kTapSize> tapIn_{}, tapOut_{};
	std::atomic<uint64_t> tapWritten_{0};
};

} // namespace studiomixer::dsp
