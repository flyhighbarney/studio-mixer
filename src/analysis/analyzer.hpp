/*
Studio Mixer: the Analyzer. What each track's input sounds like before its
rack, for Auto EQ (tools/automix) and anyone else through obs-websocket:
a 1/6-octave spectrum, loudness (ITU-R BS.1770: momentary and short-term),
the peak, whether the track is playing, and a long average of the spectrum
over the time it was playing.

The audio thread only copies samples into each strip's tap (StripState),
and only while someone has asked in the last few seconds. Everything else
runs here, on the UI thread, ten times a second.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <obs-data.h>

#include <atomic>
#include <vector>

namespace studiomixer::analysis {

/* The audio thread fills the taps while this is set. */
inline std::atomic<bool> tapping{false};

/* Band centres: 1/6 octave, 1 kHz · 2^(k/6), about 25 Hz to 18 kHz. */
const std::vector<double> &bandCentres();

/* Starts the Analyzer (or keeps it running) for the next seconds. Each
   GetAnalysis calls it; with nobody asking, it stops and costs nothing. */
void touch();
/* Starts the long averages again (a new soundcheck). */
void resetLong();
/* {"rate", "bands": [Hz…], "gate_lufs", "tracks": [{"index", "id", "name",
   "role", "active", "momentary_lufs", "short_lufs", "peak_db",
   "spectrum": [dB…], "long": [dB…], "long_seconds", and for tracks
   "post_momentary_lufs", "post_short_lufs", "post_peak_db": after the rack,
   before the fader}]}. Values below the
   floor are -120. The first second after a start has little to show. */
void report(obs_data_t *out);
/* The recorder: Autopilot's virtual ears. Records every track for the next
   seconds (post: after its rack, before the fader; else the input) into
   folder, one 32-bit float stereo WAV per track. The desk plays on as it
   was: nothing is heard or changed. Recording runs on the UI thread behind
   the taps, so a stall longer than the tap holds leaves a short gap. With
   outs, each out is recorded as well (what the stream hears), listed with out. */
void startCapture(double seconds, const char *folder, bool post, bool outs = false);
/* {"state": "idle" | "recording" | "done", "seconds", "recorded" (seconds so
   far), "post", "files": [{"id", "name", "role", "path"}]} */
void captureState(obs_data_t *out);
void shutdown();

} // namespace studiomixer::analysis
