/*
Studio Mixer: a DAW-style mixing console for OBS Studio. Tracks take any
input (every channel of an ASIO audio interface, a mic or line in, desktop
audio, an app, a test tone), run it through a rack of effects (EQ,
Compressor, Limiter, Reverb, Delay, Gain, VST 2 and VST 3 plug-ins, OBS's
audio filters), then fader, pan, mute, solo and sends to returns, out to
the Master or another output. Each output is an OBS audio source in OBS's
own Audio Mixer. Listen plays through OBS's monitoring device or straight
out of the audio interface.
Copyright (C) 2026 Glad Tidings Media

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 3 of the License, or
(at your option) any later version. (The plugin's own code is GPL-2.0-or-later;
built with Steinberg's ASIO SDK under GPLv3, the plugin as a whole is GPLv3.)

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>
#include <callback/proc.h>

#include "asio/asio-host.hpp"
#include "wasapi/channel-capture.hpp"
#include "analysis/analyzer.hpp"
#include "console/automation.hpp"
#include "console/console.hpp"
#include "console/console-window.hpp"
#include "mixer-style.hpp"
#include "hub.hpp"
#include "presets/remote.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return obs_module_text("Description");
}

namespace {

using studiomixer::console::Console;
using studiomixer::console::ConsoleWindow;
using studiomixer::console::Strip;

/* Studio UI's top bar and layouts reach the console through these, so
   neither plugin needs the other. */
void procSetOpen(void *, calldata_t *cd)
{
	if (ConsoleWindow *window = ConsoleWindow::existing())
		window->setOpen(calldata_bool(cd, "open"));
}

void procIsOpen(void *, calldata_t *cd)
{
	ConsoleWindow *window = ConsoleWindow::existing();
	calldata_set_bool(cd, "open", window && window->isOpen());
}

void procEnsureRunning(void *, calldata_t *)
{
	Console::instance()->ensureRunning();
}

/* Studio UI's Audio Mixer: the headphones on a Sound Desk output go through
   the console's own Listen, with its checks and its route (the interface's
   outputs or OBS's monitoring). */
void procListen(void *, calldata_t *cd)
{
	auto *source = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
	Strip *out = Console::instance()->outFor(source);
	QWidget *parent = static_cast<QWidget *>(obs_frontend_get_main_window());
	calldata_set_bool(cd, "listening", out && Console::instance()->requestListen(out, calldata_bool(cd, "on"), parent));
}

void procIsListening(void *, calldata_t *cd)
{
	Strip *out = Console::instance()->outFor(static_cast<obs_source_t *>(calldata_ptr(cd, "source")));
	calldata_set_bool(cd, "known", out != nullptr);
	calldata_set_bool(cd, "listening", out && Console::instance()->outMonitored(out));
}

void toolsOpen(void *)
{
	ConsoleWindow::instance()->setOpen(true);
}

} // namespace

bool obs_module_load(void)
{
	Hub::instance()->start();
	studiomixer::loadFonts();
	studiomixer::installPointer();

	studiomixer::console::initConsoleWindow();
	studiomixer::console::initConsole();
	studiomixer::console::initAutomation();

	proc_handler_t *ph = obs_get_proc_handler();
	proc_handler_add(ph, "void studio_mixer_set_open(in bool open)", procSetOpen, nullptr);
	proc_handler_add(ph, "void studio_mixer_is_open(out bool open)", procIsOpen, nullptr);
	proc_handler_add(ph, "void studio_mixer_ensure_running()", procEnsureRunning, nullptr);
	proc_handler_add(ph, "void studio_mixer_listen(in ptr source, in bool on, out bool listening)", procListen, nullptr);
	proc_handler_add(ph, "void studio_mixer_is_listening(in ptr source, out bool known, out bool listening)",
			 procIsListening, nullptr);
	obs_frontend_add_tools_menu_item(obs_module_text("Tools.Open"), toolsOpen, nullptr);

	QObject::connect(Hub::instance(), &Hub::frontendEvent, Hub::instance(), [](int event) {
		if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING)
			studiomixer::console::openSavedInterface();
		else if (event == OBS_FRONTEND_EVENT_EXIT) {
			studiomixer::presets::unregisterRemote();
			studiomixer::analysis::shutdown();
			studiomixer::asio::Host::instance()->close();
		}
	});

	obs_log(LOG_INFO, "plugin loaded (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_post_load(void)
{
	/* obs-websocket may load after this plugin: its vendor API only now. */
	studiomixer::presets::registerRemote();
}

void obs_module_unload(void)
{
	studiomixer::asio::Host::instance()->close();
	studiomixer::channels::shutdown();
	studiomixer::console::shutdownAutomation();
	studiomixer::console::shutdownConsole();
	Hub::instance()->stop();
	obs_log(LOG_INFO, "plugin unloaded");
}
