# Offline DSP tests

Plain C++17 tests and tools for the devices in `src/dsp/` (no OBS, no Qt). Two programs:

- `dsp-test`: runs every registered test and returns nonzero if any check fails.
- `dsp-render`: runs one device over a WAV, so the audio lab can measure it.

## Build and run

```
tests/dsp/build.sh [build-folder]     # g++; default $TEMP/studio-mixer-dsp-tests (keep it outside the repo)
<build-folder>/dsp-test.exe           # all tests; "dsp-test.exe core" runs one group
ctest --test-dir <build> -C Release   # after the CMake route below
```

CMake route (standalone project, MSVC or g++, not part of the top-level build):
`cmake -S tests/dsp -B <build folder> && cmake --build <build folder> --config Release`.
Every `tests/dsp/test-*.cpp` is picked up automatically (build.sh and CMake both glob).

## dsp-render

```
dsp-render <type> <in.wav> <out.wav> [id=value ...] [--off] [--off-between=A,B] [--compensate]
dsp-render --list
```

- Any type `createDevice()` knows. `--list` prints every type with its parameters as JSON
  (`id`, `name`, `min`, `max`, `default`, `unit`, `scale`, `choices`).
- Values are in the unit the device shows (dB, Hz, ms, %, enum index). An unknown type or id exits with 2.
- Input: 16/24-bit PCM or 32-bit float WAV, mono (duplicated) or stereo; the sample rate is the file's.
  Output: 32-bit float stereo WAV.
- `--off` renders with the device off; `--off-between=A,B` switches it off from A to B seconds.
- `--compensate` removes the device's reported `latency()`: the first N output samples are dropped and the
  tail is rendered, so the output lines up with the input. Default off (output is `latency()` samples late).

## Writing a test file

Create `tests/dsp/test-<name>.cpp`, define `int test_<name>()` returning its number of failures, and register it:

```cpp
#include "check.hpp"
#include "registry.hpp"

int test_tape()
{
	int fails = 0;
	// ... fails += dsptest::check(ok, "what is checked", value);
	return fails;
}

DSPTEST_REGISTER(tape);
```

`check.hpp` has `check`, `run`, `set`, `rmsDb`, `sine`. `registry.hpp` has `DSPTEST_REGISTER(name)`, which
puts `&test_<name>` in a static registry before `main()`. A file may instead define a plain `int test_<name>()`
without registering when `<name>` is in the `DSPTEST_KNOWN` list in `dsp-test.cpp` (core, new_effects, tape,
denoise, compressor_character, delay_tape, eq_character, reverb_type); that uses weak linking, so it works with
g++ only. A test that does both runs once. Registering is the portable way.

## What is covered

- `test-core.cpp`: every type in `deviceTypes()`: parameter table (unique ids, `find`, ranges, enum choice
  counts); no NaN/Inf, peak under +24 dBFS and latency in 0..8191 at defaults, each parameter at min and at max,
  all at min/max and random sets, at 44.1/48/96 kHz; off/on cycles; an off device delays an impulse by exactly
  `latency()`; silence in gives silence out (at most -120 dBFS) for devices that do not generate sound.
- `test-new-effects.cpp`: Gate, Imager and Resonance behaviour.
