/*
Studio Mixer: the limits the desk enforces on an automatic plan (src/console/plan-limits.hpp, plan rule S5,
section 3.2 live limits, section 8b.2 request limits), offline. The desk refuses a whole plan on the first
violation, so each rule is checked at its edge: just inside passes, just outside is refused.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/console/plan-limits.hpp"

namespace {

using namespace studiomixer::console::planlimits;
using dsptest::check;

EqBands flat()
{
	EqBands b{};
	for (EqBand &x : b) {
		x.on = false;
		x.type = 3;
		x.freq = 1000.0;
		x.gain = 0.0;
		x.q = 1.0;
	}
	return b;
}

int testWhitelist()
{
	int f = 0;
	f += check(paramAllowed("eq8", "a3_gain", Mode::Tweak), "tweak: an EQ band's gain is on the list", 0);
	f += check(!paramAllowed("eq8", "output", Mode::Tweak), "tweak: the EQ's output is not", 0);
	f += check(!paramAllowed("eq8", "b3_gain", Mode::Tweak), "tweak: the B set is not", 0);
	f += check(!paramAllowed("eq8", "a9_gain", Mode::Tweak), "tweak: band 9 does not exist", 0);
	f += check(paramAllowed("compressor", "output", Mode::Tweak), "tweak: compressor output", 0);
	f += check(!paramAllowed("compressor", "lookahead", Mode::Tweak), "tweak: never a latency parameter", 0);
	f += check(!paramAllowed("compressor", "character", Mode::Tweak), "tweak: never the compressor character", 0);
	f += check(!paramAllowed("limiter", "ceiling", Mode::Tweak), "tweak: the limiter is the Copilot's", 0);
	f += check(!paramAllowed("reverb", "size", Mode::Tweak), "tweak: no reverb", 0);
	f += check(paramAllowed("deesser", "threshold", Mode::Sounds), "sounds: a de-esser's threshold", 0);
	f += check(!paramAllowed("compressor", "threshold", Mode::Sounds), "sounds: no compressor", 0);
	f += check(paramAllowed("limiter", "lookahead", Mode::Build), "build: a latency parameter in rehearsal", 0);
	f += check(!paramAllowed("limiter", "lookahead", Mode::BuildLive), "build while live: no latency parameter", 0);
	f += check(paramAllowed("reverb", "size", Mode::BuildLive), "build while live: other parameters", 0);
	f += check(!whatAllowed("volume", Mode::Tweak) && !whatAllowed("pan", Mode::Tweak) && !whatAllowed("on", Mode::Tweak),
		   "tweak: no fader, pan or on/off", 0);
	f += check(whatAllowed("send", Mode::Sounds) && !whatAllowed("volume", Mode::Sounds), "sounds: sends, not faders", 0);
	f += check(whatAllowed("on", Mode::Build) && whatAllowed("volume", Mode::BuildLive), "build: every kind of item", 0);
	return f;
}

int testEqBands()
{
	int f = 0;
	EqBands before = flat();
	before[2].on = true;
	before[2].freq = 1000.0;
	before[2].gain = -2.0;
	before[2].q = 2.0;
	EqBands after = before;
	after[2].gain = 1.0;
	f += check(checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: gain moves exactly 3 dB", 3.0);
	after[2].gain = 1.2;
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: 3.2 dB is refused", 3.2);
	f += check(checkEqBands(before, after, Mode::Sounds).ok, "eq sounds: 3.2 dB is inside 5 dB", 3.2);
	after[2].gain = 3.2;
	f += check(!checkEqBands(before, after, Mode::Sounds).ok, "eq sounds: 5.2 dB is refused", 5.2);

	after = before;
	after[2].freq = 1000.0 * std::pow(2.0, 0.33);
	f += check(checkEqBands(before, after, Mode::Tweak).ok, "eq: frequency within 1/3 octave", 0.33);
	after[2].freq = 1000.0 * std::pow(2.0, 0.40);
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq: frequency beyond 1/3 octave is refused", 0.40);

	after = before;
	after[2].q = 3.9;
	f += check(checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: Q within a factor of 2", 3.9);
	after[2].q = 4.2;
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: Q beyond a factor of 2 is refused", 4.2);
	f += check(checkEqBands(before, after, Mode::Sounds).ok, "eq sounds: Q is free", 4.2);

	after = before;
	after[2].type = 5;
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq: a playing band keeps its shape", 0);

	/* A free band. */
	after = before;
	after[5].on = true;
	after[5].freq = 655.0;
	after[5].q = 4.0;
	after[5].gain = -3.0;
	f += check(checkEqBands(before, after, Mode::Tweak).ok, "eq: a free band takes any frequency and Q, at 3 dB", 0);
	after[5].gain = -3.5;
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: a new band over 3 dB is refused", 0);
	f += check(checkEqBands(before, after, Mode::Sounds).ok, "eq sounds: a new band up to 5 dB", 0);
	after[5].gain = 0.0;
	after[5].type = 0;
	f += check(!checkEqBands(before, after, Mode::Tweak).ok, "eq tweak: a new low cut is refused", 0);
	f += check(checkEqBands(before, after, Mode::Sounds).ok, "eq sounds: a new low cut is a request's choice", 0);

	/* Switching a band off. */
	after = before;
	after[2].on = false;
	f += check(checkEqBands(before, after, Mode::Tweak).ok, "eq: a -2 dB band can go off", 0);
	EqBands loud = before;
	loud[2].gain = 6.0;
	after = loud;
	after[2].on = false;
	f += check(!checkEqBands(loud, after, Mode::Tweak).ok, "eq: a +6 dB band can't just switch off", 0);
	EqBands cut = before;
	cut[0].on = true;
	cut[0].type = 1;
	cut[0].freq = 80.0;
	after = cut;
	after[0].on = false;
	f += check(!checkEqBands(cut, after, Mode::Tweak).ok, "eq: a playing low cut can't switch off", 0);
	return f;
}

int testEqResult()
{
	int f = 0;
	EqBands before = flat();
	/* Build's own resonance cut: 8 dB at 655 Hz. */
	before[0].on = true;
	before[0].freq = 655.0;
	before[0].gain = -8.0;
	before[0].q = 4.0;
	EqBands after = before;
	after[1].on = true;
	after[1].freq = 655.0;
	after[1].gain = -3.0;
	after[1].q = 4.0;
	const double depth = cutDepthDb(after, 655.0);
	f += check(depth > 9.0, "the two cuts together are deeper than 9 dB at 655 Hz", depth);
	f += check(!checkEqResult(before, after, Mode::Sounds, false).ok, "sounds: the 9 dB cap counts Build's cut", depth);
	f += check(checkEqResult(before, after, Mode::Tweak, false).ok, "tweak: the cap is a request limit only", depth);

	after = before;
	after[1].on = true;
	after[1].freq = 655.0;
	after[1].gain = -1.0;
	after[1].q = 4.0;
	f += check(checkEqResult(before, after, Mode::Sounds, false).ok, "sounds: 8 dB plus 1 dB reaches 9 dB, not over", cutDepthDb(after, 655.0));

	/* A cut that was already deeper than 9 dB elsewhere never blocks an unrelated fix. */
	EqBands hp = flat();
	hp[0].on = true;
	hp[0].type = 0;
	hp[0].freq = 120.0;
	EqBands plus = hp;
	plus[3].on = true;
	plus[3].freq = 3000.0;
	plus[3].gain = 2.0;
	f += check(checkEqResult(hp, plus, Mode::Sounds, false).ok, "sounds: an existing high-pass doesn't block a fix elsewhere", 0);

	/* The lead's 1-4 kHz. */
	EqBands lead = flat();
	EqBands cut2 = lead;
	cut2[2].on = true;
	cut2[2].freq = 3000.0;
	cut2[2].gain = -1.5;
	cut2[2].q = 1.0;
	f += check(checkEqResult(lead, cut2, Mode::Tweak, true).ok, "lead: a 1.5 dB presence cut is allowed", presenceCutDb(lead, cut2));
	cut2[2].gain = -2.6;
	f += check(!checkEqResult(lead, cut2, Mode::Tweak, true).ok, "lead: 2.6 dB of presence cut is refused", presenceCutDb(lead, cut2));
	f += check(checkEqResult(lead, cut2, Mode::Tweak, false).ok, "other parts: no such limit", 0);
	EqBands low = lead;
	low[2].on = true;
	low[2].freq = 300.0;
	low[2].gain = -3.0;
	low[2].q = 4.0;
	f += check(checkEqResult(lead, low, Mode::Tweak, true).ok, "lead: a cut at 300 Hz isn't presence", presenceCutDb(lead, low));
	return f;
}

int testScalars()
{
	int f = 0;
	f += check(checkScalar("compressor", "threshold", -20, -16, Mode::Tweak).ok, "comp: threshold +4 dB", 0);
	f += check(!checkScalar("compressor", "threshold", -20, -15.5, Mode::Tweak).ok, "comp: threshold +4.5 dB refused", 0);
	f += check(checkScalar("compressor", "ratio", 8, 4, Mode::Tweak).ok, "comp: ratio 4:1", 0);
	f += check(!checkScalar("compressor", "ratio", 3, 5, Mode::Tweak).ok, "comp: ratio 5:1 refused", 0);
	f += check(!checkScalar("compressor", "ratio", 3, 1.2, Mode::Tweak).ok, "comp: ratio 1.2:1 refused", 0);
	f += check(checkScalar("compressor", "attack", 10, 1, Mode::Tweak).ok && !checkScalar("compressor", "attack", 10, 0.5, Mode::Tweak).ok &&
			   !checkScalar("compressor", "attack", 10, 90, Mode::Tweak).ok,
		   "comp: attack 1-80 ms", 0);
	f += check(checkScalar("compressor", "release", 100, 600, Mode::Tweak).ok && !checkScalar("compressor", "release", 100, 30, Mode::Tweak).ok &&
			   !checkScalar("compressor", "release", 100, 700, Mode::Tweak).ok,
		   "comp: release 40-600 ms", 0);
	f += check(checkScalar("compressor", "output", 0, -3, Mode::Tweak).ok, "comp: output down 3 dB", 0);
	f += check(!checkScalar("compressor", "output", 0, 0.5, Mode::Tweak).ok, "comp: output never up", 0);
	f += check(!checkScalar("compressor", "output", 0, -3.5, Mode::Tweak).ok, "comp: output down 3.5 dB refused", 0);
	f += check(checkScalar("saturation", "drive", 5, 1, Mode::Tweak).ok, "sat: drive down", 0);
	f += check(!checkScalar("saturation", "drive", 5, 6, Mode::Tweak).ok, "sat: drive never up", 0);
	f += check(!checkScalar("saturation", "drive", 12, 5, Mode::Tweak).ok, "sat: drive down at most 6 dB", 0);
	f += check(!checkScalar("saturation", "mix", 50, 60, Mode::Tweak).ok, "sat: mix never up", 0);
	f += check(checkScalar("deesser", "threshold", -15, -10, Mode::Sounds).ok && !checkScalar("deesser", "threshold", -15, -9, Mode::Sounds).ok,
		   "sounds: de-esser threshold 5 dB", 0);
	f += check(checkSend(-12, -8, Mode::Sounds).ok && !checkSend(-12, -7, Mode::Sounds).ok, "sounds: a send moves 4 dB at most", 0);
	f += check(checkScalar("compressor", "ratio", 3, 20, Mode::Build).ok, "build: no relative limits", 0);
	return f;
}

int testGridAndBatches()
{
	int f = 0;
	/* The grid rule: 1/48 octave from lo, hi appended, plus every switched-on bell centre in range. */
	EqBands none = flat();
	const std::vector<double> pres = checkFrequencies(none, none, 1000.0, 4000.0);
	f += check(pres.size() == 97 && std::abs(pres.front() - 1000.0) < 1e-9 && std::abs(pres.back() - 4000.0) < 1e-6,
		   "grid: presence band is 97 points, 1000..4000 Hz", static_cast<double>(pres.size()));
	const std::vector<double> cap = checkFrequencies(none, none, 20.0, 20000.0);
	f += check(cap.size() == 480 && std::abs(cap.back() - 20000.0) < 1e-6, "grid: cap is 479 steps plus 20 kHz", static_cast<double>(cap.size()));
	EqBands b2 = flat();
	b2[4].on = true;
	b2[4].freq = 2345.0;
	f += check(checkFrequencies(none, b2, 1000.0, 4000.0).size() == 98, "grid: a bell centre in range is added", 0);
	b2[4].freq = 8000.0;
	f += check(checkFrequencies(none, b2, 1000.0, 4000.0).size() == 97, "grid: a bell centre out of range is not", 0);

	/* A very narrow lead cut between two grid points (W2): was missed by the old 25-point sampling. */
	EqBands lead = flat();
	EqBands cut = flat();
	cut[2].on = true;
	cut[2].freq = 1777.0;
	cut[2].gain = -3.0;
	cut[2].q = 30.0;
	f += check(presenceCutDb(lead, cut) > kLeadPresenceCutDb + 0.5, "lead: a narrow 3 dB bell at its centre is seen", presenceCutDb(lead, cut));
	f += check(!checkEqResult(lead, cut, Mode::Tweak, true).ok, "lead: the narrow bell is refused", 0);
	f += check(checkEqResult(lead, cut, Mode::Tweak, false).ok, "other parts: the narrow bell is fine", 0);
	/* 9 dB cap: two narrow 5 dB bells on the same centre, off the grid. */
	EqBands two = flat();
	for (int i = 0; i < 2; ++i) {
		two[i].on = true;
		two[i].freq = 3333.0;
		two[i].gain = -5.0;
		two[i].q = 40.0;
	}
	f += check(!checkEqResult(flat(), two, Mode::Sounds, false).ok, "cap: narrow bells stacking to 10 dB are refused", cutDepthDb(two, 3333.0));

	/* Batch bookkeeping (F10): a stale timer must not commit a later batch. */
	BatchBook<int> book;
	const uint64_t a = book.add(0.0);
	book.find(a)->items = {1, 2};
	const uint64_t b = book.add(5.0);
	book.find(b)->items = {3};
	f += check(book.pendingItems() == 3, "batches: three items pending", static_cast<double>(book.pendingItems()));
	f += check(book.take(a) != nullptr && book.take(a) == nullptr, "batches: taken once", 0);
	f += check(book.pendingItems() == 1, "batches: one pending after the first", 0);
	book.clear();
	const uint64_t c = book.add(5.0);
	f += check(c != a && c != b, "batches: ids are not reused after a clear", 0);
	f += check(book.take(b) == nullptr && book.take(a) == nullptr, "batches: a stale timer finds nothing", 0);
	f += check(book.take(c) != nullptr, "batches: the new batch still commits", 0);
	f += check(book.pendingItems() == 0, "batches: none pending at the end", 0);
	return f;
}

} // namespace

int test_plan_limits()
{
	int fails = 0;
	std::printf("--- plan limits: whitelist ---\n");
	fails += testWhitelist();
	std::printf("--- plan limits: EQ bands ---\n");
	fails += testEqBands();
	fails += testEqResult();
	std::printf("--- plan limits: compressor, saturation, sends ---\n");
	fails += testScalars();
	std::printf("--- plan limits: check grid, batches ---\n");
	fails += testGridAndBatches();
	return fails;
}

DSPTEST_REGISTER(plan_limits);
