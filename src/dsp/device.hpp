/*
Studio Mixer: audio devices for the Mixing Console (EQ, compressor,
limiter, reverb, delay, utility). Plain C++, no OBS, so a test program can
run them offline through offline measurement tools.
Designs come from published DSP only; see the clean-room design notes (published DSP only).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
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
   process() works in place on two float channels.

   On and off never jump. The input is written into a delay line every block
   (so bypass is always lined up with the effect's own latency), and
   switching is a 15 ms crossfade between the effect and that bypass. When it
   switches on, the effect first runs warm on the live input (its latency and
   a settle time, output discarded) and then fades in; a switch back in the
   middle of a fade just turns around, nothing is reset. */
class Device {
public:
	virtual ~Device() = default;

	virtual const char *type() const = 0;
	virtual const std::vector<ParamInfo> &params() const = 0;

	/* UI thread. */
	void prepare(double sampleRate);
	void set(size_t index, double value);
	/* Several parameters in one go: one lock, one version bump, so the audio
	   thread sees all of them together or none (never a half-set effect). */
	void setMany(const std::vector<std::pair<size_t, double>> &values);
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
	/* The latency the console lines up with: the same, except that a hosted
	   plug-in's jittery reports are acted on only when they hold for 500 ms
	   or differ by more than 32 samples. Audio thread, after process(). */
	int effectiveLatency() const { return effLat_; }

	/* A counter the operator's touches bump (a parameter, on/off), so an
	   automatic run can tell that a person has been at this effect. The
	   console and the automation layer call bumpGeneration from operator
	   paths; set() and setMany() don't bump it. */
	uint32_t generation() const { return generation_.load(); }
	void bumpGeneration() { generation_.fetch_add(1); }

	/* False for devices that can't render twice in one block (a hosted
	   plug-in): they switch at once instead of crossfading. */
	virtual bool alwaysProcesses() const { return true; }
	/* True for devices whose reported latency jitters or changes mid-stream. */
	virtual bool latencyJitters() const { return false; }
	/* Added harmonics against the output, in dB (Saturation), or NaN for a
	   device that doesn't measure it. Read from the UI thread. */
	virtual float distortionDb() const { return NAN; }

	/* On, with the warm-up before the fade-in even if it is the first block
	   (a new effect added to a rack that is playing). */
	void setOnWarm();
	/* On or off at once, with no fade, at the start of the next block (a
	   rack that is resting: nothing is playing, so nothing can click). */
	void setOnNow(bool on);
	/* Being taken out of (or moved within) the rack: fades to bypass without
	   touching on(); retired(false) fades it back in (warm). `snap` makes it
	   immediate. UI thread. */
	void retire(bool retired, bool snap = false);
	/* The audio thread has finished fading out (it is in bypass for good).
	   Stays false for a device the audio thread has never run. */
	bool fadedOut() const { return fadedOut_.load(); }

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
	/* The block length the next render() call will get is at most this. */
	static constexpr int kMaxChunk = 4096;

	double sampleRate_ = 48000.0;

private:
	std::vector<double> ui_;      /* UI copy */
	std::vector<double> pending_; /* under mutex_ */
	std::vector<double> live_;    /* audio thread */
	mutable std::mutex mutex_;
	std::atomic<uint32_t> version_{1};
	uint32_t seen_ = 0;
	std::atomic<bool> on_{true};
	std::atomic<bool> retired_{false};
	std::atomic<bool> warmStart_{false};
	std::atomic<bool> snap_{false};
	std::atomic<bool> fadedOut_{false};
	std::atomic<int> latency_{0};
	std::atomic<uint32_t> generation_{0};
	/* The input, written every block: bypass reads it `latency` samples back,
	   so an off (or fading) device never shifts the track against the others. */
	std::vector<float> bypass_[2];
	size_t bypassPos_ = 0;
	/* Audio thread. */
	void processBlock(float *left, float *right, int frames);
	void processChunk(float *left, float *right, int n);
	int hostedLatency(int raw, int frames);
	enum class Phase { Steady, Warm, Fading };
	Phase phase_ = Phase::Steady;
	float mix_ = 1.0f; /* 1 = all effect, 0 = all bypass */
	bool fadeUp_ = false;
	bool started_ = false;
	bool poisoned_ = false; /* the last output had a non-number: reset before the next block */
	int warm_ = 0;
	int effLat_ = 0;
	int hostedApplied_ = 0, hostedCandidate_ = 0, hostedHeld_ = 0;
	bool hostedInit_ = false;
	std::vector<float> dry_[2], proc_[2];
};

/* "eq8", "compressor", "limiter", "reverb", "delay", "utility", "air", "saturation", "dyneq", "deesser",
   "gate", "imager", "resonance", "tape", "denoise". */
std::unique_ptr<Device> createDevice(const std::string &type);
/* Shown in the Add menu, in this order. */
const std::vector<std::pair<std::string, std::string>> &deviceTypes();

} // namespace studiomixer::dsp
