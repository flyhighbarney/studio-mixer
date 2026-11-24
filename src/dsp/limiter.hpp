/*
Studio Mixer: a lookahead brickwall limiter with Standard, Soft Clip and
True Peak ceilings (true peak per ITU-R BS.1770 Annex 2, 4x oversampling),
Link, auto release and Maximize. Design notes:
audio-lab/devices/limiter/README.md.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "device.hpp"

#include <array>

namespace studiomixer::dsp {

/* 4x polyphase interpolator: 96 taps, 24 per phase (Kaiser-windowed sinc).
   BS.1770's 48-tap example under-reads by ~0.3 dB near fs/4. */
class TruePeak {
public:
	TruePeak();
	/* Push one sample; returns the largest |value| among the 4 points between
	   the previous and this sample. It describes the signal kDelay samples ago. */
	double push(double x);
	void reset();
	static constexpr int kDelay = 12;

private:
	static constexpr int kPerPhase = 24;
	std::array<std::array<double, kPerPhase>, 4> phase_;
	std::array<double, kPerPhase> hist_{};
	int pos_ = 0;
};

class Limiter : public Device {
public:
	enum P { Gain, Ceiling, Release, AutoRelease, Lookahead, Mode, Link, Maximize, Threshold, MaxOutput, kCount };
	enum ModeValue { Standard, SoftClip, TruePeakMode };

	const char *type() const override { return "limiter"; }
	const std::vector<ParamInfo> &params() const override;
	/* meter[0]: gain reduction dB (>= 0); meter[1]: output peak dB (true peak in True Peak mode). */

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	/* Sliding minimum over the last `size` values (monotonic deque). */
	struct MinWindow {
		std::vector<double> value;
		std::vector<int64_t> when;
		size_t head = 0, count = 0;
		void init(size_t capacity);
		double push(double v, int64_t now, int64_t window);
	};

	double inTarget_ = 1, in_ = 1;
	double ceiling_ = 1, limit_ = 1;
	int mode_ = TruePeakMode;
	double link_ = 1;
	double relCoef_ = 0, fastRel_ = 0, slowAtt_ = 0, slowRel_ = 0;
	bool autoRelease_ = false;
	int look_ = 72;
	int delay_ = 72;

	int64_t now_ = 0;
	MinWindow window_[2];
	double held_[2] = {1, 1}, slow_[2] = {1, 1};
	std::vector<double> box_[2];
	double boxSum_[2] = {0, 0};
	size_t boxPos_ = 0;
	std::vector<float> audio_[2];
	size_t audioPos_ = 0;
	TruePeak tp_[2];
	std::vector<double> sampleHist_[2]; /* |x| kDelay samples back, for True Peak mode */
};

} // namespace studiomixer::dsp
