/*
Studio Mixer: eight-band EQ.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "eq8.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {

constexpr int kSub = 32;             /* samples between coefficient updates */
constexpr double kSmoothSec = 0.02;  /* parameter glide */
constexpr double kAmountSec = 0.006; /* band in/out and shape swaps */

struct BandDefault {
	Shape shape;
	double hz;
	bool on;
};

/* Low cut and high cut at the ends (off), shelves next, four bells between. */
constexpr BandDefault kDefaults[Eq8::kBands] = {
	{Shape::LowCut12, 80, false},   {Shape::LowShelf, 120, false}, {Shape::Bell, 250, true},
	{Shape::Bell, 600, true},       {Shape::Bell, 1500, true},     {Shape::Bell, 3500, true},
	{Shape::HighShelf, 8000, false}, {Shape::HighCut12, 16000, false},
};

bool hasGain(Shape shape)
{
	return shape == Shape::Bell || shape == Shape::LowShelf || shape == Shape::HighShelf;
}

} // namespace

const std::vector<ParamInfo> &Eq8::params() const
{
	static const std::vector<ParamInfo> list = [] {
		std::vector<ParamInfo> p;
		p.push_back({"mode", "Mode", 0, 2, 0, "", Scale::Enum, {"Stereo", "L/R", "M/S"}});
		p.push_back({"adaptive_q", "Adaptive Q", 0, 1, 0, "", Scale::Toggle});
		p.push_back({"scale", "Scale", -200, 200, 100, "%", Scale::Linear});
		p.push_back({"output", "Output", -12, 12, 0, "dB", Scale::Linear, {}, true});
		const std::vector<std::string> shapes = {"Low Cut 48", "Low Cut 12", "Low Shelf", "Bell",
							 "Notch",      "High Shelf", "High Cut 12", "High Cut 48"};
		for (int set = 0; set < 2; ++set) {
			const std::string s = set == 0 ? "a" : "b";
			for (int band = 0; band < kBands; ++band) {
				const std::string n = std::to_string(band + 1);
				const BandDefault &d = kDefaults[band];
				p.push_back({s + n + "_on", n + " On", 0, 1, d.on ? 1.0 : 0.0, "", Scale::Toggle});
				p.push_back({s + n + "_type", n + " Type", 0, 7, static_cast<double>(d.shape), "", Scale::Enum,
					     shapes});
				p.push_back({s + n + "_freq", n + " Freq", 10, 22000, d.hz, "Hz", Scale::Log});
				p.push_back({s + n + "_gain", n + " Gain", -15, 15, 0, "dB", Scale::Linear});
				p.push_back({s + n + "_q", n + " Q", 0.1, 18, 0.71, "", Scale::Log});
			}
		}
		return p;
	}();
	return list;
}

double Eq8::effectiveQ(Shape shape, double q, double gain, bool adaptive)
{
	/* Adaptive Q: narrower as the boost or cut grows (our curve; see the
	   EQ README, H-EQ-3). */
	if (adaptive && shape == Shape::Bell)
		return q * (1.0 + std::abs(gain) / 12.0);
	return q;
}

void Eq8::onPrepare()
{
	for (auto &set : sets_)
		for (Band &band : set) {
			band.fresh = true;
			for (auto &ch : band.state)
				for (Section &s : ch)
					s.reset();
		}
	modeGain_ = 1.0;
}

void Eq8::onReset()
{
	for (auto &set : sets_)
		for (Band &band : set)
			for (auto &ch : band.state)
				for (Section &s : ch)
					s.reset();
}

void Eq8::update(const std::vector<double> &v)
{
	mode_ = static_cast<int>(v[Mode]);
	adaptive_ = v[Adaptive] > 0.5;
	scale_ = v[ScalePct] / 100.0;
	outTarget_ = dbToGain(v[Output]);
	for (int set = 0; set < 2; ++set)
		for (int b = 0; b < kBands; ++b) {
			Band &band = sets_[set][b];
			band.on = v[index(set, b, On)] > 0.5;
			band.shape = static_cast<Shape>(static_cast<int>(v[index(set, b, Type)]));
			const double gain = hasGain(band.shape) ? v[index(set, b, Gain)] * scale_ : 0.0;
			band.gain = gain;
			band.logF = std::log(v[index(set, b, Freq)]);
			band.logQ = std::log(effectiveQ(band.shape, v[index(set, b, Q)], gain, adaptive_));
			if (band.fresh) {
				band.fresh = false;
				band.curShape = band.shape;
				band.sLogF = band.logF, band.sGain = band.gain, band.sLogQ = band.logQ;
				band.amount = band.on ? 1.0 : 0.0;
				recompute(band);
			}
		}
	if (curMode_ != mode_ && modeGain_ <= 0.0)
		curMode_ = mode_;
}

void Eq8::recompute(Band &band) const
{
	const int n = bandSections(band.curShape);
	for (int i = 0; i < n; ++i)
		band.coeffs[i] = bandSection(band.curShape, i, std::exp(band.sLogF), std::exp(band.sLogQ), band.sGain,
					     sampleRate_);
}

void Eq8::render(float *left, float *right, int frames)
{
	const double subGlide = 1.0 - onePole(kSmoothSec, sampleRate_ / kSub);
	const double amountStep = kSub / (kAmountSec * sampleRate_);
	const double outGlide = 1.0 - onePole(kSmoothSec, sampleRate_);

	for (int start = 0; start < frames; start += kSub) {
		const int count = std::min(kSub, frames - start);

		/* Mode change: fade out, switch, fade in. */
		const double modeFrom = modeGain_;
		if (curMode_ != mode_) {
			modeGain_ = std::max(0.0, modeGain_ - amountStep);
			if (modeGain_ <= 0.0) {
				curMode_ = mode_;
				onPrepare();
				for (auto &set : sets_)
					for (Band &band : set)
						band.fresh = false;
				modeGain_ = 0.0;
			}
		} else {
			modeGain_ = std::min(1.0, modeGain_ + amountStep);
		}

		/* Glide every band toward its targets once per sub-block. */
		double from[2][kBands], to[2][kBands];
		for (int set = 0; set < 2; ++set)
			for (int b = 0; b < kBands; ++b) {
				Band &band = sets_[set][b];
				from[set][b] = band.amount;
				const bool swapping = band.curShape != band.shape;
				const double target = (band.on && !swapping) ? 1.0 : 0.0;
				band.amount = target > band.amount ? std::min(target, band.amount + amountStep)
								   : std::max(target, band.amount - amountStep);
				if (band.amount <= 0.0 && swapping) {
					band.curShape = band.shape;
					band.sLogF = band.logF, band.sGain = band.gain, band.sLogQ = band.logQ;
					for (auto &ch : band.state)
						for (Section &s : ch)
							s.reset();
					recompute(band);
				}
				if (band.amount <= 0.0 && from[set][b] <= 0.0) {
					/* Out of the signal: jump to the targets so it comes back where it was set. */
					to[set][b] = 0.0;
					if (band.sLogF != band.logF || band.sGain != band.gain || band.sLogQ != band.logQ) {
						band.sLogF = band.logF, band.sGain = band.gain, band.sLogQ = band.logQ;
						recompute(band);
					}
					continue;
				}
				to[set][b] = band.amount;
				const double dF = band.logF - band.sLogF, dG = band.gain - band.sGain,
					     dQ = band.logQ - band.sLogQ;
				if (std::abs(dF) > 1e-7 || std::abs(dG) > 1e-6 || std::abs(dQ) > 1e-7) {
					band.sLogF += dF * subGlide, band.sGain += dG * subGlide, band.sLogQ += dQ * subGlide;
					recompute(band);
				}
				for (auto &ch : band.state)
					for (int k = 0; k < bandSections(band.curShape); ++k)
						ch[k].c = band.coeffs[k];
			}

		for (int i = 0; i < count; ++i) {
			const double t = (i + 1) / static_cast<double>(count);
			double x[2] = {left[start + i], right[start + i]};
			if (curMode_ == MidSide) {
				const double m = 0.5 * (x[0] + x[1]), s = 0.5 * (x[0] - x[1]);
				x[0] = m, x[1] = s;
			}
			for (int ch = 0; ch < 2; ++ch) {
				const int set = curMode_ == Stereo ? 0 : ch;
				double y = x[ch];
				for (int b = 0; b < kBands; ++b) {
					const double a = from[set][b] + (to[set][b] - from[set][b]) * t;
					if (a <= 0.0)
						continue;
					Band &band = sets_[set][b];
					double f = y;
					const int n = bandSections(band.curShape);
					for (int k = 0; k < n; ++k)
						f = band.state[ch][k].run(f);
					y = a >= 1.0 ? f : y + a * (f - y);
				}
				x[ch] = y;
			}
			if (curMode_ == MidSide) {
				const double m = x[0], s = x[1];
				x[0] = m + s, x[1] = m - s;
			}
			out_ += (outTarget_ - out_) * outGlide;
			const double g = out_ * (modeFrom + (modeGain_ - modeFrom) * t);
			left[start + i] = static_cast<float>(x[0] * g);
			right[start + i] = static_cast<float>(x[1] * g);
		}

		/* Bands that went fully out start clean when they come back. */
		for (auto &set : sets_)
			for (Band &band : set) {
				for (auto &ch : band.state)
					for (Section &s : ch) {
						if (band.amount <= 0.0)
							s.reset();
						else
							s.flush();
					}
			}
	}
}

std::complex<double> Eq8::bandCurve(int set, int b, double hz) const
{
	const Shape shape = static_cast<Shape>(static_cast<int>(get(index(set, b, Type))));
	const double scale = get(ScalePct) / 100.0;
	const double gain = hasGain(shape) ? get(index(set, b, Gain)) * scale : 0.0;
	const double q = effectiveQ(shape, get(index(set, b, Q)), gain, get(Adaptive) > 0.5);
	std::complex<double> h = 1.0;
	for (int k = 0; k < bandSections(shape); ++k)
		h *= bandSection(shape, k, get(index(set, b, Freq)), q, gain, sampleRate_).at(hz, sampleRate_);
	return h;
}

std::complex<double> Eq8::curve(int set, double hz) const
{
	std::complex<double> h = dbToGain(get(Output));
	for (int b = 0; b < kBands; ++b)
		if (get(index(set, b, On)) > 0.5)
			h *= bandCurve(set, b, hz);
	return h;
}

} // namespace studiomixer::dsp
