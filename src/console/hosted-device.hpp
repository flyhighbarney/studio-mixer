/*
Studio Mixer: a console device that runs someone else's processing: an
OBS audio filter (VST 2 through OBS's own host, noise suppression…) or a
VST 3 plug-in. The rack and device windows draw them all the same way.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QString>

class QWidget;

namespace studiomixer::console {

class HostedDevice : public dsp::Device {
public:
	/* Someone else's code can't be rendered twice in a block, so switching it
	   on or off is instant, and its latency reports jitter or change mid-
	   stream: the console lines up with a change only when it holds. */
	bool alwaysProcesses() const override { return false; }
	bool latencyJitters() const override { return true; }
	/* What hosts it: "VST 2.x Plug-in", "VST 3 plug-in", an OBS filter's name. */
	virtual QString typeName() const = 0;
	/* The plug-in it runs, or empty while none is chosen. */
	virtual QString detail() const = 0;
	/* A plug-in host (choose a plug-in, open its window), not an OBS filter
	   with a settings dialog. */
	virtual bool isPlugin() const = 0;
	/* Choose the plug-in, or the filter's settings. UI thread. */
	virtual void openSettings(QWidget *parent) = 0;
	/* The plug-in's own window. UI thread. */
	virtual void openInterface(QWidget *parent) = 0;
	/* A line for its device window. */
	virtual QString note() const = 0;
	/* What identifies the plug-in it runs, the same on every PC and in every
	   language (a VST 3 class id, a VST 2 file name); empty while none is
	   chosen. Presets of one plug-in are filed under it. */
	virtual QString presetIdentity() const = 0;
};

/* Held while someone else's code runs on the UI thread (a plug-in loading):
   it may run a native modal loop that still delivers Qt's posted events and
   timers. Remote requests that change the desk wait until none is held
   (presets/remote.cpp). UI thread only. */
struct ForeignCall {
	ForeignCall() { ++depth(); }
	~ForeignCall() { --depth(); }
	ForeignCall(const ForeignCall &) = delete;
	ForeignCall &operator=(const ForeignCall &) = delete;
	static int &depth()
	{
		static int d = 0;
		return d;
	}
};

} // namespace studiomixer::console
