/*
Studio Mixer: requests through obs-websocket (vendor "studio-mixer"), for the
tests and for remote tools such as a Stream Deck: read and set the whole
desk, save, load, list and remove presets, set an effect's value. Each runs
on OBS's UI thread and asks no questions. obs-websocket is OBS's own remote
control, with its own password, so this reaches nothing it couldn't already.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

namespace studiomixer::presets {

/* After every module has loaded (obs-websocket may load after us). */
void registerRemote();
/* At OBS_FRONTEND_EVENT_EXIT, while obs-websocket is still there. */
void unregisterRemote();

} // namespace studiomixer::presets
