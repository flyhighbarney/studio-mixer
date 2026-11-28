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

/* Antiderivative of tanh(x): log(cosh(x)), without overflow. */
inline double logCosh(double x)
{
	const double a = std::abs(x);
	return a + std::log1p(std::exp(-2.0 * a)) - 0.6931471805599453;
}

inline uint32_t xorshift(uint32_t &s)
{
	s ^= s << 13;
	s ^= s >> 17;
	s ^= s << 5;
	return s;
}

constexpr double kWowHz = 0.6, kFlutterHz = 7.3, kDriftSeconds = 0.35; /* drift: a new random target this often */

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
		{"mode", "Mode", 0, 1, 0, "", Scale::Enum, {"Digital", "Tape"}},
		{"saturation", "Saturation", 0, 24, 6, "dB", Scale::Linear},
		{"age", "Age", 0, 100, 30, "%", Scale::Linear},
		{"wobble", "Wobble", 0, 100, 20, "%", Scale::Linear},
		{"taps", "Taps", 1, 16, 1, "", Scale::Linear},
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
	onReset();
}

void Delay::onReset()
{
	for (auto &b : buf_)
		std::fill(b.begin(), b.end(), 0.0f);
	bp_[0].reset(), bp_[1].reset();
	for (int ch = 0; ch < 2; ++ch) {
		loopLp_[ch].reset(), loopHp_[ch].reset();
		adaaX_[ch] = drift_[ch] = driftNext_[ch] = driftPhase_[ch] = 0;
	}
	rng_[0] = 0x12345678u, rng_[1] = 0x9e3779b9u;
	wowPhase_ = flutterPhase_ = 0;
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

	/* Tape mode. Drive 0 dB is off; above it the curve bends from nearly clean to heavy (like Saturation). */
	tape_ = static_cast<int>(v[Mode]) == Tape;
	satDrive_ = v[Saturation] > 0.05 ? 0.2 * dbToGain(v[Saturation]) : 0.0;
	wobble_ = v[Wobble] / 100.0;
	taps_ = std::clamp(static_cast<int>(std::lround(v[Taps])), 1, 16);
	/* Age: the loop's low-pass slides from 20 kHz to 2.5 kHz, its high-pass from 20 Hz to 300 Hz. */
	const double age = v[Age] / 100.0;
	const Coeffs lp = cookbook(Shape::LowPass, std::min(20000.0 * std::pow(0.125, age), 0.45 * sampleRate_), 0.7071,
				   0, sampleRate_);
	const Coeffs hp = cookbook(Shape::HighPass, 20.0 * std::pow(15.0, age), 0.7071, 0, sampleRate_);
	for (int ch = 0; ch < 2; ++ch)
		loopLp_[ch].c = lp, loopHp_[ch].c = hp;
}

double Delay::read(int ch, double d) const
{
	/* 4-point cubic Hermite interpolation. The time is clamped below the
	   buffer, but modulation (LFO, wobble) comes on top: never reach past the
	   oldest sample, or the read would wrap onto the newest audio. */
	d = std::min(d, static_cast<double>(kBuf) - 8.0);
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
	if (tape_) {
		renderTape(left, right, frames);
		return;
	}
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

/* Tape mode: the Digital loop with a tape-style feedback path, a wobbling read pointer and several heads. */
void Delay::renderTape(float *left, float *right, int frames)
{
	const double slew = 1.0 - onePole(0.08, sampleRate_);
	const double fadeStep = 1.0 / (0.05 * sampleRate_);
	const double mixGlide = 1.0 - onePole(0.02, sampleRate_);
	const double modDepth = lfoTime_ * 0.005 * sampleRate_; /* up to ±5 ms */
	/* Wobble depths in samples, from the pitch swing wanted at 100%: wow 0.8%, flutter 0.25%, drift 0.3%. The
	   drift is random targets joined by cosine curves (smooth, so its pitch swing is bounded); between two
	   targets a step of ~0.8 moves the delay with a peak slope of 0.8*pi/(2*segment) per sample. */
	const double wowA = wobble_ * 0.008 * sampleRate_ / (2.0 * kPi * kWowHz);
	const double flutA = wobble_ * 0.0025 * sampleRate_ / (2.0 * kPi * kFlutterHz);
	const double segment = kDriftSeconds * sampleRate_;
	const double driftA = wobble_ * 0.003 * segment / (0.8 * kPi / 2.0);
	const int taps = taps_;

	for (int i = 0; i < frames; ++i) {
		lfo_ += lfoRate_ / sampleRate_;
		if (lfo_ >= 1.0)
			lfo_ -= 1.0;
		const double lfo = std::sin(2.0 * kPi * lfo_);
		wowPhase_ += kWowHz / sampleRate_;
		if (wowPhase_ >= 1.0)
			wowPhase_ -= 1.0;
		flutterPhase_ += kFlutterHz / sampleRate_;
		if (flutterPhase_ >= 1.0)
			flutterPhase_ -= 1.0;
		const double wow = std::sin(2.0 * kPi * wowPhase_), flutter = std::sin(2.0 * kPi * flutterPhase_);

		if (filterOn_ && coefCountdown_-- <= 0) {
			coefCountdown_ = 32;
			const double hz = filterHz_ * std::pow(2.0, 2.0 * lfoFilter_ * lfo);
			const Coeffs c = cookbook(Shape::BandPass, hz, filterQ_, 0, sampleRate_);
			bp_[0].c = c, bp_[1].c = c;
		}

		double wet[2], last[2];
		for (int ch = 0; ch < 2; ++ch) {
			if (transition_ == Repitch)
				cur_[ch] += (target_[ch] - cur_[ch]) * slew;
			double mod = modDepth * (ch == 0 ? lfo : -lfo);
			if (wobble_ > 0.0) {
				driftPhase_[ch] += 1.0 / segment;
				if (driftPhase_[ch] >= 1.0) {
					driftPhase_[ch] -= 1.0;
					drift_[ch] = driftNext_[ch];
					driftNext_[ch] = static_cast<double>(xorshift(rng_[ch])) / 2147483648.0 - 1.0;
				}
				const double u = 0.5 - 0.5 * std::cos(kPi * driftPhase_[ch]);
				const double s = ch == 0 ? 1.0 : -1.0;
				mod += s * (wowA * wow + flutA * flutter) + driftA * (drift_[ch] + (driftNext_[ch] - drift_[ch]) * u);
			}
			double sum = 0, y = 0;
			for (int k = 1; k <= taps; ++k) {
				/* Head k sits at k/taps of the time; the wobble scales with the distance too. */
				const double frac = static_cast<double>(k) / taps;
				y = read(ch, std::max(4.0, (cur_[ch] + mod) * frac));
				if (fade_[ch] < 1.0) {
					const double o = read(ch, std::max(4.0, (old_[ch] + mod) * frac));
					y = o + (y - o) * fade_[ch];
				}
				sum += y;
			}
			if (fade_[ch] < 1.0)
				fade_[ch] = std::min(1.0, fade_[ch] + fadeStep);
			wet[ch] = sum;
			last[ch] = y;
		}

		/* Feedback path: gain, saturation (antiderivative-anti-aliased tanh), then each repeat gets duller
		   and thinner, then the same soft limit as Digital as the last guard. */
		double fb[2];
		for (int ch = 0; ch < 2; ++ch) {
			double x = feedback_ * last[ch];
			if (satDrive_ > 0.0) {
				const double d = satDrive_, px = adaaX_[ch], dx = x - px;
				if (std::abs(dx) > 1e-6)
					x = (logCosh(d * x) - logCosh(d * px)) / (d * d * dx);
				else
					x = std::tanh(d * 0.5 * (x + px)) / d;
				adaaX_[ch] = feedback_ * last[ch];
			}
			x = loopHp_[ch].run(loopLp_[ch].run(x));
			fb[ch] = soft(x);
		}

		const double inL = left[i], inR = right[i];
		double write[2];
		if (freeze_) {
			/* The last head only, like the feedback path: the sum of several
			   heads would add up a little more on every pass. */
			write[0] = pingPong_ ? last[1] : last[0];
			write[1] = pingPong_ ? last[0] : last[1];
		} else {
			if (pingPong_) {
				write[0] = 0.5 * (inL + inR) + fb[1];
				write[1] = fb[0];
			} else {
				write[0] = inL + fb[0];
				write[1] = inR + fb[1];
			}
			if (filterOn_)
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
	for (int ch = 0; ch < 2; ++ch)
		loopLp_[ch].flush(), loopHp_[ch].flush();
}

} // namespace studiomixer::dsp
