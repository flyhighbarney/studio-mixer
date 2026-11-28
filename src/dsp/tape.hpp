/*
Studio Mixer: Tape. A tape machine in a box: the warm, slightly soft sound of
a take recorded to tape and played back.

What it does, in the order the signal meets it:
 - Drive pushes the signal into a saturator that works on a pre-emphasised
   copy (highs boosted before the curve, cut by the exact opposite filter
   after it), so the highs saturate earlier than the lows, as they do on
   tape. The curve is a tanh whose positive half bends a little earlier than
   its negative half: nothing at low levels, more even harmonics the harder
   it is driven. It runs at 8x the sample rate (three linear-phase half-band
   stages), so the added harmonics don't fold back down. Small signals pass
   at unity gain. Bias moves the working point: more bias is cleaner and
   darker, less is dirtier and brighter. Auto gain keeps the loudness where
   it was.
 - Wow and Flutter move a short delay (3 ms) in time, read with 3rd-order
   Lagrange interpolation: wow is slow (0.5-2 Hz, with a little drift),
   flutter is faster (5-20 Hz plus a filtered random part that is slightly
   different left and right). The delay is also the device's latency.
 - Speed (7.5, 15, 30 ips) sets the head bump (a low bell with a small dip
   above it: lower and stronger at low speeds) and the gap loss (a gentle
   low-pass that opens up with speed).
 - Hiss adds pink-ish noise, off by default.
With Drive at 0, Wow and Flutter at 0, Hiss off, Bump and Loss at 0 the
output is the input delayed by exactly latency() samples (a null test).

Methods are textbook and published: Lagrange fractional delay (Laakso et al.,
"Splitting the Unit Delay", IEEE SPM 1996), Kaiser-window half-band
oversampling (Kaiser, Oppenheim and Schafer), pre/de-emphasis around a static
waveshaper (Zolzer, DAFX), the pink-noise filter from the music-dsp archive
(Kellet), and magnetic-recording head-bump and gap-loss behaviour as described
in Mallinson's "The Magnetic Recording Handbook". An original design; no code
from any product.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "biquad.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace studiomixer::dsp {

namespace tape_detail {

inline double bessel0(double x)
{
	double sum = 1.0, term = 1.0;
	for (int k = 1; k < 60; ++k) {
		const double h = x / (2.0 * k);
		term *= h * h;
		sum += term;
	}
	return sum;
}

/* A half-band FIR with an even centre c: only the centre and the taps at odd
   offsets are non-zero. Windowed sinc, Kaiser window. */
struct HalfBand {
	int c = 0;
	double centre = 0.5;
	std::vector<double> h;    /* h[t] = filter tap number 2t+1 (c taps) */
	std::vector<double> coef; /* 2 * h, for the interpolator */

	void design(int centreTap, double beta)
	{
		c = centreTap;
		h.assign(static_cast<size_t>(c), 0.0);
		const double i0 = bessel0(beta);
		double sum = 0;
		for (int t = 0; t < c; ++t) {
			const int j = 2 * t + 1, o = j - c; /* o is odd */
			const double r = static_cast<double>(o) / c;
			const double w = bessel0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0;
			const double s = std::sin(kPi * o / 2.0) / (kPi * o);
			h[static_cast<size_t>(t)] = s * w;
			sum += s * w;
		}
		for (auto &v : h)
			v *= 0.5 / sum; /* unity gain at DC */
		coef.resize(h.size());
		for (size_t t = 0; t < h.size(); ++t)
			coef[t] = 2.0 * h[t];
	}
};

/* x -> two samples at twice the rate (even phase: the centre tap, odd phase: the interpolated sample). */
struct HalfBandUp {
	const HalfBand *hb = nullptr;
	std::vector<double> ring;
	size_t pos = 0, mask = 0;

	void init(const HalfBand *design)
	{
		hb = design;
		size_t n = 1;
		while (n < static_cast<size_t>(hb->c) + 2)
			n <<= 1;
		ring.assign(n, 0.0);
		mask = n - 1;
		pos = 0;
	}
	void reset() { std::fill(ring.begin(), ring.end(), 0.0); }
	inline void process(double x, double &a, double &b)
	{
		pos = (pos + 1) & mask;
		ring[pos] = x;
		a = ring[(pos - static_cast<size_t>(hb->c / 2)) & mask];
		double s = 0;
		const double *k = hb->coef.data();
		const size_t n = hb->coef.size();
		for (size_t t = 0; t < n; ++t)
			s += k[t] * ring[(pos - t) & mask];
		b = s;
	}
};

/* Two samples at twice the rate -> one. */
struct HalfBandDown {
	const HalfBand *hb = nullptr;
	std::vector<double> even, odd;
	size_t pos = 0, mask = 0;

	void init(const HalfBand *design)
	{
		hb = design;
		size_t n = 1;
		while (n < static_cast<size_t>(hb->c) + 2)
			n <<= 1;
		even.assign(n, 0.0);
		odd.assign(n, 0.0);
		mask = n - 1;
		pos = 0;
	}
	void reset()
	{
		std::fill(even.begin(), even.end(), 0.0);
		std::fill(odd.begin(), odd.end(), 0.0);
	}
	inline double process(double e, double o)
	{
		pos = (pos + 1) & mask;
		even[pos] = e;
		odd[pos] = o;
		double s = 0.5 * even[(pos - static_cast<size_t>(hb->c / 2)) & mask];
		const double *k = hb->h.data();
		const size_t n = hb->h.size();
		for (size_t t = 0; t < n; ++t)
			s += k[t] * odd[(pos - 1 - t) & mask];
		return s;
	}
};

/* The exact inverse of a biquad (zeros and poles swapped); stable for a minimum-phase section like a shelf. */
inline Coeffs inverse(const Coeffs &c)
{
	Coeffs r;
	r.b0 = 1.0 / c.b0;
	r.b1 = c.a1 / c.b0;
	r.b2 = c.a2 / c.b0;
	r.a1 = c.b1 / c.b0;
	r.a2 = c.b2 / c.b0;
	return r;
}

struct Rng {
	uint32_t s = 2463534242u;
	inline double next() /* uniform, -1..1 */
	{
		s ^= s << 13;
		s ^= s >> 17;
		s ^= s << 5;
		return static_cast<double>(s) * (2.0 / 4294967296.0) - 1.0;
	}
};

/* White noise through two identical one-poles, scaled to unit standard deviation. */
struct SlowNoise {
	Rng rng;
	double z1 = 0, z2 = 0;
	inline double next(double a, double norm)
	{
		z1 = a * z1 + (1.0 - a) * rng.next();
		z2 = a * z2 + (1.0 - a) * z1;
		return z2 * norm;
	}
	static double norm(double a) /* 1 / std of the output for uniform input (variance 1/3) */
	{
		const double sum = std::pow(1.0 - a, 4) * (1.0 + a * a) / std::pow(1.0 - a * a, 3);
		return 1.0 / std::sqrt(sum / 3.0);
	}
};

/* Pink-ish noise: white through the three-to-seven pole approximation of a -3 dB/octave slope. */
struct Pink {
	Rng rng;
	double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
	inline double next()
	{
		const double w = rng.next();
		b0 = 0.99886 * b0 + w * 0.0555179;
		b1 = 0.99332 * b1 + w * 0.0750759;
		b2 = 0.96900 * b2 + w * 0.1538520;
		b3 = 0.86650 * b3 + w * 0.3104856;
		b4 = 0.55000 * b4 + w * 0.5329522;
		b5 = -0.7616 * b5 - w * 0.0168980;
		const double out = b0 + b1 + b2 + b3 + b4 + b5 + b6 + w * 0.5362;
		b6 = w * 0.115926;
		return out;
	}
	void reset() { b0 = b1 = b2 = b3 = b4 = b5 = b6 = 0; }
};

} // namespace tape_detail

class Tape : public Device {
public:
	enum P { Speed, Drive, Bias, Wow, Flutter, Hiss, AutoGain, Output, Mix, WowRate, FlutterRate, Bump, Loss, kCount };

	const char *type() const override { return "tape"; }
	const std::vector<ParamInfo> &params() const override
	{
		static const std::vector<ParamInfo> list = {
			{"speed", "Speed", 0, 2, 1, "", Scale::Enum, {"7.5 ips", "15 ips", "30 ips"}, true},
			{"drive", "Drive", 0, 24, 6, "dB", Scale::Linear, {}, true},
			{"bias", "Bias", 0, 100, 50, "%", Scale::Linear, {}, true},
			{"wow", "Wow", 0, 100, 0, "%", Scale::Linear, {}, true},
			{"flutter", "Flutter", 0, 100, 0, "%", Scale::Linear, {}, true},
			{"hiss", "Hiss", -90, -30, -90, "dB", Scale::Linear},
			{"auto_gain", "Auto gain", 0, 1, 1, "", Scale::Toggle},
			{"output", "Output", -12, 12, 0, "dB", Scale::Linear},
			{"mix", "Mix", 0, 100, 100, "%", Scale::Linear},
			{"wow_rate", "Wow rate", 0.5, 2, 1, "Hz", Scale::Log},
			{"flutter_rate", "Flutter rate", 5, 20, 10, "Hz", Scale::Log},
			{"bump", "Head bump", 0, 200, 100, "%", Scale::Linear},
			{"loss", "Gap loss", 0, 100, 100, "%", Scale::Linear},
		};
		return list;
	}

	/* The designed head bump per speed index (0 = 7.5, 1 = 15, 2 = 30 ips) and the gap-loss corner. */
	static double bumpHz(int speed)
	{
		static const double hz[3] = {38.0, 55.0, 105.0};
		return hz[std::clamp(speed, 0, 2)];
	}
	static double bumpDb(int speed)
	{
		static const double db[3] = {3.0, 2.5, 1.5};
		return db[std::clamp(speed, 0, 2)];
	}
	static double lossHz(int speed)
	{
		static const double hz[3] = {11000.0, 17000.0, 22000.0};
		return hz[std::clamp(speed, 0, 2)];
	}
	/* Samples the oversampling chain adds (the same at every sample rate). */
	static int oversamplingDelay() { return kStage1Centre + kStage2Centre / 2 + kStage3Centre / 4; }

protected:
	void update(const std::vector<double> &v) override
	{
		const int speed = std::clamp(static_cast<int>(v[Speed]), 0, 2);
		const double bias = (v[Bias] - 50.0) / 50.0; /* -1 .. 1 */
		const double fs = sampleRate_;

		gainT_ = 0.15 * dbToGain(v[Drive]) * std::pow(2.0, -0.4 * bias);
		satOn_ = v[Drive] > 0.0;
		auto_ = v[AutoGain] > 0.5;
		outT_ = dbToGain(v[Output]);
		mixT_ = v[Mix] / 100.0;
		hissT_ = v[Hiss] > -89.5 ? dbToGain(v[Hiss]) * hissNorm_ : 0.0;
		/* Lower speeds wander more. */
		static const double speedWander[3] = {1.4, 1.0, 0.7};
		const double wander = speedWander[speed];
		wowT_ = v[Wow] / 100.0 * kWowMs * 0.001 * fs * wander;
		flutterT_ = v[Flutter] / 100.0 * kFlutterMs * 0.001 * fs * wander;
		wowInc_ = 2.0 * kPi * v[WowRate] / fs;
		flutterInc_ = 2.0 * kPi * v[FlutterRate] / fs;

		/* Head bump: a bell plus a shallow dip above it. Amount scales both; 0 is exactly flat. */
		const double amount = v[Bump] / 100.0;
		/* Targets only: render() glides the head EQ to them (a Speed change
		   would otherwise jump the bell an octave in one sample and click). */
		headLogFT_ = std::log(bumpHz(speed));
		headGT_ = bumpDb(speed) * amount;
		gapLogFT_ = std::log(lossHz(speed) * std::pow(2.0, -0.5 * bias));
		lossAmt_ = v[Loss] / 100.0;
		if (snap_) {
			headLogF_ = headLogFT_, headG_ = headGT_, gapLogF_ = gapLogFT_;
			setHead();
		}
		if (snap_) {
			sGain_ = gainT_, sOut_ = outT_, sMix_ = mixT_, sHiss_ = hissT_, sWow_ = wowT_, sFlutter_ = flutterT_;
			sSat_ = satOn_ ? 1.0 : 0.0;
			snap_ = false;
		}
	}

	void onPrepare() override
	{
		const double fs = sampleRate_;
		stage1_.design(kStage1Centre, 9.0);
		stage2_.design(kStage2Centre, 9.0);
		stage3_.design(kStage3Centre, 9.0);
		for (int ch = 0; ch < 2; ++ch) {
			up1_[ch].init(&stage1_);
			up2_[ch].init(&stage2_);
			up3_[ch].init(&stage3_);
			dn3_[ch].init(&stage3_);
			dn2_[ch].init(&stage2_);
			dn1_[ch].init(&stage1_);
			in_[ch].assign(kRing, 0.0f);
			line_[ch].assign(kRing, 0.0f);
		}
		baseDelay_ = static_cast<int>(std::lround(0.003 * fs));
		osDelay_ = oversamplingDelay();
		setLatency(osDelay_ + baseDelay_);

		const Coeffs emph = cookbook(Shape::HighShelf, 3000.0, 0.6, 6.0, fs);
		const Coeffs deemph = tape_detail::inverse(emph);
		for (int ch = 0; ch < 2; ++ch) {
			pre_[ch].c = emph;
			de_[ch].c = deemph;
		}
		dcR_ = std::exp(-2.0 * kPi * 4.0 / fs);
		level_ = onePole(0.300, fs);
		glide_ = 1.0 - onePole(0.02, fs);
		satGlide_ = 1.0 - onePole(0.005, fs);
		headGlide_ = 1.0 - onePole(0.015, fs / kHeadStep);
		headCountdown_ = 0;
		/* Noise generators scaled to a known level. */
		aSlow_ = std::exp(-2.0 * kPi * 1.5 / fs);
		aFast_ = std::exp(-2.0 * kPi * 20.0 / fs);
		slowNorm_ = tape_detail::SlowNoise::norm(aSlow_);
		fastNorm_ = tape_detail::SlowNoise::norm(aFast_);
		tape_detail::Pink pink;
		double sq = 0;
		const int n = 1 << 16;
		for (int i = 0; i < n; ++i) {
			const double p = pink.next();
			sq += p * p;
		}
		hissNorm_ = 1.0 / std::sqrt(sq / n);
		hiss_[0].rng.s = 0x1234567u, hiss_[1].rng.s = 0x7654321u;
		slow_.rng.s = 0xA5A5A5A5u;
		fast_.rng.s = 0x3C3C3C3Cu;
		fastCh_[0].rng.s = 0x9E3779B9u, fastCh_[1].rng.s = 0x85EBCA6Bu;
		snap_ = true;
		onReset();
	}

	void onReset() override
	{
		for (int ch = 0; ch < 2; ++ch) {
			up1_[ch].reset();
			up2_[ch].reset();
			up3_[ch].reset();
			dn3_[ch].reset();
			dn2_[ch].reset();
			dn1_[ch].reset();
			std::fill(in_[ch].begin(), in_[ch].end(), 0.0f);
			std::fill(line_[ch].begin(), line_[ch].end(), 0.0f);
			pre_[ch].reset(), de_[ch].reset(), bump_[ch].reset(), dip_[ch].reset(), gap_[ch].reset();
			dcIn_[ch] = dc_[ch] = 0;
			hiss_[ch].reset();
		}
		wp_ = 0;
		msIn_ = msOut_ = 1e-9;
		comp_ = 1.0;
	}

	void render(float *left, float *right, int frames) override
	{
		float *io[2] = {left, right};
		const size_t mask = kRing - 1;
		const double base = static_cast<double>(baseDelay_);
		for (int i = 0; i < frames; ++i) {
			if (--headCountdown_ <= 0) {
				headCountdown_ = kHeadStep;
				glideHead();
			}
			sGain_ += (gainT_ - sGain_) * glide_;
			sOut_ += (outT_ - sOut_) * glide_;
			sMix_ += (mixT_ - sMix_) * glide_;
			sHiss_ += (hissT_ - sHiss_) * glide_;
			sWow_ += (wowT_ - sWow_) * glide_;
			sFlutter_ += (flutterT_ - sFlutter_) * glide_;
			sSat_ += ((satOn_ ? 1.0 : 0.0) - sSat_) * satGlide_;
			if (sSat_ < 1e-9)
				sSat_ = 0;
			if (sSat_ > 1.0 - 1e-9)
				sSat_ = 1.0;

			/* Slow movements, shared by both channels. */
			wowPhase_ += wowInc_;
			if (wowPhase_ > 2.0 * kPi)
				wowPhase_ -= 2.0 * kPi;
			flutterPhase_ += flutterInc_;
			if (flutterPhase_ > 2.0 * kPi)
				flutterPhase_ -= 2.0 * kPi;
			const double wowMove = std::clamp(0.8 * std::sin(wowPhase_) + 0.2 * 0.5 * slow_.next(aSlow_, slowNorm_), -1.0, 1.0);
			const double flutterShared = 0.12 * fast_.next(aFast_, fastNorm_);
			const double flutterSine = std::sin(flutterPhase_);

			double inSq = 0, outSq = 0;
			double wet[2], dry[2];
			for (int ch = 0; ch < 2; ++ch) {
				const double x = io[ch][i];
				in_[ch][wp_] = static_cast<float>(x);

				/* Saturator, 8x oversampled: three half-band stages up, the curve, three down. */
				const double e = pre_[ch].run(x);
				double a1, b1, mid[4], hi[8];
				up1_[ch].process(e, a1, b1);
				up2_[ch].process(a1, mid[0], mid[1]);
				up2_[ch].process(b1, mid[2], mid[3]);
				for (int k = 0; k < 4; ++k)
					up3_[ch].process(mid[k], hi[2 * k], hi[2 * k + 1]);
				double back[4];
				for (int k = 0; k < 4; ++k)
					back[k] = dn3_[ch].process(shape(hi[2 * k]), shape(hi[2 * k + 1]));
				const double ya = dn2_[ch].process(back[0], back[1]);
				const double yb = dn2_[ch].process(back[2], back[3]);
				double y = dn1_[ch].process(ya, yb);
				y = de_[ch].run(y);
				const double blocked = y - dcIn_[ch] + dcR_ * dc_[ch];
				dcIn_[ch] = y, dc_[ch] = blocked;
				inSq += x * x, outSq += blocked * blocked;
				satOut_[ch] = blocked;

				const double bypass = in_[ch][(wp_ - static_cast<size_t>(osDelay_)) & mask];
				dry[ch] = in_[ch][(wp_ - static_cast<size_t>(osDelay_ + baseDelay_)) & mask];
				bypassOut_[ch] = bypass;
			}
			msIn_ = level_ * msIn_ + (1 - level_) * inSq;
			msOut_ = level_ * msOut_ + (1 - level_) * outSq;
			if (auto_ && msIn_ > 1e-10)
				comp_ = std::clamp(std::sqrt(msIn_ / std::max(msOut_, 1e-12)), 0.25, 4.0);
			else if (!auto_)
				comp_ = 1.0;

			for (int ch = 0; ch < 2; ++ch) {
				const double bypass = bypassOut_[ch];
				const double sat = satOut_[ch] * comp_;
				const double signal = sSat_ > 0.0 ? bypass + sSat_ * (sat - bypass) : bypass;
				line_[ch][wp_] = static_cast<float>(signal);

				/* Wow and flutter: the read pointer moves; flutter differs a little between the channels. */
				const double flutterMove = std::clamp(
					0.7 * flutterSine + flutterShared + 0.08 * fastCh_[ch].next(aFast_, fastNorm_), -1.0, 1.0);
				double d = base;
				if (sWow_ != 0.0 || sFlutter_ != 0.0)
					d += sWow_ * wowMove + sFlutter_ * flutterMove;
				d = std::clamp(d, 2.0, static_cast<double>(kRing) - 8.0);
				double t = read(line_[ch], d);

				/* Head bump, its dip, and the gap loss (a blend, so Gap loss 0 is flat). */
				t = bump_[ch].run(t);
				t = dip_[ch].run(t);
				const double lp = gap_[ch].run(t);
				t += lossAmt_ * (lp - t);
				if (sHiss_ > 0.0)
					t += sHiss_ * hiss_[ch].next();
				wet[ch] = t;
			}
			for (int ch = 0; ch < 2; ++ch) {
				const double out = dry[ch] + sMix_ * (wet[ch] - dry[ch]);
				io[ch][i] = static_cast<float>(out * sOut_);
			}
			wp_ = (wp_ + 1) & mask;
		}
		for (int ch = 0; ch < 2; ++ch) {
			pre_[ch].flush(), de_[ch].flush(), bump_[ch].flush(), dip_[ch].flush(), gap_[ch].flush();
			if (std::abs(dc_[ch]) < 1e-25)
				dc_[ch] = 0;
		}
		slow_.z1 = std::abs(slow_.z1) < 1e-25 ? 0 : slow_.z1;
		slow_.z2 = std::abs(slow_.z2) < 1e-25 ? 0 : slow_.z2;
		meter[0].store(static_cast<float>(gainToDb(comp_)));
	}

private:
	/* The head EQ (bump, dip, gap loss) from the current glide values. */
	void setHead()
	{
		const double fs = sampleRate_, f0 = std::exp(headLogF_);
		const Coeffs bell = cookbook(Shape::Bell, f0, 1.0, headG_, fs);
		const Coeffs dip = cookbook(Shape::Bell, f0 * 2.6, 0.8, -0.3 * headG_, fs);
		const Coeffs gap = cookbook(Shape::LowPass, std::exp(gapLogF_), 0.55, 0, fs);
		for (int ch = 0; ch < 2; ++ch) {
			bump_[ch].c = bell;
			dip_[ch].c = dip;
			gap_[ch].c = gap;
		}
	}

	/* Audio thread, every kHeadStep samples: move toward the targets (about
	   15 ms), redesigning only while something still moves. */
	void glideHead()
	{
		if (headLogF_ == headLogFT_ && headG_ == headGT_ && gapLogF_ == gapLogFT_)
			return;
		auto step = [this](double &cur, double target, double eps) {
			cur += (target - cur) * headGlide_;
			if (std::abs(target - cur) < eps)
				cur = target;
		};
		step(headLogF_, headLogFT_, 1e-4);
		step(headG_, headGT_, 1e-4);
		step(gapLogF_, gapLogFT_, 1e-4);
		setHead();
	}

	static constexpr int kHeadStep = 32;
	double headLogF_ = 0, headLogFT_ = 0, headG_ = 0, headGT_ = 0, gapLogF_ = 0, gapLogFT_ = 0, headGlide_ = 0;
	int headCountdown_ = 0;

	static constexpr int kStage1Centre = 36; /* even */
	static constexpr int kStage2Centre = 14;
	static constexpr int kStage3Centre = 8; /* a multiple of 4 */
	static constexpr size_t kRing = 8192;
	static constexpr double kWowMs = 0.6;     /* peak delay swing at 100 % */
	static constexpr double kFlutterMs = 0.06;

	/* Unity gain for small signals; the positive half saturates sooner. */
	inline double shape(double u) const
	{
		constexpr double kPos = 1.3;
		const double g = sGain_;
		if (u >= 0.0) {
			const double gk = g * kPos;
			return std::tanh(gk * u) / gk;
		}
		return std::tanh(g * u) / g;
	}

	/* Third-order Lagrange read at a delay of d samples (d >= 2), exact at whole numbers. */
	inline double read(const std::vector<float> &line, double d) const
	{
		const size_t mask = kRing - 1;
		const double fl = std::floor(d);
		const double f = d - fl;
		const size_t i = static_cast<size_t>(fl);
		if (f == 0.0)
			return line[(wp_ - i) & mask];
		const double w0 = -f * (f - 1.0) * (f - 2.0) / 6.0;
		const double w1 = (f + 1.0) * (f - 1.0) * (f - 2.0) / 2.0;
		const double w2 = -(f + 1.0) * f * (f - 2.0) / 2.0;
		const double w3 = (f + 1.0) * f * (f - 1.0) / 6.0;
		return w0 * line[(wp_ - (i - 1)) & mask] + w1 * line[(wp_ - i) & mask] + w2 * line[(wp_ - i - 1) & mask] +
		       w3 * line[(wp_ - i - 2) & mask];
	}

	tape_detail::HalfBand stage1_, stage2_, stage3_;
	std::array<tape_detail::HalfBandUp, 2> up1_, up2_, up3_;
	std::array<tape_detail::HalfBandDown, 2> dn1_, dn2_, dn3_;
	std::array<Section, 2> pre_, de_, bump_, dip_, gap_;
	std::array<tape_detail::Pink, 2> hiss_;
	std::array<tape_detail::SlowNoise, 2> fastCh_;
	tape_detail::SlowNoise slow_, fast_;
	std::vector<float> in_[2], line_[2];
	size_t wp_ = 0;
	int baseDelay_ = 144, osDelay_ = 45;

	double gainT_ = 0.15, outT_ = 1, mixT_ = 1, hissT_ = 0, wowT_ = 0, flutterT_ = 0;
	double sGain_ = 0.15, sOut_ = 1, sMix_ = 1, sHiss_ = 0, sWow_ = 0, sFlutter_ = 0, sSat_ = 1;
	double glide_ = 0, satGlide_ = 0, lossAmt_ = 1;
	bool satOn_ = true, auto_ = true, snap_ = true;
	double msIn_ = 1e-9, msOut_ = 1e-9, comp_ = 1.0, level_ = 0;
	double dcR_ = 0.9995, dc_[2] = {0, 0}, dcIn_[2] = {0, 0};
	double satOut_[2] = {0, 0}, bypassOut_[2] = {0, 0};
	double wowPhase_ = 0, flutterPhase_ = 0, wowInc_ = 0, flutterInc_ = 0;
	double aSlow_ = 0.999, aFast_ = 0.99, slowNorm_ = 1, fastNorm_ = 1, hissNorm_ = 0.1;
};

} // namespace studiomixer::dsp
