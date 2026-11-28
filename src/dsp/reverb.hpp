/*
Studio Mixer: an algorithmic reverb. Predelay, input filters, early
reflections, four Schroeder allpass diffusers (1962) and a feedback delay
network with a Householder matrix after Jot and Chaigne (1991), with
frequency-dependent decay, chorus and freeze. Design notes:
the clean-room design notes (published DSP only).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

#include <array>

namespace studiomixer::dsp {

class Reverb : public Device {
public:
	enum P { Predelay, Size, Decay, HighDecay, LoCut, LoCutFreq, HiCut, HiCutFreq, Diffusion, Early, Diffuse, Width,
		 Chorus, ChorusRate, Quality, Freeze, DryWet, Type, kCount };
	/* Type (the last parameter). Custom: the user's knobs alone, as always. The
	   others voice the engine inside (line lengths, early reflection pattern,
	   diffusion, decay balance, modulation, a gate for Drum) on top of the knobs,
	   which keep their own values and meaning. */
	enum TypeValue { Custom, Room, Hall, Plate, Chamber, Drum, kTypes };
	static constexpr int kMaxLines = 16;

	const char *type() const override { return "reverb"; }
	const std::vector<ParamInfo> &params() const override;

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	struct Allpass {
		std::vector<float> buf;
		size_t pos = 0;
		size_t len = 1;
		double run(double x, double g);
	};

	/* What a type does inside; 1 / 0 / false everywhere is Custom. */
	struct Voicing {
		double lenScale = 1; /* delay line lengths */
		double decayMul = 1; /* decay time, all bands */
		double lowMul = 1;   /* extra decay at low frequencies */
		double highMul = 1;  /* High decay knob scaled (brighter > 1) */
		double diffAdd = 0;  /* allpass diffusion coefficient */
		double erGain = 1;   /* early reflection level */
		double erSpace = 1;  /* early reflection spacing */
		double modAdd = 0;   /* chorus depth (0..1) added */
		double tailGain = 1; /* diffuse tail level */
		bool gate = false;   /* gate the wet signal with the input envelope */
	};
	static Voicing voicingFor(int type);
	/* Audio thread: settings the engine runs with, from the knobs and voice_. */
	void applyVoicing();
	double readLine(int line, double delay) const;

	/* settings */
	double predelay_ = 0, size_ = 1, decay_ = 2, hf_ = 0.5, diffusion_ = 0.7;
	double early_ = 1, diffuse_ = 1, width_ = 1, chorus_ = 0, chorusRate_ = 0.5;
	int lines_ = 16;
	bool freeze_ = false, loCut_ = false, hiCut_ = false;
	double dryT_ = 0, wetT_ = 1, dry_ = 0, wet_ = 1;
	Section loCutF_, hiCutF_;

	/* state */
	std::vector<float> pre_;
	size_t prePos_ = 0;
	std::array<Allpass, 4> diffusers_;
	std::array<std::vector<float>, kMaxLines> line_;
	size_t linePos_ = 0;
	std::array<double, kMaxLines> len_{}, damp_{}, b_{}, p_{};
	double phase_ = 0;
	double predelayS_ = 0; /* smoothed, in samples */

	/* type: target, the one playing, and the fade around a switch */
	int type_ = Custom, curType_ = Custom;
	bool typeInit_ = true;
	double typeFade_ = 1.0;
	Voicing voice_;
	double diffusionEff_ = 0.7, earlyEff_ = 1, diffuseEff_ = 1, chorusEff_ = 0, decayLow_ = 2, decayHigh_ = 1;
	/* Drum's gate */
	double env_ = 0, gateGain_ = 1;
	int64_t gateHold_ = 0;
};

} // namespace studiomixer::dsp
