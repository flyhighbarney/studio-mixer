/*
Studio Mixer: every channel of a Windows recording device as a track of its
own, in shared mode, so the audio interface keeps working in the DAW at the
same time. OBS's own Audio Input Capture mixes a 4-channel device (an
audio interface's In 1-4) down to stereo; this splits it: In 1, In 2, the
pair In 3/4.

One capture per device, opened when its first track needs it and closed
after its last. Each runs on its own thread (event-driven WASAPI, "Pro
Audio" priority), splits the device's interleaved samples into channels and
hands each subscribed input its channels with obs_source_output_audio,
timestamped with the device's own clock (QPC, the clock OBS uses).
If the device goes away (unplugged, its format changed), the thread tries
again every second.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QString>

#include <obs.h>

#include <vector>

namespace studiomixer::channels {

/* A recording device as the input menu shows it. */
struct DeviceInfo {
	QString id;   /* the endpoint id OBS's own capture uses as device_id */
	QString name; /* "Microphone (UMC404HD 192k)" */
	int channels = 0;
	/* More than two inputs on a plug-in (USB, Thunderbolt…) device that
	   isn't a webcam, headset or microphone array: an audio interface. */
	bool isInterface = false;
};

/* Active recording devices, with their channel count in shared mode, audio
   interfaces first. Cached: Windows tells us when devices come, go or change,
   and only then is the list read again. UI thread. */
std::vector<DeviceInfo> devices();

/* The endpoint id Windows uses for "Default": recording (capture) or playback. */
QString defaultEndpoint(bool capture);

/* Resolves OBS's "default" (or an empty device_id) to that endpoint's id. */
QString resolveDevice(const QString &deviceId, bool capture);

/* The OBS source type that a console track uses for one or two channels of
   a device (settings: device_id, first (0-based), count 1 or 2). */
constexpr const char *kInputId = "studio_device_channels";
void registerInputSource();

/* For the audio interface's own inputs (Ext. In): `source` gets channel
   `first` (and the next, when `count` is 2) of `deviceId`, until unsubscribed.
   Subscribing again moves it. Any thread but the capture's. */
void subscribe(const QString &deviceId, obs_source_t *source, int first, int count);
void unsubscribe(obs_source_t *source);

/* Stops every capture (OBS is closing). */
void shutdown();

} // namespace studiomixer::channels
