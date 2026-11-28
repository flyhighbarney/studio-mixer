/*
Studio Mixer: the limits an automatic plan keeps (docs/AUTO_MIX_DESIGN.md,
rule S5, section 3.2 live limits, section 8b.2 request limits). Plain C++, no Qt and no OBS, so the
offline test program checks it. The desk (automation.cpp) refuses a whole plan on the first
violation; Python trims to the same numbers first (tools/automix/limits.py), so a refusal is a bug.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/biquad.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace studiomixer::console::planlimits {

/* What a plan is allowed to do:
   Build      the Autopilot mixing from scratch in rehearsal: every control and parameter.
   BuildLive  the same while OBS streams or records (the owner said yes in the dialog): no latency parameter.
   Tweak      the Copilot's live fix and "Tweak live now": EQ bands, compressor, saturation turned down.
   Sounds     a "Sounds..." request: EQ bands, a de-esser's threshold and a return send.

   What each mode allows (whatAllowed + paramAllowed; tools/automix/limits.py mirrors this table):

   item / parameter                     Build  BuildLive  Tweak  Sounds
   "volume" (fader)                     yes    yes        no     no
   "pan"                                yes    yes        no     no
   "send" (a track's send level)        yes    yes        no     yes (moves at most 4 dB)
   "on" (an effect's on/off)            yes    yes        no     no
   "param", any parameter               yes    yes        no     no
   "param", a latency/character one     yes    NO         no     no     (lookahead, character, model, mode,
                                                                          oversampling, quality: isLatencyParam)
   "param", EQ band A1-A8 (type, freq,
     gain, q, on)                       yes    yes        yes    yes    (relative limits below, Tweak/Sounds)
   "param", compressor threshold, ratio,
     attack, release, output            yes    yes        yes    no
   "param", saturation drive, mix       yes    yes        yes (down only)  no
   "param", de-esser threshold          yes    yes        no     yes
   anything else                        yes    yes        no     no

   Build/BuildLive have no relative limits at all (only the ranges of the parameters themselves and a fader
   of -100..6 dB, a pan of -1..1, a send of -100..6 dB). BuildLive is chosen by the desk whenever the run is
   a build and OBS is live (or the client says so); it needs the operator's confirmation, which is consumed
   at BeginRun and binds to that run. Structural changes (add, remove, move an effect) are not plan items:
   only a "build" run's own tokened requests may do them, and never while live (S9). */
enum class Mode { Build, BuildLive, Tweak, Sounds };

/* Plan section 3.2. Relative limits are around the value the plan finds. */
constexpr double kEqGainTweak = 3.0;      /* dB per band */
constexpr double kEqGainClearly = 5.0;    /* dB per move, "clearly" (8b.2) */
constexpr double kEqFreqOctaves = 1.0 / 3.0;
constexpr double kEqQFactor = 2.0;
constexpr double kLeadPresenceCutDb = 2.0; /* the lead's 1-4 kHz, in total */
constexpr double kCompThresholdDb = 4.0;
constexpr double kCompRatioMin = 1.5, kCompRatioMax = 4.0;
constexpr double kCompAttackMin = 1.0, kCompAttackMax = 80.0;
constexpr double kCompReleaseMin = 40.0, kCompReleaseMax = 600.0;
constexpr double kCompOutputDownDb = 3.0;
constexpr double kSatDriveDownDb = 6.0;
constexpr double kDeesserThresholdDb = 5.0;
constexpr double kSendClearlyDb = 4.0;
constexpr double kCutCapDb = 9.0;         /* one frequency, every band together (8b.2) */
constexpr double kEps = 1e-6;
constexpr double kResponseRate = 48000.0;

struct Verdict {
	bool ok = true;
	std::string why;
};

inline Verdict yes()
{
	return {};
}
inline Verdict no(std::string why)
{
	return {false, std::move(why)};
}

/* Parameters that change a device's latency or its character (plan S9): never while live. */
inline bool isLatencyParam(const std::string &id)
{
	return id == "lookahead" || id == "character" || id == "model" || id == "mode" || id == "oversampling" ||
	       id == "quality";
}

/* "a3_gain" -> band 2 (0-based), field "gain". Only the A set is automatic. */
inline bool parseEqParam(const std::string &id, int *band, std::string *field)
{
	if (id.size() < 4 || id[0] != 'a' || id[1] < '1' || id[1] > '8' || id[2] != '_')
		return false;
	const std::string f = id.substr(3);
	if (f != "type" && f != "freq" && f != "gain" && f != "q" && f != "on")
		return false;
	if (band)
		*band = id[1] - '1';
	if (field)
		*field = f;
	return true;
}

/* Which kinds of item a mode may carry. */
inline bool whatAllowed(const std::string &what, Mode mode)
{
	if (what == "param")
		return true;
	if (mode == Mode::Build || mode == Mode::BuildLive)
		return what == "volume" || what == "pan" || what == "send" || what == "on";
	if (mode == Mode::Sounds)
		return what == "send";
	return false;
}

/* The parameter whitelist per device type and mode (S5). */
inline bool paramAllowed(const std::string &type, const std::string &id, Mode mode)
{
	if (id.empty())
		return false;
	if (mode == Mode::Build)
		return true;
	if (isLatencyParam(id))
		return false;
	if (mode == Mode::BuildLive)
		return true;
	if (type == "eq8")
		return parseEqParam(id, nullptr, nullptr);
	if (mode == Mode::Tweak) {
		if (type == "compressor")
			return id == "threshold" || id == "ratio" || id == "attack" || id == "release" || id == "output";
		if (type == "saturation")
			return id == "drive" || id == "mix"; /* only ever turned down */
		return false;
	}
	return type == "deesser" && id == "threshold";
}

/* One EQ band as the plan sees it. */
struct EqBand {
	int type = 3; /* the EQ's Shape order: LowCut48, LowCut12, LowShelf, Bell, Notch, HighShelf, HighCut12, HighCut48 */
	double freq = 1000.0;
	double gain = 0.0;
	double q = 0.71;
	bool on = false;
};
using EqBands = std::array<EqBand, 8>;

inline bool hasGain(int type)
{
	return type == 2 || type == 3 || type == 5;
}

/* What the band adds at its peak or shelf, for the gain limit (cuts and notches have no gain). */
inline double effectiveGain(const EqBand &b)
{
	return (b.on && hasGain(b.type)) ? b.gain : 0.0;
}

/* The whole EQ's response at one frequency, in dB. `gainScale` is the EQ's Scale parameter / 100. */
inline double eqResponseDb(const EqBands &bands, double hz, double gainScale = 1.0)
{
	double db = 0.0;
	for (const EqBand &b : bands) {
		if (!b.on)
			continue;
		const dsp::Shape shape = static_cast<dsp::Shape>(std::clamp(b.type, 0, 7));
		const double gain = hasGain(b.type) ? b.gain * gainScale : 0.0;
		std::complex<double> h = 1.0;
		for (int k = 0; k < dsp::bandSections(shape); ++k)
			h *= dsp::bandSection(shape, k, b.freq, b.q, gain, kResponseRate).at(hz, kResponseRate);
		db += 20.0 * std::log10(std::max(std::abs(h), 1e-9));
	}
	return db;
}

/* How far the EQ cuts at a frequency (>= 0). */
inline double cutDepthDb(const EqBands &bands, double hz, double gainScale = 1.0)
{
	return std::max(0.0, -eqResponseDb(bands, hz, gainScale));
}

/* THE GRID RULE (tools/automix/limits.py must mirror it exactly).
   A whole-EQ response check looks at these frequencies, never fewer:
     grid:   hz_k = lo * 2^(k / 48), k = 0, 1, 2 ... up to and including the last hz_k <= hi
             (1/48 octave spacing, starting at `lo`); then `hi` itself if the last step fell short of it.
     bells:  the centre frequency `freq` of EVERY band that is switched on, in the EQ before the plan and in
             the EQ after it, if it lies inside [lo, hi] (a narrow bell peaks at its centre, between grid points).
   The 9 dB cap uses lo = 20 Hz, hi = 20000 Hz (k = 0..478, the last grid point is about 19.9 kHz, then 20000 Hz itself).
   The lead's presence cut uses lo = 1000 Hz, hi = 4000 Hz (k = 0..96, ends exactly at 4000 Hz).
   At each of those frequencies the response of the whole EQ (every band, the Scale parameter applied) is
   evaluated at 48 kHz. */
constexpr int kGridPerOctave = 48;
constexpr double kCapLoHz = 20.0, kCapHiHz = 20000.0;
constexpr double kPresenceLoHz = 1000.0, kPresenceHiHz = 4000.0;

inline std::vector<double> checkFrequencies(const EqBands &before, const EqBands &after, double lo, double hi)
{
	std::vector<double> out;
	for (int k = 0;; ++k) {
		const double hz = lo * std::pow(2.0, static_cast<double>(k) / kGridPerOctave);
		if (hz > hi * (1.0 + 1e-9))
			break;
		out.push_back(hz);
	}
	if (out.empty() || out.back() < hi * (1.0 - 1e-9))
		out.push_back(hi);
	for (const EqBands *set : {&before, &after})
		for (const EqBand &b : *set)
			if (b.on && b.freq >= lo && b.freq <= hi)
				out.push_back(b.freq);
	return out;
}

/* The most the new EQ cuts the lead's 1-4 kHz beyond the old one (>= 0). */
inline double presenceCutDb(const EqBands &before, const EqBands &after, double gainScale = 1.0)
{
	double worst = 0.0;
	for (const double hz : checkFrequencies(before, after, kPresenceLoHz, kPresenceHiHz))
		worst = std::max(worst, eqResponseDb(before, hz, gainScale) - eqResponseDb(after, hz, gainScale));
	return worst;
}

/* The per-band limits (Tweak: plan 3.2; Sounds: 8b.2, where Q is free and the gain limit is "clearly"). */
inline Verdict checkEqBands(const EqBands &before, const EqBands &after, Mode mode)
{
	const double limit = mode == Mode::Sounds ? kEqGainClearly : kEqGainTweak;
	for (size_t i = 0; i < before.size(); ++i) {
		const EqBand &a = before[i], &b = after[i];
		const std::string n = "EQ band " + std::to_string(i + 1);
		if (a.on && b.on) {
			if (a.type != b.type)
				return no(n + ": the shape can't change while it plays");
			if (std::abs(effectiveGain(b) - effectiveGain(a)) > limit + kEps)
				return no(n + ": gain moves more than " + std::to_string(static_cast<int>(limit)) + " dB");
			if (std::abs(std::log2(b.freq / a.freq)) > kEqFreqOctaves + 1e-4)
				return no(n + ": frequency moves more than 1/3 octave");
			if (mode != Mode::Sounds && std::max(b.q / a.q, a.q / b.q) > kEqQFactor + 1e-4)
				return no(n + ": Q changes by more than a factor of 2");
		} else if (!a.on && b.on) {
			/* A free band claimed: any frequency and Q, but it starts small, and only a bell or a shelf in a tweak. */
			if (mode != Mode::Sounds && !hasGain(b.type))
				return no(n + ": only a bell or a shelf can be switched on");
			if (std::abs(effectiveGain(b)) > limit + kEps)
				return no(n + ": a new band starts at most " + std::to_string(static_cast<int>(limit)) + " dB");
		} else if (a.on && !b.on) {
			if (!hasGain(a.type))
				return no(n + ": a filter can't be switched off while it plays");
			if (std::abs(effectiveGain(a)) > limit + kEps)
				return no(n + ": a band with more than " + std::to_string(static_cast<int>(limit)) +
					  " dB can't be switched off");
		}
	}
	return yes();
}

/* Whole-EQ checks that look at the result: the 9 dB cap at any one frequency (Sounds), counting cuts that were
   already there (Build's own resonance cuts), and the lead's 1-4 kHz cut (Tweak and Sounds). Only a frequency the
   plan made deeper than before counts, so an EQ that already cuts hard elsewhere never blocks a small fix. */
inline Verdict checkEqResult(const EqBands &before, const EqBands &after, Mode mode, bool leadRole, double gainScale = 1.0)
{
	if (mode == Mode::Sounds) {
		auto worse = [&](double hz) {
			const double was = cutDepthDb(before, hz, gainScale), now = cutDepthDb(after, hz, gainScale);
			return now > kCutCapDb + 1e-3 && now > was + 0.1;
		};
		for (const double hz : checkFrequencies(before, after, kCapLoHz, kCapHiHz))
			if (worse(hz))
				return no("more than 9 dB of cut at " + std::to_string(static_cast<int>(hz)) + " Hz, all effects together");
	}
	if (leadRole && (mode == Mode::Tweak || mode == Mode::Sounds) &&
	    presenceCutDb(before, after, gainScale) > kLeadPresenceCutDb + 1e-3)
		return no("the lead's 1-4 kHz would be cut by more than 2 dB in total");
	return yes();
}

/* One compressor, saturation or de-esser parameter against the value it has now. */
inline Verdict checkScalar(const std::string &type, const std::string &id, double cur, double next, Mode mode)
{
	if (mode != Mode::Tweak && mode != Mode::Sounds)
		return yes();
	if (type == "compressor") {
		if (id == "threshold" && std::abs(next - cur) > kCompThresholdDb + kEps)
			return no("compressor threshold moves more than 4 dB");
		if (id == "ratio" && (next < kCompRatioMin - kEps || next > kCompRatioMax + kEps))
			return no("compressor ratio must stay between 1.5:1 and 4:1");
		if (id == "attack" && (next < kCompAttackMin - kEps || next > kCompAttackMax + kEps))
			return no("compressor attack must stay between 1 and 80 ms");
		if (id == "release" && (next < kCompReleaseMin - kEps || next > kCompReleaseMax + kEps))
			return no("compressor release must stay between 40 and 600 ms");
		if (id == "output" && (next > cur + kEps || next < cur - kCompOutputDownDb - kEps))
			return no("compressor output only goes down, by at most 3 dB");
	} else if (type == "saturation") {
		if (next > cur + kEps)
			return no("saturation only goes down");
		if (id == "drive" && next < cur - kSatDriveDownDb - kEps)
			return no("saturation drive goes down by at most 6 dB");
	} else if (type == "deesser" && id == "threshold") {
		if (std::abs(next - cur) > kDeesserThresholdDb + kEps)
			return no("de-esser threshold moves more than 5 dB");
	}
	return yes();
}

/* A send to a return, against its value now (a "Sounds..." request: 2 dB "a bit", 4 dB "clearly"). */
inline Verdict checkSend(double cur, double next, Mode mode)
{
	if (mode == Mode::Sounds && std::abs(next - cur) > kSendClearlyDb + kEps)
		return no("a send moves more than 4 dB");
	return yes();
}

/* The bookkeeping of a plan's staged batches (automation.cpp keeps one). A batch has an id that is never reused,
   not even after clear(): a timer that fires for a batch that was cancelled finds no such id and does nothing,
   so it can't commit a later batch that happens to sit at the same place in the list. */
template <class Item> class BatchBook {
public:
	struct Batch {
		uint64_t id = 0;
		double start = 0.0;
		std::vector<Item> items;
		bool done = false;
	};
	/* A new batch; the id to give the timer. */
	uint64_t add(double start)
	{
		batches_.push_back({nextId_, start, {}, false});
		return nextId_++;
	}
	Batch *find(uint64_t id)
	{
		for (Batch &b : batches_)
			if (b.id == id)
				return &b;
		return nullptr;
	}
	/* The batch to commit now: null when it is gone (cancelled) or was already committed. Marks it done. */
	Batch *take(uint64_t id)
	{
		Batch *b = find(id);
		if (!b || b->done)
			return nullptr;
		b->done = true;
		return b;
	}
	/* Cancels everything not committed; ids already given out stay dead. */
	void clear() { batches_.clear(); }
	size_t pendingItems() const
	{
		size_t n = 0;
		for (const Batch &b : batches_)
			if (!b.done)
				n += b.items.size();
		return n;
	}
	size_t size() const { return batches_.size(); }

private:
	std::vector<Batch> batches_;
	uint64_t nextId_ = 1;
};

} // namespace studiomixer::console::planlimits
