/*
Studio Mixer: the tiny check helper shared by the offline DSP tests.
Each tests/dsp/test-<name>.cpp defines `int test_<name>()` returning its
number of failures; dsp-test.cpp calls them all. No OBS, no Qt.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../../src/dsp/device.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace dsptest {

constexpr double kRate = 48000.0;

/* Prints one line; returns 1 on failure so callers can sum. */
inline int check(bool ok, const std::string &what, double value)
{
	std::printf("%s %-60s %.4f\n", ok ? "OK  " : "FAIL", what.c_str(), value);
	return ok ? 0 : 1;
}

/* Runs a device over two channels in 480-frame blocks (OBS-like). */
inline void run(studiomixer::dsp::Device &d, std::vector<float> &l, std::vector<float> &r, int block = 480)
{
	for (size_t i = 0; i < l.size(); i += static_cast<size_t>(block)) {
		const int n = static_cast<int>(std::min<size_t>(static_cast<size_t>(block), l.size() - i));
		d.process(&l[i], &r[i], n);
	}
}

inline void set(studiomixer::dsp::Device &d, const char *id, double v)
{
	const int i = d.find(id);
	if (i < 0) {
		std::printf("FAIL no parameter '%s' on %s\n", id, d.type());
		return;
	}
	d.set(static_cast<size_t>(i), v);
}

inline double rmsDb(const std::vector<float> &x, size_t a, size_t b)
{
	double s = 0;
	for (size_t i = a; i < b; ++i)
		s += static_cast<double>(x[i]) * x[i];
	return 10.0 * std::log10(s / static_cast<double>(b - a) + 1e-30);
}

inline std::vector<float> sine(double hz, double amp, size_t n, double rate = kRate)
{
	std::vector<float> x(n);
	for (size_t i = 0; i < n; ++i)
		x[i] = static_cast<float>(amp * std::sin(2.0 * studiomixer::dsp::kPi * hz * static_cast<double>(i) / rate));
	return x;
}

} // namespace dsptest
