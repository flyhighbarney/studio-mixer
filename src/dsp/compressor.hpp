/*
Studio Mixer: a feed-forward compressor and expander after Giannoulis,
Massberg and Reiss, "Digital Dynamic Range Compressor Design" (JAES 2012):
Peak / RMS / Expand, soft knee, lookahead, Lin or Log envelope, auto release,
makeup, dry/wet and a sidechain high-pass. Design notes:
audio-lab/devices/compressor/README.md.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

namespace studiomixer::dsp {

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

} // namespace studiomixer::dsp
