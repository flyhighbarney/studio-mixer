/*
Studio Mixer: Air. Opens a sound up: Mid Air lifts the presence (a wide
bell, 3.2 kHz by default), High Air the top (a shelf, from 10 kHz by
default). Each lift is dynamic: it backs off as that band gets loud
(sibilance, a harsh note), so it brightens without getting sharp. On top,
each band's second harmonic (Saturation) adds the sparkle an exciter gives. An original design from published methods (dynamic EQ,
band-limited soft saturation); not a copy of any product.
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

class Air : public Device {
public:
	enum P { MidAir, HighAir, MidFreq, HighFreq, Drive, Output, Mix, kCount };

	const char *type() const override { return "air"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"mid_air", "Mid Air", 0, 100, 0, "%", Scale::Linear, {}, true},
			{"high_air", "High Air", 0, 100, 0, "%", Scale::Linear, {}, true},
			{"mid_freq", "Mid freq", 1500, 6000, 3200, "Hz", Scale::Log},
			{"high_freq", "High freq", 6000, 16000, 10000, "Hz", Scale::Log},
			{"drive", "Saturation", 0, 100, 35, "%", Scale::Linear},
			{"output", "Output", -12, 12, 0, "dB", Scale::Linear, {}, true},
			{"mix", "Mix", 0, 100, 100, "%", Scale::Linear},
		};
		return list;
	}

	static constexpr double kMidMaxDb = 6.0;  /* Mid Air at 100% on quiet material */
	static constexpr double kHighMaxDb = 9.0; /* High Air at 100% on quiet material */

	/* For the display: the bell's and the shelf's gains now (dB, after each
	   lift backed off for its band's level), and the sample rate. */
	double midGainDb() const { return liveMidDb_.load(std::memory_order_relaxed); }
	double highGainDb() const { return liveHighDb_.load(std::memory_order_relaxed); }
	double rate() const { return sampleRate_; }

protected:
	void update(const std::vector<double> &v) override
	{
		midAmt_ = v[MidAir] / 100.0;
		highAmt_ = v[HighAir] / 100.0;
		midFreq_ = v[MidFreq];
		highFreq_ = v[HighFreq];
		harm_ = v[Drive] / 100.0;
		out_ = dbToGain(v[Output]);
		mix_ = v[Mix] / 100.0;
		const Coeffs mid = cookbook(Shape::BandPass, midFreq_, 0.7, 0, sampleRate_);
		const Coeffs high = cookbook(Shape::HighPass, highFreq_, 0.7071, 0, sampleRate_);
		const Coeffs spark = cookbook(Shape::LowPass, 0.23 * sampleRate_, 0.7071, 0, sampleRate_);
		for (int ch = 0; ch < 2; ++ch) {
			midDet_[ch].c = mid;
			highDet_[ch].c = high;
			sparkLp_[ch].c = spark;
		}
	}

	void onPrepare() override
	{
		for (int ch = 0; ch < 2; ++ch) {
			for (Section *s : {&midDet_[ch], &highDet_[ch], &bell_[ch], &shelf_[ch], &sparkLp_[ch]})
				s->z1 = s->z2 = 0;
			envMid_[ch] = envHigh_[ch] = 0;
			eIn_[ch] = eOut_[ch] = 0;
		}
		attack_ = onePole(0.002, sampleRate_);
		release_ = onePole(0.080, sampleRate_);
		glide_ = 1.0 - onePole(0.02, sampleRate_ / kSub);
		sMid_ = midAmt_, sHigh_ = highAmt_, sOut_ = out_, sMix_ = mix_;
		recompute();
	}

	void onReset() override { onPrepare(); }

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		for (int start = 0; start < frames; start += kSub) {
			const int count = std::min(kSub, frames - start);
			sMid_ += (midAmt_ - sMid_) * glide_, sHigh_ += (highAmt_ - sHigh_) * glide_;
			sOut_ += (out_ - sOut_) * glide_, sMix_ += (mix_ - sMix_) * glide_;
			recompute();
			for (int i = start; i < start + count; ++i) {
				for (int ch = 0; ch < 2; ++ch) {
					const double x = io[ch][i];
					const double m = midDet_[ch].run(x);
					const double h = highDet_[ch].run(x);
					follow(envMid_[ch], std::abs(m));
					follow(envHigh_[ch], std::abs(h));
					/* The lift: a bell and a shelf whose gains follow the bands. */
					double y = shelf_[ch].run(bell_[ch].run(x));
					/* The sparkle: each band squared, which is its second
					   harmonic plus DC and carries no fundamental (so nothing
					   cancels); the DC is taken out. Louder bands sparkle more. */
					/* The high band feeds it only up to ~11 kHz, so its
					   harmonics stay under 22 kHz (nothing folds back). */
					const double hs = sparkLp_[ch].run(h);
					const double e = sMid_ * 2.0 * m * m + sHigh_ * 4.0 * hs * hs;
					const double blocked = e - eIn_[ch] + 0.999 * eOut_[ch];
					eIn_[ch] = e, eOut_[ch] = blocked;
					y += harm_ * blocked;
					io[ch][i] = static_cast<float>((x + (y - x) * sMix_) * sOut_);
				}
			}
		}
	}

private:
	static constexpr int kSub = 32;

	/* The gains now: each lift backs off as its band gets loud, halving at
	   about -18 dBFS (mid) / -24 dBFS (high) in the band. */
	void recompute()
	{
		const double em = std::max(envMid_[0], envMid_[1]), eh = std::max(envHigh_[0], envHigh_[1]);
		const double midDb = kMidMaxDb * sMid_ / (1.0 + em / 0.126);
		const double highDb = kHighMaxDb * sHigh_ / (1.0 + eh / 0.063);
		liveMidDb_.store(static_cast<float>(midDb), std::memory_order_relaxed);
		liveHighDb_.store(static_cast<float>(highDb), std::memory_order_relaxed);
		const Coeffs bell = cookbook(Shape::Bell, midFreq_, 0.7, midDb, sampleRate_);
		const Coeffs shelf = cookbook(Shape::HighShelf, highFreq_, 0.7071, highDb, sampleRate_);
		for (int ch = 0; ch < 2; ++ch) {
			bell_[ch].c = bell;
			shelf_[ch].c = shelf;
		}
	}

	void follow(double &env, double x) const
	{
		env = x > env ? attack_ * env + (1 - attack_) * x : release_ * env + (1 - release_) * x;
	}

	double midAmt_ = 0, highAmt_ = 0, midFreq_ = 3200, highFreq_ = 10000, harm_ = 0.35, out_ = 1, mix_ = 1;
	double sMid_ = 0, sHigh_ = 0, sOut_ = 1, sMix_ = 1;
	double attack_ = 0, release_ = 0, glide_ = 0;
	std::array<Section, 2> midDet_, highDet_, bell_, shelf_, sparkLp_;
	double envMid_[2] = {0, 0}, envHigh_[2] = {0, 0};
	double eIn_[2] = {0, 0}, eOut_[2] = {0, 0};
	std::atomic<float> liveMidDb_{0.0f}, liveHighDb_{0.0f};
};

} // namespace studiomixer::dsp
