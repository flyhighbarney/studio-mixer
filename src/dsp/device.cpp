/*
Studio Mixer: the device base (thread hand-off, bypass, registry).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "device.hpp"

#include "air.hpp"
#include "compressor.hpp"
#include "deesser.hpp"
#include "dyneq.hpp"
#include "saturation.hpp"
#include "delay.hpp"
#include "eq8.hpp"
#include "gate.hpp"
#include "imager.hpp"
#include "resonance.hpp"
#include "denoise.hpp"
#include "tape.hpp"
#include "limiter.hpp"
#include "reverb.hpp"
#include "utility.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {
constexpr size_t kBypassSize = 8192; /* > the longest latency any device reports; a power of two */
constexpr size_t kBypassMask = kBypassSize - 1;
constexpr double kFadeSeconds = 0.015;   /* on/off crossfade */
constexpr double kSettleSeconds = 0.030; /* a switched-on effect runs this long (plus its latency) before the fade-in */
constexpr int kHostedJumpSamples = 32;   /* a hosted latency change this big is acted on at once */
constexpr double kHostedHoldSeconds = 0.5;
} // namespace

void Device::initValues()
{
	if (!ui_.empty())
		return;
	const auto &info = params();
	ui_.resize(info.size());
	for (size_t i = 0; i < info.size(); ++i)
		ui_[i] = info[i].def;
	pending_ = ui_;
	live_ = ui_;
}

void Device::prepare(double sampleRate)
{
	initValues();
	sampleRate_ = sampleRate;
	for (auto &buffer : bypass_)
		buffer.assign(kBypassSize, 0.0f);
	for (int ch = 0; ch < 2; ++ch) {
		dry_[ch].assign(kMaxChunk, 0.0f);
		proc_[ch].assign(kMaxChunk, 0.0f);
	}
	bypassPos_ = 0;
	started_ = false; /* the first block decides on or off without a fade */
	onPrepare();
	/* The audio thread runs update() on its first block. */
	version_.fetch_add(1);
}

void Device::set(size_t index, double value)
{
	initValues();
	if (index >= ui_.size())
		return;
	if (!std::isfinite(value))
		return; /* NaN or infinity is never a setting: the old value stays */
	const ParamInfo &info = params()[index];
	value = std::clamp(value, info.min, info.max);
	if (info.scale == Scale::Enum || info.scale == Scale::Toggle)
		value = std::round(value);
	ui_[index] = value;
	std::lock_guard<std::mutex> lock(mutex_);
	pending_[index] = value;
	version_.fetch_add(1);
}

void Device::setMany(const std::vector<std::pair<size_t, double>> &values)
{
	initValues();
	if (values.empty())
		return;
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &item : values) {
		const size_t index = item.first;
		if (index >= ui_.size() || !std::isfinite(item.second))
			continue; /* (a value that isn't a number keeps the old one) */
		const ParamInfo &info = params()[index];
		double value = std::clamp(item.second, info.min, info.max);
		if (info.scale == Scale::Enum || info.scale == Scale::Toggle)
			value = std::round(value);
		ui_[index] = value;
		pending_[index] = value;
	}
	version_.fetch_add(1);
}

double Device::get(size_t index) const
{
	if (index < ui_.size())
		return ui_[index];
	return index < params().size() ? params()[index].def : 0.0;
}

int Device::find(const std::string &id) const
{
	const auto &info = params();
	for (size_t i = 0; i < info.size(); ++i)
		if (info[i].id == id)
			return static_cast<int>(i);
	return -1;
}

void Device::setOnWarm()
{
	warmStart_.store(true);
	on_.store(true);
}

void Device::setOnNow(bool on)
{
	on_.store(on);
	snap_.store(true);
}

void Device::retire(bool retired, bool snap)
{
	retired_.store(retired);
	if (snap)
		snap_.store(true);
}

/* A hosted plug-in's latency, lined up only when a change holds (audio thread). */
int Device::hostedLatency(int raw, int frames)
{
	if (!hostedInit_) {
		hostedInit_ = true;
		hostedApplied_ = hostedCandidate_ = raw;
		hostedHeld_ = 0;
		return raw;
	}
	if (raw == hostedApplied_) {
		hostedHeld_ = 0;
		hostedCandidate_ = raw;
		return hostedApplied_;
	}
	if (raw != hostedCandidate_) {
		hostedCandidate_ = raw;
		hostedHeld_ = 0;
	}
	hostedHeld_ += frames;
	if (std::abs(raw - hostedApplied_) > kHostedJumpSamples ||
	    hostedHeld_ >= static_cast<int>(kHostedHoldSeconds * sampleRate_)) {
		hostedApplied_ = raw;
		hostedHeld_ = 0;
	}
	return hostedApplied_;
}

/* Replaces anything that isn't a number with 0; true when it found some. */
static bool scrub(float *x, int n)
{
	bool bad = false;
	for (int i = 0; i < n; ++i)
		if (!std::isfinite(x[i])) {
			x[i] = 0.0f;
			bad = true;
		}
	return bad;
}

/* A sample that isn't a number must never get into an effect's state (every
   filter and envelope would stay NaN for good) or out of it into the rest of
   the rack. The input is cleaned before it is used; if an effect still makes
   one, its output is cleaned and the effect forgets its state (onReset), at
   the start of the next block. No allocation, no lock. */
void Device::process(float *left, float *right, int frames)
{
	if (poisoned_) {
		poisoned_ = false;
		onReset();
	}
	scrub(left, frames);
	scrub(right, frames);
	processBlock(left, right, frames);
	const bool a = scrub(left, frames), b = scrub(right, frames);
	if (a || b)
		poisoned_ = true;
}

void Device::processBlock(float *left, float *right, int frames)
{
	bool changed = false;
	const uint32_t version = version_.load();
	if (version != seen_ && mutex_.try_lock()) {
		/* Same size every time, so the copy doesn't allocate. */
		std::copy(pending_.begin(), pending_.end(), live_.begin());
		seen_ = version_.load();
		mutex_.unlock();
		changed = true;
	}
	if (changed)
		update(live_);

	const int raw = latency_.load();
	effLat_ = std::clamp(latencyJitters() ? hostedLatency(raw, frames) : raw, 0, static_cast<int>(kBypassSize) - 1);

	if (dry_[0].empty()) { /* never prepared: no bypass to fade through */
		if (on_.load() && !retired_.load())
			render(left, right, frames);
		return;
	}

	const bool want = on_.load() && !retired_.load();
	const bool snap = snap_.exchange(false);
	if (!started_ || snap) {
		/* First block, or told to switch at once: no fade. A warm start is
		   the one case that begins in bypass even though it is wanted on. */
		const bool warmStart = warmStart_.exchange(false) && !snap;
		started_ = true;
		phase_ = Phase::Steady;
		mix_ = want && !warmStart ? 1.0f : 0.0f;
		if (snap && want)
			onReset();
	}

	if (!alwaysProcesses()) {
		/* Can't render twice in a block: an instant switch. */
		const bool isOn = mix_ >= 1.0f;
		if (want != isOn) {
			mix_ = want ? 1.0f : 0.0f;
			if (want)
				onReset();
		}
		phase_ = Phase::Steady;
	} else {
		switch (phase_) {
		case Phase::Steady:
			if (want && mix_ < 1.0f) {
				onReset(); /* only here: never reset in the middle of a fade */
				warm_ = effLat_ + static_cast<int>(kSettleSeconds * sampleRate_);
				phase_ = Phase::Warm;
			} else if (!want && mix_ >= 1.0f) {
				phase_ = Phase::Fading;
				fadeUp_ = false;
			}
			break;
		case Phase::Warm:
			if (!want)
				phase_ = Phase::Steady; /* mix_ is 0: stays off */
			break;
		case Phase::Fading:
			fadeUp_ = want; /* turns around where it is */
			break;
		}
	}

	int done = 0;
	while (done < frames) {
		const int n = std::min(frames - done, kMaxChunk);
		processChunk(left + done, right + done, n);
		done += n;
	}
	fadedOut_.store(phase_ == Phase::Steady && mix_ <= 0.0f);
}

void Device::processChunk(float *left, float *right, int n)
{
	float *io[2] = {left, right};
	const int lat = effLat_;
	const bool steadyOn = phase_ == Phase::Steady && mix_ >= 1.0f;

	/* The input goes into the delay line every block, and the bypass signal
	   (the input `lat` samples back) is read when it is needed. */
	for (int ch = 0; ch < 2; ++ch) {
		float *ring = bypass_[ch].data();
		size_t p = bypassPos_;
		if (steadyOn) {
			for (int i = 0; i < n; ++i) {
				ring[p] = io[ch][i];
				p = (p + 1) & kBypassMask;
			}
		} else {
			float *dry = dry_[ch].data();
			for (int i = 0; i < n; ++i) {
				ring[p] = io[ch][i];
				dry[i] = ring[(p + kBypassSize - static_cast<size_t>(lat)) & kBypassMask];
				p = (p + 1) & kBypassMask;
			}
		}
	}
	bypassPos_ = (bypassPos_ + static_cast<size_t>(n)) & kBypassMask;

	if (steadyOn) {
		render(left, right, n);
		return;
	}
	if (phase_ == Phase::Steady) { /* off */
		if (lat > 0)
			for (int ch = 0; ch < 2; ++ch)
				std::copy(dry_[ch].begin(), dry_[ch].begin() + n, io[ch]);
		return;
	}

	/* Warm or fading: the effect runs on a copy of the input. */
	for (int ch = 0; ch < 2; ++ch)
		std::copy(io[ch], io[ch] + n, proc_[ch].begin());
	render(proc_[0].data(), proc_[1].data(), n);

	if (phase_ == Phase::Warm) {
		for (int ch = 0; ch < 2; ++ch)
			std::copy(dry_[ch].begin(), dry_[ch].begin() + n, io[ch]);
		warm_ -= n;
		if (warm_ <= 0) {
			phase_ = Phase::Fading;
			fadeUp_ = true;
			mix_ = 0.0f;
		}
		return;
	}

	const float step = static_cast<float>(1.0 / (kFadeSeconds * sampleRate_));
	const float goal = fadeUp_ ? 1.0f : 0.0f;
	float m = mix_;
	for (int i = 0; i < n; ++i) {
		if (m < goal)
			m = std::min(goal, m + step);
		else if (m > goal)
			m = std::max(goal, m - step);
		for (int ch = 0; ch < 2; ++ch)
			io[ch][i] = dry_[ch][static_cast<size_t>(i)] * (1.0f - m) + proc_[ch][static_cast<size_t>(i)] * m;
	}
	mix_ = m;
	if (m == goal)
		phase_ = Phase::Steady;
}

std::unique_ptr<Device> createDevice(const std::string &type)
{
	if (type == "eq8")
		return std::make_unique<Eq8>();
	if (type == "compressor")
		return std::make_unique<Compressor>();
	if (type == "limiter")
		return std::make_unique<Limiter>();
	if (type == "reverb")
		return std::make_unique<Reverb>();
	if (type == "delay")
		return std::make_unique<Delay>();
	if (type == "utility")
		return std::make_unique<Utility>();
	if (type == "air")
		return std::make_unique<Air>();
	if (type == "saturation")
		return std::make_unique<Saturation>();
	if (type == "dyneq")
		return std::make_unique<DynEq>();
	if (type == "deesser")
		return std::make_unique<DeEsser>();
	if (type == "gate")
		return std::make_unique<Gate>();
	if (type == "imager")
		return std::make_unique<Imager>();
	if (type == "resonance")
		return std::make_unique<Resonance>();
	if (type == "tape")
		return std::make_unique<Tape>();
	if (type == "denoise")
		return std::make_unique<Denoise>();
	return nullptr;
}

const std::vector<std::pair<std::string, std::string>> &deviceTypes()
{
	static const std::vector<std::pair<std::string, std::string>> types = {
		{"eq8", "EQ"},           {"compressor", "Compressor"}, {"limiter", "Limiter"},
		{"reverb", "Reverb"},    {"delay", "Delay"},           {"utility", "Gain"},
		{"air", "Air"},          {"saturation", "Saturation"}, {"dyneq", "Dynamic EQ"},
		{"deesser", "De-esser"},  {"gate", "Gate"},             {"imager", "Imager"},
		{"resonance", "Resonance"}, {"tape", "Tape"},         {"denoise", "Denoise"},
	};
	return types;
}

} // namespace studiomixer::dsp
