/*
Studio Mixer: the device base (thread hand-off, bypass, registry).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "device.hpp"

#include "compressor.hpp"
#include "delay.hpp"
#include "eq8.hpp"
#include "limiter.hpp"
#include "reverb.hpp"
#include "utility.hpp"

#include <algorithm>

namespace studiomixer::dsp {

namespace {
constexpr size_t kBypassSize = 8192; /* > the longest latency any device reports */
}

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
	bypassPos_ = 0;
	onPrepare();
	/* The audio thread runs update() on its first block. */
	version_.fetch_add(1);
}

void Device::set(size_t index, double value)
{
	initValues();
	if (index >= ui_.size())
		return;
	const ParamInfo &info = params()[index];
	value = std::clamp(value, info.min, info.max);
	if (info.scale == Scale::Enum || info.scale == Scale::Toggle)
		value = std::round(value);
	ui_[index] = value;
	std::lock_guard<std::mutex> lock(mutex_);
	pending_[index] = value;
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

void Device::process(float *left, float *right, int frames)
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

	const bool on = on_.load();
	if (on != wasOn_) {
		wasOn_ = on;
		if (on)
			onReset();
		else
			for (auto &buffer : bypass_)
				std::fill(buffer.begin(), buffer.end(), 0.0f);
	}
	if (on) {
		render(left, right, frames);
		return;
	}
	const int lat = latency_.load();
	if (lat <= 0)
		return;
	float *io[2] = {left, right};
	for (int i = 0; i < frames; ++i) {
		const size_t read = (bypassPos_ + kBypassSize - static_cast<size_t>(lat)) % kBypassSize;
		for (int ch = 0; ch < 2; ++ch) {
			bypass_[ch][bypassPos_] = io[ch][i];
			io[ch][i] = bypass_[ch][read];
		}
		bypassPos_ = (bypassPos_ + 1) % kBypassSize;
	}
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
	return nullptr;
}

const std::vector<std::pair<std::string, std::string>> &deviceTypes()
{
	static const std::vector<std::pair<std::string, std::string>> types = {
		{"eq8", "EQ"},           {"compressor", "Compressor"}, {"limiter", "Limiter"},
		{"reverb", "Reverb"},    {"delay", "Delay"},           {"utility", "Gain"},
	};
	return types;
}

} // namespace studiomixer::dsp
