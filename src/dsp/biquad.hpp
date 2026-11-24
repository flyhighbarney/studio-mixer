/*
Studio Mixer: second-order filter sections from R. Bristow-Johnson's
"Audio EQ Cookbook" (W3C note), in transposed direct form II with double
state, so low, narrow bands stay clean.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "device.hpp"

#include <algorithm>
#include <complex>

namespace studiomixer::dsp {

enum class Shape { LowCut48, LowCut12, LowShelf, Bell, Notch, HighShelf, HighCut12, HighCut48, LowPass, HighPass, BandPass };

struct Coeffs {
	double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;

	/* |H| and phase at a frequency, for drawing curves. */
	std::complex<double> at(double hz, double sampleRate) const
	{
		const std::complex<double> z1 = std::polar(1.0, -2.0 * kPi * hz / sampleRate);
		const std::complex<double> z2 = z1 * z1;
		return (b0 + b1 * z1 + b2 * z2) / (1.0 + a1 * z1 + a2 * z2);
	}
};

/* One cookbook section. Cuts and passes use the given Q; bells and shelves
   also take gain. */
inline Coeffs cookbook(Shape shape, double hz, double q, double gainDb, double sampleRate)
{
	hz = std::clamp(hz, 1.0, 0.499 * sampleRate);
	q = std::max(q, 0.025);
	const double A = std::pow(10.0, gainDb / 40.0);
	const double w0 = 2.0 * kPi * hz / sampleRate;
	const double cw = std::cos(w0), sw = std::sin(w0);
	const double alpha = sw / (2.0 * q);
	double b0, b1, b2, a0, a1, a2;
	switch (shape) {
	case Shape::Bell:
		b0 = 1 + alpha * A, b1 = -2 * cw, b2 = 1 - alpha * A;
		a0 = 1 + alpha / A, a1 = -2 * cw, a2 = 1 - alpha / A;
		break;
	case Shape::Notch:
		b0 = 1, b1 = -2 * cw, b2 = 1;
		a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
		break;
	case Shape::LowShelf:
	case Shape::HighShelf: {
		const double s = 2 * std::sqrt(A) * alpha;
		if (shape == Shape::LowShelf) {
			b0 = A * ((A + 1) - (A - 1) * cw + s), b1 = 2 * A * ((A - 1) - (A + 1) * cw),
			b2 = A * ((A + 1) - (A - 1) * cw - s);
			a0 = (A + 1) + (A - 1) * cw + s, a1 = -2 * ((A - 1) + (A + 1) * cw), a2 = (A + 1) + (A - 1) * cw - s;
		} else {
			b0 = A * ((A + 1) + (A - 1) * cw + s), b1 = -2 * A * ((A - 1) + (A + 1) * cw),
			b2 = A * ((A + 1) + (A - 1) * cw - s);
			a0 = (A + 1) - (A - 1) * cw + s, a1 = 2 * ((A - 1) - (A + 1) * cw), a2 = (A + 1) - (A - 1) * cw - s;
		}
		break;
	}
	case Shape::HighCut12:
	case Shape::HighCut48:
	case Shape::LowPass:
		b0 = (1 - cw) / 2, b1 = 1 - cw, b2 = (1 - cw) / 2;
		a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
		break;
	case Shape::LowCut12:
	case Shape::LowCut48:
	case Shape::HighPass:
		b0 = (1 + cw) / 2, b1 = -(1 + cw), b2 = (1 + cw) / 2;
		a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
		break;
	case Shape::BandPass: /* 0 dB peak */
	default:
		b0 = alpha, b1 = 0, b2 = -alpha;
		a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
		break;
	}
	Coeffs c;
	c.b0 = b0 / a0, c.b1 = b1 / a0, c.b2 = b2 / a0, c.a1 = a1 / a0, c.a2 = a2 / a0;
	return c;
}

/* Sections a band needs: 48 dB cuts are four Butterworth sections whose
   sharpest one takes the user's Q (scaled against Butterworth's 0.707). */
inline int bandSections(Shape shape)
{
	return (shape == Shape::LowCut48 || shape == Shape::HighCut48) ? 4 : 1;
}

inline Coeffs bandSection(Shape shape, int index, double hz, double q, double gainDb, double sampleRate)
{
	if (bandSections(shape) == 1)
		return cookbook(shape, hz, q, gainDb, sampleRate);
	/* Butterworth Q of section k of an 8th-order filter: 1 / (2 cos((2k+1)π/16)) */
	const double butter = 1.0 / (2.0 * std::cos((2.0 * index + 1.0) * kPi / 16.0));
	const double qq = index == 3 ? butter * q / 0.70710678 : butter;
	return cookbook(shape, hz, qq, 0.0, sampleRate);
}

struct Section {
	Coeffs c;
	double z1 = 0, z2 = 0;

	inline double run(double x)
	{
		const double y = c.b0 * x + z1;
		z1 = c.b1 * x - c.a1 * y + z2;
		z2 = c.b2 * x - c.a2 * y;
		return y;
	}
	void reset() { z1 = z2 = 0; }
	/* Flush denormal-sized state (a long silence after a loud passage). */
	void flush()
	{
		if (std::abs(z1) < 1e-25)
			z1 = 0;
		if (std::abs(z2) < 1e-25)
			z2 = 0;
	}
};

} // namespace studiomixer::dsp
