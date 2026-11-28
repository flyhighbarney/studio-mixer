/*
Studio Mixer: the test registry for the offline DSP tests. A test file adds
its function with one line, and dsp-test.cpp runs everything registered.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <vector>

namespace dsptest {

struct TestEntry {
	const char *name;
	int (*fn)(); /* returns its number of failures */
};

inline std::vector<TestEntry> &registry()
{
	static std::vector<TestEntry> tests; /* built before main(), in any file order */
	return tests;
}

struct Reg {
	Reg(const char *name, int (*fn)()) { registry().push_back({name, fn}); }
};

} // namespace dsptest

/* At file scope, after `int test_<name>() { ... }`: DSPTEST_REGISTER(tape); */
#define DSPTEST_REGISTER(name) static const dsptest::Reg dsptest_reg_##name(#name, &test_##name)
