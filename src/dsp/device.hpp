/*
Studio Mixer: audio devices for the Mixing Console (EQ, compressor,
limiter, reverb, delay, utility). Plain C++, no OBS, so a test program can
run them offline through audio-lab's measurements.
Designs come from published DSP only; see audio-lab/devices/<device>/README.md.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace studiomixer::dsp {

constexpr double kPi = 3.14159265358979323846;

inline double dbToGain(double db)
{
	return std::pow(10.0, db / 20.0);
}

inline double gainToDb(double gain)
{
	return 20.0 * std::log10(gain > 1e-12 ? gain : 1e-12);
}

/* One-pole coefficient for a time constant in seconds. */
inline double onePole(double seconds, double sampleRate)
{
	return seconds > 0.0 ? std::exp(-1.0 / (seconds * sampleRate)) : 0.0;
}

enum class Scale { Linear, Log, Enum, Toggle };

/* What the UI needs to draw and store a parameter. Values are in the unit
   shown (dB, Hz, ms, %, ratio); enums and toggles are 0, 1, 2… */
struct ParamInfo {
	std::string id;   /* saved in the scene collection: never rename */
	std::string name; /* shown */
	double min;
	double max;
	double def;
	std::string unit;
	Scale scale = Scale::Linear;
	std::vector<std::string> choices = {};
	/* Shown in the device's compact rack view. */
	bool main = false;
};

/* A stereo audio device. The UI thread sets parameters; the audio thread
   picks them up at the start of a block with try_lock, so it never waits.
   process() works in place on two float channels. */
class Device {
public:
	virtual ~Device() = default;

	virtual const char *type() const = 0;
	virtual const std::vector<ParamInfo> &params() const = 0;

	/* UI thread. */
	void prepare(double sampleRate);
	void set(size_t index, double value);
	double get(size_t index) const;
	int find(const std::string &id) const;
	void setOn(bool on) { on_.store(on); }
	bool on() const { return on_.load(); }
	/* State beyond the parameters (a hosted plug-in's), as text; saved with
	   the console. UI thread. */
	virtual std::string saveExtra() { return {}; }
	virtual void loadExtra(const std::string &) {}
	/* Samples of delay the device adds; the console lines tracks up with it. */
	int latency() const { return latency_.load(); }

	/* Audio thread. */
	void process(float *left, float *right, int frames);

	/* Read by the UI for meters (device-defined: gain reduction in dB, …). */
	std::atomic<float> meter[2] = {0.0f, 0.0f};

protected:
	/* Audio thread, when values changed; also once after prepare. */
	virtual void update(const std::vector<double> &values) = 0;
	virtual void render(float *left, float *right, int frames) = 0;
	/* UI thread, before the device is used: allocate here. */
	virtual void onPrepare() {}
	/* Audio thread, when the device is switched back on: forget the audio
	   it held (delay lines, envelopes) so nothing stale plays. No allocation. */
	virtual void onReset() {}
	void setLatency(int samples) { latency_.store(samples); }
	void initValues();

	double sampleRate_ = 48000.0;

private:
	std::vector<double> ui_;      /* UI copy */
	std::vector<double> pending_; /* under mutex_ */
	std::vector<double> live_;    /* audio thread */
	mutable std::mutex mutex_;
	std::atomic<uint32_t> version_{1};
	uint32_t seen_ = 0;
	std::atomic<bool> on_{true};
	std::atomic<int> latency_{0};
	/* Keeps an off device's latency, so switching it off doesn't shift the
	   track against the others. */
	std::vector<float> bypass_[2];
	size_t bypassPos_ = 0;
	bool wasOn_ = true; /* audio thread */
};

/* "eq8", "compressor", "limiter", "reverb", "delay", "utility". */
std::unique_ptr<Device> createDevice(const std::string &type);
/* Shown in the Add menu, in this order. */
const std::vector<std::pair<std::string, std::string>> &deviceTypes();

} // namespace studiomixer::dsp
