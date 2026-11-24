/*
Studio Mixer: a stereo delay. Free or tempo-synced time per side, Link,
Offset, feedback through a band-pass in the loop, Ping Pong, an LFO on time
and filter, Repitch / Fade / Jump time changes, Freeze. Design notes:
audio-lab/devices/delay/README.md.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

namespace studiomixer::dsp {

class Delay : public Device {
public:
	enum P { TimeL, TimeR, Link, SyncL, SyncR, DivL, DivR, OffsetL, OffsetR, Tempo, Feedback, PingPong, FilterOn,
		 FilterFreq, FilterWidth, LfoRate, LfoTime, LfoFilter, Transition, Freeze, DryWet, kCount };
	enum TransitionValue { Repitch, Fade, Jump };

	const char *type() const override { return "delay"; }
	const std::vector<ParamInfo> &params() const override;

	/* The delay time of one side in ms from the UI's values (for the display). */
	double timeMs(int side) const;

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	double read(int ch, double delaySamples) const;
	static double sideTime(const std::vector<double> &v, int side);

	double target_[2] = {12000, 12000}; /* samples */
	double cur_[2] = {12000, 12000};
	double old_[2] = {12000, 12000}; /* Fade: the head being faded out */
	double fade_[2] = {1, 1};        /* Fade: 0 → 1 */
	double feedback_ = 0.5;
	bool pingPong_ = false, filterOn_ = false, freeze_ = false;
	double filterHz_ = 1000, filterQ_ = 0.7;
	double lfoRate_ = 1, lfoTime_ = 0, lfoFilter_ = 0;
	int transition_ = Repitch;
	double dryT_ = 0, wetT_ = 1, dry_ = 0, wet_ = 1;

	std::vector<float> buf_[2];
	size_t pos_ = 0;
	Section bp_[2];
	double lfo_ = 0;
	int coefCountdown_ = 0;
};

} // namespace studiomixer::dsp
