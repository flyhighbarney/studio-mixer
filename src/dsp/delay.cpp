/*
Studio Mixer: stereo delay.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "delay.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {

constexpr size_t kBuf = 1 << 18; /* 5.4 s at 48 kHz */
constexpr double kSixteenths[] = {1, 2, 3, 4, 5, 6, 8, 16};

/* Unity below 0.9, then rounds off toward 1: keeps high feedback from
   running away without colouring normal echoes. */
inline double soft(double x)
{
	const double a = std::abs(x);
	if (a <= 0.9)
		return x;
	const double u = std::min((a - 0.9) / 0.2, 1.0);
	return (x < 0 ? -1 : 1) * (0.9 + 0.1 * (2 * u - u * u));
}

} // namespace

const std::vector<ParamInfo> &Delay::params() const
{
	static const std::vector<std::string> divs = {"1/16", "1/8", "3/16", "1/4", "5/16", "3/8", "1/2", "1 bar"};
	static const std::vector<ParamInfo> list = {
		{"time_l", "Time L", 1, 5000, 250, "ms", Scale::Log, {}, true},
		{"time_r", "Time R", 1, 5000, 250, "ms", Scale::Log},
		{"link", "Link", 0, 1, 1, "", Scale::Toggle},
		{"sync_l", "Sync L", 0, 1, 0, "", Scale::Toggle},
		{"sync_r", "Sync R", 0, 1, 0, "", Scale::Toggle},
		{"div_l", "Division L", 0, 7, 3, "", Scale::Enum, divs},
		{"div_r", "Division R", 0, 7, 3, "", Scale::Enum, divs},
		{"offset_l", "Offset L", -33, 33, 0, "%", Scale::Linear},
		{"offset_r", "Offset R", -33, 33, 0, "%", Scale::Linear},
		{"tempo", "Tempo", 40, 240, 120, "BPM", Scale::Linear},
		{"feedback", "Feedback", 0, 95, 40, "%", Scale::Linear, {}, true},
		{"ping_pong", "Ping pong", 0, 1, 0, "", Scale::Toggle},
		{"filter_on", "Filter", 0, 1, 0, "", Scale::Toggle},
		{"filter_freq", "Filter freq", 50, 18000, 1000, "Hz", Scale::Log},
		{"filter_width", "Filter width", 0.5, 9, 3, "oct", Scale::Linear},
		{"lfo_rate", "LFO rate", 0.01, 40, 1, "Hz", Scale::Log},
		{"lfo_time", "LFO to time", 0, 100, 0, "%", Scale::Linear},
		{"lfo_filter", "LFO to filter", 0, 100, 0, "%", Scale::Linear},
		{"transition", "Time change", 0, 2, 0, "", Scale::Enum, {"Repitch", "Fade", "Jump"}},
		{"freeze", "Freeze", 0, 1, 0, "", Scale::Toggle},
		{"dry_wet", "Dry/Wet", 0, 100, 30, "%", Scale::Linear, {}, true},
	};
	return list;
}

double Delay::sideTime(const std::vector<double> &v, int side)
{
	const int s = v[Link] > 0.5 ? 0 : side;
	if (v[s == 0 ? SyncL : SyncR] > 0.5) {
		const int div = std::clamp(static_cast<int>(v[s == 0 ? DivL : DivR]), 0, 7);
		const double sixteenth = 60000.0 / v[Tempo] / 4.0;
		/* Offset stays per side, also when linked. */
		return kSixteenths[div] * sixteenth * (1.0 + v[side == 0 ? OffsetL : OffsetR] / 100.0);
	}
	return v[s == 0 ? TimeL : TimeR];
}

double Delay::timeMs(int side) const
{
	std::vector<double> v(kCount);
	for (size_t i = 0; i < v.size(); ++i)
		v[i] = get(i);
	return sideTime(v, side);
}

void Delay::onPrepare()
{
	for (auto &b : buf_)
		b.assign(kBuf, 0.0f);
	pos_ = 0;
	bp_[0].reset(), bp_[1].reset();
	for (int ch = 0; ch < 2; ++ch)
		cur_[ch] = old_[ch] = target_[ch], fade_[ch] = 1;
}

void Delay::onReset()
{
	for (auto &b : buf_)
		std::fill(b.begin(), b.end(), 0.0f);
	bp_[0].reset(), bp_[1].reset();
}

void Delay::update(const std::vector<double> &v)
{
	transition_ = static_cast<int>(v[Transition]);
	for (int ch = 0; ch < 2; ++ch) {
		const double t = std::clamp(sideTime(v, ch) * sampleRate_ / 1000.0, 1.0, static_cast<double>(kBuf - 16));
		if (t == target_[ch])
			continue;
		target_[ch] = t;
		if (transition_ == Jump) {
			cur_[ch] = t;
		} else if (transition_ == Fade) {
			old_[ch] = cur_[ch];
			cur_[ch] = t;
			fade_[ch] = 0;
		}
	}
	feedback_ = v[Feedback] / 100.0;
	pingPong_ = v[PingPong] > 0.5;
	filterOn_ = v[FilterOn] > 0.5;
	filterHz_ = v[FilterFreq];
	const double w = std::pow(2.0, v[FilterWidth]);
	filterQ_ = std::sqrt(w) / (w - 1.0); /* bandwidth in octaves → Q */
	lfoRate_ = v[LfoRate];
	lfoTime_ = v[LfoTime] / 100.0;
	lfoFilter_ = v[LfoFilter] / 100.0;
	freeze_ = v[Freeze] > 0.5;
	const double mix = v[DryWet] / 100.0; /* equal-power crossfade */
	dryT_ = std::cos(mix * kPi / 2), wetT_ = std::sin(mix * kPi / 2);
	coefCountdown_ = 0;
}

double Delay::read(int ch, double d) const
{
	/* 4-point cubic Hermite interpolation. */
	const double pos = static_cast<double>(pos_) - d;
	const double fl = std::floor(pos);
	const double t = pos - fl;
	const int64_t i = static_cast<int64_t>(fl);
	const auto at = [&](int64_t k) { return static_cast<double>(buf_[ch][static_cast<size_t>(k) & (kBuf - 1)]); };
	const double y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(i + 2);
	const double c1 = 0.5 * (y2 - y0);
	const double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
	const double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
	return ((c3 * t + c2) * t + c1) * t + y1;
}

void Delay::render(float *left, float *right, int frames)
{
	const double slew = 1.0 - onePole(0.08, sampleRate_);
	const double fadeStep = 1.0 / (0.05 * sampleRate_);
	const double mixGlide = 1.0 - onePole(0.02, sampleRate_);
	const double modDepth = lfoTime_ * 0.005 * sampleRate_; /* up to ±5 ms */

	for (int i = 0; i < frames; ++i) {
		lfo_ += lfoRate_ / sampleRate_;
		if (lfo_ >= 1.0)
			lfo_ -= 1.0;
		const double lfo = std::sin(2.0 * kPi * lfo_);

		if (filterOn_ && coefCountdown_-- <= 0) {
			coefCountdown_ = 32;
			const double hz = filterHz_ * std::pow(2.0, 2.0 * lfoFilter_ * lfo);
			const Coeffs c = cookbook(Shape::BandPass, hz, filterQ_, 0, sampleRate_);
			bp_[0].c = c, bp_[1].c = c;
		}

		double wet[2];
		for (int ch = 0; ch < 2; ++ch) {
			if (transition_ == Repitch)
				cur_[ch] += (target_[ch] - cur_[ch]) * slew;
			const double mod = modDepth * (ch == 0 ? lfo : -lfo);
			double y = read(ch, std::max(2.0, cur_[ch] + mod));
			if (fade_[ch] < 1.0) {
				const double o = read(ch, std::max(2.0, old_[ch] + mod));
				y = o + (y - o) * fade_[ch];
				fade_[ch] = std::min(1.0, fade_[ch] + fadeStep);
			}
			wet[ch] = y;
		}

		const double inL = left[i], inR = right[i];
		double write[2];
		if (freeze_) {
			write[0] = pingPong_ ? wet[1] : wet[0];
			write[1] = pingPong_ ? wet[0] : wet[1];
		} else {
			if (pingPong_) {
				/* The input starts on the left; each repeat crosses over. */
				write[0] = 0.5 * (inL + inR) + soft(feedback_ * wet[1]);
				write[1] = soft(feedback_ * wet[0]);
			} else {
				write[0] = inL + soft(feedback_ * wet[0]);
				write[1] = inR + soft(feedback_ * wet[1]);
			}
			if (filterOn_) /* before the line, so every repeat passes it once more */
				write[0] = bp_[0].run(write[0]), write[1] = bp_[1].run(write[1]);
		}
		buf_[0][pos_] = static_cast<float>(write[0]);
		buf_[1][pos_] = static_cast<float>(write[1]);
		pos_ = (pos_ + 1) & (kBuf - 1);

		dry_ += (dryT_ - dry_) * mixGlide;
		wet_ += (wetT_ - wet_) * mixGlide;
		left[i] = static_cast<float>(inL * dry_ + wet[0] * wet_);
		right[i] = static_cast<float>(inR * dry_ + wet[1] * wet_);
	}
	bp_[0].flush(), bp_[1].flush();
}

} // namespace studiomixer::dsp
