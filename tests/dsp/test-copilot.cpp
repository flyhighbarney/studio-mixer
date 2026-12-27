/*
Studio Mixer: the Copilot core's timing and rules (src/console/copilot-core.hpp),
offline: blocks of 1024 frames at 48 kHz (21.3 ms), like OBS's audio thread.
The owner's requirement: it reacts in under 50 ms.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include "../../src/console/copilot-core.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <limits>
#include <vector>

using studiomixer::console::CopilotCore;
using studiomixer::console::CopilotPhase;
using studiomixer::console::CopilotProfile;
using studiomixer::console::CopilotRule;
using studiomixer::console::fadeCapSeconds;
using studiomixer::console::humanFadeSeconds;
using studiomixer::console::CopilotState;
using dsptest::check;

namespace {

constexpr size_t kBlock = 1024;
constexpr double kRate = 48000.0;
constexpr double kBlockMs = 1000.0 * kBlock / kRate;

/* A desk of tracks: each block, each track plays a 1 kHz tone at its level (dBFS rms) or silence. */
struct Desk {
	CopilotCore core;
	std::vector<CopilotRule> rules;
	std::vector<CopilotState> states;
	std::vector<double> levels; /* dB rms, <= -150 for silence */
	std::vector<double> phase;
	std::vector<float> l, r;

	explicit Desk(size_t n) : rules(n), states(n), levels(n, -200.0), phase(n, 0.0), l(kBlock), r(kBlock)
	{
		core.prepare(kRate, kBlock);
	}
	void block()
	{
		std::vector<CopilotState *> ptrs;
		for (size_t t = 0; t < states.size(); ++t) {
			const double amp = levels[t] > -150 ? std::pow(10.0, levels[t] / 20.0) * std::sqrt(2.0) : 0.0;
			for (size_t i = 0; i < kBlock; ++i) {
				l[i] = r[i] = static_cast<float>(amp * std::sin(phase[t]));
				phase[t] += 2.0 * 3.14159265358979 * 1000.0 / kRate;
			}
			core.measure(states[t], l.data(), r.data(), kBlock);
			ptrs.push_back(&states[t]);
		}
		core.step(rules, ptrs);
	}
	void run(double seconds)
	{
		const int n = static_cast<int>(seconds * 1000.0 / kBlockMs);
		for (int i = 0; i < n; ++i)
			block();
	}
};

/* A desk fed with levels directly (no audio): for events and jitter the tone desk can't make. */
struct Rig {
	CopilotCore core;
	std::vector<CopilotRule> rules;
	std::vector<CopilotState> states;
	std::vector<CopilotState *> ptrs;
	double t = 0.0;

	explicit Rig(size_t n) : rules(n), states(n)
	{
		core.prepare(kRate, kBlock);
		for (auto &s : states)
			ptrs.push_back(&s);
	}
	void level(size_t i, double db)
	{
		states[i].fastDb = db;
		states[i].fastMs = std::isfinite(db) ? std::pow(10.0, (db + 0.691) / 10.0) : db;
		states[i].blockMs = states[i].fastMs;
	}
	void block()
	{
		core.step(rules, ptrs);
		t += kBlock / kRate;
	}
	void run(double seconds)
	{
		const int n = static_cast<int>(seconds * kRate / kBlock);
		for (int i = 0; i < n; ++i)
			block();
	}
};

/* Lead at -20, a guitar placed 6 under, both playing (the guitar needs -3.5 dB). */
Desk settled()
{
	Desk d(2);
	d.rules[0] = {true, true, true, 0.0f};
	d.rules[1] = {true, false, false, -6.0f};
	d.levels[0] = -20.0;
	d.levels[1] = -22.5; /* 3.5 dB too loud for its place (inside the engineer's +-4 dB range) */
	d.run(40.0); /* past the start-up hold (30 s of playing), then settled */
	return d;
}


/* A lead at -20 and a guitar at -26 (placed 6 under: it needs no gain), steady for 35 s (the start-up hold is
   30 s of playing; the surge guard's reference needs 20 s before it catches anything). */
Desk steady(double guitarLevel = -26.0, bool guitarVocal = false)
{
	Desk d(2);
	d.rules[0] = {true, true, true, 0.0f};
	d.rules[1] = {true, false, guitarVocal, -6.0f};
	d.levels = {-20.0, guitarLevel};
	d.run(35.0);
	return d;
}

constexpr double kBlockS = kBlockMs / 1000.0;

/* One move seen from outside: how long its fade took (whole blocks), and the sharpest corner in its path. */
struct Move {
	double seconds = 0.0, maxD2 = 0.0, end = 0.0, rise = 0.0;
	bool done = false;
};

/* Runs blocks after a change until the track's fade is over (or maxS), reading track t. */
Move watch(Desk &d, size_t t, double maxS)
{
	Move m;
	std::vector<double> g;
	g.push_back(d.states[t].gainDb);
	const double g0 = g[0];
	int started = -1, ended = -1;
	for (int b = 0; b < static_cast<int>(maxS * 1000.0 / kBlockMs); ++b) {
		d.block();
		g.push_back(d.states[t].gainDb);
		if (started < 0 && d.states[t].fading)
			started = b;
		if (started >= 0 && ended < 0 && !d.states[t].fading) {
			ended = b;
			/* a little tail so the last corner is measured too */
			for (int k = 0; k < 3; ++k) {
				d.block();
				g.push_back(d.states[t].gainDb);
			}
			break;
		}
	}
	if (started >= 0 && ended >= 0) {
		m.done = true;
		m.seconds = (ended - started + 1) * kBlockS;
	}
	for (size_t k = 1; k + 1 < g.size(); ++k)
		m.maxD2 = std::max(m.maxD2, std::abs(g[k + 1] - 2.0 * g[k] + g[k - 1]));
	m.end = g.back();
	m.rise = *std::max_element(g.begin(), g.end()) - g0;
	return m;
}

} // namespace

int test_copilot()
{
	int fails = 0;

	/* Balance: settles on its place, within 0.3 dB, and then stays still. */
	{
		Desk d = settled();
		const double rendered = d.states[1].slowDb + d.states[1].gainDb - d.states[0].slowDb;
		fails += check(std::abs(rendered - (-6.0)) < 0.3, "copilot balance: guitar settles at its place (LU vs lead)", rendered);
		double g0 = d.states[1].gainDb, moved = 0;
		for (int i = 0; i < 1000; ++i) {
			d.block();
			moved = std::max(moved, std::abs(d.states[1].gainDb - g0));
		}
		fails += check(moved < 0.05, "copilot balance: no hunting over 21 s of steady playing (max move dB)", moved);
		fails += check(d.states[0].gainDb == 0.0, "copilot: the lead never gets a gain", d.states[0].gainDb);
	}

	/* Surge (D2c): the guitar jumps 12 dB: the test must hold 150 ms, then the catch begins (under 300 ms in all). */
	{
		Desk d = settled();
		const double g0 = d.states[1].gainDb;
		d.levels[1] += 12.0;
		int firstMove = -1, within = -1;
		for (int b = 0; b < 30; ++b) {
			d.block();
			if (firstMove < 0 && d.states[1].gainDb < g0 - 0.1)
				firstMove = b;
			const double over = d.levels[1] + d.states[1].gainDb - (d.states[0].slowDb + 0.691) - (-6.0);
			if (within < 0 && over <= CopilotCore::kSurgeDb + 1.0)
				within = b;
		}
		const double firstMs = (firstMove + 1) * kBlockMs, withinMs = (within + 1) * kBlockMs;
		fails += check(firstMove >= 0 && firstMs >= 150.0 - kBlockMs && firstMs < 300.0, "copilot surge: reacts after the 150 ms test, before 300 ms (first gain change, ms)", firstMs);
		fails += check(within >= 0 && withinMs < 450.0, "copilot surge: back within its place + 7 dB (ms, 150 ms test + the fast catch)", withinMs);
	}

	/* Stops playing: held, never pushed up (5 s of silence). */
	{
		Desk d = settled();
		const double g0 = d.states[1].gainDb;
		d.levels[1] = -200.0;
		double most = -100;
		for (int b = 0; b < static_cast<int>(5000 / kBlockMs); ++b) {
			d.block();
			most = std::max(most, d.states[1].gainDb - g0);
		}
		fails += check(most <= 0.0, "copilot: a track that stops is held, never pushed up (dB)", most);
		/* ...and when it plays again it is recognised within 50 ms. */
		d.levels[1] = -20.0;
		int on = -1;
		for (int b = 0; b < 10 && on < 0; ++b) {
			d.block();
			if (d.states[1].playing)
				on = b;
		}
		fails += check(on >= 0 && (on + 1) * kBlockMs < 50.0, "copilot: playing again recognised (ms)", (on + 1) * kBlockMs);
	}

	/* A voice alone for the rule's 2 s: up to the lead's level, with the human fade (8 dB: 3 s). */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -8.0f}; /* a BGV mic, a speaker on it later */
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -28.0, -26.0};
		d.run(20.0);
		d.levels[0] = -200.0; /* the lead stops; the speaker talks alone (band stops too) */
		d.levels[2] = -200.0;
		d.levels[1] = -28.0;
		double reached = -1;
		for (int b = 0; b < static_cast<int>(8000 / kBlockMs); ++b) {
			d.block();
			const double rel = d.states[1].slowDb + d.states[1].gainDb - d.states[0].slowDb;
			if (reached < 0 && rel > -0.5)
				reached = (b + 1) * kBlockMs;
		}
		fails += check(reached > 4000 && reached < 6000, "copilot: a voice alone reaches the lead's level after the 2 s rule and the 8 dB fade (ms)", reached);
	}

	/* Nobody leads yet: nothing moves. */
	{
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.levels = {-200.0, -12.0};
		d.run(10.0);
		fails += check(d.states[1].gainDb == 0.0, "copilot: with no lead heard, nothing moves (dB)", d.states[1].gainDb);
	}

	/* Off folds the gain into the fader; on again must not add it twice. */
	{
		Desk d = settled();
		auto rendered = [&d]() {
			return d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb - (d.states[0].slowDb + d.rules[0].faderDb);
		};
		const double before = rendered();
		for (int k = 0; k < 3; ++k) { /* three restarts, like three style changes */
			d.rules[1].faderDb += static_cast<float>(d.states[1].gainDb);
			d.states[1].gainDb = 0.0;
			for (auto &st : d.states)
				st.baseSet = false;
			d.run(10.0);
		}
		fails += check(std::abs(rendered() - before) < 0.5, "copilot: three off/on restarts change nothing (dB)", rendered() - before);
	}

	/* The operator pulls a fader 4 dB down: it stays 4 dB down (the engine doesn't fight). */
	{
		Desk d = settled();
		const double before = d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb;
		d.rules[1].faderDb -= 4.0f;
		d.run(20.0);
		const double after = d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb;
		fails += check(std::abs((after - before) + 4.0) < 0.3, "copilot: your fader move stays (dB moved, want -4)", after - before);
	}

	/* The lead's fader goes up 3 dB: the guitar follows. */
	{
		Desk d = settled();
		const double before = d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb;
		d.rules[0].faderDb += 3.0f;
		d.run(20.0);
		const double after = d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb;
		fails += check(std::abs((after - before) - 3.0) < 0.4, "copilot: the guitar follows the lead's fader (dB, want +3)", after - before);
	}


	/* The human fade table (owner, rule O8). */
	{
		fails += check(std::abs(humanFadeSeconds(0.5f) - 1.0f) < 1e-6, "fade table: 0.5 dB takes 1 s", humanFadeSeconds(0.5f));
		fails += check(std::abs(humanFadeSeconds(2.0f) - 1.0f) < 1e-6, "fade table: 2 dB takes 1 s", humanFadeSeconds(2.0f));
		fails += check(std::abs(humanFadeSeconds(3.0f) - 1.5f) < 1e-6, "fade table: 3 dB takes 1.5 s", humanFadeSeconds(3.0f));
		fails += check(std::abs(humanFadeSeconds(4.0f) - 2.0f) < 1e-6, "fade table: 4 dB takes 2 s", humanFadeSeconds(4.0f));
		fails += check(std::abs(humanFadeSeconds(5.0f) - 2.25f) < 1e-6, "fade table: 5 dB takes 2.25 s", humanFadeSeconds(5.0f));
		fails += check(std::abs(humanFadeSeconds(8.0f) - 3.0f) < 1e-6, "fade table: 8 dB takes 3 s", humanFadeSeconds(8.0f));
		fails += check(std::abs(humanFadeSeconds(10.0f) - 3.5f) < 1e-6, "fade table: 10 dB takes 3.5 s", humanFadeSeconds(10.0f));
		fails += check(std::abs(humanFadeSeconds(-8.0f) - 3.0f) < 1e-6, "fade table: a move down takes the same time", humanFadeSeconds(-8.0f));
	}

	/* Engineer: a new place moves with the human fade (>= 1 s, <= the table's, no corner), for several sizes. */
	{
		struct Case {
			double place, delta;
			bool vocal;
		};
		const Case cases[] = {{-4.4, 1.6, false}, {-3.0, 3.0, false}, {-2.0, 4.0, false}, {-1.0, 5.0, true}, {2.0, 8.0, true}};
		for (const Case &c : cases) {
			Desk d = steady(-26.0, c.vocal);
			d.rules[0].vocal = true; /* two vocals playing: nobody is "alone" */
			d.rules[1].placeLu = static_cast<float>(c.place);
			const Move m = watch(d, 1, 6.0);
			const double table = humanFadeSeconds(static_cast<float>(c.delta));
			fails += check(m.done && m.seconds >= 1.0 - 1e-9, "engineer fade: takes at least 1 s (s)", m.seconds);
			fails += check(m.done && m.seconds <= table + kBlockS + 1e-9, "engineer fade: no longer than the table (s)", m.seconds);
			fails += check(m.maxD2 < 0.02, "engineer fade: no corner (max second difference dB)", m.maxD2);
			fails += check(std::abs(m.end - c.delta) < 0.35, "engineer fade: arrives at the place (dB)", m.end);
		}
	}

	/* Engineer: a new target in the middle of a fade bends it: still no corner, still arrives. */
	{
		Desk d = steady();
		d.rules[1].placeLu = -2.0f; /* +4 dB */
		d.run(0.7);
		const double mid = d.states[1].gainDb;
		fails += check(mid > 0.3 && d.states[1].fading, "bend: the first fade is under way (dB)", mid);
		d.rules[1].placeLu = -8.0f; /* now -2 dB: the other way */
		const Move m = watch(d, 1, 8.0);
		fails += check(m.done && m.maxD2 < 0.03, "bend: a new target mid-fade has no corner (max second difference dB)", m.maxD2);
		fails += check(std::abs(m.end - (-2.0)) < 0.35, "bend: it arrives at the new place (dB)", m.end);
		fails += check(m.done && m.seconds >= 1.0, "bend: the new fade takes at least 1 s (s)", m.seconds);
	}

	/* Two tracks given orders in one call start in the same block. */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -26.0, -26.0};
		d.run(32.0); /* past the start-up hold (30 s of playing) */
		d.rules[1].placeLu = -3.0f; /* +3 */
		d.rules[2].placeLu = -9.0f; /* -3 */
		int first[3] = {-1, -1, -1};
		for (int b = 0; b < 10; ++b) {
			d.block();
			for (int t = 1; t < 3; ++t)
				if (first[t] < 0 && std::abs(d.states[t].gainDb) > 1e-6)
					first[t] = b;
		}
		fails += check(first[1] >= 0 && first[1] == first[2], "parallel: two orders in one call start in the same block", first[1] - first[2]);
		fails += check(d.states[1].fading && d.states[2].fading, "parallel: both fade at the same time", 0);
	}

	/* fade_s: clamped to 1 s .. the table's time. */
	{
		struct Case {
			float asked;
			double lo, hi;
		};
		const Case cases[] = {{1.0f, 1.0, 1.0 + kBlockS}, {0.2f, 1.0, 1.0 + kBlockS}, {9.0f, 2.0, 2.0 + kBlockS}, {1.3f, 1.3, 1.3 + kBlockS}};
		for (const Case &c : cases) {
			Desk d = steady();
			d.rules[1].placeLu = -3.0f; /* +3 dB: the table says 1.5 s, the cap is 2 s */
			d.rules[1].fadeS = c.asked;
			d.rules[1].fadeGen++;
			const Move m = watch(d, 1, 4.0);
			fails += check(m.done && m.seconds >= c.lo - 1e-9 && m.seconds <= c.hi + 1e-9, "fade_s: clamped to 1 s .. the cap (s)", m.seconds);
		}
	}

	/* The range: +-4 dB (not vocal) and +-10 dB (vocal) around the gain at the start. */
	{
		auto settleAt = [](double level, double place, bool vocal, double &lo, double &hi, bool &hit) {
			Desk d(3);
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, vocal, static_cast<float>(place)};
			d.rules[2] = {true, false, true, -6.0f};
			d.levels = {-20.0, level, -26.0};
			lo = hi = 0.0;
			for (int b = 0; b < static_cast<int>(60000 / kBlockMs); ++b) {
				d.block();
				lo = std::min(lo, d.states[1].gainDb);
				hi = std::max(hi, d.states[1].gainDb);
			}
			hit = d.states[1].rangeHit;
			return d.states[1].gainDb;
		};
		double lo, hi;
		bool hit;
		double end = settleAt(-36.0, -6.0, false, lo, hi, hit); /* needs +10 */
		fails += check(hi <= 4.0 + 1e-6 && std::abs(end - 4.0) < 0.05, "range: a non-vocal stops at +4 dB (dB)", end);
		fails += check(hit, "range: range_hit is raised when the place can't be reached", hit);
		end = settleAt(-18.0, -6.0, false, lo, hi, hit); /* needs -8: the surge guard pulls it first */
		fails += check(end >= -4.0 - 1e-6 && end < -2.0 && hit, "range: a non-vocal is held to -4 dB at most, with range_hit (dB)", end);
		end = settleAt(-31.5, 0.0, true, lo, hi, hit); /* a quiet singer, needs +11.5 */
		fails += check(hi <= 10.0 + 1e-6 && std::abs(end - 10.0) < 0.05, "range: a vocal stops at +10 dB (dB)", end);
		end = settleAt(-12.0, -6.0, true, lo, hi, hit); /* needs -14 */
		fails += check(end >= -10.0 - 1e-6 && end < -7.0 && hit, "range: a vocal is held to -10 dB at most, with range_hit (dB)", end);
		/* A place that is reachable does not raise range_hit. */
		end = settleAt(-26.0, -6.0, false, lo, hi, hit);
		fails += check(!hit && std::abs(end) < 0.1, "range: a reachable place raises no range_hit", end);
	}

	/* The centre of the range is the gain when the profile was entered. */
	{
		Desk d = steady(-30.0); /* needs +4: right at the edge of 0 +- 4 */
		d.run(60.0);
		const double first = d.states[1].gainDb;
		fails += check(first > 3.5, "range centre: first settled near +4 (dB)", first);
		d.core.profile = CopilotProfile::Assist; /* a new profile entry ... */
		d.block();
		d.core.profile = CopilotProfile::Engineer; /* ... and back: the centre is the gain now */
		d.rules[1].placeLu = 0.0f;                 /* needs +10 */
		d.run(60.0);
		fails += check(d.states[1].gainDb < first + 4.0 + 1e-6, "range centre: bounded around the entry gain (dB)", d.states[1].gainDb);
	}

	/* Dead band: 1.5 dB in a song, 1.0 dB between songs. */
	{
		Desk song = steady();
		song.rules[1].placeLu = -4.8f; /* 1.2 dB off */
		song.run(10.0);
		Desk between = steady();
		between.core.phase = CopilotPhase::Between;
		between.rules[1].placeLu = -4.8f;
		between.run(10.0);
		fails += check(std::abs(song.states[1].gainDb) < 1e-6, "dead band: 1.2 dB off does not move in a song (dB)", song.states[1].gainDb);
		fails += check(between.states[1].gainDb > 1.0, "dead band: 1.2 dB off moves between songs (dB)", between.states[1].gainDb);
	}

	/* The slow average: 30 s in a song, 10 s between songs. */
	{
		Desk a = steady(), b = steady();
		b.core.phase = CopilotPhase::Between;
		a.levels[1] = b.levels[1] = -22.0; /* 4 dB louder */
		a.run(15.0);
		b.run(15.0);
		fails += check(a.states[1].slowDb < b.states[1].slowDb - 0.5, "slow average: a song's is slower than between songs (dB apart)", b.states[1].slowDb - a.states[1].slowDb);
	}

	/* Assist: no place riding. */
	{
		Desk d = steady();
		d.core.profile = CopilotProfile::Assist;
		d.levels[1] = -21.0; /* 5 dB over its place (under the surge guard): the engineer would pull it down */
		d.run(40.0);
		fails += check(std::abs(d.states[1].gainDb) < 1e-9 && !d.states[1].fading, "assist: no place riding (dB)", d.states[1].gainDb);
	}

	/* Assist: after a surge the gain comes back to 0 dB with the human fade. */
	{
		Desk d = steady();
		d.core.profile = CopilotProfile::Assist;
		d.run(1.0);
		d.levels[1] += 12.0; /* a shout */
		d.run(0.6);
		fails += check(d.states[1].surge && d.states[1].gainDb < -3.0, "assist surge: caught and held (dB)", d.states[1].gainDb);
		d.run(1.0);
		d.levels[1] -= 12.0; /* it is over: held 2 s, then the fade back */
		int guard = 0;
		while (!d.states[1].fading && guard++ < 400)
			d.block();
		const double from = d.states[1].gainDb;
		fails += check(!d.states[1].surge && from < -3.0, "assist surge: let go once it is over (dB)", from);
		std::vector<double> g{from};
		int n = 0;
		while (d.states[1].fading && n++ < 400) {
			d.block();
			g.push_back(d.states[1].gainDb);
		}
		double maxD2 = 0.0;
		for (size_t k = 1; k + 1 < g.size(); ++k)
			maxD2 = std::max(maxD2, std::abs(g[k + 1] - 2.0 * g[k] + g[k - 1]));
		const double table = humanFadeSeconds(static_cast<float>(-from));
		fails += check(n * kBlockS >= 1.0 - kBlockS && (n + 1) * kBlockS <= table + 2 * kBlockS, "assist surge: gives back with the human fade (s)", n * kBlockS);
		fails += check(maxD2 < 0.02, "assist surge: the give-back has no corner (dB)", maxD2);
		fails += check(std::abs(d.states[1].gainDb) < 1e-9, "assist surge: back at 0 dB (dB)", d.states[1].gainDb);
	}

	/* The surge catch itself is fast (the one exception to the human fade). */
	{
		Desk d = steady();
		d.levels[1] += 12.0;
		int began = -1, caught = -1;
		for (int b = 0; b < 40 && caught < 0; ++b) {
			d.block();
			if (began < 0 && d.states[1].surge)
				began = b;
			if (began >= 0 && !d.states[1].fading)
				caught = b;
		}
		const double took = (caught - began + 1) * kBlockS;
		fails += check(began >= 0 && began <= 12 && caught >= 0 && took <= 0.35, "surge catch: done in 0.35 s at most (0.2 s fade, a little longer while the 400 ms window still rises) (s)", took);
		fails += check(d.states[1].surge, "surge catch: the surge flag is up", 0);
	}

	/* Assist: a voice alone is brought up with the human fade, then goes back to 0 dB with it. */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -8.0f};
		d.rules[2] = {true, false, false, -6.0f};
		d.core.profile = CopilotProfile::Assist;
		d.levels = {-20.0, -28.0, -26.0};
		d.run(20.0);
		d.levels[0] = d.levels[2] = -200.0; /* the speaker is alone */
		double prev = d.states[1].gainDb, fastest = 0.0;
		for (int b = 0; b < static_cast<int>(10000 / kBlockMs); ++b) {
			d.block();
			fastest = std::max(fastest, std::abs(d.states[1].gainDb - prev) / kBlockS);
			prev = d.states[1].gainDb;
		}
		fails += check(d.states[1].alone && d.states[1].gainDb > 7.5, "assist alone: brought up to the lead's level (dB)", d.states[1].gainDb);
		fails += check(fastest < 4.0, "assist alone: no faster than a human fade (max dB/s)", fastest);
		/* The band comes back: the voice is no longer alone, and the gain returns to 0 with the human fade. */
		d.levels[0] = -20.0;
		d.levels[2] = -26.0;
		int guard = 0;
		while (d.states[1].alone && guard++ < 1000)
			d.block();
		std::vector<double> g{d.states[1].gainDb};
		int n = 0;
		do {
			d.block();
			g.push_back(d.states[1].gainDb);
		} while (d.states[1].fading && ++n < 600);
		double maxD2 = 0.0;
		for (size_t k = 1; k + 1 < g.size(); ++k)
			maxD2 = std::max(maxD2, std::abs(g[k + 1] - 2.0 * g[k] + g[k - 1]));
		fails += check(std::abs(d.states[1].gainDb) < 1e-9, "assist alone: back at 0 dB after it (dB)", d.states[1].gainDb);
		fails += check((n + 1) * kBlockS >= 1.0 && (n + 1) * kBlockS <= 3.5 + 2 * kBlockS, "assist alone: goes back with the human fade (s)", (n + 1) * kBlockS);
		fails += check(maxD2 < 0.03, "assist alone: the way back has no corner (dB)", maxD2);
	}

	/* Engineer: a voice alone fades up with the human fade too (inside its range). */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -8.0f};
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -28.0, -26.0};
		d.run(20.0);
		d.levels[0] = d.levels[2] = -200.0;
		double prev = d.states[1].gainDb, fastest = 0.0;
		for (int b = 0; b < static_cast<int>(10000 / kBlockMs); ++b) {
			d.block();
			fastest = std::max(fastest, std::abs(d.states[1].gainDb - prev) / kBlockS);
			prev = d.states[1].gainDb;
		}
		fails += check(d.states[1].gainDb > 7.5 && d.states[1].gainDb <= 10.0 + 1e-9, "engineer alone: up to the lead's level inside the range (dB)", d.states[1].gainDb);
		fails += check(fastest < 4.0, "engineer alone: no faster than a human fade (max dB/s)", fastest);
	}

	/* A track that is not playing is never raised (engineer), also when its fade was rising as it stopped. */
	{
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, 0.0f}; /* placed at the lead: it wants +6 */
		d.levels = {-20.0, -200.0};
		d.run(10.0);
		fails += check(d.states[1].gainDb == 0.0, "never raised: a silent track stays at 0 dB", d.states[1].gainDb);
		Desk e = steady();
		e.rules[1].placeLu = -2.0f; /* +4 dB */
		e.run(0.8);
		const double at = e.states[1].gainDb;
		e.levels[1] = -200.0; /* it stops mid-fade */
		double most = at;
		for (int b = 0; b < static_cast<int>(8000 / kBlockMs); ++b) {
			e.block();
			most = std::max(most, e.states[1].gainDb);
		}
		fails += check(most - at < 0.8, "never raised: a track that stops mid-fade rises by under 0.8 dB more", most - at);
	}

	/* Old callers: a core left at its defaults is the engineer in a song. */
	{
		Desk a = steady();
		Desk b = steady();
		b.core.profile = CopilotProfile::Engineer;
		b.core.phase = CopilotPhase::Song;
		a.rules[1].placeLu = -3.0f;
		b.rules[1].placeLu = -3.0f;
		a.run(5.0);
		b.run(5.0);
		fails += check(a.states[1].gainDb == b.states[1].gainDb && a.states[1].gainDb > 2.5, "old SetCopilot: no profile behaves as the engineer in a song (dB)", a.states[1].gainDb);
	}

	/* Report fields: the target, the fade left, and that nothing is "fading" at rest. */
	{
		Desk d = steady();
		fails += check(!d.states[1].fading && d.states[1].fadeLeftS == 0.0, "report: at rest nothing fades", d.states[1].fadeLeftS);
		d.rules[1].placeLu = -3.0f;
		d.run(0.5);
		fails += check(d.states[1].fading && std::abs(d.states[1].targetDb - 3.0) < 0.35 && d.states[1].fadeLeftS > 0.5,
			       "report: fading, with its target and time left", d.states[1].fadeLeftS);
	}

	/* Profile switch: engineer to assist hands every gain back to 0 dB with the human fade. */
	{
		Desk d = steady();
		d.rules[1].placeLu = -2.0f; /* +4 */
		d.run(10.0);
		fails += check(d.states[1].gainDb > 3.5, "profile switch: the engineer holds +4 dB first (dB)", d.states[1].gainDb);
		d.core.profile = CopilotProfile::Assist;
		const Move m = watch(d, 1, 6.0);
		fails += check(m.done && m.seconds >= 1.0 && m.seconds <= 2.0 + kBlockS && m.maxD2 < 0.02, "profile switch: the give-back is a human fade (s)", m.seconds);
		fails += check(std::abs(d.states[1].gainDb) < 1e-9, "profile switch: back at 0 dB (dB)", d.states[1].gainDb);
	}

	/* ---- Second review round (E1-E10) ---- */

	/* E1 (W1, B2, K3): the lead's fader. Down 10 dB or more, or at the bottom: lead off, every gain holds, nothing fast. */
	{
		for (double fader : {-10.5, -12.0, -20.0, -30.0, -60.5, -100.0}) {
			Desk d(3);
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, true, -8.0f};
			d.rules[2] = {true, false, false, -6.0f};
			d.levels = {-20.0, -28.0, -26.0};
			d.run(30.0);
			const double g1 = d.states[1].gainDb, g2 = d.states[2].gainDb;
			d.rules[0].faderDb = static_cast<float>(fader);
			double moved = 0.0, speed = 0.0, prev1 = g1;
			bool surge = false;
			for (int b = 0; b < static_cast<int>(20000 / kBlockMs); ++b) {
				d.block();
				moved = std::max({moved, std::abs(d.states[1].gainDb - g1), std::abs(d.states[2].gainDb - g2)});
				speed = std::max(speed, std::abs(d.states[1].gainDb - prev1) / kBlockS);
				prev1 = d.states[1].gainDb;
				surge = surge || d.states[1].surge || d.states[2].surge;
			}
			fails += check(moved < 0.2 && !surge, "lead off: nothing follows, every gain holds (max move dB)", moved);
			/* ...and the lead coming back is a human fade, never the catch. */
			d.rules[0].faderDb = 0.0f;
			double fastest = 0.0, last2 = d.states[2].gainDb;
			for (int b = 0; b < static_cast<int>(12000 / kBlockMs); ++b) {
				d.block();
				fastest = std::max(fastest, std::abs(d.states[2].gainDb - last2) / kBlockS);
				last2 = d.states[2].gainDb;
				surge = surge || d.states[2].surge;
			}
			fails += check(fastest < 4.5 && !surge, "lead off: the lead's return is a human fade (max dB/s)", fastest);
		}
		/* A lead fader down 3 dB (not off): the others follow, with human fades, inside their range, never the catch. */
		Desk d = steady();
		const double before = d.states[1].gainDb;
		d.rules[0].faderDb = -3.0f;
		double speed = 0.0, prev = before, lo = before;
		bool surge = false, catching = false;
		for (int b = 0; b < static_cast<int>(25000 / kBlockMs); ++b) {
			d.block();
			speed = std::max(speed, std::abs(d.states[1].gainDb - prev) / kBlockS);
			prev = d.states[1].gainDb;
			lo = std::min(lo, d.states[1].gainDb);
			surge = surge || d.states[1].surge;
			catching = catching || d.states[1].catching;
		}
		fails += check(!surge && !catching && speed < 3.0, "lead down 3 dB: the guitar follows with a human fade (max dB/s)", speed);
		fails += check(lo >= -4.0 - 1e-6 && std::abs(d.states[1].gainDb - (before - 3.0)) < 0.35, "lead down 3 dB: inside the range, and it did follow (dB)", d.states[1].gainDb);
	}

	/* E2 (W3, D2): a lowered place is a human fade, never the surge catch. */
	{
		for (double newPlace : {-8.0, -9.0}) {
			Desk d = steady(-26.0, true);
			d.rules[0].vocal = true;
			d.rules[1].placeLu = -3.0f; /* +3 dB first (the floor is measured from this: 6 under it is -9) */
			d.run(0.6);
			d.rules[1].placeLu = static_cast<float>(newPlace); /* then down, mid-fade */
			double speed = 0.0, prev = d.states[1].gainDb;
			bool surge = false;
			for (int b = 0; b < static_cast<int>(8000 / kBlockMs); ++b) {
				d.block();
				speed = std::max(speed, std::abs(d.states[1].gainDb - prev) / kBlockS);
				prev = d.states[1].gainDb;
				surge = surge || d.states[1].surge || d.states[1].catching;
			}
			fails += check(!surge && speed < 4.5, "lowered place: a human fade, not the catch (max dB/s)", speed);
			fails += check(std::abs(d.states[1].gainDb - (newPlace + 6.0)) < 0.4, "lowered place: arrives (dB)", d.states[1].gainDb);
		}
		Desk d = steady(); /* a plain settled 0 gain, place lowered 8 dB: takes the table's time, no fast first step */
		d.rules[1].placeLu = -14.0f;
		d.rules[1].vocal = true;
		d.rules[0].vocal = true;
		double prev = 0.0, speed = 0.0;
		bool surge = false;
		for (int b = 0; b < static_cast<int>(6000 / kBlockMs); ++b) {
			d.block();
			speed = std::max(speed, std::abs(d.states[1].gainDb - prev) / kBlockS);
			prev = d.states[1].gainDb;
			surge = surge || d.states[1].surge;
		}
		fails += check(!surge && speed < 4.5, "lowered place (8 dB from rest): no surge, no fast first step (max dB/s)", speed);
	}

	/* E2 (W4): after a shout the track lets go 2 s after it is over, and its slow level never carried the shout. */
	{
		Desk d = settled();
		const double g0 = d.states[1].gainDb, slow0 = d.states[1].slowDb;
		d.levels[1] += 14.0;
		d.run(3.0);
		fails += check(d.states[1].surge && d.states[1].gainDb < g0 - 4.0, "shout: caught", d.states[1].gainDb);
		d.levels[1] -= 14.0;
		d.run(2.0 + 3.5 + 1.0); /* held 2 s, then at most the 10 dB fade */
		fails += check(!d.states[1].surge && std::abs(d.states[1].gainDb - g0) < 1.0, "shout: back where it was within 6.5 s after (dB off)", d.states[1].gainDb - g0);
		fails += check(std::abs(d.states[1].slowDb - slow0) < 0.3, "shout: the slow average never carried the shout (dB)", d.states[1].slowDb - slow0);
	}

	/* E2 (D2): the surge is against the track's own last 10 s whatever the place is: a track far over its place
	   is not a surge; a jump over its own level is, in the engineer and the assistant alike. */
	{
		Desk d = steady(-14.0); /* 12 dB over its place from the start: the engineer rides it down, no catch */
		bool surge = false;
		for (int b = 0; b < static_cast<int>(20000 / kBlockMs); ++b) {
			d.block();
			surge = surge || d.states[1].surge;
		}
		fails += check(!surge, "surge: far over its place but steady is not a surge", 0);
		Desk e = steady();
		e.core.profile = CopilotProfile::Assist;
		e.run(1.0);
		e.levels[1] += 10.0;
		e.run(0.5);
		fails += check(e.states[1].surge, "surge: a jump over its own 10 s in the assistant", e.states[1].gainDb);
		Desk f = steady();
		f.run(1.0);
		f.levels[1] += 10.0;
		f.run(0.5);
		fails += check(f.states[1].surge && f.states[1].gainDb < -3.0, "surge: a jump over its own 10 s in the engineer", f.states[1].gainDb);
	}

	/* E3 (B6): the floor in the engine. A script sending a place far under its benchmark is held 6 dB under it;
	   the operator's own fader offset is not part of it. */
	{
		Desk d = steady(-26.0, true); /* a vocal: range +-10, so the floor, not the range, is what holds */
		d.rules[0].vocal = true;
		d.run(5.0);
		d.rules[1].placeLu = -30.0f; /* wants -24 dB: the floor says -12 against the place it came in with, -6 dB of gain */
		d.run(8.0);
		fails += check(std::abs(d.states[1].gainDb - (-6.0)) < 0.6, "floor: never aimed more than 6 dB under its place (gain dB, want -6)", d.states[1].gainDb);
		fails += check(d.states[1].rangeHit, "floor: the track says the place can't be reached", 0);
		d.run(150.0); /* a real style change would let go slowly */
		fails += check(d.states[1].gainDb < -8.0, "floor: lets go slowly for a lasting change (gain dB)", d.states[1].gainDb);
		Desk e = steady(-26.0, true);
		e.rules[0].vocal = true;
		e.run(5.0);
		const double before = e.states[1].slowDb + e.rules[1].faderDb + e.states[1].gainDb;
		e.rules[1].faderDb -= 12.0f; /* the operator pulls it 12 dB down: far under its place, and that is theirs */
		e.run(30.0);
		const double after = e.states[1].slowDb + e.rules[1].faderDb + e.states[1].gainDb;
		fails += check(std::abs((after - before) + 12.0) < 0.4 && std::abs(e.states[1].gainDb) < 0.2, "floor: the operator's own offset is exempt (dB moved, want -12)", after - before);
		Desk f = steady(-26.0, true);
		f.rules[0].vocal = true;
		f.rules[1].placeLu = -2.0f;
		f.run(20.0);
		f.rules[1].placeLu = -9.0f; /* 7 under the highest place: only 6 of it is allowed at once */
		f.run(20.0);
		fails += check(std::abs(f.states[1].gainDb - (-2.0)) < 0.6, "floor: measured from the highest place it had (gain dB, want -2)", f.states[1].gainDb);
	}

	/* E4 (D4, W6, B8): fade_s is one-shot, inside 1 s .. the cap, and a place carrying it moves even inside the dead band. */
	{
		fails += check(std::abs(fadeCapSeconds(3.0f) - 2.0f) < 1e-6 && std::abs(fadeCapSeconds(4.0f) - 2.0f) < 1e-6, "fade cap: 2 s up to 4 dB", fadeCapSeconds(3.0f));
		fails += check(std::abs(fadeCapSeconds(8.0f) - 3.0f) < 1e-6 && std::abs(fadeCapSeconds(10.0f) - 3.5f) < 1e-6, "fade cap: 3 s up to 8 dB, then 0.25 s per dB", fadeCapSeconds(10.0f));
		/* A pair: one request, one time, two members of different sizes: both get exactly that time. */
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -26.0, -26.0};
		d.run(32.0); /* past the start-up hold (30 s of playing) */
		d.rules[1].placeLu = -3.0f; /* +3 */
		d.rules[2].placeLu = -6.5f; /* -0.5: inside the dead band */
		d.rules[1].fadeS = d.rules[2].fadeS = 1.7f;
		d.rules[1].fadeGen++;
		d.rules[2].fadeGen++;
		const Move m1 = watch(d, 1, 4.0);
		fails += check(m1.done && std::abs(m1.seconds - 1.7) < kBlockS * 1.5, "pair: the shared time is used (s)", m1.seconds);
		fails += check(std::abs(d.states[2].gainDb - (-0.5)) < 0.1, "pair: a small ease inside the dead band is carried out (dB)", d.states[2].gainDb);
		/* The ask was used once: the next place change, with the same fadeS still in the rule, takes the table's time. */
		d.rules[1].placeLu = -5.0f; /* -2 dB from +3 */
		const Move m2 = watch(d, 1, 4.0);
		fails += check(m2.done && m2.seconds < 1.0 + kBlockS * 1.5, "fade_s is one-shot: the next move takes the table's time (s)", m2.seconds);
		/* A small move without an ask stays inside the dead band. */
		Desk e = steady();
		e.rules[1].placeLu = -5.5f; /* 0.5 dB */
		e.run(8.0);
		fails += check(std::abs(e.states[1].gainDb) < 1e-9, "no ask: 0.5 dB stays in the dead band (dB)", e.states[1].gainDb);
	}

	/* E5 (D3): rebase takes the fader now as the new base; the riding eases the track back to its place. */
	{
		Desk d = steady(-26.0, false); /* at its place: gain 0 */
		d.run(5.0);
		const double lead = d.states[0].slowDb + d.rules[0].faderDb;
		auto heard = [&]() { return d.states[1].slowDb + d.rules[1].faderDb + d.states[1].gainDb - lead; };
		const double atPlace = heard();
		d.rules[1].faderDb = 3.0f; /* the operator lifts it 3 dB */
		d.run(20.0);
		fails += check(std::abs(heard() - (atPlace + 3.0)) < 0.3, "operator +3 dB stays +3 dB heard (dB)", heard() - atPlace);
		d.rules[1].rebaseGen++; /* the between-songs rebase */
		const Move m = watch(d, 1, 8.0);
		fails += check(m.done && m.seconds >= 1.0 - 1e-9 && m.maxD2 < 0.03, "rebase: the way back is a human fade, no corner (s)", m.seconds);
		d.run(5.0);
		fails += check(std::abs(heard() - atPlace) < 0.3, "rebase: eased back to the benchmark place (dB off)", heard() - atPlace);
		fails += check(std::abs(d.states[1].gainDb - (-3.0)) < 0.3, "rebase: by the gain, the fader stays where the operator left it (gain dB)", d.states[1].gainDb);
		/* A second rebase with nothing to do changes nothing. */
		const double g = d.states[1].gainDb;
		d.rules[1].rebaseGen++;
		d.run(5.0);
		fails += check(std::abs(d.states[1].gainDb - g) < 0.05, "rebase: twice does nothing more (dB)", d.states[1].gainDb - g);
		/* A rebase that was already in the rules when the Copilot starts is not this start's. */
		Desk e = steady(-26.0, false);
		e.rules[1].rebaseGen = 5;
		for (auto &st : e.states)
			st.baseSet = false;
		e.run(1.0);
		fails += check(e.states[1].rebaseSeen == 5, "rebase: an old order is already seen at a start (gen)", e.states[1].rebaseSeen);
		e.rules[1].faderDb = 2.0f; /* the operator's offset after the start stays */
		e.run(10.0);
		fails += check(std::abs(e.states[1].gainDb) < 0.05, "rebase: an old order is not applied at a start (dB)", e.states[1].gainDb);
	}

	/* E6 (D7): frozen holds the place riding only. */
	{
		Desk d = steady();
		d.core.frozen = true;
		d.rules[1].placeLu = -2.0f; /* +4: a place change during a listen */
		d.run(10.0);
		fails += check(std::abs(d.states[1].gainDb) < 1e-9, "frozen: the place riding holds (dB)", d.states[1].gainDb);
		d.core.frozen = false;
		d.run(6.0);
		fails += check(std::abs(d.states[1].gainDb - 4.0) < 0.3, "frozen: riding resumes after (dB)", d.states[1].gainDb);
		/* A fade in flight keeps running. */
		Desk e = steady();
		e.rules[1].placeLu = -2.0f;
		e.run(0.5);
		const double mid = e.states[1].gainDb;
		e.core.frozen = true;
		e.run(4.0);
		fails += check(mid > 0.1 && e.states[1].gainDb > 3.7, "frozen: a fade in flight keeps running (dB)", e.states[1].gainDb);
		/* The surge guard keeps running, and the way back too. */
		Desk f = steady();
		f.run(1.0);
		f.core.frozen = true;
		f.levels[1] += 12.0;
		f.run(0.6);
		fails += check(f.states[1].surge && f.states[1].gainDb < -3.0, "frozen: the surge guard still catches a shout (dB)", f.states[1].gainDb);
		f.levels[1] -= 12.0;
		f.run(2.0 + 3.5 + 1.0);
		fails += check(!f.states[1].surge && std::abs(f.states[1].gainDb) < 0.3, "frozen: the way back from a surge still runs (dB)", f.states[1].gainDb);
		/* A voice alone still goes up. */
		Desk g(3);
		g.rules[0] = {true, true, true, 0.0f};
		g.rules[1] = {true, false, true, -8.0f};
		g.rules[2] = {true, false, false, -6.0f};
		g.levels = {-20.0, -28.0, -26.0};
		g.run(20.0);
		g.core.frozen = true;
		g.levels[0] = g.levels[2] = -200.0;
		g.run(10.0);
		fails += check(g.states[1].alone && g.states[1].gainDb > 7.0, "frozen: a voice alone still goes up (dB)", g.states[1].gainDb);
	}

	/* E7 (K4): a speaker alone on a BGV mic is not pulled down first. */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -6.0f}; /* a BGV-role mic: silent so far */
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -200.0, -26.0};
		d.run(20.0);
		d.levels[0] = d.levels[2] = -200.0; /* the song is over */
		d.levels[1] = -22.0;                /* the first words */
		double lowest = 0.0;
		for (int b = 0; b < static_cast<int>(10000 / kBlockMs); ++b) {
			d.block();
			lowest = std::min(lowest, d.states[1].gainDb);
		}
		fails += check(lowest > -0.05, "lone voice: never pulled down on the way up (min dB)", lowest);
		fails += check(d.states[1].alone && d.states[1].gainDb > 1.5, "lone voice: lifted to the lead's level (dB)", d.states[1].gainDb);
	}

	/* E7 (W5): a lone voice stays alone through phrase gaps (no pumping); another voice or 4 s of nothing ends it. */
	{
		for (double gap : {0.3, 0.6, 1.5}) {
			Desk d(2);
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, true, -6.0f};
			d.levels = {-20.0, -200.0};
			d.run(1.0);
			d.levels[0] = -200.0;
			int flips = 0;
			bool wasAlone = false;
			double lo = 100.0, hi = -100.0;
			double t = 0.0;
			while (t < 70.0) {
				const double phrase = 4.0;
				d.levels[1] = -24.0;
				d.run(phrase);
				t += phrase;
				d.levels[1] = -200.0;
				d.run(gap);
				t += gap;
				if (t > 30.0) {
					lo = std::min(lo, d.states[1].gainDb);
					hi = std::max(hi, d.states[1].gainDb);
				}
				if (wasAlone && !d.states[1].alone)
					++flips;
				wasAlone = d.states[1].alone;
			}
			fails += check(flips == 0, "lone voice: stays alone through phrase gaps (flips)", flips);
			fails += check(hi - lo < 0.5, "lone voice: the gain does not pump with the gaps (dB swing)", hi - lo);
		}
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -6.0f};
		d.levels = {-20.0, -200.0};
		d.run(1.0);
		d.levels[0] = -200.0;
		d.levels[1] = -24.0;
		d.run(6.0);
		fails += check(d.states[1].alone, "lone voice: alone after alone_s", 0);
		d.levels[1] = -200.0;
		d.run(3.0);
		fails += check(d.states[1].alone, "lone voice: still alone 3 s into silence", 0);
		d.run(2.0);
		fails += check(!d.states[1].alone, "lone voice: not alone after 4 s without a voice", 0);
		d.levels[1] = -24.0;
		d.run(6.0);
		d.levels[0] = -20.0; /* the lead sings again */
		d.run(0.2);
		fails += check(!d.states[1].alone, "lone voice: another voice ends it at once", 0);
	}

	/* 1.3.1: an open vocal mic that only hears the room is never raised, and a lone speaker's lift is given back. */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, -6.0f};
		d.rules[2] = {true, false, true, 0.0f}; /* the pastor's own mic */
		d.levels = {-20.0, -26.0, -200.0};
		d.run(60.0);
		d.levels = {-200.0, -40.0, -24.0}; /* the sermon: 16 dB lower in the backing vocal's mic */
		double hi = -100.0;
		for (int k = 0; k < 90; ++k) {
			d.run(1.0);
			hi = std::max(hi, d.states[1].gainDb);
		}
		fails += check(hi < 0.5, "idle mic: the pastor in an open BGV mic is not raised (dB)", hi);
		fails += check(d.states[2].alone && d.states[2].gainDb > 2.0, "idle mic: the pastor is still the voice alone (dB)", d.states[2].gainDb);
		d.levels[2] = -200.0; /* nobody speaks, the BGV mic hears the band */
		d.levels[1] = -38.0;
		d.run(40.0);
		fails += check(!d.states[1].alone && d.states[1].gainDb < 0.5, "idle mic: the band in an open BGV mic is not raised (dB)", d.states[1].gainDb);
		fails += check(std::abs(d.states[2].gainDb) < 0.05, "idle mic: a silent mic gives its lift back (dB)", d.states[2].gainDb);
		d.levels = {-20.0, -30.0, -200.0}; /* the song again: a soft backing vocal is still brought to its place */
		d.run(60.0);
		fails += check(d.states[1].gainDb > 2.0, "idle mic: a soft singer is still raised (dB)", d.states[1].gainDb);
	}

	{ /* ...but a pastor who speaks softly after the worship is lifted (and their open mic isn't, during it). */
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, 0.0f};
		d.rules[1].speech = true;
		d.levels = {-20.0, -35.0};
		d.run(60.0);
		fails += check(d.states[1].gainDb < 0.5, "soft speaker: the open mic isn't raised during the song (dB)", d.states[1].gainDb);
		d.levels = {-200.0, -34.0};
		d.run(30.0);
		fails += check(d.states[1].alone && d.states[1].gainDb > 6.0, "soft speaker: lifted after the song (dB)", d.states[1].gainDb);
	}
	{ /* The band in the pastor's open mic, between the verses: not raised. And a lift never stays on a dead mic. */
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, true, 0.0f};
		d.rules[1].speech = true;
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -36.0, -24.0};
		d.run(60.0);
		d.levels[0] = -200.0;
		double hi = -100.0;
		for (int k = 0; k < 40; ++k) {
			d.run(1.0);
			hi = std::max(hi, d.states[1].gainDb);
		}
		fails += check(hi < 0.5, "speech mic: the band in it isn't raised in an instrumental (dB)", hi);
		d.levels = {-200.0, -34.0, -200.0};
		d.run(30.0);
		fails += check(d.states[1].gainDb > 6.0, "speech mic: the soft speaker is lifted (dB)", d.states[1].gainDb);
		d.levels = {-20.0, -36.0, -24.0};
		d.run(8.0);
		fails += check(d.states[1].gainDb < 0.5, "speech mic: the lift is gone soon after the song starts (dB)", d.states[1].gainDb);
		d.levels = {-200.0, -34.0, -200.0};
		d.run(30.0);
		d.rules[0].faderDb = -40.0f; /* the lead's fader goes down for the sermon */
		d.levels[1] = -200.0;
		d.run(20.0);
		fails += check(d.states[1].gainDb > 6.0, "speech mic: a long pause keeps the lift (dB)", d.states[1].gainDb);
		d.run(60.0);
		fails += check(std::abs(d.states[1].gainDb) < 0.05, "speech mic: a dead mic gives it back with the lead's fader down (dB)", d.states[1].gainDb);
	}


	/* E8 (W7): a steady or compressed track keeps playing; bleed does not; the floor rises only slowly. */
	{
		Rig r(2);
		r.rules[0] = {true, true, true, 0.0f};
		r.rules[1] = {true, false, false, -6.0f};
		r.level(0, -20.0);
		r.level(1, -26.0);
		int played = 0, total = 0;
		for (int b = 0; b < static_cast<int>(600.0 * kRate / kBlock); ++b) {
			r.block();
			if (r.t > 120.0) {
				++total;
				played += r.states[1].playing;
			}
		}
		fails += check(played == total, "playing: a steady -26 LUFS track plays for 10 min (fraction)", static_cast<double>(played) / total);
		struct Jit {
			double mean, amp;
		};
		for (const Jit &j : {Jit{-26.0, 3.0}, Jit{-30.0, 3.0}, Jit{-26.0, 1.0}}) {
			Rig q(2);
			q.rules[0] = {true, true, true, 0.0f};
			q.rules[1] = {true, false, false, -6.0f};
			q.level(0, -20.0);
			unsigned seed = 12345;
			int pl = 0, tot = 0;
			for (int b = 0; b < static_cast<int>(300.0 * kRate / kBlock); ++b) {
				seed = seed * 1664525u + 1013904223u;
				const double u = ((seed >> 8) & 0xffff) / 65535.0 * 2.0 - 1.0;
				q.level(1, j.mean + u * j.amp);
				q.block();
				if (q.t > 60.0) {
					++tot;
					pl += q.states[1].playing;
				}
			}
			fails += check(pl >= tot * 0.98, "playing: a jittering track plays (fraction)", static_cast<double>(pl) / tot);
		}
		Rig q(2);
		q.rules[0] = {true, true, true, 0.0f};
		q.rules[1] = {true, false, false, -6.0f};
		q.level(0, -20.0);
		q.level(1, -55.0);
		int any = 0;
		for (int b = 0; b < static_cast<int>(120.0 * kRate / kBlock); ++b) {
			q.block();
			any += q.states[1].playing;
		}
		fails += check(any == 0, "playing: bleed at -55 LUFS is never playing (blocks)", any);
		/* A quiet moment first, then steady: the floor is not dragged up to the signal. */
		Rig f(2);
		f.rules[0] = {true, true, true, 0.0f};
		f.rules[1] = {true, false, false, -6.0f};
		f.level(0, -20.0);
		f.level(1, -70.0);
		f.run(2.0);
		f.level(1, -26.0);
		f.run(300.0);
		fails += check(f.states[1].playing && f.states[1].floorDb <= -26.0 - CopilotCore::kFloorUnderSlowDb + 1e-6, "playing: the floor stays under slow - 20 dB (dB)", f.states[1].floorDb);
	}

	/* E9 (W8, K7): not finite never latches. */
	{
		Rig r(2);
		r.rules[0] = {true, true, true, 0.0f};
		r.rules[1] = {true, false, false, -6.0f};
		r.level(0, -20.0);
		r.level(1, -26.0);
		r.run(20.0);
		const double g = r.states[1].gainDb;
		r.rules[1].placeLu = std::nanf("");
		r.run(10.0);
		fails += check(std::isfinite(r.states[1].gainDb) && std::abs(r.states[1].gainDb - g) < 1e-9, "NaN place: ignored, the gain stays (dB)", r.states[1].gainDb);
		r.rules[1].placeLu = -3.0f;
		r.run(8.0);
		fails += check(std::isfinite(r.states[1].gainDb) && std::abs(r.states[1].gainDb - 3.0) < 0.3, "NaN place: a good place works after it (dB)", r.states[1].gainDb);
		r.rules[1].placeLu = std::numeric_limits<float>::infinity();
		r.run(8.0);
		fails += check(std::isfinite(r.states[1].gainDb) && r.states[1].gainDb <= 4.0 + 1e-6, "inf place: held inside the range (dB)", r.states[1].gainDb);
		r.rules[1].placeLu = -3.0f;
		r.rules[1].faderDb = std::nanf("");
		r.run(5.0);
		fails += check(std::isfinite(r.states[1].gainDb), "NaN fader: harmless", r.states[1].gainDb);
		/* A gain that went wrong is put right. */
		r.states[1].gainDb = std::nan("");
		r.block();
		fails += check(std::isfinite(r.states[1].gainDb) && std::isfinite(r.states[1].velDb), "NaN gain: reset, never published", r.states[1].gainDb);
		/* A reading that is not a number (or inf) is not a loud track. */
		Rig k(2);
		k.rules[0] = {true, true, true, 0.0f};
		k.rules[1] = {true, false, false, -6.0f};
		k.level(0, -20.0);
		k.level(1, -26.0);
		k.run(20.0);
		k.level(1, std::numeric_limits<double>::infinity());
		k.run(10.0);
		fails += check(std::abs(k.states[1].gainDb) < 0.05 && !k.states[1].surge, "inf level: ignored, nothing pulled down (dB)", k.states[1].gainDb);
		/* One bad sample in a block does not kill the measurement for good. */
		CopilotCore core;
		core.prepare(kRate, kBlock);
		for (float bad : {std::nanf(""), std::numeric_limits<float>::infinity()}) {
			CopilotState s;
			std::vector<float> l(kBlock, 0.1f), rr(kBlock, 0.1f);
			for (int i = 0; i < 100; ++i)
				core.measure(s, l.data(), rr.data(), kBlock);
			const double healthy = s.fastDb;
			l[500] = bad;
			core.measure(s, l.data(), rr.data(), kBlock);
			l[500] = 0.1f;
			for (int i = 0; i < 200; ++i)
				core.measure(s, l.data(), rr.data(), kBlock);
			fails += check(std::isfinite(s.fastMs) && std::abs(s.fastDb - healthy) < 0.5, "measure: one non-finite sample is skipped, not latched (dB off)", s.fastDb - healthy);
		}
	}

	/* E10 (W10): a retarget at speed does not overshoot its target by more than 0.1 dB, has no corner, and is no faster than the cap. */
	{
		struct Case {
			double t, first, second;
		};
		const Case cases[] = {{2.0, 8.0, 6.0}, {1.0, 8.0, 3.0}, {1.5, 4.0, 1.0}, {0.7, 6.0, 4.0}, {2.0, 8.0, 9.7}, {1.2, -5.0, -2.5}};
		for (const Case &c : cases) {
			Desk d = steady(-26.0, true);
			d.rules[0].vocal = true;
			d.rules[1].placeLu = static_cast<float>(-6.0 + c.first);
			d.run(c.t);
			const double v0 = std::abs(d.states[1].velDb);
			d.rules[1].placeLu = static_cast<float>(-6.0 + c.second);
			double over = 0.0, peak = 0.0, prev = d.states[1].gainDb, maxD2 = 0.0, p1 = prev, p2 = prev;
			const double sg = c.second - d.states[1].gainDb >= 0 ? 1.0 : -1.0; /* past the target on the side it is heading to */
			const double tgt = c.second;
			int seen = 0;
			for (int b = 0; b < static_cast<int>(8000 / kBlockMs); ++b) {
				d.block();
				const double x = d.states[1].gainDb;
				over = std::max(over, (x - tgt) * sg);
				if (++seen > 2)
					maxD2 = std::max(maxD2, std::abs(x - 2.0 * p1 + p2));
				peak = std::max(peak, std::abs(x - prev) / kBlockS);
				p2 = p1;
				p1 = x;
				prev = x;
			}
			/* 0.1 dB, plus what the speed itself carries on within the acceleration limit (the physics of not stopping dead). */
			fails += check(over < 0.12 + 1.3 * v0 * v0 / (2.0 * CopilotCore::kBendAccelDbS2), "retarget at speed: overshoot past the new target (dB)", over);
			fails += check(maxD2 < 0.03, "retarget at speed: no corner (max second difference dB)", maxD2);
			fails += check(peak < 4.6, "retarget at speed: within the speed cap (max dB/s)", peak);
			fails += check(std::abs(d.states[1].gainDb - c.second) < 0.35, "retarget at speed: arrives (dB)", d.states[1].gainDb);
		}
	}

	/* D2b: a surge is over its own 10 s AND over its place against the lead (the lead before its fader). */
	{
		Desk d(3);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.rules[2] = {true, false, false, -6.0f};
		d.levels = {-20.0, -26.0, -26.0};
		d.run(15.0);
		for (double &l : d.levels)
			l += 8.0; /* the chorus: lead and band lift together */
		bool surge = false;
		for (int b = 0; b < static_cast<int>(12000 / kBlockMs); ++b) {
			d.block();
			surge = surge || d.states[1].surge || d.states[2].surge;
		}
		fails += check(!surge, "D2b: lead and band +8 dB together: no catch", 0);
		d.levels[1] += 8.0; /* then one guitar alone */
		d.run(0.5);
		fails += check(d.states[1].surge && !d.states[2].surge, "D2b: one guitar +8 dB alone is caught", d.states[1].gainDb);
		Desk e(3);
		e.rules[0] = {true, true, true, 0.0f};
		e.rules[1] = {true, false, false, -6.0f};
		e.rules[2] = {true, false, false, -6.0f};
		e.levels = {-20.0, -26.0, -26.0};
		e.run(15.0);
		e.rules[0].faderDb = -30.0f;
		bool any = false;
		for (int b = 0; b < static_cast<int>(10000 / kBlockMs); ++b) {
			e.block();
			any = any || e.states[1].surge || e.states[2].surge;
		}
		fails += check(!any, "D2b: lead fader -30: no catch anywhere", 0);
		/* Assist: a place of its own level against the lead, taken at the start, when none is sent. */
		Desk a(2);
		a.core.profile = CopilotProfile::Assist;
		a.rules[0] = {true, true, true, 0.0f};
		a.rules[1].managed = true;
		a.rules[1].placeLu = std::nanf(""); /* none sent */
		a.levels = {-20.0, -26.0};
		a.run(25.0);
		a.levels[0] += 8.0;
		a.levels[1] += 8.0;
		a.run(5.0);
		fails += check(!a.states[1].surge, "D2b assist: band and lead together: no catch", 0);
		a.levels[1] += 8.0;
		a.run(0.5);
		fails += check(a.states[1].surge, "D2b assist: a part alone is caught", a.states[1].gainDb);
	}

	/* D2c: the surge guard's rule, on tones (the real stems are in test-copilot-real.cpp). */
	{
		/* Nothing is caught before the reference has 20 s of playing to go by. */
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.levels = {-20.0, -26.0};
		d.run(5.0);
		d.levels[1] += 14.0;
		bool surge = false;
		for (int b = 0; b < static_cast<int>(2000 / kBlockMs); ++b) {
			d.block();
			surge = surge || d.states[1].surge;
		}
		fails += check(!surge, "D2c: a jump in the first seconds is not judged (the reference is not warm)", 0);
		/* A drum hit (+15 dB for 60 ms: three blocks) is never a surge, however often it comes. */
		Desk h = steady();
		bool hit = false;
		for (int k = 0; k < 20; ++k) {
			h.levels[1] += 15.0;
			for (int b = 0; b < 3; ++b) {
				h.block();
				hit = hit || h.states[1].surge;
			}
			h.levels[1] -= 15.0;
			h.run(1.0);
			hit = hit || h.states[1].surge;
		}
		fails += check(!hit, "D2c: a +15 dB drum hit of 60 ms, twenty times, is never caught", 0);
		/* A sustained jump of 6 dB or less over its own loud level is not a surge; 8 dB (with the place test) is. */
		Desk e = steady();
		e.levels[1] += 5.0;
		bool soft = false;
		for (int b = 0; b < static_cast<int>(5000 / kBlockMs); ++b) {
			e.block();
			soft = soft || e.states[1].surge;
		}
		fails += check(!soft, "D2c: +5 dB sustained is not a surge", 0);
		/* A phrase that starts after a pause is compared with the last phrase, not with the silence: the track
		   plays 12 s loud, is silent 40 s, and comes back at the same level: no catch. */
		Desk p = steady();
		p.levels[1] = -200.0;
		p.run(40.0);
		p.levels[1] = -26.0;
		bool back = false;
		for (int b = 0; b < static_cast<int>(5000 / kBlockMs); ++b) {
			p.block();
			back = back || p.states[1].surge;
		}
		fails += check(!back, "D2c: a phrase after a pause is compared with the last phrase (no catch)", 0);
		/* ...and a jump of 12 dB over the last phrase after the pause is caught. */
		p.levels[1] = -200.0;
		p.run(5.0);
		p.levels[1] = -14.0;
		bool loud = false;
		for (int b = 0; b < static_cast<int>(2000 / kBlockMs); ++b) {
			p.block();
			loud = loud || p.states[1].surge;
		}
		fails += check(loud, "D2c: a phrase 12 dB over the last one after a pause is caught", 0);
		/* One catch per 20 s unless the jump is 12 dB or more: a 10 dB shout, then another 5 s later: the second is
		   not caught; a 14 dB one is. */
		Desk q = steady();
		q.levels[1] += 10.0;
		q.run(1.5);
		const bool first = q.states[1].surge;
		q.levels[1] -= 10.0;
		q.run(8.0);
		fails += check(first && !q.states[1].surge, "D2c: a 10 dB shout is caught, and let go", 0);
		q.levels[1] += 10.0;
		bool again = false;
		for (int b = 0; b < static_cast<int>(1500 / kBlockMs); ++b) {
			q.block();
			again = again || q.states[1].surge;
		}
		fails += check(!again, "D2c: a second 10 dB shout within 20 s is not caught again", 0);
		q.levels[1] -= 10.0;
		q.run(8.0);
		q.levels[1] += 14.0;
		q.run(1.0);
		fails += check(q.states[1].surge, "D2c: a 14 dB jump is caught even within 20 s", 0);
	}

	/* ---- Start-up hold, set-level hold (O11), too loud (L10), hands off (CONTRACT3 section 1) ---- */
	{
		/* No riding before warm: the guitar needs -3.5 dB, it gets none for the first 29 s of playing, then it is ridden. */
		Desk d(2);
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.levels = {-20.0, -22.5};
		double most = 0.0;
		bool warmEarly = false;
		for (int b = 0; b < static_cast<int>(29.0 * 1000.0 / kBlockMs); ++b) {
			d.block();
			most = std::max(most, std::abs(d.states[1].gainDb));
			warmEarly = warmEarly || d.states[1].warm;
		}
		fails += check(most < 0.01 && !warmEarly, "start-up: no place riding in the first 29 s of playing (largest gain, dB)", most);
		d.run(12.0);
		fails += check(d.states[1].warm && d.states[1].gainDb < -2.5, "start-up: after 30 s the track is warm and is ridden to its place (gain, dB)", d.states[1].gainDb);
		/* Silence does not count as playing time. */
		Desk q(2);
		q.rules[0] = {true, true, true, 0.0f};
		q.rules[1] = {true, false, false, -6.0f};
		q.levels = {-20.0, -200.0};
		q.run(30.0);
		fails += check(!q.states[1].warm, "start-up: a silent track is not warm", q.states[1].warmPlayedS);
	}
	{
		/* The set-level hold (assist): inside 2 dB nothing moves, outside it is brought back within 1 dB, a fader touch resnaps. */
		auto base = []() {
			Desk d(2);
			d.core.profile = CopilotProfile::Assist;
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, false, -6.0f};
			d.levels = {-20.0, -26.0};
			d.run(36.0);
			return d;
		};
		Desk d = base();
		fails += check(d.states[1].warm && d.states[1].holdRefSet && std::abs(d.states[1].gainDb) < 0.01, "set hold: warm with its reference taken, gain 0", d.states[1].holdRef);
		d.levels[1] += 1.5;
		d.run(15.0);
		fails += check(std::abs(d.states[1].gainDb) < 0.01, "set hold: a track 1.5 dB up is left alone (gain, dB)", d.states[1].gainDb);
		d.levels[1] += 2.5; /* 4 dB over its set level in all */
		d.run(150.0); /* the hold goes by the slow level (a 30 s average), so it takes a while to settle */
		const double outDb = (d.levels[1] + d.states[1].gainDb) - (-26.0);
		fails += check(std::abs(outDb) <= 2.05 && d.states[1].gainDb < -1.9, "set hold: a track 4 dB up is held within +-2 dB of its set level (dB over)", outDb);
		d.levels[1] -= 4.0; /* back where it was: the gain is given back */
		d.run(120.0);
		fails += check(std::abs(d.states[1].gainDb) < 0.01, "set hold: back at its level the gain is given back (gain, dB)", d.states[1].gainDb);

		Desk t = base();
		t.rules[1].faderDb += 4.0f; /* the operator raised the fader: the output is 4 dB up and that is their set level now */
		t.rules[1].touchGen++;
		t.run(12.0);
		fails += check(std::abs(t.states[1].gainDb) < 0.01, "set hold: a fader touch resnaps the reference, the new level is kept (gain, dB)", t.states[1].gainDb);
		t.levels[1] += 4.0; /* now the source rises 4 dB over the new reference */
		t.run(90.0);
		fails += check(t.states[1].gainDb < -1.9, "set hold: after the resnap a rise of 4 dB is held again (gain, dB)", t.states[1].gainDb);

		Desk h = base();
		h.rules[1].managed = false;
		h.rules[1].handsOff = true;
		h.levels[1] += 6.0;
		h.run(20.0);
		fails += check(h.states[1].gainDb == 0.0, "hands off: the set hold never moves it (gain, dB)", h.states[1].gainDb);
		/* The lead is not held. */
		Desk l = base();
		l.levels[0] += 6.0;
		l.run(15.0);
		fails += check(std::abs(l.states[0].gainDb) < 0.01, "set hold: the lead is not held (gain, dB)", l.states[0].gainDb);
	}
	{
		/* Too loud by mistake (L10), both profiles. A 1 kHz tone has its peak 3.01 dB over its rms. */
		const char *pn[2] = {"engineer", "assist"};
		const CopilotProfile pr[2] = {CopilotProfile::Engineer, CopilotProfile::Assist};
		for (int pi = 0; pi < 2; ++pi) {
			const std::string p = std::string("too loud ") + pn[pi] + ": ";
			auto make = [&](double rms, bool vocal) {
				Desk d(2);
				d.core.profile = pr[pi];
				d.rules[0] = {true, true, true, 0.0f};
				d.rules[1] = {true, false, vocal, -6.0f};
				d.levels = {-20.0, rms};
				return d;
			};
			/* A guitar with its peaks at -4 dBFS (2 dB over the line): eased by average + 6.5 dB, i.e. -2.5 dB. */
			Desk g = make(-7.0, false);
			g.run(8.0);
			fails += check(g.states[1].tooLoud && std::abs(g.states[1].peakAvgDb - (-7.0 + 3.01 - 2.5)) < 0.5, p + "a guitar with peaks at -4 dBFS is eased (peak average now, dBFS)", g.states[1].peakAvgDb);
			fails += check(std::abs(g.states[1].gainDb - (-2.5)) < 0.3, p + "  by average + 6.5 dB (gain, dB)", g.states[1].gainDb);
			/* The ease takes the human fade: 1 to 2 s for 2.5 dB. */
			{
				Desk w = make(-7.0, false);
				w.run(3.0);
				double prev = w.states[1].gainDb, firstMove = -1.0, lastMove = -1.0;
				for (int b = 0; b < static_cast<int>(10000 / kBlockMs); ++b) {
					w.block();
					if (std::abs(w.states[1].gainDb - prev) > 1e-6) {
						if (firstMove < 0)
							firstMove = b;
						lastMove = b;
					}
					prev = w.states[1].gainDb;
				}
				const double sec = firstMove < 0 ? 0.0 : (lastMove - firstMove + 1) * kBlockS;
				fails += check(sec >= 0.9 && sec <= 2.5, p + "the ease takes the human fade, 1 to 2 s for 2.5 dB (s)", sec);
			}
			/* Let go: the source falls to -20 rms and stays there. */
			g.levels[1] = -20.0;
			g.run(8.0);
			fails += check(!g.states[1].tooLoud, p + "when it is quiet again the rule lets go (peak average, dBFS)", g.states[1].peakAvgDb);
			/* A vocal never. */
			Desk v = make(-7.0, true);
			v.run(12.0);
			fails += check(!v.states[1].tooLoud && v.states[1].peakAvgDb > -120.0, p + "a vocal is never eased by the rule (peak average, dBFS)", v.states[1].peakAvgDb);
			if (pi == 1)
				fails += check(std::abs(v.states[1].gainDb) < 0.01, p + "  (a vocal: gain, dB)", v.states[1].gainDb);
			/* A raised fader is intended. */
			Desk f = make(-7.0, false);
			f.block();
			f.rules[1].faderDb = 3.0f;
			f.rules[1].touchGen++;
			f.run(10.0);
			fails += check(f.states[1].loudIntended && !f.states[1].tooLoud, p + "a raised fader is left alone, loud_intended is set (gain, dB)", f.states[1].gainDb);
			if (pi == 1)
				fails += check(std::abs(f.states[1].gainDb) < 0.01, p + "  (assist: gain, dB)", f.states[1].gainDb);
			/* A touch that LOWERS the fader is not intent. */
			Desk lo = make(-7.0, false);
			lo.block();
			lo.rules[1].faderDb = -1.0f;
			lo.rules[1].touchGen++;
			lo.levels[1] = -3.0; /* the peaks are well over the line even after the fader */
			lo.run(8.0);
			fails += check(!lo.states[1].loudIntended && lo.states[1].tooLoud, p + "a lowered fader is not intent: still held (peak average, dBFS)", lo.states[1].peakAvgDb);
			/* Beyond the range: -2 rms (peak +1): the target is under -4, the range holds it and says so. */
			Desk r = make(-2.0, false);
			r.run(8.0);
			fails += check(r.states[1].tooLoud && r.states[1].rangeHit && r.states[1].gainDb < -3.5 && r.states[1].gainDb >= -4.05, p + "past the range of 4 dB: held at the range and range_hit (gain, dB)", r.states[1].gainDb);
			/* Hands off: never. */
			Desk h = make(-2.0, false);
			h.rules[1].managed = false;
			h.rules[1].handsOff = true;
			h.run(30.0);
			h.levels[1] = -40.0;
			h.run(10.0);
			fails += check(h.states[1].gainDb == 0.0 && !h.states[1].tooLoud, p + "a hands_off track never moves (gain, dB)", h.states[1].gainDb);
		}
	}
	{
		/* D8: the set-level reference excludes the automatic gain. A too-loud cut that is on when the track turns warm
		   must not become the set level. */
		Desk d(2);
		d.core.profile = CopilotProfile::Assist;
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.levels = {-20.0, -7.0}; /* peaks at -4 dBFS: eased by about 2.5 dB at 3 s */
		d.run(40.0);
		const CopilotState &g = d.states[1];
		fails += check(g.tooLoud && g.gainDb < -2.0 && g.warm && g.holdRefSet, "D8: a too-loud cut is on when the track is warm (gain, dB)", g.gainDb);
		fails += check(std::abs(g.holdRef - g.slowDb) < 0.1, "D8: the reference is the slow level, without the cut (R - slow level, dB)", g.holdRef - g.slowDb);
		/* The source gets 4 dB quieter: the gain follows the hold (R - 1 dB) limited by the too-loud line, it is not left on the old cut. */
		d.levels[1] = -11.0;
		d.run(160.0);
		fails += check(g.gainDb > 0.5 && g.peakAvgDb < -5.5 && g.peakAvgDb > -7.5, "D8: after the source gets quieter the track returns to its true level, not the cut (gain, dB)", g.gainDb);
		/* The same track with the cut released (source quiet from far below): the hold's own gain only. */
		d.levels[1] = -24.0;
		d.run(200.0);
		fails += check(!g.tooLoud, "D8: the too-loud rule lets go on the average the normal rules give (flag)", g.peakAvgDb);
		/* A chorus of +4 dB over the set level is still held (the reference had no cut in it). */
		Desk c(2);
		c.core.profile = CopilotProfile::Assist;
		c.rules[0] = {true, true, true, 0.0f};
		c.rules[1] = {true, false, false, -6.0f};
		c.levels = {-20.0, -26.0};
		c.run(40.0);
		c.levels[1] += 4.0;
		c.run(150.0);
		fails += check(c.states[1].gainDb < -1.9 && c.states[1].gainDb > -3.5, "D8: a +4 dB chorus is still held (gain, dB)", c.states[1].gainDb);
		/* The reference is retaken when the phase becomes "between" (one song of memory). */
		Desk b(2);
		b.core.profile = CopilotProfile::Assist;
		b.rules[0] = {true, true, true, 0.0f};
		b.rules[1] = {true, false, false, -6.0f};
		b.levels = {-20.0, -26.0};
		b.run(40.0);
		const double ref0 = b.states[1].holdRef;
		b.levels[1] += 1.5; /* inside the band: nothing moves, the reference stays */
		b.run(120.0);
		fails += check(std::abs(b.states[1].holdRef - ref0) < 0.01 && std::abs(b.states[1].gainDb) < 0.01, "D8: inside the band the reference stays (dB)", b.states[1].holdRef - ref0);
		b.core.phase = CopilotPhase::Between;
		b.block();
		const bool cleared = !b.states[1].holdRefSet || std::abs(b.states[1].holdRef - ref0) > 1.0;
		b.run(1.0);
		fails += check(cleared && std::abs(b.states[1].holdRef - (ref0 + 1.5)) < 0.3, "D8: the reference is taken again when the phase becomes between (R now - R before, dB)", b.states[1].holdRef - ref0);
	}
	{
		/* D8: a rebase and a fader touch retake the reference too (the touch is the existing resnap test above). */
		Desk d(2);
		d.core.profile = CopilotProfile::Assist;
		d.rules[0] = {true, true, true, 0.0f};
		d.rules[1] = {true, false, false, -6.0f};
		d.levels = {-20.0, -26.0};
		d.run(40.0);
		const double ref0 = d.states[1].holdRef;
		d.levels[1] += 1.5;
		d.run(120.0);
		d.rules[1].rebaseGen++;
		d.block();
		d.run(1.0);
		fails += check(std::abs(d.states[1].holdRef - (ref0 + 1.5)) < 0.3, "D8: a rebase takes the reference again (R now - R before, dB)", d.states[1].holdRef - ref0);
	}
	{
		/* D9 / D10: the start-up hold is 30 s of playing; a lone speaker is safety and acts before warm. */
		fails += check(CopilotCore::kWarmS == 30.0, "D9: the start-up hold is 30 s of playing (s)", CopilotCore::kWarmS);
		const CopilotProfile pr[2] = {CopilotProfile::Engineer, CopilotProfile::Assist};
		for (int pi = 0; pi < 2; ++pi) {
			Desk d(2);
			d.core.profile = pr[pi];
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, true, 0.0f}; /* the pastor on a BGV mic */
			d.levels = {-20.0, -30.0};
			d.run(5.0);
			d.levels[0] = -200.0; /* the lead stops: the speaker is alone */
			d.run(14.0);
			const std::string p = pi == 0 ? "D10 engineer: " : "D10 assist: ";
			fails += check(!d.states[1].warm && d.states[1].alone && d.states[1].gainDb > 5.0, p + "a lone speaker is brought up before the track is warm (gain, dB)", d.states[1].gainDb);
		}
	}
	{
		/* E5: the too-loud average only counts while the track plays; a silent track is never too loud and its old
		   peaks do not wait for the next song. */
		const CopilotProfile pr[2] = {CopilotProfile::Engineer, CopilotProfile::Assist};
		for (int pi = 0; pi < 2; ++pi) {
			const std::string p = std::string("too loud ") + (pi ? "assist: " : "engineer: ");
			Desk d(2);
			d.core.profile = pr[pi];
			d.rules[0] = {true, true, true, 0.0f};
			d.rules[1] = {true, false, false, -6.0f};
			d.levels = {-20.0, -7.0};
			d.run(8.0);
			fails += check(d.states[1].tooLoud, p + "eased while it plays loud (flag)", d.states[1].peakAvgDb);
			d.levels[1] = -200.0;
			d.run(4.0);
			fails += check(!d.states[1].tooLoud && d.states[1].peakAvgDb <= -119.0 && d.states[1].peakCount == 0, p + "a silent track is not too loud and its old peaks are dropped (peak count)", d.states[1].peakCount);
			d.levels[1] = -20.0; /* the next song: quiet */
			bool again = false;
			for (int b = 0; b < static_cast<int>(8000 / kBlockMs); ++b) {
				d.block();
				again = again || d.states[1].tooLoud;
			}
			fails += check(!again, p + "the next song does not start under the old song's too-loud average (flag)", again);
		}
		/* A short quiet moment inside a song (under the 3 s) keeps the rule's state: no pumping. */
		Desk q(2);
		q.rules[0] = {true, true, true, 0.0f};
		q.rules[1] = {true, false, false, -6.0f};
		q.levels = {-20.0, -7.0};
		q.run(8.0);
		q.levels[1] = -200.0;
		q.run(1.5);
		q.levels[1] = -7.0;
		q.run(1.0);
		fails += check(q.states[1].tooLoud, "too loud: a 1.5 s pause inside a song keeps the rule (flag)", q.states[1].gainDb);
	}
	{
		/* Cost of step() per block for 64 tracks (O(tracks), no allocation: nothing in step() allocates). */
		auto per = [](size_t tracks) {
			CopilotCore core;
			core.prepare(kRate, kBlock);
			core.profile = CopilotProfile::Assist;
			std::vector<CopilotRule> rules(tracks);
			std::vector<CopilotState> states(tracks);
			std::vector<CopilotState *> ptrs;
			std::vector<float> l(kBlock), r(kBlock);
			for (size_t t = 0; t < tracks; ++t) {
				rules[t].managed = true;
				rules[t].lead = t == 0;
				rules[t].vocal = t < 4;
				rules[t].placeLu = t ? -6.0f : 0.0f;
				ptrs.push_back(&states[t]);
			}
			double ph = 0.0;
			auto feed = [&](size_t t) {
				const double amp = std::pow(10.0, (-20.0 - 0.5 * static_cast<double>(t % 7)) / 20.0);
				for (size_t i = 0; i < kBlock; ++i, ph += 0.13)
					l[i] = r[i] = static_cast<float>(amp * std::sin(ph));
				core.measure(states[t], l.data(), r.data(), kBlock);
			};
			for (int b = 0; b < 1500; ++b) { /* 32 s: warm, riding */
				for (size_t t = 0; t < tracks; ++t)
					feed(t);
				core.step(rules, ptrs);
			}
			double stepUs = 0.0, measureUs = 0.0;
			const int blocks = 400;
			for (int b = 0; b < blocks; ++b) {
				const auto a0 = std::chrono::steady_clock::now();
				for (size_t t = 0; t < tracks; ++t)
					feed(t);
				const auto a1 = std::chrono::steady_clock::now();
				core.step(rules, ptrs);
				const auto a2 = std::chrono::steady_clock::now();
				measureUs += std::chrono::duration<double, std::micro>(a1 - a0).count();
				stepUs += std::chrono::duration<double, std::micro>(a2 - a1).count();
			}
			std::printf("     %zu tracks: step() %.2f us per block, measure() incl. tone synthesis %.1f us per block\n", tracks, stepUs / blocks, measureUs / blocks);
			return stepUs / blocks;
		};
		const double s8 = per(8), s64 = per(64);
		fails += check(s64 < 500.0, "cost: step() for 64 tracks under 500 us per block (us)", s64);
		fails += check(s64 < 24.0 * std::max(s8, 0.5), "cost: step() grows with the tracks, not faster (64 vs 8 tracks, ratio)", s64 / std::max(s8, 0.5));
	}

	/* The loop's period: one block, 21.3 ms at 48 kHz. */
	fails += check(CopilotCore().blockSeconds() * 1000.0 < 50.0, "copilot: control period (ms)", CopilotCore().blockSeconds() * 1000.0);
	return fails;
}

DSPTEST_REGISTER(copilot);
