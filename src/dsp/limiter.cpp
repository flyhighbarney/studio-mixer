/*
Studio Mixer: lookahead limiter.

How the ceiling is guaranteed: each sample's target gain is ceiling / peak.
H = the minimum target over the last L+1 samples; it rises only at the
release rate; G = the average of the last L values of that. The audio is
delayed by L, so every value G averages already covers the sample it is
applied to, and gain is fully down when a peak arrives.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "limiter.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {

constexpr double kLookaheadMs[] = {1.5, 3.0, 6.0};
constexpr size_t kRing = 8192;

double besselI0(double x)
{
	double sum = 1, term = 1;
	for (int k = 1; k < 30; ++k) {
		term *= (x / (2 * k)) * (x / (2 * k));
		sum += term;
	}
	return sum;
}

} // namespace

TruePeak::TruePeak()
{
	constexpr int taps = 4 * kPerPhase;
	constexpr double beta = 9.0;
	double h[taps];
	/* Centred on tap 48 (a 97-point window whose last, zero tap is dropped),
	   so the four phases land at 0, 1/4, 1/2 and 3/4 of a sample: a peak
	   exactly between two samples is read, not 0.17 dB under. */
	for (int j = 0; j < taps; ++j) {
		const double t = (j - taps / 2.0) / 4.0;
		const double sinc = std::abs(t) < 1e-12 ? 1.0 : std::sin(kPi * t) / (kPi * t);
		const double r = 2.0 * j / taps - 1.0;
		h[j] = sinc * besselI0(beta * std::sqrt(std::max(0.0, 1 - r * r))) / besselI0(beta);
	}
	for (int p = 0; p < 4; ++p) {
		double sum = 0;
		for (int m = 0; m < kPerPhase; ++m)
			sum += h[4 * m + p];
		for (int m = 0; m < kPerPhase; ++m)
			phase_[p][m] = h[4 * m + p] / sum; /* every phase passes DC at 1 */
	}
}

void TruePeak::reset()
{
	hist_.fill(0);
	pos_ = 0;
}

double TruePeak::push(double x)
{
	pos_ = (pos_ + 1) % kPerPhase;
	hist_[pos_] = x;
	double peak = 0;
	for (int p = 0; p < 4; ++p) {
		double y = 0;
		for (int m = 0; m < kPerPhase; ++m)
			y += phase_[p][m] * hist_[(pos_ + kPerPhase - m) % kPerPhase];
		peak = std::max(peak, std::abs(y));
	}
	return peak;
}

void Limiter::MinWindow::init(size_t capacity)
{
	value.assign(capacity, 1.0);
	when.assign(capacity, 0);
	head = count = 0;
}

double Limiter::MinWindow::push(double v, int64_t now, int64_t window)
{
	const size_t cap = value.size();
	while (count > 0 && value[(head + count - 1) % cap] >= v)
		--count;
	value[(head + count) % cap] = v;
	when[(head + count) % cap] = now;
	++count;
	while (when[head] <= now - window) {
		head = (head + 1) % cap;
		--count;
	}
	return value[head];
}

const std::vector<ParamInfo> &Limiter::params() const
{
	static const std::vector<ParamInfo> list = {
		{"gain", "Gain", -24, 24, 0, "dB", Scale::Linear, {}, true},
		{"ceiling", "Ceiling", -24, 0, -1, "dB", Scale::Linear, {}, true},
		{"release", "Release", 1, 3000, 80, "ms", Scale::Log, {}, true},
		{"auto_release", "Auto release", 0, 1, 0, "", Scale::Toggle},
		{"lookahead", "Lookahead", 0, 2, 0, "", Scale::Enum, {"1.5 ms", "3 ms", "6 ms"}},
		{"mode", "Ceiling mode", 0, 2, 2, "", Scale::Enum, {"Standard", "Soft clip", "True peak"}},
		{"link", "Link", 0, 100, 100, "%", Scale::Linear},
		{"maximize", "Maximize", 0, 1, 0, "", Scale::Toggle},
		{"threshold", "Threshold", -24, 0, 0, "dB", Scale::Linear},
		{"max_output", "Output", -24, 0, -1, "dB", Scale::Linear},
	};
	return list;
}

void Limiter::onPrepare()
{
	for (auto &w : window_)
		w.init(kRing);
	for (int ch = 0; ch < 2; ++ch) {
		box_[ch].assign(kRing, 1.0);
		audio_[ch].assign(kRing, 0.0f);
		sampleHist_[ch].assign(TruePeak::kDelay + 1, 0.0);
		tp_[ch].reset();
		held_[ch] = slow_[ch] = 1.0;
		boxSum_[ch] = look_;
	}
	boxPos_ = audioPos_ = 0;
	now_ = 0;
	fastRel_ = onePole(0.040, sampleRate_);
	slowAtt_ = onePole(0.200, sampleRate_);
	slowRel_ = onePole(1.000, sampleRate_);
}

void Limiter::onReset()
{
	for (auto &w : window_)
		w.init(kRing); /* same size: no allocation */
	for (int ch = 0; ch < 2; ++ch) {
		std::fill(box_[ch].begin(), box_[ch].end(), 1.0);
		std::fill(audio_[ch].begin(), audio_[ch].end(), 0.0f);
		std::fill(sampleHist_[ch].begin(), sampleHist_[ch].end(), 0.0);
		tp_[ch].reset();
		held_[ch] = slow_[ch] = 1.0;
		boxSum_[ch] = look_;
	}
}

void Limiter::update(const std::vector<double> &v)
{
	const bool maximize = v[Maximize] > 0.5;
	inTarget_ = dbToGain(maximize ? -v[Threshold] : v[Gain]);
	ceiling_ = dbToGain(maximize ? v[MaxOutput] : v[Ceiling]);
	mode_ = static_cast<int>(v[Mode]);
	/* Soft Clip lets 1.5 dB past the limiter for the clipper to round off;
	   True Peak keeps 0.15 dB of margin for the interpolator's error. */
	limit_ = ceiling_ * (mode_ == SoftClip ? dbToGain(1.5) : mode_ == TruePeakMode ? dbToGain(-0.15) : 1.0);
	link_ = v[Link] / 100.0;
	relCoef_ = onePole(v[Release] / 1000.0, sampleRate_);
	autoRelease_ = v[AutoRelease] > 0.5;
	const int look = static_cast<int>(
		std::round(kLookaheadMs[std::clamp(static_cast<int>(v[Lookahead]), 0, 2)] * sampleRate_ / 1000.0));
	const int delay = look + (mode_ == TruePeakMode ? TruePeak::kDelay : 0);
	if (look != look_ || delay != delay_) {
		look_ = std::max(1, look);
		delay_ = delay;
		/* A new window length: start the averages over at unity. */
		for (int ch = 0; ch < 2; ++ch) {
			std::fill(box_[ch].begin(), box_[ch].end(), 1.0);
			boxSum_[ch] = look_;
		}
	}
	setLatency(delay_);
}

void Limiter::render(float *left, float *right, int frames)
{
	const double glide = 1.0 - onePole(0.02, sampleRate_);
	const double knee = ceiling_ * 0.5, span = ceiling_ - knee;
	const size_t L = static_cast<size_t>(look_);
	float minGain = 1.0f, peakOut = 0.0f;
	float *io[2] = {left, right};

	for (int i = 0; i < frames; ++i) {
		in_ += (inTarget_ - in_) * glide;
		double x[2] = {io[0][i] * in_, io[1][i] * in_};
		double t[2];
		for (int ch = 0; ch < 2; ++ch) {
			double det = std::abs(x[ch]);
			if (mode_ == TruePeakMode) {
				/* Both describe the sample kDelay back. */
				auto &hist = sampleHist_[ch];
				std::rotate(hist.begin(), hist.begin() + 1, hist.end());
				hist.back() = det;
				det = std::max(hist.front(), tp_[ch].push(x[ch]));
			}
			t[ch] = det > limit_ ? limit_ / det : 1.0;
		}
		const double linked = std::min(t[0], t[1]);
		double g[2];
		for (int ch = 0; ch < 2; ++ch) {
			const double target = link_ * linked + (1 - link_) * t[ch];
			const double H = window_[ch].push(target, now_, static_cast<int64_t>(L) + 1);
			double R;
			if (autoRelease_) {
				held_[ch] = H < held_[ch] ? H : fastRel_ * held_[ch] + (1 - fastRel_) * H;
				slow_[ch] = H < slow_[ch] ? slowAtt_ * slow_[ch] + (1 - slowAtt_) * H
							  : slowRel_ * slow_[ch] + (1 - slowRel_) * H;
				R = std::min(held_[ch], slow_[ch]);
			} else {
				held_[ch] = H < held_[ch] ? H : relCoef_ * held_[ch] + (1 - relCoef_) * H;
				R = held_[ch];
			}
			const size_t slot = boxPos_ % L;
			boxSum_[ch] += R - box_[ch][slot];
			box_[ch][slot] = R;
			g[ch] = boxSum_[ch] / static_cast<double>(L);
		}
		boxPos_ = (boxPos_ + 1) % (L * 4096);
		if ((now_ & 0xFFFF) == 0) /* keep the running sums exact over hours */
			for (int ch = 0; ch < 2; ++ch) {
				double s = 0;
				for (size_t k = 0; k < L; ++k)
					s += box_[ch][k];
				boxSum_[ch] = s;
			}

		const size_t read = (audioPos_ + kRing - static_cast<size_t>(delay_)) % kRing;
		for (int ch = 0; ch < 2; ++ch) {
			audio_[ch][audioPos_] = static_cast<float>(x[ch]);
			double y = audio_[ch][read] * std::min(1.0, g[ch]);
			if (mode_ == SoftClip) {
				const double a = std::abs(y);
				if (a > knee) {
					const double u = std::min((a - knee) / (2 * span), 1.0);
					y = (y < 0 ? -1 : 1) * (knee + span * (2 * u - u * u));
				}
			}
			y = std::clamp(y, -ceiling_, ceiling_); /* safety net for rounding */
			io[ch][i] = static_cast<float>(y);
			peakOut = std::max(peakOut, static_cast<float>(std::abs(y)));
			minGain = std::min(minGain, static_cast<float>(g[ch]));
		}
		audioPos_ = (audioPos_ + 1) % kRing;
		++now_;
	}
	meter[0].store(static_cast<float>(-gainToDb(minGain)));
	meter[1].store(static_cast<float>(gainToDb(peakOut)));
}

} // namespace studiomixer::dsp
