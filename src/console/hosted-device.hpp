/*
Church Control: a console device that runs someone else's processing: an
OBS audio filter (VST 2 through OBS's own host, noise suppression…) or a
VST 3 plug-in. The rack and device windows draw them all the same way.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QString>

class QWidget;

namespace church::console {

class HostedDevice : public dsp::Device {
public:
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
};

} // namespace church::console
