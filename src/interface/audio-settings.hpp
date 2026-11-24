/*
Studio Mixer: the Audio settings window, laid out like a DAW's audio
preferences. Driver type and device, the driver's own settings (ASIO), the
input config (each pair stereo or two monos), a track for each input, and
where Listen plays.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#pragma once

class QWidget;

namespace studiomixer::audio {

/* Opens it (or brings the open one to the front). */
void showAudioSettings(QWidget *parent);

} // namespace studiomixer::audio
