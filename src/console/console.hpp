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
#include "../dsp/glide.hpp"
#include "../dsp/lineup.hpp"
#include "../dsp/satguard.hpp"

#include <QColor>
#include <QStringList>
#include <QObject>
#include <QString>
#include <QTimer>

class QWidget;

#include <obs.h>

#include "../stems/stem-player.hpp"
#include "copilot-core.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace studiomixer::console {

constexpr int kMaxReturns = 4;
constexpr int kMaxOuts = 4;
constexpr int kMaxRack = 16;
constexpr float kSilentDb = -70.0f; /* a fader or send at or below this is off */

enum class Kind { Track, Return, Out };

/* A strip's controls that glide (setControl). The sends line up with the
   return numbers. */
enum class Control { Volume, Pan, Send0, Send1, Send2, Send3, Mute, Solo };
constexpr int kControlCount = 8;
static_assert(kMaxReturns == 4, "Control::Send0..Send3 are the four returns");

/* What a track listens to. */
struct Input {
	/* Saved as numbers: new types go at the end. */
	/* Stem: a WAV file (device = its path) played from the stem transport. */
	enum Type { None, Device, Desktop, App, Tone, Asio, Channels, Ext, Stem };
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

/* A strip's live values: written by the UI, read by the audio thread.

   Fader, pan and sends glide. The UI sets a target and a rate (volumeTarget,
   volumeRate…) through Console::setControl; only the audio thread owns the
   current value, steps it toward the target every block and publishes it in
   volumeDb, pan and send[] for the UI to read. A direct write to one of
   those (an older caller) counts as an instant move: the glide stops and the
   target follows. */
struct StripState {
	std::atomic<float> volumeDb{0.0f};
	std::atomic<float> pan{0.0f}; /* -1 … 1 */
	std::atomic<bool> mute{false};
	std::atomic<bool> solo{false};
	std::array<std::atomic<float>, kMaxReturns> send{};
	/* Where the glides are going and how fast (dB per second for the fader and
	   the sends, pan units per second for the pan; 0 or less is instant). */
	std::atomic<float> volumeTarget{0.0f}, volumeRate{0.0f};
	std::atomic<float> panTarget{0.0f}, panRate{0.0f};
	std::array<std::atomic<float>, kMaxReturns> sendTarget{}, sendRate{};
	/* Bumped when the operator touches a control (Console::operatorTouched). */
	std::array<std::atomic<uint32_t>, kControlCount> controlGen{};
	/* From the audio thread, for the UI: the rack is longer than the latency
	   budget, and the rack is resting (silent, skipped). */
	std::atomic<bool> overBudget{false};
	std::atomic<bool> resting{false};
	std::atomic<int> inputChannels{0};
	std::atomic<bool> tone{false}; /* the test tone instead of a source */
	std::atomic<int> out{0};
	/* Outs: Listen is on while the audio interface plays it (instead of
	   OBS's monitoring device). Kept while the interface is away, so Listen
	   moves back to it when it returns. */
	std::atomic<bool> listen{false};
	/* Meters: the audio thread raises them, the UI takes and clears them. */
	std::atomic<float> peak[2] = {0.0f, 0.0f};
	/* Its DCAs (tracks): the sum of their offsets, added to the fader, and
	   muted while any of them is. Set by Console::applyDcas (UI thread). */
	std::atomic<float> dcaDb{0.0f};
	std::atomic<bool> dcaMute{false};
	/* The Analyzer's tap (tracks): the input before the rack, filled by the
	   audio thread only while analysis::tapping is set, read behind it by the
	   Analyzer on the UI thread. A ring; tapWritten counts every sample. */
	static constexpr uint64_t kTapSize = 16384;
	std::array<std::atomic<float>, kTapSize> tap[2]{};
	std::atomic<uint64_t> tapWritten{0};
	/* The same after the rack, before the fader (tracks): what the effects
	   made of it, for level rules (the co-pilot) that must hear the chain. */
	std::array<std::atomic<float>, kTapSize> postTap[2]{};
	std::atomic<uint64_t> postWritten{0};
	/* The Copilot (copilot-core.hpp): the rule the UI thread sets, what the
	   audio thread reports back, and its state (audio thread only). Its
	   automatic gain is added to the fader, which stays the operator's. */
	std::atomic<bool> copilotManaged{false}, copilotLead{false}, copilotVocal{false};
	std::atomic<bool> copilotSpeech{false}; /* the Speech label: a mic for one person speaking */
	std::atomic<float> copilotPlace{0.0f};
	std::atomic<float> autoDb{0.0f};
	std::atomic<bool> copilotPlaying{false};
	std::atomic<float> copilotLevel{-120.0f};
	/* A fade time for a new place (0: the table's), and what the audio thread reports back (GetCopilot). */
	std::atomic<float> copilotFadeS{0.0f};
	/* Counters the audio thread compares with what it has seen: a fade_s order (used once) and a rebase order. */
	std::atomic<uint32_t> copilotFadeGen{0}, copilotRebaseGen{0};
	std::atomic<float> copilotTarget{0.0f}, copilotFadeLeft{0.0f};
	std::atomic<bool> copilotFading{false}, copilotRangeHit{false}, copilotSurge{false}, copilotAloneNow{false};
	/* hands_off (AUX, presentation: the engine never moves it), and what the audio thread reports back: warm (20 s
	   of playing since the profile began), the 3 s peak-meter average, the too-loud rule holding it down, the fader
	   the operator raised on purpose, and the set-level reference of the assist profile. */
	std::atomic<bool> copilotHandsOff{false};
	std::atomic<bool> copilotWarm{false}, copilotTooLoud{false}, copilotLoudIntended{false}, copilotRefValid{false};
	std::atomic<float> copilotPeakAvg{-120.0f}, copilotRefDb{0.0f};
	CopilotState copilot;

	StripState();

	/* Audio thread only. */
	float buf[2][AUDIO_OUTPUT_FRAMES];
	double gain[2] = {0, 0};
	/* Outs: the trim's gain at the end of the last block (see Console::setControl). */
	double outTrimGain = 1.0;
	std::array<double, kMaxReturns> sendGain{};
	/* This strip's delay to the latency budget (dsp/lineup.hpp). */
	dsp::LineUp lineUp;
	/* The glides' current values. */
	dsp::GlideSlot volSlot, panSlot;
	std::array<dsp::GlideSlot, kMaxReturns> sendSlot;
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
	/* What the track is ("lead-vocal", "kick"…, analysis/roles.hpp); "" for none. */
	QString role;
	std::shared_ptr<StripState> state = std::make_shared<StripState>();
	std::vector<std::shared_ptr<dsp::Device>> rack;
	Input input;                      /* tracks */
	std::shared_ptr<SourceRef> source; /* tracks: the input; outs: the OBS output */
	std::shared_ptr<const stems::Clip> stem; /* tracks with a Stem input: the file, read */
	/* An effect taken out of the rack (or moved within it) stays in the audio
	   graph, fading to bypass, until it is done (or the rack rests): `rack` is
	   what the person sees, ghosts are what the audio thread still runs.
	   Console only (UI thread). */
	struct Ghost {
		std::shared_ptr<dsp::Device> device;
		std::shared_ptr<dsp::Device> before; /* it sat in front of this one (null: at the end) */
		bool returning = false;              /* a move: it is in `rack` at its new place */
		std::chrono::steady_clock::time_point since;
		std::chrono::steady_clock::time_point doneAt{}; /* when it was first seen faded out (epoch: not yet) */
	};
	std::vector<Ghost> ghosts;
	/* Outs glide through OBS's own source volume from the UI tick. */
	struct OutGlide {
		bool active = false;
		float target = 0.0f, rate = 0.0f;
	} outGlide;
	/* What the UI tick last saw of an out's OBS volume and mute (to tell the
	   operator's touches from its own). */
	bool outSeen = false;
	float outSeenDb = 0.0f;
	bool outSeenMuted = false;
};

/* A DCA: one fader and mute over a group of tracks, chosen by their roles
   (Vocals, BGV, Instruments, Drums, Bass, Guitars, Keyboard, Keys). It never
   moves the tracks' faders: its offset is added on top of theirs, so Auto
   Mix keeps working on the faders and the DCA stays yours. */
struct Dca {
	QString id;
	float db = 0.0f;
	bool mute = false;
};

/* What the audio thread runs: an immutable copy of the console's layout. */
struct Graph {
	struct Node {
		std::shared_ptr<StripState> state;
		std::vector<std::shared_ptr<dsp::Device>> rack;
		std::shared_ptr<SourceRef> source;
		std::shared_ptr<const stems::Clip> stem;
	};
	std::vector<Node> tracks, returns, outs;
	/* Each track's rack latency, written by the audio thread (the only one
	   that uses a graph once published); sized when it is made. */
	std::vector<int> latency;
};

/* The fixed latency budget every strip is lined up to, in milliseconds. */
constexpr double kLatencyBudgetMs = 10.0;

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
	/* A track per stem file (WAV), named from the file, playing from the
	   stem transport. Files that can't be read are skipped and listed in why. */
	std::vector<Strip *> addStemTracks(const std::vector<QString> &files, QString *why = nullptr);
	Strip *addReturn();
	Strip *addOut();
	void removeStrip(Kind kind, int index);
	void moveStrip(Kind kind, int from, int to);
	void rename(Strip *strip, const QString &name);
	void setColor(Strip *strip, const QColor &color);
	void setRole(Strip *strip, const QString &role);
	/* DCAs: all of them, always in this order; the ones without members
	   aren't shown. */
	const std::vector<Dca> &dcas() const { return dcas_; }
	static QString dcaName(const QString &id);
	static bool inDca(const QString &dcaId, const QString &role);
	QStringList dcaMembers(const QString &id) const;
	void setDcaDb(const QString &id, float db);
	void setDcaMute(const QString &id, bool mute);
	void setInput(Strip *strip, const Input &input);
	/* type: a built-in ("eq8"…) or "obs:<filter id>" for an OBS audio filter (VST 2…). */
	std::shared_ptr<dsp::Device> addDevice(Strip *strip, const std::string &type, int position = -1);
	/* The same, made, given its parameters (an object of parameter id to
	   number, or null), prepared and, when `warm`, run warm on the live input
	   before it fades in; `on` false leaves it off. A rack that is resting
	   takes it at once. */
	std::shared_ptr<dsp::Device> addDevice(Strip *strip, const std::string &type, int position, obs_data_t *params,
					       bool on, bool warm);
	std::shared_ptr<dsp::Device> makeDevice(const std::string &type, const Strip *strip) const;
	/* Removing and moving fade the effect to bypass first (the audio graph
	   keeps it a few milliseconds); a resting rack changes at once. */
	void removeDevice(Strip *strip, int position);
	void moveDevice(Strip *strip, int from, int to);
	/* Several structural changes, one publish. Nest freely. */
	void beginBatch();
	void endBatch();

	/* Glides and the operator. setControl is the one write path for faders,
	   pans, sends, mute and solo: glideSeconds 0 is instant, otherwise the
	   control moves there at a steady rate. The Master (outs) glides through
	   OBS's source volume from the UI tick. It never counts as the operator;
	   widgets, MIDI and so on call operatorTouched after (or before) it. */
	void setControl(Strip *strip, Control control, float target, float glideSeconds);
	/* The operator touched a control: its glide stops, its generation is
	   bumped, operatorTouch is emitted. */
	void operatorTouched(Strip *strip, Control control);
	/* The same for an effect (a parameter or its on/off): its glides stop and
	   its generation is bumped. devicePos is its place in the rack. */
	void operatorTouchedDevice(Strip *strip, int devicePos);
	/* An effect was edited from its own window (a hosted plug-in's editor):
	   finds it in the racks and counts it as the operator's touch. UI thread. */
	void deviceEdited(const dsp::Device *device);
	uint32_t controlGeneration(const Strip *strip, Control control) const;
	/* Bumped only when strips or effects are added, removed or moved. */
	uint32_t structureRevision() const { return structure_.load(); }
	/* Ramps an effect's parameters on the UI's 33 ms tick through
	   Device::setMany (each device smooths between the steps itself).
	   Switches and choices jump at the end. Cancelled by an operator touch. */
	void glideDeviceParams(Strip *strip, int devicePos, const std::vector<std::pair<size_t, double>> &targets,
			       float seconds);
	/* Rack latency is over the budget (lined up as far as it reaches). */
	bool overBudget(const Strip *strip) const;
	/* OBS is streaming or recording. */
	bool live() const;
	/* Holds every track's automatic gain still (an Autopilot listen). */
	void setCopilotFrozen(bool frozen) { copilotFrozen_.store(frozen); }
	bool copilotFrozen() const { return copilotFrozen_.load(); }
	/* Role limits for the saturation watchdog: the most distortion
	   (distortionDb) an effect may make, and the most drive its role takes
	   (a large number for roles with no cap). */
	static double distortionLimitDb(const QString &role);
	static double driveCapDb(const QString &role);
	/* The Copilot's real-time engine (copilot-core.hpp), run by the audio
	   thread every block while on. Switched off, each track's automatic gain
	   folds into its fader once, so nothing jumps. */
	void setCopilotOn(bool on) { copilotOn_.store(on); }
	bool copilotOn() const { return copilotOn_.load(); }
	void setCopilotAloneSeconds(double s) { copilotAlone_.store(s); }
	/* The profile (0 engineer, 1 assist) and the phase (0 song, 1 between songs). */
	void setCopilotProfile(int profile) { copilotProfile_.store(profile); }
	int copilotProfile() const { return copilotProfile_.load(); }
	void setCopilotPhase(int phase) { copilotPhase_.store(phase); }
	int copilotPhase() const { return copilotPhase_.load(); }
	/* UI thread: a group of rule changes is written between these two calls (one SetCopilot), and the audio
	   thread takes the whole group in one block, so paired fades start together. */
	void copilotRulesBegin() { copilotSeq_.fetch_add(1, std::memory_order_acq_rel); }
	void copilotRulesEnd() { copilotSeq_.fetch_add(1, std::memory_order_release); }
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
	float outVolumeDb(const Strip *out) const; /* what it plays at: OBS's volume + the desk's trim */
	float outObsDb(const Strip *out) const;    /* OBS's own volume on the out's source (the operator's) */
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
	/* Structure only: strips or effects added, removed, moved, renamed… */
	void changed();
	/* Values only (faders, knobs, on/off, glide steps): nothing to rebuild. */
	void valuesChanged();
	/* The operator touched a control: control is a Control as an int and
	   devicePos is -1, or control is -1 and devicePos is the effect's place. */
	void operatorTouch(QString stripId, int control, int devicePos);
	/* True while any glide is running (the UI refreshes every tick meanwhile). */
	void glidesActive(bool active);
	/* The saturation watchdog turned a drive down. moreThanHalf: it is now
	   under half of what it was. */
	void saturationLowered(QString stripId, double newDriveDb, bool moreThanHalf);
	void runningChanged(bool running);

private:
	Console();
	void tick();
	void stepDeviceGlides();
	void serviceGhosts();
	void watchSaturation(double dt);
	void notifyChanged();
	void bumpStructure() { structure_.fetch_add(1); }
	bool rackResting(const Strip *strip) const;
	/* The graph's rack for a strip: its effects with the ghosts in place. */
	std::vector<std::shared_ptr<dsp::Device>> audioRack(const Strip &strip) const;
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
	/* Each track's DCA offset and mute, from the DCAs and its role. */
	void applyDcas();

	std::vector<std::unique_ptr<Strip>> tracks_, returns_, outs_;
	std::vector<Dca> dcas_ = {{"vocals"}, {"bgv"}, {"instruments"}, {"drums"}, {"bass"},
				  {"guitars"}, {"keyboard"}, {"keys"}};
	obs_source_t *engine_ = nullptr;
	int engineChannel_ = -1;
	std::atomic<bool> copilotOn_{false};
	std::atomic<bool> copilotFrozen_{false};
	std::atomic<double> copilotAlone_{2.0};
	std::atomic<int> copilotProfile_{0}, copilotPhase_{0};
	std::atomic<uint32_t> copilotSeq_{0}; /* odd while a group of rules is being written */
	/* The audio thread has rendered at least one block of this graph. */
	std::atomic<bool> graphRan_{false};
	std::atomic<uint32_t> structure_{1};
	int batch_ = 0;
	bool batchPublish_ = false, batchChanged_ = false;
	QTimer tickTimer_;
	uint32_t tickCount_ = 0;
	std::chrono::steady_clock::time_point lastTick_{};
	double watchAccum_ = 0.0;
	bool glidesWere_ = false;
	struct DeviceGlide {
		QString stripId;
		std::shared_ptr<dsp::Device> device;
		struct Item {
			size_t index;
			double from, to;
			bool jump, log;
		};
		std::vector<Item> items;
		std::chrono::steady_clock::time_point start;
		double seconds = 0.0;
	};
	std::vector<DeviceGlide> deviceGlides_;
	/* The saturation watchdog's memory per effect (UI thread). */
	std::unordered_map<const dsp::Device *, dsp::SatGuard> satWatch_;
	/* Audio thread only; the vectors are reserved up front (no allocation there). */
	CopilotCore copilotCore_;
	size_t copilotRate_ = 0;
	bool copilotWasOn_ = false;
	std::vector<CopilotRule> copilotRules_, copilotRulesNew_;
	uint32_t copilotSeenSeq_ = 0xffffffffu;
	int budgetSamples_ = 0;
	size_t budgetRate_ = 0;
	std::vector<CopilotState *> copilotStates_;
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
