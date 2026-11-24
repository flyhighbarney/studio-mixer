/*
Studio Mixer: algorithmic reverb.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "reverb.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {

constexpr size_t kPre = 1 << 17;  /* predelay + early reflections: 2.7 s at 48 kHz */
constexpr size_t kLine = 1 << 16; /* longest line at Size 500 % */
constexpr int kSub = 32;
/* Balance of early reflections against the tail (C80 near +3 dB at 2 s). */
constexpr double kEarlyScale = 0.35;
constexpr double kTailScale = 1.4;

/* Mutually prime-ish line lengths (ms at Size 100 %); the first 8 are the
   Low-quality network. */
constexpr double kLineMs[Reverb::kMaxLines] = {29.7, 37.1, 41.1, 43.7, 53.3, 59.9, 67.1, 73.1,
					       31.9, 34.7, 46.3, 49.9, 56.9, 62.3, 70.3, 79.7};
/* Input and output sign patterns: spread over every mode of the network
   (the Householder matrix only flips an all-equal vector, so equal signs
   would leave the input in one mode). */
constexpr double kInSign[Reverb::kMaxLines] = {1, -1, 1, 1, -1, 1, -1, -1, 1, 1, -1, -1, -1, 1, 1, -1};
constexpr double kOutL[Reverb::kMaxLines] = {1, 1, -1, 1, -1, -1, 1, -1, -1, 1, 1, -1, 1, -1, -1, 1};
/* Orthogonal to kOutL over the first 8 and all 16 lines: an uncorrelated tail. */
constexpr double kOutR[Reverb::kMaxLines] = {1, -1, -1, 1, 1, 1, -1, -1, -1, -1, 1, 1, 1, -1, 1, -1};
constexpr double kDiffuserMs[4] = {4.77, 3.59, 12.73, 9.31};
constexpr int kTaps = 12;
/* Early reflections: times (ms at Size 100 %) and gains, alternating sides. */
constexpr double kTapMs[kTaps] = {5.3, 9.1, 13.7, 17.9, 23.3, 29.1, 34.7, 41.9, 49.3, 57.1, 66.7, 77.9};
constexpr double kTapGain[kTaps] = {0.84, -0.71, 0.62, -0.55, 0.47, -0.41, 0.35, -0.30, 0.25, -0.21, 0.17, -0.14};

} // namespace

double Reverb::Allpass::run(double x, double g)
{
	const double delayed = buf[pos];
	const double v = x + g * delayed;
	buf[pos] = static_cast<float>(v);
	pos = (pos + 1) % len;
	return delayed - g * v;
}

const std::vector<ParamInfo> &Reverb::params() const
{
	static const std::vector<ParamInfo> list = {
		{"predelay", "Predelay", 0, 250, 20, "ms", Scale::Linear, {}, true},
		{"size", "Size", 20, 500, 100, "%", Scale::Log, {}, true},
		{"decay", "Decay", 0.2, 60, 2.0, "s", Scale::Log, {}, true},
		{"high_decay", "High decay", 10, 100, 50, "%", Scale::Linear},
		{"lo_cut", "Low cut", 0, 1, 0, "", Scale::Toggle},
		{"lo_cut_freq", "Low cut freq", 20, 1000, 120, "Hz", Scale::Log},
		{"hi_cut", "High cut", 0, 1, 0, "", Scale::Toggle},
		{"hi_cut_freq", "High cut freq", 1000, 20000, 8000, "Hz", Scale::Log},
		{"diffusion", "Diffusion", 0, 100, 70, "%", Scale::Linear},
		{"early", "Early", -30, 6, -3, "dB", Scale::Linear},
		{"diffuse", "Diffuse", -30, 6, 0, "dB", Scale::Linear},
		{"width", "Width", 0, 120, 100, "%", Scale::Linear},
		{"chorus", "Chorus", 0, 100, 0, "%", Scale::Linear},
		{"chorus_rate", "Chorus rate", 0.05, 4, 0.5, "Hz", Scale::Log},
		{"quality", "Quality", 0, 1, 1, "", Scale::Enum, {"Low", "High"}},
		{"freeze", "Freeze", 0, 1, 0, "", Scale::Toggle},
		{"dry_wet", "Dry/Wet", 0, 100, 30, "%", Scale::Linear, {}, true},
	};
	return list;
}

void Reverb::onPrepare()
{
	pre_.assign(kPre, 0.0f);
	prePos_ = 0;
	for (int i = 0; i < 4; ++i) {
		diffusers_[i].len = std::max<size_t>(1, static_cast<size_t>(kDiffuserMs[i] * sampleRate_ / 1000.0));
		diffusers_[i].buf.assign(diffusers_[i].len, 0.0f);
		diffusers_[i].pos = 0;
	}
	for (int i = 0; i < kMaxLines; ++i) {
		line_[i].assign(kLine, 0.0f);
		len_[i] = kLineMs[i] * sampleRate_ / 1000.0;
		damp_[i] = 0;
	}
	linePos_ = 0;
	loCutF_.reset(), hiCutF_.reset();
	predelayS_ = predelay_;
}

void Reverb::onReset()
{
	std::fill(pre_.begin(), pre_.end(), 0.0f);
	for (Allpass &ap : diffusers_)
		std::fill(ap.buf.begin(), ap.buf.end(), 0.0f);
	for (auto &l : line_)
		std::fill(l.begin(), l.end(), 0.0f);
	damp_.fill(0);
	loCutF_.reset(), hiCutF_.reset();
}

void Reverb::update(const std::vector<double> &v)
{
	predelay_ = v[Predelay] * sampleRate_ / 1000.0;
	size_ = v[Size] / 100.0;
	decay_ = v[Decay];
	hf_ = v[HighDecay] / 100.0;
	loCut_ = v[LoCut] > 0.5;
	hiCut_ = v[HiCut] > 0.5;
	loCutF_.c = cookbook(Shape::HighPass, v[LoCutFreq], 0.7071, 0, sampleRate_);
	hiCutF_.c = cookbook(Shape::LowPass, v[HiCutFreq], 0.7071, 0, sampleRate_);
	diffusion_ = 0.25 + 0.5 * v[Diffusion] / 100.0;
	early_ = v[Early] <= -30 ? 0.0 : dbToGain(v[Early]);
	diffuse_ = v[Diffuse] <= -30 ? 0.0 : dbToGain(v[Diffuse]);
	width_ = v[Width] / 100.0;
	chorus_ = v[Chorus] / 100.0;
	chorusRate_ = v[ChorusRate];
	lines_ = v[Quality] > 0.5 ? 16 : 8;
	freeze_ = v[Freeze] > 0.5;
	const double w = v[DryWet] / 100.0; /* equal-power crossfade */
	dryT_ = std::cos(w * kPi / 2), wetT_ = std::sin(w * kPi / 2);
}

double Reverb::readLine(int i, double delay) const
{
	const double pos = static_cast<double>(linePos_) - delay;
	const double fl = std::floor(pos);
	const double frac = pos - fl;
	const size_t a = static_cast<size_t>(static_cast<int64_t>(fl) & static_cast<int64_t>(kLine - 1));
	const size_t b = (a + 1) & (kLine - 1);
	return line_[i][a] + frac * (line_[i][b] - line_[i][a]);
}

void Reverb::render(float *left, float *right, int frames)
{
	const int N = lines_;
	const double hh = 2.0 / N;
	const double norm = 1.0 / std::sqrt(static_cast<double>(N));
	const double sizeGlide = 1.0 - onePole(0.08, sampleRate_ / kSub);
	const double mixGlide = 1.0 - onePole(0.02, sampleRate_);
	const double twoPi = 2.0 * kPi;
	const double depth = chorus_ * 0.0004 * sampleRate_; /* up to ±0.4 ms */
	double tap[kMaxLines], filt[kMaxLines];

	for (int start = 0; start < frames; start += kSub) {
		const int count = std::min(kSub, frames - start);
		/* Lengths glide to a new Size; gains follow the lengths. */
		for (int i = 0; i < N; ++i) {
			const double target = kLineMs[i] * size_ * sampleRate_ / 1000.0;
			len_[i] += (target - len_[i]) * sizeGlide;
			if (freeze_) {
				b_[i] = 1.0, p_[i] = 0.0;
				continue;
			}
			const double gdc = std::pow(10.0, -3.0 * len_[i] / (decay_ * sampleRate_));
			const double gny = std::pow(10.0, -3.0 * len_[i] / (decay_ * hf_ * sampleRate_));
			p_[i] = (gdc - gny) / (gdc + gny);
			b_[i] = gdc * (1 - p_[i]);
		}
		for (int k = 0; k < count; ++k) {
			const int idx = start + k;
			double in = freeze_ ? 0.0 : 0.5 * (static_cast<double>(left[idx]) + right[idx]);
			if (loCut_)
				in = loCutF_.run(in);
			if (hiCut_)
				in = hiCutF_.run(in);
			pre_[prePos_] = static_cast<float>(in);

			/* Predelay and early reflections, read from one buffer. */
			predelayS_ += (predelay_ - predelayS_) * 0.0005;
			auto readPre = [&](double back) {
				const size_t at = (prePos_ + kPre - (static_cast<size_t>(back) & (kPre - 1))) & (kPre - 1);
				return static_cast<double>(pre_[at]);
			};
			const double pd = readPre(predelayS_);
			double erL = 0, erR = 0;
			if (early_ > 0 && !freeze_) {
				for (int t = 0; t < kTaps; ++t) {
					const double v = kTapGain[t] * readPre(predelayS_ + kTapMs[t] * size_ * sampleRate_ / 1000.0);
					(t % 2 == 0 ? erL : erR) += v;
				}
			}
			prePos_ = (prePos_ + 1) & (kPre - 1);

			double d = pd;
			for (Allpass &ap : diffusers_)
				d = ap.run(d, diffusion_);

			/* The network. */
			phase_ += chorusRate_ / sampleRate_;
			if (phase_ >= 1.0)
				phase_ -= 1.0;
			double sum = 0;
			for (int i = 0; i < N; ++i) {
				double delay = len_[i];
				if (depth > 0)
					delay += depth * std::sin(twoPi * (phase_ + i / static_cast<double>(N)));
				tap[i] = readLine(i, delay);
				damp_[i] = b_[i] * tap[i] + p_[i] * damp_[i];
				filt[i] = damp_[i];
				sum += filt[i];
			}
			double outL = 0, outR = 0;
			for (int i = 0; i < N; ++i) {
				const double fb = filt[i] - hh * sum;
				line_[i][linePos_] = static_cast<float>(fb + (freeze_ ? 0.0 : kInSign[i] * d * norm));
				outL += kOutL[i] * filt[i];
				outR += kOutR[i] * filt[i];
			}
			linePos_ = (linePos_ + 1) & (kLine - 1);

			outL = outL * norm * kTailScale * diffuse_ + erL * kEarlyScale * early_;
			outR = outR * norm * kTailScale * diffuse_ + erR * kEarlyScale * early_;
			const double mid = 0.5 * (outL + outR), side = 0.5 * (outL - outR) * width_;
			dry_ += (dryT_ - dry_) * mixGlide;
			wet_ += (wetT_ - wet_) * mixGlide;
			left[idx] = static_cast<float>(left[idx] * dry_ + (mid + side) * wet_);
			right[idx] = static_cast<float>(right[idx] * dry_ + (mid - side) * wet_);
		}
		for (int i = 0; i < N; ++i)
			if (std::abs(damp_[i]) < 1e-25)
				damp_[i] = 0;
	}
}

} // namespace studiomixer::dsp
