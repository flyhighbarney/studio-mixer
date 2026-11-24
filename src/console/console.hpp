/*
Studio Mixer: the Mixing Console, a DAW-style mixer beside OBS's own.

Tracks take an audio input (a mic or line in, desktop audio, an app), run
it through a rack of devices (EQ, Compressor, Limiter, Reverb, Delay,
Utility) in order, then fader, pan, mute and solo, sends to Return tracks,
and out to the Master or another console output. Each output is an OBS
audio source ("Sound Desk · Master", "Sound Desk · Out 2"…) that shows up in
OBS's own Audio Mixer, where it is routed to OBS's tracks like any mic.

How it runs inside OBS: a private composite source (the engine) sits on an
output channel, so OBS's audio thread renders the inputs (its children)
first and lines them up in time; in the engine's audio_render the console
mixes one 1024-frame block and hands it to the output sources with
obs_source_output_audio. The engine itself returns no audio, so nothing is
heard twice. Its state is saved in the scene collection.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QColor>
#include <QStringList>
#include <QObject>
#include <QString>
#include <QTimer>

class QWidget;

#include <obs.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace studiomixer::console {

constexpr int kMaxReturns = 4;
constexpr int kMaxOuts = 4;
constexpr int kMaxRack = 16;
constexpr float kSilentDb = -70.0f; /* a fader or send at or below this is off */

enum class Kind { Track, Return, Out };

/* What a track listens to. */
struct Input {
	/* Saved as numbers: new types go at the end. */
	enum Type { None, Device, Desktop, App, Tone, Asio, Channels, Ext };
	Type type = None;
	/* Ext: "first:count" of the mixer's audio interface (Audio settings),
	   whatever its driver; it follows the interface when that changes. */
	/* device_id, the app's window string, for Asio "first:count" (0-based
	   channel of the audio interface; 1 = mono, 2 = a stereo pair), for
	   Channels "first:count|device_id" (channels of a Windows recording
	   device, shared with other programs). */
	QString device;
	QString label;  /* shown */
	int channels = 0; /* 0 = stereo (1/2), 1 = left only (1), 2 = right only (2) */
};

/* An OBS source held for the console; released on the UI thread. */
struct SourceRef {
	explicit SourceRef(obs_source_t *s) : source(s) {}
	~SourceRef();
	SourceRef(const SourceRef &) = delete;
	SourceRef &operator=(const SourceRef &) = delete;
	obs_source_t *source;
};

/* A strip's live values: written by the UI, read by the audio thread. */
struct StripState {
	std::atomic<float> volumeDb{0.0f};
	std::atomic<float> pan{0.0f}; /* -1 … 1 */
	std::atomic<bool> mute{false};
	std::atomic<bool> solo{false};
	std::array<std::atomic<float>, kMaxReturns> send{};
	std::atomic<int> inputChannels{0};
	std::atomic<bool> tone{false}; /* the test tone instead of a source */
	std::atomic<int> out{0};
	/* Outs: Listen is on while the audio interface plays it (instead of
	   OBS's monitoring device). Kept while the interface is away, so Listen
	   moves back to it when it returns. */
	std::atomic<bool> listen{false};
	/* Meters: the audio thread raises them, the UI takes and clears them. */
	std::atomic<float> peak[2] = {0.0f, 0.0f};

	StripState();

	/* Audio thread only. */
	float buf[2][AUDIO_OUTPUT_FRAMES];
	double gain[2] = {0, 0};
	std::array<double, kMaxReturns> sendGain{};
	std::vector<float> pdc[2];
	size_t pdcPos = 0;
	double tonePhase = 0;
	/* Blocks of digital silence in a row into this strip's rack. */
	int silentBlocks = 0;
	/* The rack's output was digital silence last block (its tails have run out). */
	bool restOut = false;
};

/* One strip as the console edits it (UI thread). */
struct Strip {
	Kind kind = Kind::Track;
	QString id;
	QString name;
	QColor color;
	std::shared_ptr<StripState> state = std::make_shared<StripState>();
	std::vector<std::shared_ptr<dsp::Device>> rack;
	Input input;                      /* tracks */
	std::shared_ptr<SourceRef> source; /* tracks: the input; outs: the OBS output */
};

/* What the audio thread runs: an immutable copy of the console's layout. */
struct Graph {
	struct Node {
		std::shared_ptr<StripState> state;
		std::vector<std::shared_ptr<dsp::Device>> rack;
		std::shared_ptr<SourceRef> source;
	};
	std::vector<Node> tracks, returns, outs;
	/* Each track's rack latency, written by the audio thread (the only one
	   that uses a graph once published); sized when it is made. */
	std::vector<int> latency;
};

class Console : public QObject {
	Q_OBJECT

public:
	static Console *instance();

	/* Built and running (the collection is loaded and the console in use). */
	bool running() const { return engine_ != nullptr; }
	/* Starts the console for this collection if it isn't yet (first open). */
	void ensureRunning();

	std::vector<std::unique_ptr<Strip>> &tracks() { return tracks_; }
	std::vector<std::unique_ptr<Strip>> &returns() { return returns_; }
	std::vector<std::unique_ptr<Strip>> &outs() { return outs_; }
	Strip *strip(Kind kind, int index);
	std::vector<std::unique_ptr<Strip>> &list(Kind kind);
	/* The strip is still part of the console (a pointer kept across an event loop). */
	bool contains(const Strip *strip) const;
	/* A strip by its id (ids are never reused): the same strip after a dialog. */
	Strip *byId(const QString &id);

	/* Structure (each publishes a new graph and emits changed). */
	Strip *addTrack();
	Strip *addReturn();
	Strip *addOut();
	void removeStrip(Kind kind, int index);
	void moveStrip(Kind kind, int from, int to);
	void rename(Strip *strip, const QString &name);
	void setColor(Strip *strip, const QColor &color);
	void setInput(Strip *strip, const Input &input);
	/* type: a built-in ("eq8"…) or "obs:<filter id>" for an OBS audio filter (VST 2…). */
	std::shared_ptr<dsp::Device> addDevice(Strip *strip, const std::string &type, int position = -1);
	std::shared_ptr<dsp::Device> makeDevice(const std::string &type, const Strip *strip) const;
	void removeDevice(Strip *strip, int position);
	void moveDevice(Strip *strip, int from, int to);
	/* After a change: structural ones save the collection soon, values
	   (faders, knobs, on/off) within 30 s. */
	void touched(bool structural = false);

	/* Saving and loading, shared by the scene collection and the presets, so
	   the two never differ: one effect, a strip's rack, the whole desk. */
	static obs_data_t *saveDevice(dsp::Device &device, bool withOn = true);
	static obs_data_array_t *saveRack(const Strip &strip);
	/* The desk as the collection holds it; null while the console isn't running. */
	obs_data_t *saveDesk() const;
	/* Null when the type isn't known here (a plug-in that isn't installed). */
	std::shared_ptr<dsp::Device> loadDevice(obs_data_t *data, const Strip *strip, bool withOn = true) const;

	/* Presets. Each is one change of the desk; false (and why) when refused,
	   with nothing changed. */
	/* The effect at `position` takes the preset's values (same type only). */
	bool applyEffect(Strip *strip, int position, obs_data_t *device, QString *why);
	/* The strip's rack becomes the preset's; types not known here are skipped
	   and named in `skipped`. */
	bool applyRack(Strip *strip, obs_data_array_t *devices, QStringList *skipped, QString *why);
	/* The whole desk becomes the preset's. The outs keep their OBS sources
	   (filters, volume, tracks, monitoring) by position; extra outs are made,
	   outs beyond the preset's are removed. */
	bool applyDesk(obs_data_t *desk, QString *why);

	/* Outs use OBS's own volume and mute, so the console and OBS's mixer agree. */
	float outVolumeDb(const Strip *out) const;
	void setOutVolumeDb(Strip *out, float db);
	bool outMuted(const Strip *out) const;
	void setOutMuted(Strip *out, bool muted);
	/* Listen (Cue): through the audio interface's outputs when one is set
	   for it, else OBS's own monitoring on the out source. */
	bool outMonitored(const Strip *out) const;
	void setOutMonitored(Strip *out, bool on);
	/* The audio interface opened or closed, or Listen's outputs changed:
	   moves each out's Listen between the interface and OBS's monitoring,
	   so whatever was heard is still heard. */
	void listenRouteChanged();
	/* Where Listen goes now, for the window's status line. */
	QString listenRouteText() const;

	/* Choices for a track's input. */
	static std::vector<Input> available(Input::Type type);

	/* Routing guards. A Desktop-audio track records what the speakers play,
	   so with Cue (OBS monitoring) on the same device the console hears
	   itself and feeds back. */
	bool feedbackRisk(const Input &input) const;
	/* Some track would feed back if Cue went on. */
	bool cueRisk() const;
	bool anyCue() const;
	/* OBS sources in OBS's own mixer that already capture this device: its
	   sound would go out twice. Interface inputs (Ext, Channels) count the
	   Mic/Aux-type captures of the same Windows device. */
	static QStringList alsoInObs(const Input &input);
	/* OBS's own active, unmuted recording-device captures of this endpoint
	   ("default" resolved to the device it means). */
	static QStringList obsCapturesOf(const QString &endpointId);
	/* OBS's own Desktop Audio captures that would record Listen through
	   OBS's monitoring device (the stream would get the mix twice). Empty
	   while Listen plays out of the interface instead. */
	QStringList obsDesktopHearingListen() const;
	/* Listen on or off for an out, with every check: refused if a Desktop
	   track would feed back; if OBS's Desktop Audio would record it, asks
	   whether to mute that first. `parent` for the questions. Returns
	   whether Listen is on afterwards. UI thread. */
	bool requestListen(Strip *out, bool on, QWidget *parent);
	/* The out whose OBS source this is. */
	Strip *outFor(obs_source_t *source);

	/* Audio thread (the engine source). */
	bool render(uint32_t mixers, size_t channels, size_t sampleRate);
	/* OBS's last mixed block start, from the raw audio callback: the clock
	   when no track has a source of its own (test tone, effect tails). */
	std::atomic<uint64_t> tickTs{0};
	/* The block being rendered, for devices that hand audio to OBS (hosted filters). */
	std::atomic<uint64_t> blockTs{0};
	void enumChildren(obs_source_enum_proc_t cb, void *param);

	/* Frontend wiring. */
	void onFrontendEvent(int event);
	void onSave(obs_data_t *data, bool saving);

signals:
	void changed();
	void runningChanged(bool running);

private:
	Console();
	void start();
	void stop();
	void buildDefault();
	void load(obs_data_t *data);
	void publish();
	void collect();
	void attachOuts();
	std::shared_ptr<SourceRef> createInputSource(const Input &input, const QString &name);
	std::shared_ptr<SourceRef> findOrCreateOut(const QString &id, const QString &name);
	QString newId(const char *prefix) const;
	static obs_data_t *saveStrip(const Strip &strip);

	std::vector<std::unique_ptr<Strip>> tracks_, returns_, outs_;
	obs_source_t *engine_ = nullptr;
	int engineChannel_ = -1;
	std::vector<int> outChannels_;
	obs_data_t *saved_ = nullptr; /* the collection's console, until it starts */
	bool loaded_ = false;
	/* ensureRunning() came before the collection was ready: start with it. */
	bool startPending_ = false;
	/* Where Listen went at the last listenRouteChanged (false until the
	   first one after a start). */
	bool listenRouted_ = false;
	bool listenVia_ = false;

	/* UI → audio hand-off. pendingMutex_ only guards the swap (the audio
	   thread try-locks it and keeps the old graph if it can't);
	   renderMutex_ is held by a rendering block, and by stop() alone. */
	std::mutex renderMutex_;
	std::mutex pendingMutex_;
	std::shared_ptr<Graph> pending_;
	std::vector<std::shared_ptr<Graph>> trash_; /* under pendingMutex_ */
	std::shared_ptr<Graph> live_;               /* audio thread */
	QTimer trashTimer_;

	std::mutex childMutex_;
	std::vector<obs_source_t *> children_;

	/* Audio thread. */
	uint64_t lastTs_ = 0;
	float sendBuf_[kMaxReturns][2][AUDIO_OUTPUT_FRAMES];
	float outBuf_[kMaxOuts][2][AUDIO_OUTPUT_FRAMES];
	float listenBuf_[2][AUDIO_OUTPUT_FRAMES];
	float pushBuf_[MAX_AUDIO_CHANNELS][AUDIO_OUTPUT_FRAMES];
};

void initConsole();
void shutdownConsole();

} // namespace studiomixer::console
