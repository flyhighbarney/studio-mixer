/*
Studio Mixer: an OBS audio filter as a Mixing Console device. Above all
the VST 2.x Plug-in filter (OBS's own VST host), and with it any audio
filter OBS has: noise suppression, noise gate, and filters from other
plugins.

How: the device owns a private "carrier" audio source with the filter on
it. Each block, render() pushes the audio into the carrier with
obs_source_output_audio; libobs runs the carrier's filters right there and
hands the result to the carrier's audio capture callback, still inside that
call, which copies it back. So the filter runs on the console's own audio
thread, in rack order, and OBS's code loads the plug-in, draws its window
and saves its state.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "hosted-device.hpp"

#include <obs.h>

#include <string>
#include <utility>
#include <vector>

namespace studiomixer::console {

constexpr const char *kObsDevicePrefix = "obs:";
constexpr const char *kVstFilterId = "vst_filter";

class ObsFilterDevice : public HostedDevice {
public:
	/* filterId: an OBS filter type, e.g. "vst_filter". name: shown in the
	   plug-in's window title (track and device). */
	ObsFilterDevice(const std::string &filterId, const QString &name);
	~ObsFilterDevice() override;

	const char *type() const override { return type_.c_str(); }
	const std::vector<dsp::ParamInfo> &params() const override;
	std::string saveExtra() override;
	void loadExtra(const std::string &json) override;

	const std::string &filterId() const { return id_; }
	bool isVst() const { return id_ == kVstFilterId; }
	/* The filter's type name ("VST 2.x Plug-in"). */
	QString typeName() const override;
	/* What it runs: the VST's file name, or empty. */
	QString detail() const override;
	bool isPlugin() const override { return isVst(); }
	/* OBS's own properties dialog for the filter (choose the plug-in…). */
	void openSettings(QWidget *parent) override;
	/* VST only: the plug-in's own window. */
	void openInterface(QWidget *parent) override;
	QString note() const override;
	QString presetIdentity() const override;

	/* OBS audio filter types the console can host, as (id, name), VST first. */
	static std::vector<std::pair<std::string, QString>> available();

protected:
	void update(const std::vector<double> &values) override;
	void render(float *left, float *right, int frames) override;
	void onPrepare() override;

private:
	static void captured(void *param, obs_source_t *source, const struct audio_data *data, bool muted);

	std::string id_;
	std::string type_;
	obs_source_t *carrier_ = nullptr;
	obs_source_t *filter_ = nullptr;

	/* audio thread */
	std::vector<float> dry_[2], wet_[2];
	/* The dry signal delayed by the filter's latency, so Dry/Wet lines up. */
	std::vector<float> dryRing_[2];
	size_t dryPos_ = 0;
	/* The block time handed to the carrier, and the filter's latency measured
	   from the time it hands back (a filter that buffers returns an earlier
	   block). */
	uint64_t sentTs_ = 0;
	int measured_ = 0;
	bool got_ = false;
	int expect_ = 0;
	double mixTarget_ = 1.0, mix_ = 1.0;
	uint64_t lastTs_ = 0;
};

/* Registers the carrier's source type. */
void registerFilterCarrier();

} // namespace studiomixer::console
