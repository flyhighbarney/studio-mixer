/*
Studio Mixer: Imager. Stereo width that never breaks the mono mix.

It works on Mid = (L+R)/2 and Side = (L-R)/2. Width is the Side gain
(0 % = mono, 100 % = as it came, 200 % = Side +6 dB). Bass mono takes the
Side out below a frequency (two Butterworth high-pass sections on the Side
only), so the low end stays centred on subs. Widen gives a mono source
(a keyboard DI, one mic) a stereo image: a short delayed copy of the Mid,
with its lows cut, is added to the Side only. Left gets +copy and right
-copy, so they cancel exactly when summed: the mono mix (L+R) is the input's
mono mix, bit for bit, whatever Widen, Width or Bass mono do. Balance moves
the image, Mono listens to the mono sum. The meter shows the correlation
(+1 mono, 0 wide, below 0 out of phase).

An original design from the published mid/side and complementary-delay
decorrelation methods; no code from any product.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace studiomixer::dsp {

class Imager : public Device {
public:
	enum P { Width, BassMono, BassFreq, Widen, Spread, Balance, Mono, kCount };

	const char *type() const override { return "imager"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"width", "Width", 0, 200, 100, "%", Scale::Linear, {}, true},
			{"bassmono", "Bass mono", 0, 1, 0, "", Scale::Toggle, {}, true},
			{"bassfreq", "Bass mono below", 40, 400, 120, "Hz", Scale::Log},
			{"widen", "Widen", 0, 100, 0, "%", Scale::Linear, {}, true},
			{"spread", "Spread", 3, 30, 12, "ms", Scale::Linear},
			{"balance", "Balance", -100, 100, 0, "%", Scale::Linear},
			{"mono", "Mono", 0, 1, 0, "", Scale::Toggle},
		};
		return list;
	}

	/* The display's tap: every kTapStride-th output sample pair, in a ring,
	   written by the audio thread only while some view watches. UI thread:
	   watch(true/false) in pairs; readTap() copies up to `max` pairs newer
	   than `cursor` and moves it (start with UINT64_MAX: from now on).
	   Returns how many. */
	static constexpr size_t kTapSize = 4096;
	static constexpr int kTapStride = 8;
	void watch(bool on) { watchers_.fetch_add(on ? 1 : -1); }
	size_t readTap(uint64_t &cursor, float *l, float *r, size_t max) const
	{
		const uint64_t written = tapWritten_.load(std::memory_order_acquire);
		if (cursor == UINT64_MAX || cursor > written)
			cursor = written;
		if (written - cursor > kTapSize / 2)
			cursor = written - kTapSize / 2;
		size_t n = 0;
		while (cursor < written && n < max) {
			const size_t at = static_cast<size_t>(cursor % kTapSize);
			l[n] = tapL_[at].load(std::memory_order_relaxed);
			r[n] = tapR_[at].load(std::memory_order_relaxed);
			++cursor, ++n;
		}
		return n;
	}

protected:
	void update(const std::vector<double> &v) override
	{
		widthT_ = v[Width] / 100.0;
		bassMono_ = v[BassMono] > 0.5;
		widenT_ = v[Widen] / 100.0 * 0.7; /* 100 % = copy 3 dB under the Mid */
		delay_ = std::clamp(static_cast<int>(std::lround(v[Spread] / 1000.0 * sampleRate_)), 1,
				    static_cast<int>(buf_.size()) - 1);
		const double b = v[Balance] / 100.0;
		balLT_ = b > 0 ? 1.0 - b : 1.0;
		balRT_ = b < 0 ? 1.0 + b : 1.0;
		mono_ = v[Mono] > 0.5;
		if (!started_) /* the first settings apply at once, no glide */
			width_ = widthT_, widen_ = widenT_, balL_ = balLT_, balR_ = balRT_;
		/* Fourth-order Butterworth high-pass on the Side (Q 0.541, 1.307). */
		sideHp_[0].c = cookbook(Shape::HighPass, v[BassFreq], 0.5412, 0, sampleRate_);
		sideHp_[1].c = cookbook(Shape::HighPass, v[BassFreq], 1.3066, 0, sampleRate_);
		/* Widen's copy keeps its lows out of the Side. */
		const double cut = std::max(250.0, v[BassFreq]);
		copyHp_[0].c = cookbook(Shape::HighPass, cut, 0.5412, 0, sampleRate_);
		copyHp_[1].c = cookbook(Shape::HighPass, cut, 1.3066, 0, sampleRate_);
	}

	void onPrepare() override
	{
		buf_.assign(static_cast<size_t>(0.032 * sampleRate_) + 2, 0.0f);
		smooth_ = onePole(0.02, sampleRate_);
		corrC_ = onePole(0.3, sampleRate_);
		started_ = false;
		onReset();
	}

	void onReset() override
	{
		std::fill(buf_.begin(), buf_.end(), 0.0f);
		pos_ = 0;
		for (Section *s : {&sideHp_[0], &sideHp_[1], &copyHp_[0], &copyHp_[1]})
			s->reset();
		lr_ = ll_ = rr_ = 0;
	}

	void render(float *left, float *right, int frames) override
	{
		const size_t size = buf_.size();
		started_ = true;
		for (int i = 0; i < frames; ++i) {
			/* Smooth every gain so moves don't click. */
			width_ = widthT_ + (width_ - widthT_) * smooth_;
			widen_ = widenT_ + (widen_ - widenT_) * smooth_;
			balL_ = balLT_ + (balL_ - balLT_) * smooth_;
			balR_ = balRT_ + (balR_ - balRT_) * smooth_;

			const double l = left[i], r = right[i];
			const double mid = 0.5 * (l + r);
			double side = 0.5 * (l - r);
			if (bassMono_)
				side = sideHp_[1].run(sideHp_[0].run(side));
			side *= width_;

			/* The delayed, low-cut Mid goes into the Side only. */
			buf_[pos_] = static_cast<float>(mid);
			const double late = buf_[(pos_ + size - static_cast<size_t>(delay_)) % size];
			pos_ = (pos_ + 1) % size;
			side += widen_ * copyHp_[1].run(copyHp_[0].run(late));

			double outL = mid + side, outR = mid - side;
			if (mono_)
				outL = outR = mid;
			outL *= balL_;
			outR *= balR_;

			lr_ = corrC_ * lr_ + (1 - corrC_) * outL * outR;
			ll_ = corrC_ * ll_ + (1 - corrC_) * outL * outL;
			rr_ = corrC_ * rr_ + (1 - corrC_) * outR * outR;
			left[i] = static_cast<float>(outL);
			right[i] = static_cast<float>(outR);
		}
		for (Section *s : {&sideHp_[0], &sideHp_[1], &copyHp_[0], &copyHp_[1]})
			s->flush();
		const double den = std::sqrt(ll_ * rr_);
		meter[0].store(den > 1e-12 ? static_cast<float>(lr_ / den) : 1.0f);
		pushTap(left, right, frames);
	}

private:
	/* Audio thread: every kTapStride-th output pair, while watched. */
	void pushTap(const float *left, const float *right, int frames)
	{
		if (watchers_.load(std::memory_order_relaxed) <= 0) {
			tapPhase_ = 0;
			return;
		}
		uint64_t w = tapWritten_.load(std::memory_order_relaxed);
		int i = tapPhase_;
		for (; i < frames; i += kTapStride, ++w) {
			const size_t at = static_cast<size_t>(w % kTapSize);
			tapL_[at].store(left[i], std::memory_order_relaxed);
			tapR_[at].store(right[i], std::memory_order_relaxed);
		}
		tapPhase_ = i - frames;
		tapWritten_.store(w, std::memory_order_release);
	}

	std::atomic<int> watchers_{0};
	std::atomic<uint64_t> tapWritten_{0};
	std::array<std::atomic<float>, kTapSize> tapL_{}, tapR_{};
	int tapPhase_ = 0;

	double widthT_ = 1, width_ = 1, widenT_ = 0, widen_ = 0;
	double balLT_ = 1, balL_ = 1, balRT_ = 1, balR_ = 1;
	double smooth_ = 0, corrC_ = 0, lr_ = 0, ll_ = 0, rr_ = 0;
	bool bassMono_ = false, mono_ = false, started_ = false;
	int delay_ = 576;
	std::vector<float> buf_;
	size_t pos_ = 0;
	std::array<Section, 2> sideHp_, copyHp_;
};

} // namespace studiomixer::dsp
