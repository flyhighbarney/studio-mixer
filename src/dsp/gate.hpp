/*
Studio Mixer: Gate. Lets a part through only while it plays, so bleed, hum
and room noise between the notes go quiet (drums, a speaker's mic between
sentences, a guitar amp).

Detector and gain are kept apart. The detector reads the sidechain (the
input through its own low cut and high cut, which only shape what opens
the gate, never the sound). Two thresholds: it opens at Threshold and
closes only below Threshold - Return, so a note hovering at the line
doesn't chatter. Hold keeps it open for a while after the level falls;
then the gain falls to Floor with the Release time (in dB, so the tail
fades evenly); it opens with Attack in plain gain, so even from a deep
Floor it is open within the attack time. Lookahead delays the sound while the detector reads it
undelayed, so the gate is already open when a hit arrives; the console
lines the other tracks up with that delay.

An original design from published gate/expander practice (hysteresis,
hold, range, lookahead, sidechain filters); no code from any product.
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

class Gate : public Device {
public:
	enum P { Threshold, Return, Attack, Hold, Release, Floor, Lookahead, ScLowCut, ScHighCut, Listen, kCount };

	const char *type() const override { return "gate"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"threshold", "Threshold", -80, 0, -40, "dB", Scale::Linear, {}, true},
			{"return", "Return", 0, 12, 3, "dB", Scale::Linear},
			{"attack", "Attack", 0.02, 50, 0.5, "ms", Scale::Log},
			{"hold", "Hold", 0, 500, 30, "ms", Scale::Linear, {}, true},
			{"release", "Release", 5, 2000, 120, "ms", Scale::Log, {}, true},
			{"floor", "Floor", -80, 0, -40, "dB", Scale::Linear, {}, true},
			{"lookahead", "Lookahead", 0, 5, 0, "ms", Scale::Linear},
			{"sclowcut", "Key low cut", 20, 2000, 20, "Hz", Scale::Log},
			{"schighcut", "Key high cut", 500, 20000, 20000, "Hz", Scale::Log},
			{"listen", "Listen to key", 0, 1, 0, "", Scale::Toggle},
		};
		return list;
	}

	/* For tests: is the gate open now. */
	bool isOpen() const { return open_; }

	/* The display's tap: a ring of entries, one per ~5 ms of audio, each the
	   loudest detector level in it (dBFS), the gain at its end (dB) and its
	   length in seconds. Written by the audio thread only while some view
	   watches. UI thread: watch(true/false) in pairs; readTap() copies up to
	   `max` entries newer than `cursor` and moves it (start with
	   UINT64_MAX: from now on). Returns how many. */
	static constexpr size_t kTapSize = 2048;
	void watch(bool on) { watchers_.fetch_add(on ? 1 : -1); }
	size_t readTap(uint64_t &cursor, float *levelDb, float *gainDb, float *seconds, size_t max) const
	{
		const uint64_t written = tapWritten_.load(std::memory_order_acquire);
		if (cursor == UINT64_MAX || cursor > written)
			cursor = written;
		if (written - cursor > kTapSize / 2)
			cursor = written - kTapSize / 2;
		size_t n = 0;
		while (cursor < written && n < max) {
			const size_t at = static_cast<size_t>(cursor % kTapSize);
			levelDb[n] = tapLevel_[at].load(std::memory_order_relaxed);
			gainDb[n] = tapGain_[at].load(std::memory_order_relaxed);
			seconds[n] = tapSeconds_[at].load(std::memory_order_relaxed);
			++cursor, ++n;
		}
		return n;
	}

protected:
	void update(const std::vector<double> &v) override
	{
		openDb_ = v[Threshold];
		closeDb_ = v[Threshold] - v[Return];
		attack_ = onePole(v[Attack] / 1000.0, sampleRate_);
		release_ = onePole(v[Release] / 1000.0, sampleRate_);
		holdSamples_ = static_cast<long>(v[Hold] / 1000.0 * sampleRate_);
		floorDb_ = v[Floor];
		listen_ = v[Listen] > 0.5;
		look_ = std::clamp(static_cast<int>(std::lround(v[Lookahead] / 1000.0 * sampleRate_)), 0,
				   static_cast<int>(buf_[0].size()) - 1);
		setLatency(look_);
		const bool lowOn = v[ScLowCut] > 21, highOn = v[ScHighCut] < 19999;
		const Coeffs hp = lowOn ? cookbook(Shape::HighPass, v[ScLowCut], 0.7071, 0, sampleRate_) : Coeffs{};
		const Coeffs lp = highOn ? cookbook(Shape::LowPass, v[ScHighCut], 0.7071, 0, sampleRate_) : Coeffs{};
		for (int ch = 0; ch < 2; ++ch) {
			hp_[ch].c = hp;
			lp_[ch].c = lp;
		}
	}

	void onPrepare() override
	{
		/* Room for 5 ms at any rate. */
		const size_t size = static_cast<size_t>(0.005 * sampleRate_) + 2;
		for (auto &b : buf_)
			b.assign(size, 0.0f);
		levelRelease_ = onePole(0.005, sampleRate_);
		onReset();
	}

	void onReset() override
	{
		for (auto &b : buf_)
			std::fill(b.begin(), b.end(), 0.0f);
		pos_ = 0;
		for (int ch = 0; ch < 2; ++ch) {
			hp_[ch].reset();
			lp_[ch].reset();
		}
		level_ = 0;
		open_ = false;
		holdLeft_ = 0;
		gainDb_ = floorDb_;
	}

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		const size_t size = buf_[0].size();
		float most = 0;
		for (int i = 0; i < frames; ++i) {
			/* Detector: the key through its filters, a fast peak follower. */
			double peak = 0, key[2];
			for (int ch = 0; ch < 2; ++ch) {
				key[ch] = lp_[ch].run(hp_[ch].run(io[ch][i]));
				peak = std::max(peak, std::abs(key[ch]));
			}
			level_ = peak > level_ ? peak : levelRelease_ * level_ + (1 - levelRelease_) * peak;
			tapPeak_ = std::max(tapPeak_, level_);
			const double levelDb = gainToDb(level_);

			/* Two thresholds and hold. */
			/* With lookahead the sound is look_ samples behind the detector:
			   hold that much longer, or the gate would close before the
			   delayed note ends. */
			if (levelDb >= openDb_) {
				open_ = true;
				holdLeft_ = holdSamples_ + look_;
			} else if (open_ && levelDb < closeDb_) {
				if (holdLeft_ > 0)
					--holdLeft_;
				else
					open_ = false;
			} else if (open_) {
				holdLeft_ = holdSamples_ + look_; /* between the lines: stay open */
			}

			/* Attack is linear (a deep floor still opens in the attack
			   time); release is in dB, so the tail fades evenly. */
			double g;
			if (open_) {
				g = 1.0 + (dbToGain(gainDb_) - 1.0) * attack_;
				gainDb_ = gainToDb(g);
			} else {
				gainDb_ = floorDb_ + (gainDb_ - floorDb_) * release_;
				g = dbToGain(gainDb_);
			}
			most = std::max(most, static_cast<float>(-gainDb_));

			/* Sound path, delayed by the lookahead. */
			const size_t read = (pos_ + size - static_cast<size_t>(look_)) % size;
			for (int ch = 0; ch < 2; ++ch) {
				buf_[ch][pos_] = io[ch][i];
				const double x = look_ > 0 ? buf_[ch][read] : io[ch][i];
				io[ch][i] = static_cast<float>(listen_ ? key[ch] : x * g);
			}
			pos_ = (pos_ + 1) % size;
		}
		for (int ch = 0; ch < 2; ++ch) {
			hp_[ch].flush();
			lp_[ch].flush();
		}
		meter[0].store(most);
		meter[1].store(open_ ? 1.0f : 0.0f);
		pushTap(frames);
	}

private:
	/* Audio thread: a tap entry every ~5 ms of audio while watched. */
	void pushTap(int frames)
	{
		if (watchers_.load(std::memory_order_relaxed) <= 0) {
			tapPeak_ = 0;
			tapFrames_ = 0;
			return;
		}
		tapFrames_ += frames;
		if (tapFrames_ < static_cast<int>(0.005 * sampleRate_))
			return;
		const uint64_t w = tapWritten_.load(std::memory_order_relaxed);
		const size_t at = static_cast<size_t>(w % kTapSize);
		tapLevel_[at].store(static_cast<float>(std::max(-120.0, gainToDb(tapPeak_))), std::memory_order_relaxed);
		tapGain_[at].store(static_cast<float>(std::max(-120.0, gainDb_)), std::memory_order_relaxed);
		tapSeconds_[at].store(static_cast<float>(tapFrames_ / sampleRate_), std::memory_order_relaxed);
		tapWritten_.store(w + 1, std::memory_order_release);
		tapPeak_ = 0;
		tapFrames_ = 0;
	}

	std::atomic<int> watchers_{0};
	std::atomic<uint64_t> tapWritten_{0};
	std::array<std::atomic<float>, kTapSize> tapLevel_{}, tapGain_{}, tapSeconds_{};
	double tapPeak_ = 0;
	int tapFrames_ = 0;

	double openDb_ = -40, closeDb_ = -43, floorDb_ = -40, gainDb_ = -40;
	double attack_ = 0, release_ = 0, levelRelease_ = 0, level_ = 0;
	long holdSamples_ = 0, holdLeft_ = 0;
	int look_ = 0;
	bool open_ = false, listen_ = false;
	std::array<std::vector<float>, 2> buf_;
	size_t pos_ = 0;
	std::array<Section, 2> hp_, lp_;
};

} // namespace studiomixer::dsp
