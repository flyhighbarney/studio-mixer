/*
Studio Mixer: Dynamic EQ. Three bands, each a bell or a shelf that only
moves when its own frequency range gets loud: over the threshold, the band
cuts (Range below 0: a ring or a resonance tamed only while it rings) or
lifts (Range above 0), by Ratio, never past Range. Each band listens to its
own range (a band-pass for a bell, a low- or high-pass for a shelf), with
its own attack and release. An original design from published dynamic-EQ
methods (a level detector per band driving that band's gain).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace studiomixer::dsp {

class DynEq : public Device {
public:
	static constexpr int kBands = 3;
	enum BandParam { On, Type, Freq, Q, Threshold, Range, Ratio, Attack, Release, kBandParams };
	enum TypeValue { Bell, LowShelf, HighShelf };
	enum Global { Output = kBands * kBandParams, kCount };

	static size_t index(int band, BandParam p) { return static_cast<size_t>(band * kBandParams + p); }

	const char *type() const override { return "dyneq"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = [] {
			std::vector<ParamInfo> l;
			const double freqs[kBands] = {250, 1000, 4000};
			for (int b = 0; b < kBands; ++b) {
				const std::string n = std::to_string(b + 1);
				const std::string k = "b" + n + "_";
				l.push_back({k + "on", "Band " + n, 0, 1, b == 1 ? 1.0 : 0.0, "", Scale::Toggle, {}, true});
				l.push_back({k + "type", n + " Type", 0, 2, 0, "", Scale::Enum, {"Bell", "Low shelf", "High shelf"}});
				l.push_back({k + "freq", n + " Freq", 20, 20000, freqs[b], "Hz", Scale::Log, {}, true});
				l.push_back({k + "q", n + " Q", 0.3, 12, 2.0, "", Scale::Log});
				l.push_back({k + "threshold", n + " Threshold", -60, 0, -30, "dB", Scale::Linear, {}, true});
				l.push_back({k + "range", n + " Range", -18, 12, -6, "dB", Scale::Linear, {}, true});
				l.push_back({k + "ratio", n + " Ratio", 1, 10, 3, ":1", Scale::Log});
				l.push_back({k + "attack", n + " Attack", 0.1, 100, 5, "ms", Scale::Log});
				l.push_back({k + "release", n + " Release", 10, 1000, 120, "ms", Scale::Log});
			}
			l.push_back({"output", "Output", -12, 12, 0, "dB", Scale::Linear});
			return l;
		}();
		return list;
	}

	/* The UI's meter: each band's gain now (dB), from the audio thread. */
	std::array<std::atomic<float>, kBands> bandGain{};

protected:
	void update(const std::vector<double> &v) override
	{
		for (int b = 0; b < kBands; ++b) {
			Band &d = bands_[b];
			d.on = v[index(b, On)] > 0.5;
			d.type = static_cast<int>(v[index(b, Type)]);
			d.freq = v[index(b, Freq)];
			d.q = v[index(b, Q)];
			d.thr = v[index(b, Threshold)];
			d.range = v[index(b, Range)];
			d.slope = 1.0 - 1.0 / std::max(1.0, v[index(b, Ratio)]);
			d.attack = onePole(v[index(b, Attack)] / 1000.0, sampleRate_);
			d.release = onePole(v[index(b, Release)] / 1000.0, sampleRate_);
			const Shape det = d.type == LowShelf ? Shape::LowPass : d.type == HighShelf ? Shape::HighPass : Shape::BandPass;
			const Coeffs c = cookbook(det, d.freq, d.type == Bell ? d.q : 0.7071, 0, sampleRate_);
			for (int ch = 0; ch < 2; ++ch)
				d.det[ch].c = c;
		}
		out_ = dbToGain(v[Output]);
	}

	void onPrepare() override
	{
		for (Band &d : bands_) {
			for (int ch = 0; ch < 2; ++ch) {
				d.det[ch].z1 = d.det[ch].z2 = 0;
				d.eq[ch].z1 = d.eq[ch].z2 = 0;
			}
			d.env = 0, d.gainDb = 0;
			setEq(d);
		}
		glide_ = 1.0 - onePole(0.02, sampleRate_);
		sOut_ = out_;
	}

	void onReset() override { onPrepare(); }

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		for (int start = 0; start < frames; start += kSub) {
			const int count = std::min(kSub, frames - start);
			/* Detect over this sub-block, then set each band's gain for it. */
			for (Band &d : bands_) {
				if (!d.on) {
					d.gainDb = 0;
					continue;
				}
				for (int i = start; i < start + count; ++i) {
					const double l = std::abs(d.det[0].run(io[0][i])), r = std::abs(d.det[1].run(io[1][i]));
					const double x = std::max(l, r);
					d.env = x > d.env ? d.attack * d.env + (1 - d.attack) * x : d.release * d.env + (1 - d.release) * x;
				}
				const double over = gainToDb(d.env * std::sqrt(2.0)) - d.thr; /* a sine reads its peak */
				const double amount = std::min(std::abs(d.range), std::max(0.0, over) * d.slope);
				d.gainDb = d.range < 0 ? -amount : amount;
				setEq(d);
			}
			for (int i = start; i < start + count; ++i) {
				sOut_ += (out_ - sOut_) * glide_;
				for (int ch = 0; ch < 2; ++ch) {
					double y = io[ch][i];
					for (Band &d : bands_)
						if (d.on)
							y = d.eq[ch].run(y);
					io[ch][i] = static_cast<float>(y * sOut_);
				}
			}
		}
		for (int b = 0; b < kBands; ++b)
			bandGain[b].store(static_cast<float>(bands_[b].gainDb));
		float most = 0;
		for (const Band &d : bands_)
			most = std::min(most, static_cast<float>(-std::abs(d.gainDb)));
		meter[0].store(-most);
	}

private:
	static constexpr int kSub = 16;

	struct Band {
		bool on = false;
		int type = Bell;
		double freq = 1000, q = 2, thr = -30, range = -6, slope = 0.667;
		double attack = 0, release = 0, env = 0, gainDb = 0;
		std::array<Section, 2> det, eq;
	};

	void setEq(Band &d) const
	{
		const Shape s = d.type == LowShelf ? Shape::LowShelf : d.type == HighShelf ? Shape::HighShelf : Shape::Bell;
		const Coeffs c = cookbook(s, d.freq, d.type == Bell ? d.q : 0.7071, d.gainDb, sampleRate_);
		for (int ch = 0; ch < 2; ++ch)
			d.eq[ch].c = c;
	}

	std::array<Band, kBands> bands_;
	double out_ = 1, sOut_ = 1, glide_ = 0;
};

} // namespace studiomixer::dsp
