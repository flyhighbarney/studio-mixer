/*
Studio Mixer: a VST 3 plug-in as a Mixing Console device. OBS's own host
(obs-vst) loads VST 2 only, so the console hosts VST 3 itself, with
Steinberg's VST 3 SDK (MIT): it scans the system VST3 folders, loads the
plug-in's component, processor and controller, processes stereo 32-bit
float in the console's 1024-frame blocks at OBS's sample rate, reports the
plug-in's latency so the console lines the other tracks up with it, shows
its own window, and saves its state with the console.

Threads: everything that talks to the plug-in's processor setup runs on the
UI thread under host_->lock; the audio thread try-locks it for process()
and plays the dry signal (delayed by the latency) when it can't. Parameter
edits from the plug-in's window reach the processor through a lock-free
queue, and its output parameters (meters) come back the same way.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "hosted-device.hpp"

#include <memory>
#include <string>

namespace studiomixer::console {

constexpr const char *kVst3DeviceType = "vst3";

/* A plug-in picked in the chooser: its module (a .vst3 bundle or file) and
   the effect class in it. */
struct Vst3Choice {
	QString path;
	std::string classId; /* VST3::UID::toString() */
	QString name;
};

class Vst3Device : public HostedDevice {
public:
	/* stripName: for the plug-in window's title. */
	explicit Vst3Device(const QString &stripName);
	~Vst3Device() override;

	const char *type() const override { return kVst3DeviceType; }
	const std::vector<dsp::ParamInfo> &params() const override;
	std::string saveExtra() override;
	void loadExtra(const std::string &json) override;

	QString typeName() const override;
	QString detail() const override;
	bool isPlugin() const override { return true; }
	void openSettings(QWidget *parent) override;
	void openInterface(QWidget *parent) override;
	QString note() const override;
	QString presetIdentity() const override;

	/* The chooser: VST 3 effects in the system folders. False when cancelled. */
	static bool pick(QWidget *parent, Vst3Choice &choice);
	/* Loads the choice in place of the current plug-in; tells the user why
	   when it can't. */
	bool load(const Vst3Choice &choice, QWidget *parent);

	struct Host;

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;
	void onReset() override;

private:
	/* UI thread. open() closes what runs, then loads, restores the given
	   state and activates. */
	bool open(const Vst3Choice &choice, const QByteArray *componentState, const QByteArray *controllerState,
		  QString &error);
	void close();
	/* Bus layout, processing setup and activation; host_->lock held. */
	bool activate(QString &error);
	/* UI thread, a few times a second: the plug-in's meters to its window,
	   restart requests, edits to save. */
	void pump();

	std::unique_ptr<Host> host_;
	QString stripName_;
	double mixTarget_ = 1.0, mix_ = 1.0; /* audio thread */
};

/* Unloads the plug-in modules once no device uses them (at OBS exit). */
void releaseVst3Modules();
/* The volunteer lock: plug-in windows follow the device windows. */
void setVst3EditorsEnabled(bool enabled);

} // namespace studiomixer::console
