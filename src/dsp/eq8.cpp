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

/* ---- Character: Analog ------------------------------------------------
   Two things make a bell or shelf sound "analog" here, both from published
   work.

   1. Proportional Q (bells). A constant-Q bell keeps the same width at every
      gain. Console EQs of the proportional-Q kind get narrower as the boost
      or cut grows, and wide and gentle for small moves (R. Moog / API-style
      stages; the relation is described in e.g. Reiss and McPherson, "Audio
      Effects: Theory, Implementation and Application", ch. 4). We use

          Q_eff = Q * (0.5 + |gain dB| / 12)

      so the Q knob is the Q you get at 6 dB; at 12 dB the bell is 1.5 times
      narrower, at 15 dB 1.75 times, at 3 dB it is 0.75 times (wider), and as
      the gain goes to 0 the bell gets broad (0.5 Q) while its depth goes to 0
      too. A cut of the same size is as wide as the boost (the bell is its own
      mirror, as in the cookbook). Shelves keep the Q they are given. Analog
      replaces Adaptive Q (which is the same idea, but only 1 + |gain|/12): the
      two are never stacked.

   2. De-cramped bells and shelves. The cookbook bilinear transform squeezes
      the whole analog axis into 0..Nyquist, so a bell or shelf above a few kHz
      comes out narrower and its response is forced back to 0 dB at Nyquist
      (a "cramped" top end). Orfanidis ("Digital parametric equalizer design
      with prescribed Nyquist-frequency gain", JAES 45(6), 1997) fixes this by
      making the digital gain at Nyquist equal the analog prototype's. We get
      the same result with the matched second-order method of M. Vicanek
      ("Matched second order digital filters", 2016): the poles are the analog
      prototype's poles mapped by z = exp(s T) and the numerator is solved so
      that the magnitude at 0 Hz, at the centre frequency and at Nyquist equals
      the analog prototype's there. The numerator comes from a 3-point fit of
      |B(e^jw)|^2 = A0 phi0 + A1 phi1 + A2 phi2 (phi0 = cos^2(w/2),
      phi1 = sin^2(w/2), phi2 = sin^2(w)). Where that fit is ill-conditioned
      (centre below ~380 Hz at 48 kHz, where the cookbook already equals the
      analog curve to a few thousandths of a dB, or within ~0.03 rad of
      Nyquist) or can't be solved, the cookbook section is used instead. */
constexpr double kAnalogQBase = 0.5;
constexpr double kAnalogQPerDb = 1.0 / 12.0;
constexpr double kMatchedMinW0 = 0.05;  /* rad/sample */
constexpr double kMatchedMinPhi2 = 1e-3;

struct Proto {
	double n[3], d[3]; /* s^2, s^1, s^0 coefficients; s is normalised to the centre frequency */
};

std::complex<double> protoAt(const Proto &p, double omega)
{
	const std::complex<double> s(0.0, omega);
	return (p.n[0] * s * s + p.n[1] * s + p.n[2]) / (p.d[0] * s * s + p.d[1] * s + p.d[2]);
}

bool matchedSection(Shape shape, double hz, double q, double gainDb, double sampleRate, Coeffs &out)
{
	if (std::abs(gainDb) < 1e-6)
		return false;
	hz = std::clamp(hz, 1.0, 0.499 * sampleRate);
	q = std::max(q, 0.025);
	const double w0 = 2.0 * kPi * hz / sampleRate;
	const double sw0 = std::sin(w0);
	if (w0 < kMatchedMinW0 || sw0 * sw0 < kMatchedMinPhi2)
		return false;
	const double A = std::pow(10.0, gainDb / 40.0), rA = std::sqrt(A);
	Proto p;
	if (shape == Shape::Bell)
		p = {{1, A / q, 1}, {1, 1 / (A * q), 1}};
	else if (shape == Shape::LowShelf)
		p = {{A, A * rA / q, A * A}, {A, rA / q, 1}};
	else
		p = {{A * A, A * rA / q, A}, {1, rA / q, A}};

	/* Poles: roots of the analog denominator, mapped with z = exp(s w0). */
	const std::complex<double> disc = std::sqrt(std::complex<double>(p.d[1] * p.d[1] - 4 * p.d[0] * p.d[2]));
	const std::complex<double> z1 = std::exp(w0 * (-p.d[1] + disc) / (2 * p.d[0]));
	const std::complex<double> z2 = std::exp(w0 * (-p.d[1] - disc) / (2 * p.d[0]));
	const double a1 = -(z1 + z2).real(), a2 = (z1 * z2).real();

	/* Denominator power at a digital frequency, and the analog target. */
	auto den2 = [&](double w) {
		const std::complex<double> e = std::polar(1.0, -w);
		return std::norm(1.0 + a1 * e + a2 * e * e);
	};
	const double wN = kPi;
	const double t0 = std::norm(protoAt(p, 0.0)) * den2(0.0);
	const double t1 = std::norm(protoAt(p, wN / w0)) * den2(wN);
	const double tc = std::norm(protoAt(p, 1.0)) * den2(w0);
	const double s2 = std::sin(w0 / 2) * std::sin(w0 / 2);
	const double phi0 = 1.0 - s2, phi1 = s2, phi2 = 4.0 * phi0 * phi1;
	const double A0 = t0, A1 = t1, A2 = (tc - A0 * phi0 - A1 * phi1) / phi2;
	const double r0 = std::sqrt(A0), r1 = std::sqrt(A1);
	const double W = 0.5 * (r0 + r1);
	const double disc2 = W * W + A2;
	if (!(disc2 >= 0.0))
		return false;
	out.b0 = 0.5 * (W + std::sqrt(disc2));
	out.b1 = 0.5 * (r0 - r1);
	out.b2 = 0.5 * (W - std::sqrt(disc2));
	out.a1 = a1, out.a2 = a2;
	return std::isfinite(out.b0 + out.b1 + out.b2 + a1 + a2);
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
		/* Last, so saved values and ids stay as they were. */
		p.push_back({"character", "Character", 0, 1, 0, "", Scale::Enum, {"Clean", "Analog"}});
		return p;
	}();
	return list;
}

Coeffs Eq8::makeSection(Shape shape, int index, double hz, double q, double gainDb, double sampleRate, int character)
{
	if (character == Analog && hasGain(shape)) {
		Coeffs c;
		if (matchedSection(shape, hz, q, gainDb, sampleRate, c))
			return c;
	}
	return bandSection(shape, index, hz, q, gainDb, sampleRate);
}

double Eq8::effectiveQ(Shape shape, double q, double gain, bool adaptive, int character)
{
	/* Analog: proportional Q (see the Character notes above). */
	if (character == Analog && shape == Shape::Bell)
		return q * (kAnalogQBase + std::abs(gain) * kAnalogQPerDb);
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
	character_ = static_cast<int>(v[kCharacterIndex]);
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
			band.logQ = std::log(effectiveQ(band.shape, v[index(set, b, Q)], gain, adaptive_, character_));
			if (band.fresh) {
				band.fresh = false;
				band.curShape = band.shape;
				band.curCharacter = character_;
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
		band.coeffs[i] = makeSection(band.curShape, i, std::exp(band.sLogF), std::exp(band.sLogQ), band.sGain,
					     sampleRate_, band.curCharacter);
}

bool Eq8::latest(std::vector<float> &in, std::vector<float> &out, size_t n) const
{
	n = std::min(n, kTapSize);
	const uint64_t w = tapWritten_.load(std::memory_order_acquire);
	if (w < n)
		return false;
	in.resize(n);
	out.resize(n);
	for (size_t i = 0; i < n; ++i) {
		const uint64_t at = (w - n + i) % kTapSize;
		in[i] = tapIn_[at].load(std::memory_order_relaxed);
		out[i] = tapOut_[at].load(std::memory_order_relaxed);
	}
	return true;
}

void Eq8::render(float *left, float *right, int frames)
{
	/* The RTA's "in": before anything below touches the samples. */
	const bool tapping = watchers_.load(std::memory_order_relaxed) > 0;
	const uint64_t tapAt = tapWritten_.load(std::memory_order_relaxed);
	if (tapping)
		for (int i = 0; i < frames; ++i)
			tapIn_[(tapAt + i) % kTapSize].store(0.5f * (left[i] + right[i]), std::memory_order_relaxed);
	renderBands(left, right, frames);
	/* … and its "out". */
	if (tapping) {
		for (int i = 0; i < frames; ++i)
			tapOut_[(tapAt + i) % kTapSize].store(0.5f * (left[i] + right[i]), std::memory_order_relaxed);
		tapWritten_.store(tapAt + static_cast<uint64_t>(frames), std::memory_order_release);
	}
}

void Eq8::renderBands(float *left, float *right, int frames)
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
				/* A new shape or character swaps behind a short fade of the band. */
				const bool swapping = band.curShape != band.shape || band.curCharacter != character_;
				const double target = (band.on && !swapping) ? 1.0 : 0.0;
				band.amount = target > band.amount ? std::min(target, band.amount + amountStep)
								   : std::max(target, band.amount - amountStep);
				if (band.amount <= 0.0 && swapping) {
					band.curShape = band.shape;
					band.curCharacter = character_;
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
	const int character = static_cast<int>(get(kCharacterIndex));
	const double q = effectiveQ(shape, get(index(set, b, Q)), gain, get(Adaptive) > 0.5, character);
	std::complex<double> h = 1.0;
	for (int k = 0; k < bandSections(shape); ++k)
		h *= makeSection(shape, k, get(index(set, b, Freq)), q, gain, sampleRate_, character)
			     .at(hz, sampleRate_);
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
