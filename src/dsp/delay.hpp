/*
Studio Mixer: a stereo delay. Free or tempo-synced time per side, Link,
Offset, feedback through a band-pass in the loop, Ping Pong, an LFO on time
and filter, Repitch / Fade / Jump time changes, Freeze. Design notes:
the clean-room design notes (published DSP only).

Mode Tape (new parameters at the end; Digital ignores them and is unchanged):
  Saturation  a tanh in the feedback loop with first-order antiderivative
              anti-aliasing (Parker, Zavalishin and Le Bivic, DAFx 2016), so
              feedback of 100% and more settles instead of running away.
  Age         each repeat passes a low-pass and a high-pass in the loop, so it
              gets duller and thinner every time (generation loss).
  Wobble      the read pointer moves with a slow wow, a faster flutter and a
              smooth random drift, read through the same 4-point cubic
              interpolation; the delay moves in proportion to the distance, as
              it would on a tape that speeds up and slows down.
  Taps        1 to 16 playback heads at equal fractions of the time, summed;
              the feedback comes from the last head.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"

namespace studiomixer::dsp {

class Delay : public Device {
public:
	enum P { TimeL, TimeR, Link, SyncL, SyncR, DivL, DivR, OffsetL, OffsetR, Tempo, Feedback, PingPong, FilterOn,
		 FilterFreq, FilterWidth, LfoRate, LfoTime, LfoFilter, Transition, Freeze, DryWet, Mode, Saturation, Age,
		 Wobble, Taps, kCount };
	enum TransitionValue { Repitch, Fade, Jump };
	enum ModeValue { Digital, Tape };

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
	void renderTape(float *left, float *right, int frames);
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

	/* Tape mode */
	bool tape_ = false;
	double satDrive_ = 0; /* 0 = off */
	double wobble_ = 0;
	int taps_ = 1;
	Section loopLp_[2], loopHp_[2];
	double adaaX_[2] = {0, 0};
	double wowPhase_ = 0, flutterPhase_ = 0;
	uint32_t rng_[2] = {0x12345678u, 0x9e3779b9u};
	double drift_[2] = {0, 0}, driftNext_[2] = {0, 0}, driftPhase_[2] = {0, 0};
};

} // namespace studiomixer::dsp
