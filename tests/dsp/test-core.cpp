/*
Studio Mixer: generic checks that every device in deviceTypes() must pass:
sane parameters, no NaN or runaway level at any setting or sample rate,
bypass keeps the latency alignment, silence stays silent.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "check.hpp"
#include "registry.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <set>

using namespace studiomixer::dsp;
using dsptest::check;

namespace {

constexpr double kMaxPeak = 15.85; /* +24 dBFS */

/* Devices that make sound on their own at their default settings, so
   silence in need not give silence out. None: Tape's hiss is off by default,
   so it must stay silent too. */
bool isGenerator(const std::string &type)
{
	(void)type;
	return false;
}

/* Output-level headroom a setting asks for on purpose: a +36 dB gain is allowed to be loud. */
double wantedGainDb(const std::vector<ParamInfo> &ps, const std::vector<std::pair<size_t, double>> &values)
{
	double db = 0;
	for (const auto &v : values)
		if ((ps[v.first].id == "output" || ps[v.first].id == "gain") && v.second > 0)
			db += v.second;
	return db;
}

struct Result {
	bool finite = true;
	double peak = 0;
	int latency = 0;
};

void scan(const std::vector<float> &x, Result &res)
{
	for (const float v : x) {
		if (!std::isfinite(v))
			res.finite = false;
		else
			res.peak = std::max(res.peak, static_cast<double>(std::abs(v)));
	}
}

std::vector<float> noise(size_t n, std::mt19937 &rng, double rms)
{
	std::normal_distribution<double> nd(0.0, rms);
	std::vector<float> x(n);
	for (auto &v : x)
		v = static_cast<float>(nd(rng));
	return x;
}

/* Fresh device at this rate with the given values (index -> value), 2 s of noise through it. */
Result render(const std::string &type, double rate, const std::vector<std::pair<size_t, double>> &values,
	      std::mt19937 &rng, double seconds = 2.0)
{
	auto d = createDevice(type);
	d->prepare(rate);
	for (const auto &v : values)
		d->set(v.first, v.second);
	const size_t n = static_cast<size_t>(rate * seconds);
	auto l = noise(n, rng, 0.25), r = noise(n, rng, 0.25);
	dsptest::run(*d, l, r);
	Result res;
	scan(l, res);
	scan(r, res);
	res.latency = d->latency();
	return res;
}

std::string describe(const std::string &type, double rate, const std::string &what)
{
	char b[64];
	std::snprintf(b, sizeof b, " @%.0f", rate);
	return type + b + " " + what;
}

double randomValue(const ParamInfo &p, std::mt19937 &rng)
{
	std::uniform_real_distribution<double> u(0.0, 1.0);
	if (p.scale == Scale::Enum || p.scale == Scale::Toggle)
		return std::floor(p.min + u(rng) * (p.max - p.min + 1.0));
	if (p.scale == Scale::Log && p.min > 0)
		return p.min * std::pow(p.max / p.min, u(rng));
	return p.min + u(rng) * (p.max - p.min);
}

} // namespace

int test_core()
{
	int fails = 0;
	std::mt19937 rng(20261125);
	std::set<std::string> typeIds;

	for (const auto &entry : deviceTypes()) {
		const std::string &type = entry.first;
		auto probe = createDevice(type);
		if (!probe) {
			fails += check(false, type + ": createDevice knows every listed type", 0);
			continue;
		}
		fails += check(typeIds.insert(type).second, type + ": type id unique", 0);
		fails += check(type == probe->type(), type + ": type() matches its id", 0);

		/* ---- parameter table ---- */
		const auto &ps = probe->params();
		std::set<std::string> ids;
		bool tableOk = !ps.empty(), idsOk = true, findOk = true, rangeOk = true, choicesOk = true;
		for (size_t i = 0; i < ps.size(); ++i) {
			const ParamInfo &p = ps[i];
			if (p.id.empty() || p.name.empty() || !ids.insert(p.id).second) {
				idsOk = false;
				std::printf("     bad or repeated id/name at %zu: '%s'\n", i, p.id.c_str());
			}
			if (probe->find(p.id) != static_cast<int>(i)) {
				findOk = false;
				std::printf("     find('%s') = %d, expected %zu\n", p.id.c_str(), probe->find(p.id), i);
			}
			if (!(p.min <= p.max) || p.def < p.min || p.def > p.max) {
				rangeOk = false;
				std::printf("     range: '%s' min %g max %g def %g\n", p.id.c_str(), p.min, p.max, p.def);
			}
			if ((p.scale == Scale::Enum && p.choices.size() != static_cast<size_t>(p.max - p.min) + 1) ||
			    (p.scale == Scale::Log && p.min <= 0)) {
				choicesOk = false;
				std::printf("     enum choices / log range: '%s' (%zu choices, min %g max %g)\n", p.id.c_str(),
					    p.choices.size(), p.min, p.max);
			}
		}
		fails += check(tableOk, type + ": has parameters", static_cast<double>(ps.size()));
		fails += check(idsOk, type + ": parameter ids unique and named", static_cast<double>(ids.size()));
		fails += check(findOk && probe->find("no-such-parameter") < 0, type + ": find(id) works for every id", 0);
		fails += check(rangeOk, type + ": min <= default <= max", 0);
		fails += check(choicesOk, type + ": enum choice count matches range, log min > 0", 0);

		/* ---- settings sweep ---- */
		for (const double rate : {44100.0, 48000.0, 96000.0}) {
			struct Case {
				std::string what;
				std::vector<std::pair<size_t, double>> values;
				bool extreme = false; /* every parameter at once: finite and bounded latency only */
			};
			std::vector<Case> cases;
			cases.push_back({"defaults", {}, false});
			if (rate == 48000.0) {
				for (size_t i = 0; i < ps.size(); ++i) {
					cases.push_back({ps[i].id + " = min", {{i, ps[i].min}}, false});
					cases.push_back({ps[i].id + " = max", {{i, ps[i].max}}, false});
				}
				std::vector<std::pair<size_t, double>> allMin, allMax;
				for (size_t i = 0; i < ps.size(); ++i) {
					allMin.push_back({i, ps[i].min});
					allMax.push_back({i, ps[i].max});
				}
				cases.push_back({"all at min", allMin, true});
				cases.push_back({"all at max", allMax, true});
			}
			for (int k = 0; k < (rate == 48000.0 ? 8 : 4); ++k) {
				Case c{"random set " + std::to_string(k), {}, false};
				for (size_t i = 0; i < ps.size(); ++i)
					c.values.push_back({i, randomValue(ps[i], rng)});
				cases.push_back(c);
			}
			int bad = 0;
			double worstPeak = 0;
			int worstLatency = 0;
			for (const auto &c : cases) {
				const Result res = render(type, rate, c.values, rng);
				worstPeak = std::max(worstPeak, res.peak);
				worstLatency = std::max(worstLatency, res.latency);
				std::string why;
				if (!res.finite)
					why = "NaN or Inf";
				else if (!c.extreme && res.peak > kMaxPeak * dbToGain(wantedGainDb(ps, c.values)))
					why = "peak above +24 dBFS";
				else if (res.latency < 0 || res.latency > 8191)
					why = "latency out of 0..8191";
				if (!why.empty()) {
					++bad;
					std::printf("     %s: %s (peak %.2f, latency %d)\n", describe(type, rate, c.what).c_str(),
						    why.c_str(), res.peak, res.latency);
					if (c.values.size() == 1)
						std::printf("       param %s = %g\n", ps[c.values[0].first].id.c_str(), c.values[0].second);
				}
			}
			char what[96];
			std::snprintf(what, sizeof what, ": %zu settings, finite, peak < +24 dBFS plus set gain, latency ok (peak %.2f)",
				      cases.size(), worstPeak);
			fails += check(bad == 0, describe(type, rate, what), worstLatency);
		}

		/* ---- off and on ---- */
		for (const double rate : {44100.0, 48000.0, 96000.0}) {
			auto d = createDevice(type);
			d->prepare(rate);
			const size_t half = static_cast<size_t>(rate * 0.5);
			Result res;
			auto run = [&](size_t n) {
				auto l = noise(n, rng, 0.25), r = noise(n, rng, 0.25);
				dsptest::run(*d, l, r);
				scan(l, res);
				scan(r, res);
			};
			run(half);
			d->setOn(false);
			run(half);
			d->setOn(true);
			run(half);
			d->setOn(false);
			run(half / 4);
			d->setOn(true);
			run(half);
			fails += check(res.finite && res.peak < kMaxPeak, describe(type, rate, ": off/on cycles stay finite"),
				       res.peak);
		}

		/* Off: an impulse comes out exactly latency() samples later, like the other tracks. */
		for (const double rate : {44100.0, 48000.0}) {
			auto d = createDevice(type);
			d->prepare(rate);
			const size_t n = static_cast<size_t>(rate * 0.5);
			std::vector<float> l(n, 0.0f), r(n, 0.0f);
			dsptest::run(*d, l, r, 480); /* first blocks apply the parameters */
			const int lat = d->latency();
			d->setOn(false);
			std::vector<float> a(n, 0.0f), b(n, 0.0f);
			const size_t at = 1000;
			a[at] = 0.5f;
			b[at] = -0.25f;
			dsptest::run(*d, a, b, 480);
			const size_t want = at + static_cast<size_t>(lat);
			bool ok = want < n && a[want] == 0.5f && b[want] == -0.25f;
			for (size_t i = 0; ok && i < n; ++i)
				if (i != want && (a[i] != 0.0f || b[i] != 0.0f))
					ok = false;
			fails += check(ok, describe(type, rate, ": off keeps the latency alignment"), lat);
		}

		/* Silence in, silence out (after the first second), at the defaults. */
		if (!isGenerator(type)) {
			double worst = -400;
			for (const double rate : {44100.0, 48000.0, 96000.0}) {
				auto d = createDevice(type);
				d->prepare(rate);
				const size_t n = static_cast<size_t>(rate * 2);
				std::vector<float> l(n, 0.0f), r(n, 0.0f);
				dsptest::run(*d, l, r);
				const size_t a = static_cast<size_t>(rate);
				worst = std::max({worst, dsptest::rmsDb(l, a, n), dsptest::rmsDb(r, a, n)});
			}
			fails += check(worst <= -120, type + ": silence in, silence out (dBFS, worst rate)", worst);
		}
	}
	return fails;
}

DSPTEST_REGISTER(core);
