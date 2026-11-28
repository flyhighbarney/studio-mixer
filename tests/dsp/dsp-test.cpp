/*
Studio Mixer: runs every registered offline DSP test and sums the failures.
A test file either calls DSPTEST_REGISTER(name) (registry.hpp) or just defines
a plain `int test_<name>()` from the known list below (weak stubs, g++ only).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "registry.hpp"

#include <cstdio>
#include <cstring>
#include <utility>

/* Known test names that may be plain functions. Add a name for a new test file. */
#define DSPTEST_KNOWN(X) \
	X(core) X(new_effects) X(tape) X(denoise) X(compressor_character) X(delay_tape) X(eq_character) X(reverb_type)

/* Returned by the weak stub of a known name nobody defined. */
constexpr int kAbsent = -1000000;

#if defined(__GNUC__)
/* A weak stub per known name; a test file's own definition replaces it at link time. */
#define DSPTEST_STUB(name) __attribute__((weak)) int test_##name() { return kAbsent; }
DSPTEST_KNOWN(DSPTEST_STUB)
#undef DSPTEST_STUB
#define DSPTEST_ADD(name) add(#name, &test_##name);
#else
#define DSPTEST_ADD(name) /* MSVC: only registered tests run */
#endif

namespace {

std::vector<dsptest::TestEntry> collect()
{
	std::vector<dsptest::TestEntry> all = dsptest::registry();
	[[maybe_unused]] auto add = [&](const char *name, int (*fn)()) {
		for (const auto &e : all)
			if (e.fn == fn)
				return; /* registered already */
		all.push_back({name, fn});
	};
	DSPTEST_KNOWN(DSPTEST_ADD)
	return all;
}

} // namespace

int main(int argc, char **argv)
{
	const auto tests = collect();
	int failures = 0, ran = 0;
	std::vector<std::pair<const char *, int>> results;
	for (const auto &t : tests) {
		if (argc > 1 && std::strcmp(argv[1], t.name) != 0)
			continue; /* dsp-test <name> runs just that one */
		std::fflush(stdout);
		std::printf("\n=== %s ===\n", t.name);
		std::fflush(stdout);
		const int f = t.fn();
		if (f == kAbsent) {
			std::printf("(not built)\n");
			continue;
		}
		results.push_back({t.name, f});
		failures += f;
		++ran;
	}
	std::printf("\n=== summary ===\n");
	for (const auto &r : results)
		std::printf("%-26s %s\n", r.first, r.second ? "FAILED" : "ok");
	std::printf("%d test groups, %d failed checks\n", ran, failures);
	if (ran == 0) {
		std::printf("no tests found\n");
		return 1;
	}
	return failures ? 1 : 0;
}
