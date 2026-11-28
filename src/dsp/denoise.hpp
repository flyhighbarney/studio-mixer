/*
Studio Mixer: Denoise. Takes steady background noise (hiss, hum, fans, room
tone) out of a speaking mic without chopping the voice up.

Short-time FFT (2048 points at 44.1/48 kHz, 4096 at 88.2/96 kHz, 8192 above, sqrt-Hann
windows, 75 % overlap, one complex FFT for left and right together). For
every bin it needs to know how loud the noise is. Two ways to learn that:
 - Learn: switch it on while only the noise is playing; it averages the noise
   power of every bin into a noise print, and switching it off freezes the
   print. The print is saved with the console.
 - Auto: it follows the noise continuously with a slow minimum follower (the
   level of each bin, lightly smoothed, drops at once to a new low and creeps
   up only 3 dB a second, plus a fixed allowance for the bias of a minimum).
   Steady tones such as hum count as noise here; speech, which comes and
   goes, does not. With no print yet, Denoise uses Auto.
Each frame, the bin's a-posteriori SNR (power over noise power, with
Threshold added to the noise) feeds the decision-directed estimate of the
a-priori SNR (Ephraim and Malah, 1984; Smoothing sets how much of the last
frame's clean estimate it keeps, which is what stops "musical noise"), kept
above a floor (Cappe, 1994). The gain is the Wiener rule xi/(1+xi), never
below -Reduction dB, restricted to the Low and High band. Gains are blurred
a little over neighbouring bins without lowering peaks, and follow Attack
(opening) and Release (closing). One real gain per bin is applied to bin k
and n-k alike, so left and right stay apart. Delta plays only what is taken
away; Mix blends. With Reduction 0 every gain is exactly 1 and the output is
the input, one FFT frame late (a null test); the console lines the other
tracks up with that. meter[0] is the average reduction in dB.

An original design from the published methods above (STFT overlap-add as in
DAFX, Zolzer ed.; speech enhancement by Ephraim and Malah, Cappe, and
Martin's minimum statistics idea); no code from any product.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "device.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace studiomixer::dsp {

class Denoise : public Device {
public:
	enum P { Learn, Auto, Reduction, Threshold, Smoothing, Attack, Release, Floor, Low, High, Delta, Mix, kCount };

	const char *type() const override { return "denoise"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"learn", "Learn", 0, 1, 0, "", Scale::Toggle, {}, true},
			{"auto", "Auto", 0, 1, 0, "", Scale::Toggle, {}, true},
			{"reduction", "Reduction", 0, 40, 12, "dB", Scale::Linear, {}, true},
			{"threshold", "Threshold", -12, 12, 0, "dB", Scale::Linear, {}, true},
			{"smoothing", "Smoothing", 0, 100, 60, "%", Scale::Linear},
			{"attack", "Attack", 1, 100, 5, "ms", Scale::Log},
			{"release", "Release", 10, 1000, 120, "ms", Scale::Log},
			{"floor", "Floor", -40, -10, -25, "dB", Scale::Linear},
			{"low", "Low", 20, 20000, 20, "Hz", Scale::Log},
			{"high", "High", 20, 20000, 20000, "Hz", Scale::Log},
			{"delta", "Delta", 0, 1, 0, "", Scale::Toggle},
			{"mix", "Mix", 0, 100, 100, "%", Scale::Linear},
		};
		return list;
	}

	int fftSize() const { return n_; }

	/* The noise print as text ("NP1,rate,fft,base64"), or nothing if none was learned. It is kept as the level
	   of each bin in dB, scaled so it does not depend on the FFT size or the sample rate (for noise). */
	std::string saveExtra() override
	{
		std::lock_guard<std::mutex> lock(share_);
		if (!sharedValid_ || shared_.empty())
			return {};
		const int bins = static_cast<int>(shared_.size());
		std::vector<uint8_t> bytes(static_cast<size_t>(bins) * 2);
		const double scale = 0.5 * sharedN_ * (sharedRate_ / 48000.0);
		for (int k = 0; k < bins; ++k) {
			const double db = 10.0 * std::log10(shared_[static_cast<size_t>(k)] / scale + 1e-20);
			const double q = std::clamp(std::round((db + 200.0) * 64.0), 0.0, 65535.0);
			const uint32_t u = static_cast<uint32_t>(q);
			bytes[static_cast<size_t>(k) * 2] = static_cast<uint8_t>(u & 255u);
			bytes[static_cast<size_t>(k) * 2 + 1] = static_cast<uint8_t>(u >> 8);
		}
		return "NP1," + std::to_string(static_cast<long>(std::lround(sharedRate_))) + "," + std::to_string(sharedN_) + "," +
		       base64(bytes);
	}

	void loadExtra(const std::string &text) override
	{
		if (text.compare(0, 4, "NP1,") != 0)
			return;
		const size_t c1 = text.find(',', 4), c2 = c1 == std::string::npos ? c1 : text.find(',', c1 + 1);
		if (c2 == std::string::npos)
			return;
		const double rate = std::atof(text.substr(4, c1 - 4).c_str());
		const int n = std::atoi(text.substr(c1 + 1, c2 - c1 - 1).c_str());
		if (rate < 8000 || rate > 400000 || n < 64 || n > 65536 || (n & (n - 1)) != 0)
			return;
		const std::vector<uint8_t> bytes = unbase64(text.substr(c2 + 1));
		const size_t bins = static_cast<size_t>(n / 2 + 1);
		if (bytes.size() != bins * 2)
			return;
		Raw raw;
		raw.n = n;
		raw.rate = rate;
		raw.db.resize(bins);
		for (size_t k = 0; k < bins; ++k)
			raw.db[k] = (static_cast<double>(bytes[k * 2] | (bytes[k * 2 + 1] << 8))) / 64.0 - 200.0;
		std::lock_guard<std::mutex> lock(share_);
		raw_ = std::move(raw);
		hasRaw_ = true;
		if (n_ > 0)
			adoptRaw();
	}

protected:
	void update(const std::vector<double> &v) override
	{
		const double frameS = hop_ / sampleRate_;
		const bool learn = v[Learn] > 0.5;
		if (learn && !learning_) { /* start: forget what was being summed */
			std::fill(accum_.begin(), accum_.end(), 0.0);
			count_ = 0;
		} else if (!learn && learning_ && count_ > 0) { /* stop: freeze the print */
			for (size_t k = 0; k < print_.size(); ++k)
				print_[k] = accum_[k] / count_;
			hasPrint_ = true;
			publish_.store(true);
		}
		learning_ = learn;
		auto_ = v[Auto] > 0.5;
		gMin_ = dbToGain(-v[Reduction]);
		thr_ = std::pow(10.0, v[Threshold] / 10.0);
		alpha_ = 0.5 + 0.48 * v[Smoothing] / 100.0;
		xiMin_ = std::pow(10.0, v[Floor] / 10.0);
		attack_ = std::exp(-frameS / (v[Attack] / 1000.0));
		release_ = std::exp(-frameS / (v[Release] / 1000.0));
		/* The ends of the range mean "no limit". */
		lowBin_ = v[Low] <= 20.5 ? -1.0 : v[Low] / sampleRate_ * n_;
		highBin_ = v[High] >= 19999.0 ? 1e9 : v[High] / sampleRate_ * n_;
		mix_ = v[Mix] / 100.0;
		delta_ = v[Delta] > 0.5;
	}

	void onPrepare() override
	{
		/* A print the old FFT size made is kept, to be resampled for the new one. */
		{
			std::lock_guard<std::mutex> lock(share_);
			if (sharedValid_ && !shared_.empty() && n_ > 0) {
				Raw raw;
				raw.n = sharedN_;
				raw.rate = sharedRate_;
				const double scale = 0.5 * sharedN_ * (sharedRate_ / 48000.0);
				raw.db.resize(shared_.size());
				for (size_t k = 0; k < shared_.size(); ++k)
					raw.db[k] = 10.0 * std::log10(shared_[k] / scale + 1e-20);
				raw_ = std::move(raw);
				hasRaw_ = true;
			}
		}
		n_ = sampleRate_ > 100000 ? 8192 : sampleRate_ > 50000 ? 4096 : 2048;
		hop_ = n_ / 4;
		const size_t bins = static_cast<size_t>(n_ / 2 + 1);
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
		inL_.assign(static_cast<size_t>(n_), 0.0), inR_.assign(static_cast<size_t>(n_), 0.0);
		outL_.assign(static_cast<size_t>(n_), 0.0), outR_.assign(static_cast<size_t>(n_), 0.0);
		for (auto *a : {&power_, &print_, &accum_, &smoothed_, &floorTrack_, &prevTerm_, &target_, &gain_, &current_})
			a->assign(bins, 0.0);
		{
			std::lock_guard<std::mutex> lock(share_);
			shared_.assign(bins, 0.0);
			sharedValid_ = false;
			sharedN_ = n_;
			sharedRate_ = sampleRate_;
			if (hasRaw_)
				adoptRaw();
		}
		hasPrint_ = false;
		learning_ = false;
		count_ = 0;
		riseFactor_ = std::pow(10.0, 0.3 * hop_ / sampleRate_); /* 3 dB per second */
		setLatency(n_);
		onReset();
		inject_.store(sharedValid_);
	}

	void onReset() override
	{
		std::fill(inL_.begin(), inL_.end(), 0.0);
		std::fill(inR_.begin(), inR_.end(), 0.0);
		std::fill(outL_.begin(), outL_.end(), 0.0);
		std::fill(outR_.begin(), outR_.end(), 0.0);
		std::fill(current_.begin(), current_.end(), 1.0);
		std::fill(prevTerm_.begin(), prevTerm_.end(), 0.0);
		trackerReady_ = false;
		pos_ = 0;
		hopCount_ = 0;
		meanReduction_ = 0;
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
			if (++hopCount_ == hop_) {
				hopCount_ = 0;
				frame();
			}
		}
		meter[0].store(static_cast<float>(meanReduction_));
	}

private:
	struct Raw {
		std::vector<double> db; /* level of each bin, dB, per 48 kHz-equivalent unit of FFT size */
		int n = 0;
		double rate = 0;
	};

	/* Turns the stored print into one for the current FFT size and rate (UI thread, share_ held). */
	void adoptRaw()
	{
		const size_t bins = static_cast<size_t>(n_ / 2 + 1);
		const size_t srcBins = raw_.db.size();
		if (srcBins < 2 || shared_.size() != bins)
			return;
		const double scale = 0.5 * n_ * (sampleRate_ / 48000.0);
		for (size_t k = 0; k < bins; ++k) {
			const double hz = static_cast<double>(k) * sampleRate_ / n_;
			const double src = std::min(hz * raw_.n / raw_.rate, static_cast<double>(srcBins - 1));
			const size_t a = static_cast<size_t>(src);
			const size_t b = std::min(a + 1, srcBins - 1);
			const double f = src - static_cast<double>(a);
			const double db = raw_.db[a] + (raw_.db[b] - raw_.db[a]) * f;
			shared_[k] = std::pow(10.0, db / 10.0) * scale;
		}
		sharedValid_ = true;
		sharedN_ = n_;
		sharedRate_ = sampleRate_;
		inject_.store(true);
		publish_.store(false);
	}

	static std::string base64(const std::vector<uint8_t> &in)
	{
		static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve((in.size() + 2) / 3 * 4);
		for (size_t i = 0; i < in.size(); i += 3) {
			const uint32_t b0 = in[i], b1 = i + 1 < in.size() ? in[i + 1] : 0u, b2 = i + 2 < in.size() ? in[i + 2] : 0u;
			const uint32_t w = (b0 << 16) | (b1 << 8) | b2;
			out += t[(w >> 18) & 63];
			out += t[(w >> 12) & 63];
			out += i + 1 < in.size() ? t[(w >> 6) & 63] : '=';
			out += i + 2 < in.size() ? t[w & 63] : '=';
		}
		return out;
	}

	static std::vector<uint8_t> unbase64(const std::string &s)
	{
		std::vector<uint8_t> out;
		uint32_t acc = 0;
		int bits = 0;
		for (const char ch : s) {
			int v;
			if (ch >= 'A' && ch <= 'Z')
				v = ch - 'A';
			else if (ch >= 'a' && ch <= 'z')
				v = ch - 'a' + 26;
			else if (ch >= '0' && ch <= '9')
				v = ch - '0' + 52;
			else if (ch == '+')
				v = 62;
			else if (ch == '/')
				v = 63;
			else
				continue; /* padding, whitespace */
			acc = (acc << 6) | static_cast<uint32_t>(v);
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				out.push_back(static_cast<uint8_t>((acc >> bits) & 255u));
			}
		}
		return out;
	}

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

	/* Print hand-over with the UI thread; never waits. */
	void sync()
	{
		if (!inject_.load() && !publish_.load())
			return;
		if (!share_.try_lock())
			return;
		if (inject_.load()) {
			if (shared_.size() == print_.size()) {
				std::copy(shared_.begin(), shared_.end(), print_.begin());
				hasPrint_ = true;
			}
			inject_.store(false);
		} else if (publish_.load()) {
			if (shared_.size() == print_.size()) {
				std::copy(print_.begin(), print_.end(), shared_.begin());
				sharedValid_ = true;
				sharedN_ = n_;
				sharedRate_ = sampleRate_;
			}
			publish_.store(false);
		}
		share_.unlock();
	}

	void frame()
	{
		const size_t n = static_cast<size_t>(n_);
		const int bins = n_ / 2 + 1;
		/* The last n input samples, oldest first; L real, R imaginary. */
		for (size_t i = 0; i < n; ++i) {
			const size_t at = (pos_ + i) % n;
			spec_[i] = {inL_[at] * window_[i], inR_[at] * window_[i]};
		}
		fft(false);

		/* Power of each bin, L and R together so the decision is the same for both. */
		for (int k = 0; k < bins; ++k) {
			const std::complex<double> z = spec_[static_cast<size_t>(k)];
			const std::complex<double> zc = std::conj(spec_[(n - static_cast<size_t>(k)) % n]);
			const std::complex<double> L = 0.5 * (z + zc), R = std::complex<double>(0, -0.5) * (z - zc);
			power_[static_cast<size_t>(k)] = 0.5 * (std::norm(L) + std::norm(R));
		}
		sync();
		trackFloor(bins);

		if (learning_) {
			for (int k = 0; k < bins; ++k)
				accum_[static_cast<size_t>(k)] += power_[static_cast<size_t>(k)];
			++count_;
			std::fill(gain_.begin(), gain_.end(), 1.0); /* passes the sound while it listens */
			std::fill(current_.begin(), current_.end(), 1.0);
			meanReduction_ = 0;
		} else {
			computeGains(bins);
		}

		/* The same real gain on bin k and n-k keeps L and R apart. */
		for (size_t k = 0; k < n; ++k)
			spec_[k] *= gain_[k <= n / 2 ? k : n - k];
		fft(true);

		/* Overlap-add: sqrt-Hann twice sums to 2 at 75 %, FFT round trip n. */
		const double scale = 0.5 / n_;
		for (size_t i = 0; i < n; ++i) {
			const size_t at = (pos_ + i) % n;
			const double w = window_[i] * scale;
			outL_[at] += spec_[i].real() * w;
			outR_[at] += spec_[i].imag() * w;
		}
	}

	/* Auto: smoothed power per bin, and its slow minimum follower. */
	void trackFloor(int bins)
	{
		for (int k = 0; k < bins; ++k) {
			const size_t i = static_cast<size_t>(k);
			if (!trackerReady_) {
				smoothed_[i] = power_[i];
				floorTrack_[i] = power_[i];
				continue;
			}
			smoothed_[i] += 0.2 * (power_[i] - smoothed_[i]);
			if (smoothed_[i] < floorTrack_[i])
				floorTrack_[i] = smoothed_[i];
			else
				floorTrack_[i] *= riseFactor_;
		}
		trackerReady_ = true;
	}

	void computeGains(int bins)
	{
		const bool useAuto = auto_ || !hasPrint_;
		const double bias = 2.0; /* a minimum of smoothed power sits about 3 dB under the mean */
		double sum = 0;
		int counted = 0;
		for (int k = 0; k < bins; ++k) {
			const size_t i = static_cast<size_t>(k);
			const double noise = (useAuto ? floorTrack_[i] * bias : print_[i]) * thr_ + 1e-30;
			const double gamma = power_[i] / noise;
			double xi = alpha_ * prevTerm_[i] + (1.0 - alpha_) * std::max(gamma - 1.0, 0.0);
			xi = std::max(xi, xiMin_);
			const double wiener = xi / (1.0 + xi);
			prevTerm_[i] = wiener * wiener * gamma;
			const bool inBand = k >= lowBin_ && k <= highBin_;
			target_[i] = inBand ? std::max(wiener, gMin_) : 1.0;
		}
		for (int k = 0; k < bins; ++k) {
			const size_t i = static_cast<size_t>(k);
			const double l = target_[static_cast<size_t>(std::max(0, k - 1))];
			const double r = target_[static_cast<size_t>(std::min(bins - 1, k + 1))];
			/* Blur over neighbours, but never below the bin's own gain: peaks stay put. */
			const double want = std::max(target_[i], 0.25 * l + 0.5 * target_[i] + 0.25 * r);
			double &g = current_[i];
			g = want + (g - want) * (want > g ? attack_ : release_);
			gain_[i] = delta_ ? 1.0 - g : 1.0 - mix_ * (1.0 - g);
			if (k >= lowBin_ && k <= highBin_) {
				sum += -gainToDb(g);
				++counted;
			}
		}
		meanReduction_ = counted > 0 ? sum / counted : 0.0;
	}

	int n_ = 0, hop_ = 512, hopCount_ = 0;
	double gMin_ = 0.25, thr_ = 1, alpha_ = 0.8, xiMin_ = 0.003, attack_ = 0, release_ = 0;
	double lowBin_ = 0, highBin_ = 1e9, mix_ = 1, riseFactor_ = 1.03, meanReduction_ = 0;
	bool auto_ = false, delta_ = false, learning_ = false, hasPrint_ = false, trackerReady_ = false;
	double count_ = 0;
	std::vector<double> window_, inL_, inR_, outL_, outR_;
	std::vector<double> power_, print_, accum_, smoothed_, floorTrack_, prevTerm_, target_, gain_, current_;
	std::vector<int> rev_;
	std::vector<std::complex<double>> twiddle_, spec_;
	size_t pos_ = 0;

	/* Hand-over of the print between the audio and UI threads. */
	std::mutex share_;
	std::vector<double> shared_; /* power per bin at sharedN_ and sharedRate_ */
	bool sharedValid_ = false;
	int sharedN_ = 0;
	double sharedRate_ = 48000.0;
	std::atomic<bool> inject_{false}, publish_{false};
	Raw raw_;
	bool hasRaw_ = false;
};

} // namespace studiomixer::dsp
