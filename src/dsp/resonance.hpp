/*
Studio Mixer: Resonance. Finds the narrow peaks that ring out of a sound
(a boxy vocal note, a harsh guitar pick, a room mode on the piano) and
turns down only those, only while they ring.

Short-time FFT (1024 points at 44.1/48 kHz, 2048 at 88.2/96 kHz, sqrt-Hann
windows, 75 % overlap). For each frame it takes the level of every bin (L
and R together, so the image stays put) and a smooth outline of the
spectrum: the average of the dB levels across a band around each bin
(Smoothness, in octaves). A bin that sticks out of the outline by more
than the line Sensitivity sets is turned down by its excess, up to Depth.
Each bin's cut follows Attack and Release, and cuts are blurred over
neighbouring bins so nothing warbles. Low and High limit where it works.
Delta plays only what it takes away. With nothing to cut it rebuilds the
input exactly (a null test), one FFT frame late; the console lines the
other tracks up with that.

An original design from the published idea of spectral dynamics against a
smoothed spectral envelope (STFT overlap-add, as in DAFX, Zolzer ed.);
no code from any product.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <vector>

namespace studiomixer::dsp {

class Resonance : public Device {
public:
	enum P { Depth, Sensitivity, Smoothness, Attack, Release, Low, High, Mix, Delta, kCount };

	const char *type() const override { return "resonance"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"depth", "Depth", 0, 20, 6, "dB", Scale::Linear, {}, true},
			{"sensitivity", "Sensitivity", 0, 100, 50, "%", Scale::Linear, {}, true},
			{"smoothness", "Smoothness", 0.2, 2, 0.5, "oct", Scale::Linear},
			{"attack", "Attack", 1, 100, 5, "ms", Scale::Log},
			{"release", "Release", 10, 500, 80, "ms", Scale::Log},
			{"low", "Low", 20, 20000, 200, "Hz", Scale::Log},
			{"high", "High", 20, 20000, 16000, "Hz", Scale::Log},
			{"mix", "Mix", 0, 100, 100, "%", Scale::Linear},
			{"delta", "Delta", 0, 1, 0, "", Scale::Toggle},
		};
		return list;
	}

	int fftSize() const { return n_; }

	/* The display's tap: the input's level (dBFS, a full-scale sine reads 0)
	   and the cut now (dB, 0 or more) at kTapPoints frequencies, log-spaced
	   from 20 Hz to 20 kHz (tapHz). Written by the audio thread after each
	   frame, only while some view watches. UI thread: watch(true/false) in
	   pairs; latest() copies the newest set (false until one was written). */
	static constexpr int kTapPoints = 256;
	static double tapHz(int i) { return 20.0 * std::pow(1000.0, i / static_cast<double>(kTapPoints - 1)); }
	void watch(bool on) { watchers_.fetch_add(on ? 1 : -1); }
	bool latest(float *levelDb, float *cutDb) const
	{
		const uint32_t s1 = tapSeq_.load(std::memory_order_acquire);
		if (s1 == 0 || (s1 & 1u))
			return false;
		for (size_t i = 0; i < static_cast<size_t>(kTapPoints); ++i) {
			levelDb[i] = tapLevel_[i].load(std::memory_order_relaxed);
			cutDb[i] = tapCut_[i].load(std::memory_order_relaxed);
		}
		std::atomic_thread_fence(std::memory_order_acquire);
		return tapSeq_.load(std::memory_order_relaxed) == s1;
	}
	double rate() const { return sampleRate_; }

protected:
	void update(const std::vector<double> &v) override
	{
		depth_ = v[Depth];
		thr_ = 12.0 * (1.0 - v[Sensitivity] / 100.0); /* 100 % cuts anything over the outline */
		octaves_ = v[Smoothness];
		const double frameS = hop_ / sampleRate_;
		attack_ = std::exp(-frameS / (v[Attack] / 1000.0));
		release_ = std::exp(-frameS / (v[Release] / 1000.0));
		lowBin_ = v[Low] / sampleRate_ * n_;
		highBin_ = v[High] / sampleRate_ * n_;
		mix_ = v[Mix] / 100.0;
		delta_ = v[Delta] > 0.5;
		widthsDirty_ = true;
	}

	void onPrepare() override
	{
		n_ = sampleRate_ > 100000 ? 4096 : sampleRate_ > 50000 ? 2048 : 1024;
		hop_ = n_ / 4;
		const int bins = n_ / 2 + 1;
		window_.resize(static_cast<size_t>(n_));
		for (int i = 0; i < n_; ++i) /* periodic sqrt-Hann: analysis x synthesis sums to 2 at 75 % */
			window_[static_cast<size_t>(i)] = std::sqrt(0.5 - 0.5 * std::cos(2.0 * kPi * i / n_));
		rev_.resize(static_cast<size_t>(n_));
		int bits = 0;
		while ((1 << bits) < n_)
			++bits;
		for (int i = 0; i < n_; ++i) {
			int r = 0;
			for (int b = 0; b < bits; ++b)
				if (i & (1 << b))
					r |= 1 << (bits - 1 - b);
			rev_[static_cast<size_t>(i)] = r;
		}
		twiddle_.resize(static_cast<size_t>(n_ / 2));
		for (int i = 0; i < n_ / 2; ++i)
			twiddle_[static_cast<size_t>(i)] = std::polar(1.0, -2.0 * kPi * i / n_);
		spec_.assign(static_cast<size_t>(n_), {});
		inL_.assign(static_cast<size_t>(n_), 0), inR_.assign(static_cast<size_t>(n_), 0);
		outL_.assign(static_cast<size_t>(n_), 0), outR_.assign(static_cast<size_t>(n_), 0);
		for (auto *a : {&db_, &prefix_, &cut_, &gain_})
			a->assign(static_cast<size_t>(bins) + 1, 0.0);
		halfWidth_.assign(static_cast<size_t>(bins), 1);
		setLatency(n_);
		widthsDirty_ = true;
		onReset();
	}

	void onReset() override
	{
		std::fill(inL_.begin(), inL_.end(), 0.0);
		std::fill(inR_.begin(), inR_.end(), 0.0);
		std::fill(outL_.begin(), outL_.end(), 0.0);
		std::fill(outR_.begin(), outR_.end(), 0.0);
		std::fill(cut_.begin(), cut_.end(), 0.0);
		pos_ = 0;
		count_ = 0;
	}

	void render(float *left, float *right, int frames) override
	{
		const size_t n = static_cast<size_t>(n_);
		for (int i = 0; i < frames; ++i) {
			inL_[pos_] = left[i];
			inR_[pos_] = right[i];
			/* Output is n samples late: read what the overlap-add finished. */
			left[i] = static_cast<float>(outL_[pos_]);
			right[i] = static_cast<float>(outR_[pos_]);
			outL_[pos_] = outR_[pos_] = 0;
			pos_ = (pos_ + 1) % n;
			if (++count_ == hop_) {
				count_ = 0;
				frame();
			}
		}
		meter[0].store(static_cast<float>(mostCut_));
	}

private:
	void fft(bool inverse)
	{
		const size_t n = static_cast<size_t>(n_);
		for (size_t i = 0; i < n; ++i) {
			const size_t r = static_cast<size_t>(rev_[i]);
			if (r > i)
				std::swap(spec_[i], spec_[r]);
		}
		for (size_t len = 2; len <= n; len <<= 1) {
			const size_t half = len / 2, step = n / len;
			for (size_t i = 0; i < n; i += len)
				for (size_t j = 0; j < half; ++j) {
					std::complex<double> w = twiddle_[j * step];
					if (inverse)
						w = std::conj(w);
					const std::complex<double> a = spec_[i + j], b = spec_[i + j + half] * w;
					spec_[i + j] = a + b;
					spec_[i + j + half] = a - b;
				}
		}
	}

	void computeWidths()
	{
		const int bins = n_ / 2 + 1;
		const double f = std::pow(2.0, octaves_ / 2.0) - 1.0;
		for (int k = 0; k < bins; ++k)
			halfWidth_[static_cast<size_t>(k)] = std::max(2, static_cast<int>(std::lround(k * f)));
		widthsDirty_ = false;
	}

	void frame()
	{
		if (widthsDirty_)
			computeWidths();
		const size_t n = static_cast<size_t>(n_);
		const int bins = n_ / 2 + 1;
		/* The last n input samples, oldest first; L real, R imaginary. */
		for (size_t i = 0; i < n; ++i) {
			const size_t at = (pos_ + i) % n;
			spec_[i] = {inL_[at] * window_[i], inR_[at] * window_[i]};
		}
		fft(false);

		/* Level of each bin, L and R together. */
		for (int k = 0; k < bins; ++k) {
			const std::complex<double> z = spec_[static_cast<size_t>(k)];
			const std::complex<double> zc = std::conj(spec_[(n - static_cast<size_t>(k)) % n]);
			const std::complex<double> L = 0.5 * (z + zc), R = std::complex<double>(0, -0.5) * (z - zc);
			const double p = 0.5 * (std::norm(L) + std::norm(R));
			db_[static_cast<size_t>(k)] = 10.0 * std::log10(p + 1e-20);
		}
		prefix_[0] = 0;
		for (int k = 0; k < bins; ++k)
			prefix_[static_cast<size_t>(k) + 1] = prefix_[static_cast<size_t>(k)] + db_[static_cast<size_t>(k)];

		/* Cut each bin by how far it sticks out of the outline. */
		const double quiet = 10.0 * std::log10(1e-9 * n_ * n_); /* about -90 dBFS */
		for (int k = 0; k < bins; ++k) {
			const int h = halfWidth_[static_cast<size_t>(k)];
			const int a = std::max(0, k - h), b = std::min(bins - 1, k + h);
			const double outline = (prefix_[static_cast<size_t>(b) + 1] - prefix_[static_cast<size_t>(a)]) / (b - a + 1);
			const double level = db_[static_cast<size_t>(k)];
			double want = 0;
			if (k >= lowBin_ && k <= highBin_ && level > quiet)
				want = std::clamp(level - outline - thr_, 0.0, depth_);
			double &c = cut_[static_cast<size_t>(k)];
			c = want + (c - want) * (want > c ? attack_ : release_);
		}
		/* Blur the cuts over neighbours (1-2-1) so they don't warble. */
		mostCut_ = 0;
		for (int k = 0; k < bins; ++k) {
			const double l = cut_[static_cast<size_t>(std::max(0, k - 1))];
			const double r = cut_[static_cast<size_t>(std::min(bins - 1, k + 1))];
			const double c = 0.25 * l + 0.5 * cut_[static_cast<size_t>(k)] + 0.25 * r;
			mostCut_ = std::max(mostCut_, c);
			const double g = dbToGain(-c);
			gain_[static_cast<size_t>(k)] = delta_ ? 1.0 - g : 1.0 - mix_ * (1.0 - g);
		}
		/* The same real gain on bin k and n-k keeps L and R apart. */
		for (size_t k = 0; k < n; ++k)
			spec_[k] *= gain_[k <= n / 2 ? k : n - k];
		fft(true);
		if (watchers_.load(std::memory_order_relaxed) > 0)
			publishTap();

		/* Overlap-add: sqrt-Hann twice sums to 2 at 75 %, FFT round trip n. */
		const double scale = 0.5 / n_;
		for (size_t i = 0; i < n; ++i) {
			const size_t at = (pos_ + i) % n;
			const double w = window_[i] * scale;
			outL_[at] += spec_[i].real() * w;
			outR_[at] += spec_[i].imag() * w;
		}
	}

	/* Audio thread: the levels and cuts of this frame at the tap's
	   frequencies (the peak of the bins a point covers; between two bins, a
	   blend), into the tap behind a sequence number (odd while writing). */
	void publishTap()
	{
		const int bins = n_ / 2 + 1;
		const double binHz = sampleRate_ / n_;
		const double ref = 20.0 * std::log10(0.3183 * n_); /* a full-scale sine's bin level */
		const double half = std::pow(2.0, std::log2(1000.0) / (kTapPoints - 1) / 2.0);
		auto cutAt = [this, bins](int k) {
			const double l = cut_[static_cast<size_t>(std::max(0, k - 1))];
			const double r = cut_[static_cast<size_t>(std::min(bins - 1, k + 1))];
			return 0.25 * l + 0.5 * cut_[static_cast<size_t>(k)] + 0.25 * r;
		};
		const uint32_t seq = tapSeq_.load(std::memory_order_relaxed);
		tapSeq_.store(seq + 1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		for (int i = 0; i < kTapPoints; ++i) {
			const double hz = tapHz(i);
			int k0 = std::max(1, static_cast<int>(std::ceil(hz / half / binHz)));
			const int k1 = std::min(bins - 1, static_cast<int>(std::floor(hz * half / binHz)));
			double level, cut;
			if (k1 >= k0) {
				level = -200.0, cut = 0.0;
				for (int k = k0; k <= k1; ++k) {
					level = std::max(level, db_[static_cast<size_t>(k)]);
					cut = std::max(cut, cutAt(k));
				}
			} else {
				const double pos = std::clamp(hz / binHz, 0.0, static_cast<double>(bins - 2));
				const int k = static_cast<int>(pos);
				const double f = pos - k;
				level = db_[static_cast<size_t>(k)] * (1 - f) + db_[static_cast<size_t>(k) + 1] * f;
				cut = cutAt(k) * (1 - f) + cutAt(k + 1) * f;
			}
			tapLevel_[static_cast<size_t>(i)].store(static_cast<float>(level - ref), std::memory_order_relaxed);
			tapCut_[static_cast<size_t>(i)].store(static_cast<float>(cut), std::memory_order_relaxed);
		}
		tapSeq_.store(seq + 2, std::memory_order_release);
	}

	std::atomic<int> watchers_{0};
	std::atomic<uint32_t> tapSeq_{0};
	std::array<std::atomic<float>, kTapPoints> tapLevel_{}, tapCut_{};

	int n_ = 1024, hop_ = 256, count_ = 0;
	double depth_ = 6, thr_ = 6, octaves_ = 0.5, attack_ = 0, release_ = 0;
	double lowBin_ = 0, highBin_ = 1e9, mix_ = 1, mostCut_ = 0;
	bool delta_ = false, widthsDirty_ = true;
	std::vector<double> window_, inL_, inR_, outL_, outR_, db_, prefix_, cut_, gain_;
	std::vector<int> rev_, halfWidth_;
	std::vector<std::complex<double>> twiddle_, spec_;
	size_t pos_ = 0;
};

} // namespace studiomixer::dsp
