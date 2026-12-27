/*
Studio Mixer: the mixing console's model and audio engine.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "console.hpp"

#include "../analysis/analyzer.hpp"
#include "../asio/asio-host.hpp"
#include "../interface/audio-interface.hpp"
#include "../wasapi/channel-capture.hpp"
#include "../mixer-style.hpp"
#include "../hub.hpp"
#include "../dsp/satguard.hpp"
#include "obs-filter-device.hpp"
#include "vst3-device.hpp"

#include <obs-frontend-api.h>
#include <plugin-support.h>

#include <QFileInfo>
#include <QHash>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QUuid>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_set>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <xmmintrin.h>
#define STUDIO_MIXER_HAVE_SSE 1
#endif

namespace studiomixer::console {

/* An out strip's source in OBS: "Sound Desk · Master". */
QString outSourceName(const QString &stripName);
/* A strip name given by an older version, as the console names it now. */
QString renamedDefault(const QString &name);

namespace {

QString uniqueSourceName(const QString &name, obs_source_t *self = nullptr);

constexpr const char *kEngineId = "studio_mixer_engine";
constexpr const char *kOutId = "studio_mixer_out";
constexpr const char *kOutKey = "console_out_id";
constexpr const char *kSaveKey = "studio_mixer";
/* Seconds of digital silence in, after which a rack of our own effects may
   rest, once its output is silent too (a 60 s reverb or a frozen delay
   rings on as long as it sounds). */
constexpr int kRestSeconds = 10;

/* Samples that aren't numbers (NaN, infinity) become silence, where audio
   comes from outside the desk's own effects: an input, a hosted plug-in.
   One would stick in every delay line and filter after it. */
void sanitize(float *left, float *right, size_t frames)
{
	for (size_t i = 0; i < frames; ++i) {
		if (!std::isfinite(left[i]))
			left[i] = 0.0f;
		if (!std::isfinite(right[i]))
			right[i] = 0.0f;
	}
}

bool silent(const float *left, const float *right, size_t frames)
{
	for (size_t i = 0; i < frames; ++i)
		if (left[i] != 0.0f || right[i] != 0.0f)
			return false;
	return true;
}

/* Our own effects give silence from silence once their tails have run out;
   a hosted plug-in or OBS filter might make sound on its own, so it never
   rests. */
bool canRest(const std::vector<std::shared_ptr<dsp::Device>> &rack)
{
	for (const auto &d : rack)
		if (dynamic_cast<const HostedDevice *>(d.get()))
			return false;
	return true;
}

/* Track colours: DAW-like, and never Live red (that means "on air"). */
const QColor kPalette[] = {QColor(0x4D, 0x9D, 0xFF), QColor(0x30, 0xD1, 0x58), QColor(0xFF, 0xC9, 0x3C),
			   QColor(0xBF, 0x5A, 0xF2), QColor(0xFF, 0x9F, 0x0A), QColor(0x64, 0xD2, 0xFF),
			   QColor(0xFF, 0x64, 0x82), QColor(0xA2, 0x84, 0x5E)};

const char *inputSourceId(Input::Type type)
{
	switch (type) {
	case Input::Device:
		return "wasapi_input_capture";
	case Input::Desktop:
		return "wasapi_output_capture";
	case Input::App:
		return "wasapi_process_output_capture";
	case Input::Asio:
		return asio::kInputId;
	case Input::Channels:
		return channels::kInputId;
	case Input::Ext:
		return audio::kInputId;
	default:
		return nullptr;
	}
}

double sampleRate()
{
	const audio_t *audio = obs_get_audio();
	return audio ? static_cast<double>(audio_output_get_sample_rate(audio)) : 48000.0;
}

inline float fromDb(float db)
{
	return db <= kSilentDb ? 0.0f : static_cast<float>(dsp::dbToGain(db));
}

/* Balance for a stereo strip: unity in the middle, the far side fades out. */
inline void panGains(float pan, double &l, double &r)
{
	const double angle = (std::clamp(pan, -1.0f, 1.0f) + 1.0) * dsp::kPi / 4.0;
	l = std::min(1.0, std::sqrt(2.0) * std::cos(angle));
	r = std::min(1.0, std::sqrt(2.0) * std::sin(angle));
}

/* The two libobs source types. */
const char *engineName(void *)
{
	return "Mixing Console engine";
}

void *engineCreate(obs_data_t *, obs_source_t *)
{
	return Console::instance();
}

void engineDestroy(void *) {}

bool engineRender(void *data, uint64_t *, struct obs_source_audio_mix *, uint32_t mixers, size_t channels,
		  size_t sampleRate)
{
	return static_cast<Console *>(data)->render(mixers, channels, sampleRate);
}

void engineEnum(void *data, obs_source_enum_proc_t cb, void *param)
{
	static_cast<Console *>(data)->enumChildren(cb, param);
}

const char *outName(void *)
{
	return obs_module_text("Console.OutType");
}

void *outCreate(obs_data_t *, obs_source_t *source)
{
	return source;
}

void outDestroy(void *) {}

/* Keeps OBS's track 1 rendering even when nothing streams or records, so
   the console can be mixed and monitored at any time. */
void keepAlive(void *, size_t, struct audio_data *data)
{
	if (data)
		Console::instance()->tickTs.store(data->timestamp);
}

/* The outputs sit in no scene, so libobs frees them at the end of loading a
   collection, before the console gets its saved data and looks for them; a
   new source each start would lose what was set on them in OBS (tracks,
   volume, monitoring, filters). From OBS's preload until the collection is
   ready, a reference keeps each one alive. */
std::mutex heldMutex;
bool holding = false;
std::vector<obs_source_t *> held;

void preloadCallback(obs_data_t *, bool, void *)
{
	std::lock_guard<std::mutex> lock(heldMutex);
	holding = true;
}

void sourceCreated(void *, calldata_t *cd)
{
	auto *source = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
	const char *id = source ? obs_source_get_unversioned_id(source) : nullptr;
	if (!id || strcmp(id, kOutId) != 0)
		return;
	std::lock_guard<std::mutex> lock(heldMutex);
	if (!holding)
		return;
	if (obs_source_t *ref = obs_source_get_ref(source))
		held.push_back(ref);
}

/* After the console has found its outputs: any left over are freed as
   libobs would have freed them. */
void releaseHeld()
{
	std::vector<obs_source_t *> list;
	{
		std::lock_guard<std::mutex> lock(heldMutex);
		holding = false;
		list.swap(held);
	}
	for (obs_source_t *source : list)
		obs_source_release(source);
}

} // namespace

SourceRef::~SourceRef()
{
	if (source)
		obs_source_release(source);
}

StripState::StripState()
{
	for (auto &s : send)
		s.store(kSilentDb);
	for (auto &s : sendTarget)
		s.store(kSilentDb);
	std::memset(buf, 0, sizeof(buf));
}

Console *Console::instance()
{
	static auto *console = new Console();
	return console;
}

Console::Console()
{
	trash_.reserve(64);
	copilotRules_.reserve(1024);
	copilotRulesNew_.reserve(1024);
	copilotStates_.reserve(1024);
	trashTimer_.setInterval(1000);
	connect(&trashTimer_, &QTimer::timeout, this, &Console::collect);
	/* The UI tick: glides of the Master and of effect parameters, the fading
	   effects, the saturation watchdog. */
	tickTimer_.setInterval(33);
	connect(&tickTimer_, &QTimer::timeout, this, &Console::tick);
	connect(Hub::instance(), &Hub::frontendEvent, this, &Console::onFrontendEvent);
}

std::vector<std::unique_ptr<Strip>> &Console::list(Kind kind)
{
	return kind == Kind::Track ? tracks_ : kind == Kind::Return ? returns_ : outs_;
}

Strip *Console::strip(Kind kind, int index)
{
	auto &l = list(kind);
	return index >= 0 && index < static_cast<int>(l.size()) ? l[static_cast<size_t>(index)].get() : nullptr;
}

QString Console::newId(const char *prefix) const
{
	return QString::fromLatin1(prefix) + QUuid::createUuid().toString(QUuid::Id128).left(12);
}

/* ---------------------------------------------------------------- lifecycle */

void Console::onFrontendEvent(int event)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		loaded_ = true;
		/* Start only for a collection that already has a console, or when
		   asked before the collection was ready (Studio UI's first layout). */
		if (saved_ || startPending_)
			start();
		startPending_ = false;
		releaseHeld();
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
	case OBS_FRONTEND_EVENT_EXIT:
		loaded_ = false;
		startPending_ = false;
		stop();
		releaseHeld();
		break;
	default:
		break;
	}
}

void Console::onSave(obs_data_t *data, bool saving)
{
	if (saving) {
		if (!running()) {
			/* Loaded but not started (no free channel, a failed start): write it
			   back as it came, or OBS's save would drop it from the collection. */
			if (saved_)
				obs_data_set_obj(data, kSaveKey, saved_);
			return;
		}
		obs_data_t *console = saveDesk();
		obs_data_set_obj(data, kSaveKey, console);
		obs_data_release(console);
		return;
	}
	/* Loading a collection: keep its console until the collection is ready. */
	if (saved_)
		obs_data_release(saved_);
	saved_ = obs_data_get_obj(data, kSaveKey);
}

void Console::ensureRunning()
{
	if (running())
		return;
	if (loaded_)
		start();
	else
		startPending_ = true;
}

void Console::start()
{
	if (running())
		return;
	/* Channels at the top of OBS's 64: the engine lowest, so OBS renders it
	   before the outputs it feeds. */
	std::vector<int> free;
	for (int ch = MAX_CHANNELS - 1; ch >= 8 && free.size() < kMaxOuts + 1; --ch) {
		obs_source_t *s = obs_get_output_source(static_cast<uint32_t>(ch));
		if (s)
			obs_source_release(s);
		else
			free.push_back(ch);
	}
	if (free.size() < kMaxOuts + 1) {
		obs_log(LOG_WARNING, "mixing console: no free output channels");
		return;
	}
	std::sort(free.begin(), free.end());
	engineChannel_ = free[0];
	outChannels_.assign(free.begin() + 1, free.end());

	engine_ = obs_source_create_private(kEngineId, "Mixing Console engine", nullptr);
	if (!engine_)
		return;
	obs_set_output_source(static_cast<uint32_t>(engineChannel_), engine_);

	if (saved_)
		load(saved_);
	else
		buildDefault();
	if (outs_.empty()) {
		/* No Master output source: nothing could reach OBS. Keep the saved
		   console (onSave writes it back) and stay off. */
		obs_log(LOG_ERROR, "mixing console: could not create its output source; not started");
		obs_set_output_source(static_cast<uint32_t>(engineChannel_), nullptr);
		{
			std::lock_guard<std::mutex> lock(pendingMutex_);
			pending_.reset();
		}
		{
			std::lock_guard<std::mutex> lock(childMutex_);
			children_.clear();
		}
		tracks_.clear();
		returns_.clear();
		obs_source_release(engine_);
		engine_ = nullptr;
		return;
	}
	/* Started: from now on onSave writes the live console. */
	if (saved_) {
		obs_data_release(saved_);
		saved_ = nullptr;
	}
	obs_add_raw_audio_callback(0, nullptr, keepAlive, nullptr);
	attachOuts();
	listenRouteChanged();
	bumpStructure();
	publish();
	trashTimer_.start();
	lastTick_ = {};
	tickTimer_.start();
	obs_log(LOG_INFO, "mixing console started: %zu tracks, %zu returns, %zu outs", tracks_.size(),
		returns_.size(), outs_.size());
	emit runningChanged(true);
	emit changed();
}

void Console::stop()
{
	if (!running())
		return;
	obs_remove_raw_audio_callback(0, keepAlive, nullptr);
	tickTs = 0;
	if (engineChannel_ >= 0) {
		obs_source_t *s = obs_get_output_source(static_cast<uint32_t>(engineChannel_));
		if (s == engine_)
			obs_set_output_source(static_cast<uint32_t>(engineChannel_), nullptr);
		obs_source_release(s);
	}
	for (size_t i = 0; i < outs_.size() && i < outChannels_.size(); ++i) {
		obs_source_t *s = obs_get_output_source(static_cast<uint32_t>(outChannels_[i]));
		if (s && outs_[i]->source && s == outs_[i]->source->source)
			obs_set_output_source(static_cast<uint32_t>(outChannels_[i]), nullptr);
		obs_source_release(s);
	}
	/* The engine may be mid-block on the audio thread: take the graph away
	   under the same lock the audio thread holds while it renders. */
	{
		std::lock_guard<std::mutex> render(renderMutex_);
		std::lock_guard<std::mutex> lock(pendingMutex_);
		if (pending_)
			trash_.push_back(std::move(pending_));
		if (live_)
			trash_.push_back(std::move(live_));
	}
	std::vector<obs_source_t *> gone;
	{
		std::lock_guard<std::mutex> lock(childMutex_);
		gone.swap(children_);
	}
	for (obs_source_t *child : gone)
		obs_source_remove_active_child(engine_, child);
	obs_source_release(engine_);
	engine_ = nullptr;
	tracks_.clear();
	returns_.clear();
	outs_.clear();
	trashTimer_.stop();
	tickTimer_.stop();
	deviceGlides_.clear();
	satWatch_.clear();
	graphRan_.store(false);
	bumpStructure();
	collect();
	lastTs_ = 0;
	listenRouted_ = false;
	emit runningChanged(false);
	emit changed();
}

void Console::collect()
{
	std::vector<std::shared_ptr<Graph>> old;
	{
		std::lock_guard<std::mutex> lock(pendingMutex_);
		old.swap(trash_);
		trash_.reserve(64);
	}
	/* Released here, on the UI thread: devices, buffers and OBS sources. */
}

void Console::buildDefault()
{
	addOut();
	if (auto *master = strip(Kind::Out, 0)) {
		auto limiter = addDevice(master, "limiter");
		(void)limiter; /* True Peak at -1 dBTP: the stream never clips */
	}
	Strip *a = addReturn();
	if (auto reverb = addDevice(a, "reverb"))
		reverb->set(static_cast<size_t>(reverb->find("dry_wet")), 100);
	Strip *b = addReturn();
	if (auto delay = addDevice(b, "delay")) {
		delay->set(static_cast<size_t>(delay->find("dry_wet")), 100);
		delay->set(static_cast<size_t>(delay->find("sync_l")), 1);
	}
	addTrack();
	addTrack();
}

/* ---------------------------------------------------------------- load */

void Console::load(obs_data_t *data)
{
	auto readStrips = [&](const char *key, Kind kind) {
		obs_data_array_t *array = obs_data_get_array(data, key);
		const size_t n = obs_data_array_count(array);
		/* A preset file may say anything: no more returns and outs than the
		   desk can mix. */
		const size_t most = kind == Kind::Return ? kMaxReturns : kind == Kind::Out ? kMaxOuts : SIZE_MAX;
		if (n > most)
			obs_log(LOG_WARNING, "mixing console: %zu %s, only the first %zu kept", n, key, most);
		for (size_t i = 0; i < n && i < most; ++i) {
			obs_data_t *o = obs_data_array_item(array, i);
			auto s = std::make_unique<Strip>();
			s->kind = kind;
			s->id = QString::fromUtf8(obs_data_get_string(o, "id"));
			s->name = renamedDefault(QString::fromUtf8(obs_data_get_string(o, "name")));
			s->color = QColor(QString::fromUtf8(obs_data_get_string(o, "color")));
			if (!s->color.isValid())
				s->color = kPalette[i % 8];
			s->role = QString::fromUtf8(obs_data_get_string(o, "role")).left(32);
			s->state->volumeDb = static_cast<float>(obs_data_get_double(o, "volume"));
			s->state->volumeTarget = s->state->volumeDb.load();
			s->state->pan = static_cast<float>(obs_data_get_double(o, "pan"));
			s->state->panTarget = s->state->pan.load();
			s->state->mute = obs_data_get_bool(o, "mute");
			s->state->solo = obs_data_get_bool(o, "solo");
			s->state->out = static_cast<int>(obs_data_get_int(o, "out"));
			s->state->listen = obs_data_get_bool(o, "listen");
			obs_data_array_t *sends = obs_data_get_array(o, "sends");
			for (size_t k = 0; k < kMaxReturns && k < obs_data_array_count(sends); ++k) {
				obs_data_t *x = obs_data_array_item(sends, k);
				s->state->send[k] = static_cast<float>(obs_data_get_double(x, "db"));
				s->state->sendTarget[k] = s->state->send[k].load();
				obs_data_release(x);
			}
			obs_data_array_release(sends);
			if (kind == Kind::Track) {
				obs_data_t *in = obs_data_get_obj(o, "input");
				s->input.type = static_cast<Input::Type>(obs_data_get_int(in, "type"));
				s->input.device = QString::fromUtf8(obs_data_get_string(in, "device"));
				s->input.label = QString::fromUtf8(obs_data_get_string(in, "label"));
				s->input.channels = static_cast<int>(obs_data_get_int(in, "channels"));
				s->state->inputChannels = s->input.channels;
				s->state->tone = s->input.type == Input::Tone;
				obs_data_release(in);
				s->source = createInputSource(s->input, s->name);
				if (s->input.type == Input::Stem) {
					QString why;
					s->stem = stems::load(s->input.device, &why);
					if (!s->stem)
						obs_log(LOG_WARNING, "mixing console: stem for '%s' not loaded: %s",
							s->name.toUtf8().constData(), why.toUtf8().constData());
				}
			}
			obs_data_array_t *devices = obs_data_get_array(o, "devices");
			for (size_t k = 0; k < obs_data_array_count(devices) && s->rack.size() < kMaxRack; ++k) {
				obs_data_t *dev = obs_data_array_item(devices, k);
				if (std::shared_ptr<dsp::Device> d = loadDevice(dev, s.get()))
					s->rack.push_back(std::move(d));
				else
					obs_log(LOG_WARNING, "mixing console: effect '%s' isn't available here; left out",
						obs_data_get_string(dev, "type"));
				obs_data_release(dev);
			}
			obs_data_array_release(devices);
			if (kind == Kind::Out)
				s->source = findOrCreateOut(s->id, outSourceName(s->name));
			if (kind != Kind::Out || s->source)
				list(kind).push_back(std::move(s));
			obs_data_release(o);
		}
		obs_data_array_release(array);
	};
	readStrips("outs", Kind::Out);
	readStrips("returns", Kind::Return);
	readStrips("tracks", Kind::Track);
	for (Dca &d : dcas_) {
		d.db = 0.0f;
		d.mute = false;
	}
	obs_data_array_t *dcas = obs_data_get_array(data, "dcas");
	for (size_t i = 0; i < obs_data_array_count(dcas); ++i) {
		obs_data_t *o = obs_data_array_item(dcas, i);
		const QString id = QString::fromUtf8(obs_data_get_string(o, "id"));
		for (Dca &d : dcas_)
			if (d.id == id) {
				d.db = std::clamp(static_cast<float>(obs_data_get_double(o, "db")), -100.0f, 10.0f);
				d.mute = obs_data_get_bool(o, "mute");
			}
		obs_data_release(o);
	}
	obs_data_array_release(dcas);
	applyDcas();
}

/* ---------------------------------------------------------------- DCAs */

bool Console::inDca(const QString &dcaId, const QString &role)
{
	static const QHash<QString, QStringList> members = {
		{"vocals", {"lead-vocal", "second-lead", "speech", "bgv", "choir"}},
		{"bgv", {"bgv", "choir"}},
		{"instruments", {"kick", "snare", "cajon", "tom", "overheads", "hihat", "bass-guitar", "acoustic-guitar",
				 "electric-guitar", "piano", "organ", "keys", "sax", "playback"}},
		{"drums", {"kick", "snare", "cajon", "tom", "overheads", "hihat"}},
		{"bass", {"bass-guitar"}},
		{"guitars", {"acoustic-guitar", "electric-guitar"}}, /* not the bass */
		{"keyboard", {"piano", "organ"}},
		{"keys", {"keys"}}, /* synths and pads */
	};
	return !role.isEmpty() && members.value(dcaId).contains(role);
}

QString Console::dcaName(const QString &id)
{
	const QByteArray key = QByteArray("Dca.") + id.toUtf8();
	const char *t = obs_module_text(key.constData());
	return t && key != t ? QString::fromUtf8(t) : id;
}

QStringList Console::dcaMembers(const QString &id) const
{
	QStringList names;
	for (const auto &s : tracks_)
		if (inDca(id, s->role))
			names << s->name;
	return names;
}

void Console::applyDcas()
{
	for (auto &s : tracks_) {
		float db = 0.0f;
		bool mute = false;
		for (const Dca &d : dcas_)
			if (inDca(d.id, s->role)) {
				db += d.db;
				mute = mute || d.mute;
			}
		s->state->dcaDb = std::max(db, -100.0f);
		s->state->dcaMute = mute;
	}
}

void Console::setDcaDb(const QString &id, float db)
{
	for (Dca &d : dcas_)
		if (d.id == id)
			d.db = std::clamp(db, -100.0f, 10.0f);
	applyDcas();
	touched();
}

void Console::setDcaMute(const QString &id, bool mute)
{
	for (Dca &d : dcas_)
		if (d.id == id)
			d.mute = mute;
	applyDcas();
	touched();
}

/* ---------------------------------------------------------------- save */

obs_data_t *Console::saveDevice(dsp::Device &d, bool withOn)
{
	obs_data_t *dev = obs_data_create();
	obs_data_set_string(dev, "type", d.type());
	if (withOn)
		obs_data_set_bool(dev, "on", d.on());
	obs_data_t *params = obs_data_create();
	const auto &info = d.params();
	for (size_t i = 0; i < info.size(); ++i)
		obs_data_set_double(params, info[i].id.c_str(), d.get(i));
	obs_data_set_obj(dev, "params", params);
	obs_data_release(params);
	const std::string extra = d.saveExtra();
	if (!extra.empty())
		obs_data_set_string(dev, "extra", extra.c_str());
	return dev;
}

obs_data_array_t *Console::saveRack(const Strip &s)
{
	obs_data_array_t *devices = obs_data_array_create();
	for (const auto &d : s.rack) {
		obs_data_t *dev = saveDevice(*d);
		obs_data_array_push_back(devices, dev);
		obs_data_release(dev);
	}
	return devices;
}

obs_data_t *Console::saveStrip(const Strip &s)
{
	obs_data_t *o = obs_data_create();
	obs_data_set_string(o, "id", s.id.toUtf8().constData());
	obs_data_set_string(o, "name", s.name.toUtf8().constData());
	obs_data_set_string(o, "color", s.color.name().toUtf8().constData());
	if (!s.role.isEmpty())
		obs_data_set_string(o, "role", s.role.toUtf8().constData());
	/* A glide in flight is saved at its destination, not where it is now. */
	auto destination = [](float value, float target, float rate) { return rate > 0.0f ? target : value; };
	obs_data_set_double(o, "volume",
			    destination(s.state->volumeDb.load(), s.state->volumeTarget.load(), s.state->volumeRate.load()));
	obs_data_set_double(o, "pan", destination(s.state->pan.load(), s.state->panTarget.load(), s.state->panRate.load()));
	obs_data_set_bool(o, "mute", s.state->mute.load());
	obs_data_set_bool(o, "solo", s.state->solo.load());
	obs_data_set_int(o, "out", s.state->out.load());
	if (s.kind == Kind::Out)
		obs_data_set_bool(o, "listen", s.state->listen.load());
	obs_data_array_t *sends = obs_data_array_create();
	for (size_t k = 0; k < s.state->send.size(); ++k) {
		obs_data_t *x = obs_data_create();
		obs_data_set_double(x, "db", destination(s.state->send[k].load(), s.state->sendTarget[k].load(),
							 s.state->sendRate[k].load()));
		obs_data_array_push_back(sends, x);
		obs_data_release(x);
	}
	obs_data_set_array(o, "sends", sends);
	obs_data_array_release(sends);
	if (s.kind == Kind::Track) {
		obs_data_t *in = obs_data_create();
		obs_data_set_int(in, "type", s.input.type);
		obs_data_set_string(in, "device", s.input.device.toUtf8().constData());
		obs_data_set_string(in, "label", s.input.label.toUtf8().constData());
		obs_data_set_int(in, "channels", s.input.channels);
		obs_data_set_obj(o, "input", in);
		obs_data_release(in);
	}
	obs_data_array_t *devices = saveRack(s);
	obs_data_set_array(o, "devices", devices);
	obs_data_array_release(devices);
	return o;
}

obs_data_t *Console::saveDesk() const
{
	if (!running())
		return nullptr;
	obs_data_t *console = obs_data_create();
	auto writeStrips = [&](const char *key, const std::vector<std::unique_ptr<Strip>> &strips) {
		obs_data_array_t *array = obs_data_array_create();
		for (const auto &s : strips) {
			obs_data_t *o = saveStrip(*s);
			obs_data_array_push_back(array, o);
			obs_data_release(o);
		}
		obs_data_set_array(console, key, array);
		obs_data_array_release(array);
	};
	obs_data_set_int(console, "version", 1);
	writeStrips("tracks", tracks_);
	writeStrips("returns", returns_);
	writeStrips("outs", outs_);
	obs_data_array_t *dcas = obs_data_array_create();
	for (const Dca &d : dcas_) {
		if (d.db == 0.0f && !d.mute)
			continue;
		obs_data_t *o = obs_data_create();
		obs_data_set_string(o, "id", d.id.toUtf8().constData());
		obs_data_set_double(o, "db", d.db);
		obs_data_set_bool(o, "mute", d.mute);
		obs_data_array_push_back(dcas, o);
		obs_data_release(o);
	}
	obs_data_set_array(console, "dcas", dcas);
	obs_data_array_release(dcas);
	return console;
}

std::shared_ptr<dsp::Device> Console::loadDevice(obs_data_t *dev, const Strip *s, bool withOn) const
{
	/* A hosted plug-in loads its code here (VST 2 in obs-vst, VST 3 in ours). */
	const ForeignCall foreign;
	std::shared_ptr<dsp::Device> d = makeDevice(obs_data_get_string(dev, "type"), s);
	if (!d)
		return nullptr;
	d->prepare(sampleRate());
	d->loadExtra(obs_data_get_string(dev, "extra"));
	obs_data_t *params = obs_data_get_obj(dev, "params");
	const auto &info = d->params();
	for (size_t p = 0; p < info.size(); ++p)
		if (obs_data_has_user_value(params, info[p].id.c_str()))
			d->set(p, obs_data_get_double(params, info[p].id.c_str()));
	obs_data_release(params);
	if (withOn)
		d->setOn(obs_data_get_bool(dev, "on"));
	return d;
}

/* ---------------------------------------------------------------- presets */

bool Console::applyEffect(Strip *s, int position, obs_data_t *dev, QString *why)
{
	if (!contains(s) || position < 0 || position >= static_cast<int>(s->rack.size())) {
		if (why)
			*why = text("Preset.NoEffect");
		return false;
	}
	const std::shared_ptr<dsp::Device> old = s->rack[static_cast<size_t>(position)];
	if (QString::fromUtf8(obs_data_get_string(dev, "type")) != QString::fromUtf8(old->type())) {
		if (why)
			*why = text("Preset.OtherEffect");
		return false;
	}
	if (!dynamic_cast<HostedDevice *>(old.get())) {
		/* Our own effects take the values in place: no click, the tails ring on. */
		obs_data_t *params = obs_data_get_obj(dev, "params");
		const auto &info = old->params();
		for (size_t p = 0; p < info.size(); ++p)
			if (obs_data_has_user_value(params, info[p].id.c_str()))
				old->set(p, obs_data_get_double(params, info[p].id.c_str()));
		obs_data_release(params);
		touched(true);
		notifyChanged();
		return true;
	}
	/* A plug-in's state is its own: a new one from the preset, the way a
	   collection loads it, in the same place and on or off as before. */
	std::shared_ptr<dsp::Device> fresh = loadDevice(dev, s, false);
	if (!fresh) {
		if (why)
			*why = text("Preset.NoEffect");
		return false;
	}
	fresh->setOn(old->on());
	s->rack[static_cast<size_t>(position)] = std::move(fresh);
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
	return true;
}

bool Console::applyRack(Strip *s, obs_data_array_t *devices, QStringList *skipped, QString *why)
{
	if (!contains(s)) {
		if (why)
			*why = text("Preset.NoStrip");
		return false;
	}
	std::vector<std::shared_ptr<dsp::Device>> rack;
	const size_t n = obs_data_array_count(devices);
	for (size_t k = 0; k < n; ++k) {
		obs_data_t *dev = obs_data_array_item(devices, k);
		const QString type = QString::fromUtf8(obs_data_get_string(dev, "type"));
		if (rack.size() >= kMaxRack) {
			obs_log(LOG_WARNING, "mixing console: rack preset has %zu effects, only %d kept", n, kMaxRack);
			obs_data_release(dev);
			break;
		}
		if (std::shared_ptr<dsp::Device> d = loadDevice(dev, s))
			rack.push_back(std::move(d));
		else if (skipped)
			skipped->append(type);
		obs_data_release(dev);
	}
	s->rack = std::move(rack);
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
	return true;
}

bool Console::applyDesk(obs_data_t *desk, QString *why)
{
	if (!running()) {
		if (why)
			*why = text("Preset.NotRunning");
		return false;
	}
	obs_data_array_t *presetOuts = obs_data_get_array(desk, "outs");
	const size_t nOuts = std::min<size_t>(obs_data_array_count(presetOuts), kMaxOuts);
	obs_data_array_release(presetOuts);
	if (nOuts == 0) {
		if (why)
			*why = text("Preset.NoMaster");
		return false;
	}
	/* A copy to give new ids: tracks and returns fresh, each out the id of the
	   out it replaces, so it finds that out's OBS source again. */
	obs_data_t *copy = obs_data_create_from_json(obs_data_get_json(desk));
	if (!copy) {
		if (why)
			*why = text("Preset.Broken");
		return false;
	}
	auto renumber = [&](const char *key, const char *prefix, bool outs) {
		obs_data_array_t *array = obs_data_get_array(copy, key);
		for (size_t i = 0; i < obs_data_array_count(array); ++i) {
			obs_data_t *o = obs_data_array_item(array, i);
			const QString id = outs && i < outs_.size() ? outs_[i]->id : newId(prefix);
			obs_data_set_string(o, "id", id.toUtf8().constData());
			obs_data_release(o);
		}
		obs_data_array_release(array);
	};
	renumber("tracks", "t", false);
	renumber("returns", "r", false);
	renumber("outs", "o", true);

	/* The outs' OBS sources are in no scene: held here across the restart, or
	   libobs would free them (and their filters) when stop() lets go. */
	std::vector<obs_source_t *> keep;
	for (auto &o : outs_)
		if (o->source)
			keep.push_back(obs_source_get_ref(o->source->source));
	obs_data_t *before = saveDesk();
	/* Listen as the preset has it. A start takes Listen as on when either the
	   saved desk or the out's OBS monitoring says so (so nothing heard goes
	   quiet), which would keep a kept out's Listen on against the preset. */
	{
		obs_data_array_t *outs = obs_data_get_array(copy, "outs");
		for (size_t i = 0; i < obs_data_array_count(outs) && i < outs_.size(); ++i) {
			obs_data_t *o = obs_data_array_item(outs, i);
			if (!obs_data_get_bool(o, "listen") && outs_[i]->source)
				obs_source_set_monitoring_type(outs_[i]->source->source, OBS_MONITORING_TYPE_NONE);
			obs_data_release(o);
		}
		obs_data_array_release(outs);
	}

	bumpStructure();
	stop();
	saved_ = copy;
	start();
	if (!running()) {
		/* It didn't start (it logged why): the desk as it was. */
		if (saved_)
			obs_data_release(saved_);
		saved_ = before;
		before = nullptr;
		start();
	}
	if (before)
		obs_data_release(before);

	const bool ok = running() && outs_.size() == nOuts;
	/* Outs the preset doesn't have leave OBS too, as Remove out does. */
	for (size_t i = 0; i < keep.size(); ++i) {
		/* Only from a desk that runs: if nothing started, saved_ still names
		   them all, and their filters must survive. */
		if (running() && i >= outs_.size())
			obs_source_remove(keep[i]);
		obs_source_release(keep[i]);
	}
	/* An out that kept its OBS source shows the preset's name in OBS's mixer. */
	for (auto &o : outs_)
		if (o->source) {
			const QString wanted = outSourceName(o->name);
			if (QString::fromUtf8(obs_source_get_name(o->source->source)) != wanted)
				obs_source_set_name(o->source->source,
						    uniqueSourceName(wanted, o->source->source).toUtf8().constData());
		}
	if (!ok && why)
		*why = text("Preset.DeskFailed");
	touched(true);
	notifyChanged();
	return ok;
}

/* ---------------------------------------------------------------- sources */

std::shared_ptr<SourceRef> Console::createInputSource(const Input &input, const QString &name)
{
	const char *id = inputSourceId(input.type);
	if (!id)
		return nullptr;
	obs_data_t *settings = obs_data_create();
	if (input.type == Input::App) {
		obs_data_set_string(settings, "window", input.device.toUtf8().constData());
	} else if (input.type == Input::Asio || input.type == Input::Ext) {
		const QStringList parts = input.device.split(QLatin1Char(':'));
		obs_data_set_int(settings, "first", parts.value(0).toInt());
		obs_data_set_int(settings, "count", parts.value(1).toInt() == 1 ? 1 : 2);
	} else if (input.type == Input::Channels) {
		const int bar = input.device.indexOf(QLatin1Char('|'));
		const QStringList parts = input.device.left(bar).split(QLatin1Char(':'));
		obs_data_set_string(settings, "device_id", input.device.mid(bar + 1).toUtf8().constData());
		obs_data_set_int(settings, "first", parts.value(0).toInt());
		obs_data_set_int(settings, "count", parts.value(1).toInt() == 1 ? 1 : 2);
	} else {
		obs_data_set_string(settings, "device_id", input.device.isEmpty() ? "default" : input.device.toUtf8().constData());
	}
	const QByteArray label = (QStringLiteral("Sound Desk: ") + name).toUtf8();
	obs_source_t *source = obs_source_create_private(id, label.constData(), settings);
	obs_data_release(settings);
	if (!source)
		return nullptr;
	/* Every track, so the console can read whichever mix OBS renders. */
	obs_source_set_audio_mixers(source, (1 << MAX_AUDIO_MIXES) - 1);
	obs_source_set_volume(source, 1.0f);
	obs_source_set_muted(source, false);
	obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_NONE);
	return std::make_shared<SourceRef>(source);
}

namespace {

/* A name nothing else uses: OBS lists sources by name. */
/* A name no other source has. The source being renamed (self) doesn't count,
   so naming it again doesn't push its number up. */
QString uniqueSourceName(const QString &name, obs_source_t *self)
{
	QString unique = name;
	for (int n = 2; n < 100; ++n) {
		obs_source_t *existing = obs_get_source_by_name(unique.toUtf8().constData());
		if (!existing)
			break;
		const bool mine = existing == self;
		obs_source_release(existing);
		if (mine)
			break;
		unique = QStringLiteral("%1 %2").arg(name).arg(n);
	}
	return unique;
}

} // namespace

QString outSourceName(const QString &stripName)
{
	return text("Console.SourceNameFor").arg(stripName);
}

QString renamedDefault(const QString &name)
{
	/* The names the console gave before the Sound Desk names (decision-ui-
	   consistency): "1 Audio" is now "Track 1", "A Return" "Return A". A
	   name someone typed is kept. */
	static const QRegularExpression track(QStringLiteral("^(\\d+) Audio$"));
	static const QRegularExpression ret(QStringLiteral("^([A-D]) Return$"));
	if (const auto m = track.match(name); m.hasMatch())
		return text("Console.TrackN").arg(m.captured(1));
	if (const auto m = ret.match(name); m.hasMatch())
		return text("Console.ReturnN").arg(m.captured(1));
	return name;
}

std::shared_ptr<SourceRef> Console::findOrCreateOut(const QString &id, const QString &name)
{
	struct Find {
		QByteArray id;
		obs_source_t *found = nullptr;
	} find{id.toUtf8()};
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *f = static_cast<Find *>(param);
			const char *type = obs_source_get_unversioned_id(source);
			if (!type || strcmp(type, kOutId) != 0)
				return true;
			obs_data_t *settings = obs_source_get_settings(source);
			const bool match = f->id == obs_data_get_string(settings, kOutKey);
			obs_data_release(settings);
			if (match) {
				f->found = obs_source_get_ref(source);
				return false;
			}
			return true;
		},
		&find);
	if (find.found) {
		/* Still the name the console gave it before the Sound Desk names
		   ("Mixing Console", "Mixing Console Out 2", maybe with " 3" added
		   to be unique): the new one, once. A name someone typed is kept. */
		static const QRegularExpression old(QStringLiteral("^Mixing Console( Out \\d+)?( \\d+)?$"));
		if (old.match(QString::fromUtf8(obs_source_get_name(find.found))).hasMatch()) {
			const QString fresh = uniqueSourceName(name);
			blog(LOG_INFO, "[studio-mixer] renamed '%s' to '%s'", obs_source_get_name(find.found),
			     fresh.toUtf8().constData());
			obs_source_set_name(find.found, fresh.toUtf8().constData());
		}
		return std::make_shared<SourceRef>(find.found);
	}

	const QString unique = uniqueSourceName(name);
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, kOutKey, find.id.constData());
	obs_source_t *source = obs_source_create(kOutId, unique.toUtf8().constData(), settings, nullptr);
	obs_data_release(settings);
	return source ? std::make_shared<SourceRef>(source) : nullptr;
}

void Console::attachOuts()
{
	/* On an output channel each out is active, so OBS's Audio Mixer shows it. */
	for (size_t i = 0; i < outChannels_.size(); ++i) {
		obs_source_t *want = i < outs_.size() && outs_[i]->source ? outs_[i]->source->source : nullptr;
		obs_source_t *have = obs_get_output_source(static_cast<uint32_t>(outChannels_[i]));
		if (have != want)
			obs_set_output_source(static_cast<uint32_t>(outChannels_[i]), want);
		obs_source_release(have);
	}
}

std::vector<Input> Console::available(Input::Type type)
{
	std::vector<Input> list;
	const char *id = inputSourceId(type);
	if (!id)
		return list;
	if (type == Input::Ext) {
		/* The audio interface's inputs, as its input config groups them. */
		for (const audio::Group &g : audio::Interface::instance()->groups()) {
			Input in;
			in.type = type;
			in.device = QStringLiteral("%1:%2").arg(g.first).arg(g.count);
			in.label = text("Audio.ExtIn").arg(audio::Interface::groupText(g));
			list.push_back(in);
		}
		return list;
	}
	if (type == Input::Channels) {
		/* Every recording device's channels: per device, pairs then each alone. */
		for (const channels::DeviceInfo &d : channels::devices()) {
			for (int c = 0; c + 1 < d.channels; c += 2) {
				Input in;
				in.type = type;
				in.device = QStringLiteral("%1:2|%2").arg(c).arg(d.id);
				in.label = text("Channels.Pair").arg(d.name).arg(c + 1).arg(c + 2);
				list.push_back(in);
			}
			for (int c = 0; c < d.channels; ++c) {
				Input in;
				in.type = type;
				in.device = QStringLiteral("%1:1|%2").arg(c).arg(d.id);
				in.label = text("Channels.Mono").arg(d.name).arg(c + 1);
				list.push_back(in);
			}
		}
		return list;
	}
	if (type == Input::Asio) {
		/* The open interface's inputs: stereo pairs first, then each one alone. */
		asio::Host *host = asio::Host::instance();
		const int n = host->isOpen() ? host->inputCount() : 0;
		for (int c = 0; c + 1 < n; c += 2) {
			Input in;
			in.type = type;
			in.device = QStringLiteral("%1:2").arg(c);
			in.label = text("Asio.Pair").arg(c + 1).arg(c + 2).arg(host->inputName(c));
			list.push_back(in);
		}
		for (int c = 0; c < n; ++c) {
			Input in;
			in.type = type;
			in.device = QStringLiteral("%1:1").arg(c);
			in.label = text("Asio.Mono").arg(c + 1).arg(host->inputName(c));
			list.push_back(in);
		}
		return list;
	}
	obs_properties_t *props = obs_get_source_properties(id);
	obs_property_t *p = obs_properties_get(props, type == Input::App ? "window" : "device_id");
	const size_t n = p ? obs_property_list_item_count(p) : 0;
	for (size_t i = 0; i < n; ++i) {
		const char *value = obs_property_list_item_string(p, i);
		if (!value || !*value)
			continue;
		Input in;
		in.type = type;
		in.device = QString::fromUtf8(value);
		in.label = QString::fromUtf8(obs_property_list_item_name(p, i));
		list.push_back(in);
	}
	obs_properties_destroy(props);
	return list;
}

/* ---------------------------------------------------------------- routing guards */

namespace {

/* The device OBS's monitoring plays on, as the endpoint id it means. */
QString monitoringEndpoint()
{
	const char *name = nullptr, *id = nullptr;
	obs_get_audio_monitoring_device(&name, &id);
	return channels::resolveDevice(QString::fromUtf8(id ? id : ""), false);
}

/* OBS's own sources of `type` ("wasapi_input_capture" for recording
   devices, "wasapi_output_capture" for Desktop Audio) that are live and
   audible on `endpoint`. */
QStringList obsSourcesOn(const char *type, const QString &endpoint, bool capture)
{
	struct Find {
		const char *type;
		QString endpoint;
		bool capture;
		QStringList names;
	} f{type, endpoint, capture, {}};
	if (endpoint.isEmpty())
		return {};
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *find = static_cast<Find *>(param);
			const char *t = obs_source_get_unversioned_id(source);
			if (!t || strcmp(t, find->type) != 0 || !obs_source_active(source) || obs_source_muted(source) ||
			    obs_source_get_volume(source) <= 0.0f)
				return true;
			obs_data_t *settings = obs_source_get_settings(source);
			const QString device = channels::resolveDevice(
				QString::fromUtf8(obs_data_get_string(settings, "device_id")), find->capture);
			obs_data_release(settings);
			if (device == find->endpoint)
				find->names << QString::fromUtf8(obs_source_get_name(source));
			return true;
		},
		&f);
	return f.names;
}

/* An app capture is found by its window string, as before. */
QStringList obsAppCaptures(const QString &window)
{
	struct Find {
		QString window;
		QStringList names;
	} f{window, {}};
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *find = static_cast<Find *>(param);
			const char *t = obs_source_get_unversioned_id(source);
			if (!t || strcmp(t, "wasapi_process_output_capture") != 0 || !obs_source_active(source) ||
			    obs_source_muted(source))
				return true;
			obs_data_t *settings = obs_source_get_settings(source);
			const bool match = find->window == QString::fromUtf8(obs_data_get_string(settings, "window"));
			obs_data_release(settings);
			if (match)
				find->names << QString::fromUtf8(obs_source_get_name(source));
			return true;
		},
		&f);
	return f.names;
}

} // namespace

bool Console::feedbackRisk(const Input &input) const
{
	/* Listen out of the audio interface's ASIO outputs never reaches
	   Windows's desktop audio, so only OBS's monitoring can feed back. */
	if (input.type != Input::Desktop || !anyCue() || asio::Host::instance()->listenReady())
		return false;
	return channels::resolveDevice(input.device, false) == monitoringEndpoint();
}

bool Console::anyCue() const
{
	for (auto &o : outs_)
		if (outMonitored(o.get()))
			return true;
	return false;
}

bool Console::cueRisk() const
{
	if (asio::Host::instance()->listenReady())
		return false;
	const QString mon = monitoringEndpoint();
	for (auto &t : tracks_)
		if (t->input.type == Input::Desktop && channels::resolveDevice(t->input.device, false) == mon)
			return true;
	return false;
}

QStringList Console::obsCapturesOf(const QString &endpointId)
{
	return obsSourcesOn("wasapi_input_capture", endpointId, true);
}

QStringList Console::obsDesktopHearingListen() const
{
	if (asio::Host::instance()->listenReady())
		return {};
	return obsSourcesOn("wasapi_output_capture", monitoringEndpoint(), false);
}

QStringList Console::alsoInObs(const Input &input)
{
	switch (input.type) {
	case Input::Device:
		return obsCapturesOf(channels::resolveDevice(input.device, true));
	case Input::Desktop:
		return obsSourcesOn("wasapi_output_capture", channels::resolveDevice(input.device, false), false);
	case Input::App:
		return obsAppCaptures(input.device);
	case Input::Channels:
		return obsCapturesOf(input.device.mid(input.device.indexOf(QLatin1Char('|')) + 1));
	case Input::Ext: {
		audio::Interface *iface = audio::Interface::instance();
		return iface->driver() == audio::Driver::Shared ? obsCapturesOf(iface->device()) : QStringList();
	}
	default:
		return {}; /* ASIO and the tone: nothing in OBS can capture them */
	}
}

Strip *Console::outFor(obs_source_t *source)
{
	for (auto &o : outs_)
		if (o->source && o->source->source == source)
			return o.get();
	return nullptr;
}

bool Console::requestListen(Strip *out, bool on, QWidget *parent)
{
	if (!out || !out->source)
		return false;
	blog(LOG_INFO, "[studio-mixer] Listen %s for '%s' (route: %s)", on ? "on" : "off", out->name.toUtf8().constData(),
	     asio::Host::instance()->listenReady() ? "interface outputs" : "OBS monitoring");
	if (!on) {
		setOutMonitored(out, false);
		return false;
	}
	/* Each question runs its own event loop, in which the desk may change (a
	   desk preset, another collection): the out is found again by its id. */
	const QString id = out->id;
	if (cueRisk()) {
		/* A Desktop-audio track would hear this output and feed back. */
		QMessageBox::warning(parent, text("Console.FeedbackTitle"), text("Console.FeedbackCue"));
		Strip *now = byId(id);
		return now && outMonitored(now);
	}
	/* OBS's own Desktop Audio records the speakers Listen plays on: the
	   stream would get the mix twice (an echo). Muting it is the easy fix;
	   it can be unmuted in the Audio Mixer at any time. */
	const QStringList echo = obsDesktopHearingListen();
	blog(LOG_INFO, "[studio-mixer] Listen: monitoring on %s; OBS Desktop Audio recording it: %s",
	     monitoringEndpoint().toUtf8().constData(),
	     echo.isEmpty() ? "none" : echo.join(QStringLiteral(", ")).toUtf8().constData());
	if (!echo.isEmpty()) {
		QMessageBox box(QMessageBox::Warning, text("Console.FeedbackTitle"),
				text("Listen.Echo").arg(echo.join(QStringLiteral(", "))), QMessageBox::NoButton, parent);
		QPushButton *mute = box.addButton(text("Listen.MuteAndListen"), QMessageBox::AcceptRole);
		QPushButton *anyway = box.addButton(text("Listen.Anyway"), QMessageBox::DestructiveRole);
		box.addButton(QMessageBox::Cancel);
		box.setDefaultButton(mute);
		box.exec();
		out = byId(id);
		if (!out || !out->source)
			return false;
		if (box.clickedButton() == mute) {
			for (const QString &name : echo)
				if (obs_source_t *s = obs_get_source_by_name(name.toUtf8().constData())) {
					obs_source_set_muted(s, true);
					obs_source_release(s);
				}
		} else if (box.clickedButton() != anyway) {
			return outMonitored(out);
		}
	}
	setOutMonitored(out, true);
	return true;
}

/* ---------------------------------------------------------------- editing */

Strip *Console::addTrack()
{
	auto s = std::make_unique<Strip>();
	s->kind = Kind::Track;
	s->id = newId("t");
	s->name = text("Console.TrackN").arg(tracks_.size() + 1);
	s->color = kPalette[tracks_.size() % 8];
	Strip *raw = s.get();
	tracks_.push_back(std::move(s));
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
	return raw;
}

Strip *Console::addReturn()
{
	if (returns_.size() >= kMaxReturns)
		return nullptr;
	auto s = std::make_unique<Strip>();
	s->kind = Kind::Return;
	s->id = newId("r");
	s->name = text("Console.ReturnN").arg(QChar('A' + static_cast<int>(returns_.size())));
	s->color = kMuted;
	Strip *raw = s.get();
	returns_.push_back(std::move(s));
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
	return raw;
}

Strip *Console::addOut()
{
	if (outs_.size() >= kMaxOuts)
		return nullptr;
	auto s = std::make_unique<Strip>();
	s->kind = Kind::Out;
	s->id = newId("o");
	s->name = outs_.empty() ? text("Console.Master") : text("Console.OutN").arg(outs_.size() + 1);
	s->color = kText;
	s->source = findOrCreateOut(s->id, outSourceName(s->name));
	if (!s->source)
		return nullptr;
	Strip *raw = s.get();
	outs_.push_back(std::move(s));
	bumpStructure();
	if (running()) {
		attachOuts();
		publish();
	}
	touched(true);
	notifyChanged();
	return raw;
}

void Console::removeStrip(Kind kind, int index)
{
	auto &l = list(kind);
	if (index < 0 || index >= static_cast<int>(l.size()))
		return;
	if (kind == Kind::Out) {
		if (index == 0)
			return; /* the Master stays */
		for (auto *group : {&tracks_, &returns_})
			for (auto &s : *group) {
				const int o = s->state->out.load();
				s->state->out = o == index ? 0 : o > index ? o - 1 : o;
			}
		/* Gone from OBS too, so its mixer strip goes. */
		if (l[static_cast<size_t>(index)]->source)
			obs_source_remove(l[static_cast<size_t>(index)]->source->source);
	}
	if (kind == Kind::Return)
		for (auto &t : tracks_) {
			for (size_t k = static_cast<size_t>(index); k + 1 < kMaxReturns; ++k)
				t->state->send[k] = t->state->send[k + 1].load();
			t->state->send[kMaxReturns - 1] = kSilentDb;
		}
	l.erase(l.begin() + index);
	bumpStructure();
	if (kind == Kind::Out)
		attachOuts();
	publish();
	touched(true);
	notifyChanged();
}

void Console::moveStrip(Kind kind, int from, int to)
{
	auto &l = list(kind);
	const int n = static_cast<int>(l.size());
	if (kind != Kind::Track || from < 0 || from >= n || to < 0 || to >= n || from == to)
		return;
	auto s = std::move(l[static_cast<size_t>(from)]);
	l.erase(l.begin() + from);
	l.insert(l.begin() + to, std::move(s));
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
}

std::vector<Strip *> Console::addStemTracks(const std::vector<QString> &files, QString *why)
{
	std::vector<Strip *> made;
	QStringList failed;
	for (const QString &file : files) {
		QString err;
		/* Read first (cached), so a bad file leaves no empty track behind. */
		if (!stems::load(file, &err)) {
			failed << QStringLiteral("%1: %2").arg(QFileInfo(file).fileName(), err);
			continue;
		}
		Strip *s = addTrack();
		if (!s)
			break;
		rename(s, stems::trackName(file));
		Input in;
		in.type = Input::Stem;
		in.device = file;
		in.label = QFileInfo(file).fileName();
		setInput(s, in);
		made.push_back(s);
	}
	if (why)
		*why = failed.join(QStringLiteral("\n"));
	return made;
}

void Console::rename(Strip *s, const QString &name)
{
	if (!s || name.trimmed().isEmpty())
		return;
	s->name = name.trimmed();
	/* OBS's mixer shows the same name with the desk's in front. */
	if (s->kind == Kind::Out && s->source) {
		const QString wanted = outSourceName(s->name);
		if (QString::fromUtf8(obs_source_get_name(s->source->source)) != wanted)
			obs_source_set_name(s->source->source,
					    uniqueSourceName(wanted, s->source->source).toUtf8().constData());
	}
	touched(true);
	notifyChanged();
}

void Console::setColor(Strip *s, const QColor &color)
{
	if (!s)
		return;
	s->color = color;
	touched(true);
	notifyChanged();
}

void Console::setRole(Strip *s, const QString &role)
{
	if (!s || s->role == role)
		return;
	s->role = role.left(32);
	applyDcas();
	bumpStructure(); /* the runner sees a relabel at once (its roles come from the structure) */
	touched(true);
	notifyChanged();
}

void Console::setInput(Strip *s, const Input &input)
{
	if (!s || s->kind != Kind::Track)
		return;
	const bool sameSource = s->source && input.type == s->input.type && input.device == s->input.device;
	s->input = input;
	s->state->inputChannels = input.channels;
	s->state->tone = input.type == Input::Tone;
	if (!sameSource)
		s->source = createInputSource(input, s->name);
	if (input.type == Input::Stem) {
		if (!s->stem || s->stem->path != QFileInfo(input.device).absoluteFilePath()) {
			QString why;
			s->stem = stems::load(input.device, &why);
			if (!s->stem)
				obs_log(LOG_WARNING, "mixing console: stem for '%s' not loaded: %s", s->name.toUtf8().constData(),
					why.toUtf8().constData());
		}
	} else {
		s->stem.reset();
	}
	publish();
	touched(true);
	notifyChanged();
}

bool Console::contains(const Strip *strip) const
{
	for (const auto *list : {&tracks_, &returns_, &outs_})
		for (const auto &s : *list)
			if (s.get() == strip)
				return true;
	return false;
}

Strip *Console::byId(const QString &id)
{
	for (auto *list : {&tracks_, &returns_, &outs_})
		for (auto &s : *list)
			if (s->id == id)
				return s.get();
	return nullptr;
}

std::shared_ptr<dsp::Device> Console::addDevice(Strip *s, const std::string &type, int position)
{
	/* An effect added by hand fades in too, after running warm. */
	return addDevice(s, type, position, nullptr, true, true);
}

std::shared_ptr<dsp::Device> Console::addDevice(Strip *s, const std::string &type, int position, obs_data_t *params,
						bool on, bool warm)
{
	if (!s || s->rack.size() >= kMaxRack)
		return nullptr;
	std::shared_ptr<dsp::Device> d = makeDevice(type, s);
	if (!d)
		return nullptr;
	d->prepare(sampleRate());
	/* Its values go in before it can be heard, so it never plays at its defaults. */
	if (params) {
		const auto &info = d->params();
		for (size_t p = 0; p < info.size(); ++p)
			if (obs_data_has_user_value(params, info[p].id.c_str()))
				d->set(p, obs_data_get_double(params, info[p].id.c_str()));
	}
	/* A rack that is resting (or a desk that hasn't played yet) takes it at once:
	   nothing is playing, so there is nothing to protect. */
	const bool silentNow = !running() || !graphRan_.load() || rackResting(s);
	if (!on)
		d->setOn(false);
	else if (warm && !silentNow)
		d->setOnWarm();
	else
		d->setOn(true);
	const int n = static_cast<int>(s->rack.size());
	const int at = position < 0 || position > n ? n : position;
	s->rack.insert(s->rack.begin() + at, d);
	bumpStructure();
	publish();
	touched(true);
	notifyChanged();
	return d;
}

std::shared_ptr<dsp::Device> Console::makeDevice(const std::string &type, const Strip *s) const
{
	const std::string prefix = kObsDevicePrefix;
	if (type.rfind(prefix, 0) == 0) {
		/* Named after its strip, so the plug-in's own window says where it is. */
		const QString name = text("Console.SourceNameFor").arg(s ? s->name : QString());
		return std::make_shared<ObsFilterDevice>(type.substr(prefix.size()), name);
	}
	if (type == kVst3DeviceType)
		return std::make_shared<Vst3Device>(s ? s->name : QString());
	return dsp::createDevice(type);
}

void Console::removeDevice(Strip *s, int position)
{
	if (!s || position < 0 || position >= static_cast<int>(s->rack.size()))
		return;
	const std::shared_ptr<dsp::Device> dev = s->rack[static_cast<size_t>(position)];
	const std::shared_ptr<dsp::Device> before =
		position + 1 < static_cast<int>(s->rack.size()) ? s->rack[static_cast<size_t>(position) + 1] : nullptr;
	s->rack.erase(s->rack.begin() + position);
	bumpStructure();
	deviceGlides_.erase(std::remove_if(deviceGlides_.begin(), deviceGlides_.end(),
					   [&](const DeviceGlide &g) { return g.device == dev; }),
			    deviceGlides_.end());
	bool kept = false;
	for (auto &g : s->ghosts)
		if (g.device == dev) {
			g.returning = false; /* a move in progress becomes a removal */
			kept = true;
		}
	/* While the rack plays, the effect stays in the audio graph, fading to
	   bypass (and delaying as it did, if it has latency) until it is done; a
	   resting rack, or an effect already off with no latency, goes at once. */
	const bool audible = running() && graphRan_.load() && !rackResting(s);
	if (!kept && audible && !(dev->fadedOut() && dev->latency() == 0)) {
		dev->retire(true);
		/* Room for another: only a ghost that has finished fading out and is not on its way
		   back in may be dropped to make it (never one that is still fading: that would be
		   a click). Over the hard limit the oldest finished one goes; if none has finished
		   they all keep waiting, which is a few more effects in the audio graph for 15 ms. */
		constexpr size_t kGhostSoftLimit = 8, kGhostHardLimit = 32;
		while (s->ghosts.size() >= kGhostSoftLimit) {
			auto it = std::find_if(s->ghosts.begin(), s->ghosts.end(),
					       [](const Strip::Ghost &g) { return !g.returning && g.device->fadedOut(); });
			if (it == s->ghosts.end())
				break;
			s->ghosts.erase(it);
		}
		if (s->ghosts.size() < kGhostHardLimit)
			s->ghosts.push_back({dev, before, false, std::chrono::steady_clock::now()});
		else
			dev->retire(true, true); /* (can't happen in practice: it would be 32 unfinished fades) */
	}
	publish();
	touched(true);
	notifyChanged();
}

void Console::moveDevice(Strip *s, int from, int to)
{
	const int n = s ? static_cast<int>(s->rack.size()) : 0;
	if (from < 0 || from >= n || to < 0 || to >= n || from == to)
		return;
	auto d = s->rack[static_cast<size_t>(from)];
	const std::shared_ptr<dsp::Device> before = from + 1 < n ? s->rack[static_cast<size_t>(from) + 1] : nullptr;
	s->rack.erase(s->rack.begin() + from);
	s->rack.insert(s->rack.begin() + to, d);
	bumpStructure();
	bool kept = false;
	for (auto &g : s->ghosts)
		if (g.device == d)
			kept = true; /* moved again while it waits: it keeps its first place */
	/* A move briefly sounds like the rack without this effect: it fades out
	   where it was and, when that is done, back in (warm) where it is now. A
	   rack that is resting, or an effect that is off, moves at once. */
	if (!kept && d->on() && running() && graphRan_.load() && !rackResting(s)) {
		d->retire(true);
		s->ghosts.push_back({d, before, true, std::chrono::steady_clock::now()});
	}
	publish();
	touched(true);
	notifyChanged();
}

void Console::beginBatch()
{
	++batch_;
}

void Console::endBatch()
{
	if (batch_ <= 0 || --batch_ > 0)
		return;
	if (batchPublish_) {
		batchPublish_ = false;
		publish();
	}
	if (batchChanged_) {
		batchChanged_ = false;
		emit changed();
	}
}

void Console::notifyChanged()
{
	if (batch_ > 0)
		batchChanged_ = true;
	else
		emit changed();
}

bool Console::rackResting(const Strip *s) const
{
	return s && running() && graphRan_.load() && s->state->resting.load();
}

std::vector<std::shared_ptr<dsp::Device>> Console::audioRack(const Strip &s) const
{
	if (s.ghosts.empty())
		return s.rack;
	std::vector<std::shared_ptr<dsp::Device>> out;
	out.reserve(s.rack.size() + s.ghosts.size());
	auto returning = [&](const dsp::Device *d) {
		for (const auto &g : s.ghosts)
			if (g.returning && g.device.get() == d)
				return true;
		return false;
	};
	for (const auto &d : s.rack) {
		/* Ghosts keep the place they had: in front of the effect they sat before. */
		for (const auto &g : s.ghosts)
			if (g.before == d)
				out.push_back(g.device);
		if (!returning(d.get())) /* a moving effect is at its old place until it has faded */
			out.push_back(d);
	}
	for (const auto &g : s.ghosts)
		if (!g.before || std::find(s.rack.begin(), s.rack.end(), g.before) == s.rack.end())
			out.push_back(g.device);
	return out;
}

void Console::touched(bool structural)
{
	/* Layout changes are saved with the collection 2 s after the last one.
	   Values (faders, knobs) at most every 30 s: moving a fader mustn't
	   rewrite the collection all through a service; OBS's own saves (and
	   exit) write the current values anyway. */
	static QTimer *timer = [] {
		auto *t = new QTimer();
		t->setSingleShot(true);
		QObject::connect(t, &QTimer::timeout, []() {
			if (Console::instance()->running())
				obs_frontend_save();
		});
		return t;
	}();
	if (!running())
		return;
	if (!structural)
		emit valuesChanged();
	if (structural) {
		if (!timer->isActive() || timer->remainingTime() > 2000)
			timer->start(2000);
	} else if (!timer->isActive()) {
		timer->start(30000);
	}
}

/* OBS's own volume on the out's source, in dB (the operator's). */
float Console::outObsDb(const Strip *out) const
{
	if (!out || !out->source)
		return 0.0f;
	const float v = obs_source_get_volume(out->source->source);
	return v <= 0.0f ? kSilentDb - 1 : static_cast<float>(dsp::gainToDb(v));
}

/* What the out plays at: OBS's volume plus the desk's own trim (the level an
   Autopilot run glides, ramped per sample in the audio thread; see setControl). */
float Console::outVolumeDb(const Strip *out) const
{
	if (!out || !out->source)
		return 0.0f;
	const float obs = outObsDb(out);
	const float trim = out->state->volumeDb.load();
	if (obs < kSilentDb || !std::isfinite(trim))
		return obs;
	return obs + trim;
}

/* The out's level, as the operator sets it: OBS's volume is set so that with
   the desk's trim the out plays at `db`. A trim that can't be made up by an
   OBS volume in range is cleared (a jump, at the operator's hand). */
void Console::setOutVolumeDb(Strip *out, float db)
{
	if (!out || !out->source)
		return;
	StripState &st = *out->state;
	float trim = st.volumeDb.load();
	if (!std::isfinite(trim) || trim == 0.0f || db - trim > 6.0f || db - trim < kSilentDb) {
		if (trim != 0.0f) {
			st.volumeRate.store(0.0f);
			st.volumeTarget.store(0.0f);
			st.volumeDb.store(0.0f);
		}
		trim = 0.0f;
	}
	obs_source_set_volume(out->source->source, fromDb(db - trim));
}

bool Console::outMuted(const Strip *out) const
{
	return out && out->source && obs_source_muted(out->source->source);
}

void Console::setOutMuted(Strip *out, bool muted)
{
	if (out && out->source)
		obs_source_set_muted(out->source->source, muted);
}

bool Console::outMonitored(const Strip *out) const
{
	if (!out || !out->source)
		return false;
	if (asio::Host::instance()->listenReady())
		return out->state->listen.load();
	return obs_source_get_monitoring_type(out->source->source) != OBS_MONITORING_TYPE_NONE;
}

void Console::setOutMonitored(Strip *out, bool on)
{
	if (!out || !out->source)
		return;
	/* `listen` is what was asked for; the route is the interface's outputs
	   when they are set for Listen, else OBS's monitoring device. */
	out->state->listen = on;
	const bool viaInterface = asio::Host::instance()->listenReady();
	obs_source_set_monitoring_type(out->source->source, on && !viaInterface ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT
										 : OBS_MONITORING_TYPE_NONE);
	touched();
}

void Console::listenRouteChanged()
{
	const bool viaInterface = asio::Host::instance()->listenReady();
	const bool moved = !listenRouted_ || viaInterface != listenVia_;
	listenRouted_ = true;
	listenVia_ = viaInterface;
	for (auto &o : outs_) {
		if (!o->source)
			continue;
		obs_source_t *source = o->source->source;
		const bool monitored = obs_source_get_monitoring_type(source) != OBS_MONITORING_TYPE_NONE;
		if (!moved) {
			/* Same route: through OBS, OBS's own setting is the truth (it may
			   have been changed in Advanced Audio Properties); through the
			   interface, nothing to move. */
			if (!viaInterface)
				o->state->listen = monitored;
			continue;
		}
		/* The route changed (or the console just started): Listen goes with it. */
		const bool want = o->state->listen.load() || monitored;
		o->state->listen = want;
		obs_source_set_monitoring_type(source, want && !viaInterface ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT
									     : OBS_MONITORING_TYPE_NONE);
	}
}

QString Console::listenRouteText() const
{
	asio::Host *host = asio::Host::instance();
	if (host->listenReady()) {
		const int first = host->listenOutput();
		return text("Asio.ListenVia").arg(host->driver()).arg(first + 1).arg(first + 2);
	}
	const char *name = nullptr, *id = nullptr;
	obs_get_audio_monitoring_device(&name, &id);
	return text("Asio.ListenObs").arg(QString::fromUtf8(name && *name ? name : "Default"));
}

/* ---------------------------------------------------------------- glides */

namespace {

/* The moving controls of a strip (published value away from its target at a
   positive rate). */
bool moving(float value, float target, float rate)
{
	return rate > 0.0f && std::fabs(value - target) > 1e-3f;
}

bool stripMoving(const StripState &st)
{
	if (moving(st.volumeDb.load(), st.volumeTarget.load(), st.volumeRate.load()) ||
	    moving(st.pan.load(), st.panTarget.load(), st.panRate.load()))
		return true;
	for (size_t r = 0; r < kMaxReturns; ++r)
		if (moving(st.send[r].load(), st.sendTarget[r].load(), st.sendRate[r].load()))
			return true;
	return false;
}

} // namespace

void Console::setControl(Strip *s, Control c, float target, float seconds)
{
	if (!s || !contains(s) || !std::isfinite(target))
		return;
	StripState &st = *s->state;
	const bool instant = !(seconds > 0.0f);
	/* An instant move writes the published value first (the audio thread takes
	   a change to it as a jump and drops any glide); a glide writes the rate
	   before the target, so a block never sees the old rate with the new target. */
	auto glide = [&](std::atomic<float> &value, std::atomic<float> &tgt, std::atomic<float> &rate, float to) {
		if (instant) {
			value.store(to);
			rate.store(0.0f);
			tgt.store(to);
		} else {
			rate.store(dsp::glideRate(value.load(), to, seconds));
			tgt.store(to);
		}
	};
	switch (c) {
	case Control::Volume: {
		const float to = std::clamp(target, -100.0f, 6.0f);
		if (s->kind == Kind::Out) {
			/* The out's own level is OBS's source volume, which stays the
			   operator's. A glide moves the desk's trim inside the out stage
			   instead (ramped per sample by the audio thread, no steps);
			   the trim's destination is saved with the strip. An instant
			   move sets OBS's volume (the operator's hand). */
			s->outGlide.target = to;
			if (instant) {
				s->outGlide.active = false;
				st.volumeRate.store(0.0f);
				st.volumeTarget.store(st.volumeDb.load());
				setOutVolumeDb(s, to);
				s->outSeenDb = outObsDb(s);
				s->outSeen = true;
			} else {
				const float trimTo = std::clamp(to - outObsDb(s), -100.0f, 24.0f);
				st.volumeRate.store(dsp::glideRate(st.volumeDb.load(), trimTo, seconds));
				st.volumeTarget.store(trimTo);
				s->outGlide.active = true;
			}
		} else {
			glide(st.volumeDb, st.volumeTarget, st.volumeRate, to);
		}
		break;
	}
	case Control::Pan:
		glide(st.pan, st.panTarget, st.panRate, std::clamp(target, -1.0f, 1.0f));
		break;
	case Control::Send0:
	case Control::Send1:
	case Control::Send2:
	case Control::Send3: {
		const size_t r = static_cast<size_t>(c) - static_cast<size_t>(Control::Send0);
		glide(st.send[r], st.sendTarget[r], st.sendRate[r], std::clamp(target, -100.0f, 6.0f));
		break;
	}
	case Control::Mute:
		if (s->kind == Kind::Out)
			setOutMuted(s, target > 0.5f);
		else
			st.mute.store(target > 0.5f);
		break;
	case Control::Solo:
		st.solo.store(target > 0.5f);
		break;
	}
	touched(false); /* emits valuesChanged */
}

void Console::operatorTouched(Strip *s, Control c)
{
	if (!s || !contains(s))
		return;
	StripState &st = *s->state;
	st.controlGen[static_cast<size_t>(c)].fetch_add(1);
	/* The glide stops where the control is now. */
	auto stop = [](std::atomic<float> &value, std::atomic<float> &tgt, std::atomic<float> &rate) {
		rate.store(0.0f);
		tgt.store(value.load());
	};
	switch (c) {
	case Control::Volume:
		if (s->kind == Kind::Out)
			s->outGlide.active = false;
		stop(st.volumeDb, st.volumeTarget, st.volumeRate);
		break;
	case Control::Pan:
		stop(st.pan, st.panTarget, st.panRate);
		break;
	case Control::Send0:
	case Control::Send1:
	case Control::Send2:
	case Control::Send3: {
		const size_t r = static_cast<size_t>(c) - static_cast<size_t>(Control::Send0);
		stop(st.send[r], st.sendTarget[r], st.sendRate[r]);
		break;
	}
	default:
		break;
	}
	emit operatorTouch(s->id, static_cast<int>(c), -1);
}

void Console::operatorTouchedDevice(Strip *s, int pos)
{
	if (!s || !contains(s) || pos < 0 || pos >= static_cast<int>(s->rack.size()))
		return;
	const std::shared_ptr<dsp::Device> dev = s->rack[static_cast<size_t>(pos)];
	dev->bumpGeneration();
	deviceGlides_.erase(std::remove_if(deviceGlides_.begin(), deviceGlides_.end(),
					   [&](const DeviceGlide &g) { return g.device == dev; }),
			    deviceGlides_.end());
	emit operatorTouch(s->id, -1, pos);
}

void Console::deviceEdited(const dsp::Device *device)
{
	for (auto *list : {&tracks_, &returns_, &outs_})
		for (auto &sp : *list)
			for (size_t pos = 0; pos < sp->rack.size(); ++pos)
				if (sp->rack[pos].get() == device) {
					operatorTouchedDevice(sp.get(), static_cast<int>(pos));
					return;
				}
	/* Not in a rack (being removed): the device still shows the touch. */
	const_cast<dsp::Device *>(device)->bumpGeneration();
}

uint32_t Console::controlGeneration(const Strip *s, Control c) const
{
	return s ? s->state->controlGen[static_cast<size_t>(c)].load() : 0;
}

void Console::glideDeviceParams(Strip *s, int pos, const std::vector<std::pair<size_t, double>> &targets, float seconds)
{
	if (!s || !contains(s) || pos < 0 || pos >= static_cast<int>(s->rack.size()))
		return;
	const std::shared_ptr<dsp::Device> dev = s->rack[static_cast<size_t>(pos)];
	if (!(seconds > 0.0f)) {
		dev->setMany(targets);
		emit valuesChanged();
		return;
	}
	const auto &info = dev->params();
	DeviceGlide glide;
	glide.stripId = s->id;
	glide.device = dev;
	glide.seconds = seconds;
	glide.start = std::chrono::steady_clock::now();
	for (const auto &t : targets) {
		if (t.first >= info.size())
			continue;
		const dsp::ParamInfo &pi = info[t.first];
		double to = std::clamp(t.second, pi.min, pi.max);
		const bool jump = pi.scale == dsp::Scale::Enum || pi.scale == dsp::Scale::Toggle;
		if (jump)
			to = std::round(to);
		const double from = dev->get(t.first);
		if (to == from)
			continue;
		glide.items.push_back({t.first, from, to, jump, pi.scale == dsp::Scale::Log && from > 0.0 && to > 0.0});
	}
	/* An earlier glide of this effect goes on from where it is, to where it was going. */
	for (auto it = deviceGlides_.begin(); it != deviceGlides_.end();) {
		if (it->device != dev) {
			++it;
			continue;
		}
		for (const auto &old : it->items) {
			const bool again = std::any_of(glide.items.begin(), glide.items.end(),
						       [&](const DeviceGlide::Item &i) { return i.index == old.index; });
			const double from = dev->get(old.index);
			if (!again && from != old.to)
				glide.items.push_back({old.index, from, old.to, old.jump, old.log && from > 0.0});
		}
		it = deviceGlides_.erase(it);
	}
	if (!glide.items.empty())
		deviceGlides_.push_back(std::move(glide));
}

void Console::stepDeviceGlides()
{
	const auto now = std::chrono::steady_clock::now();
	for (size_t i = 0; i < deviceGlides_.size();) {
		DeviceGlide &g = deviceGlides_[i];
		const Strip *strip = byId(g.stripId);
		if (!strip || std::find(strip->rack.begin(), strip->rack.end(), g.device) == strip->rack.end()) {
			deviceGlides_.erase(deviceGlides_.begin() + static_cast<long>(i));
			continue;
		}
		const double t = std::chrono::duration<double>(now - g.start).count() / g.seconds;
		std::vector<std::pair<size_t, double>> values;
		values.reserve(g.items.size());
		for (const auto &item : g.items) {
			if (t >= 1.0)
				values.emplace_back(item.index, item.to);
			else if (!item.jump)
				values.emplace_back(item.index, item.log ? item.from * std::pow(item.to / item.from, t)
									 : item.from + (item.to - item.from) * t);
		}
		g.device->setMany(values); /* one lock for the whole effect */
		if (t >= 1.0)
			deviceGlides_.erase(deviceGlides_.begin() + static_cast<long>(i));
		else
			++i;
	}
}

bool Console::overBudget(const Strip *s) const
{
	if (!s || !s->state->overBudget.load())
		return false;
	/* A return's flag means "has latency"; that only matters on air. */
	for (const auto &r : returns_)
		if (r.get() == s)
			return dsp::returnOverBudget(1, live());
	return true;
}

bool Console::live() const
{
	return obs_frontend_streaming_active() || obs_frontend_recording_active();
}

/* Effects fading out of the audio graph: dropped when they are done. */
void Console::serviceGhosts()
{
	const auto now = std::chrono::steady_clock::now();
	bool any = false;
	for (auto *list : {&tracks_, &returns_, &outs_})
		for (auto &sp : *list) {
			Strip &s = *sp;
			if (s.ghosts.empty())
				continue;
			const bool resting = rackResting(&s);
			for (auto it = s.ghosts.begin(); it != s.ghosts.end();) {
				const bool done = it->device->fadedOut();
				const bool late = now - it->since > std::chrono::milliseconds(500);
				bool leave;
				if (it->returning) {
					/* A move: back in at its new place, warm, once it has faded (or at once while resting). */
					leave = resting || done || late;
					if (leave)
						it->device->retire(false, resting);
				} else {
					/* A removal: once faded, it goes after its own latency has played out (plus a margin
					   for the UI tick); a rack that rests, or a fade that never ran, ends it at once. */
					if (done && it->doneAt.time_since_epoch().count() == 0)
						it->doneAt = now;
					const double lagS = static_cast<double>(it->device->latency()) / std::max(1.0, sampleRate()) + 0.1;
					const bool played = done && now - it->doneAt >= std::chrono::duration<double>(lagS);
					leave = resting || (done && it->device->latency() == 0) || played ||
						(!done && late && (!(running() && graphRan_.load()) || now - it->since > std::chrono::seconds(5)));
				}
				if (leave) {
					it = s.ghosts.erase(it);
					any = true;
				} else {
					++it;
				}
			}
		}
	if (any)
		publish();
}

double Console::distortionLimitDb(const QString &role)
{
	return dsp::distortionLimitDb(role.toStdString());
}

double Console::driveCapDb(const QString &role)
{
	return dsp::driveCapDb(role.toStdString());
}

/* The saturation watchdog (UI thread; the rules are dsp/satguard.hpp). An
   effect that stays 3 dB over the distortion limit for 2 s (the singer got
   louder than at setup) has its drive turned down 1 dB, ramped, never up. */
void Console::watchSaturation(double dt)
{
	std::unordered_set<const dsp::Device *> present;
	for (auto *list : {&tracks_, &returns_, &outs_})
		for (auto &sp : *list) {
			Strip &s = *sp;
			for (size_t pos = 0; pos < s.rack.size(); ++pos) {
				dsp::Device *dev = s.rack[pos].get();
				const float dist = dev->distortionDb();
				if (!std::isfinite(dist))
					continue;
				const int drive = dev->find("drive");
				if (drive < 0)
					continue;
				present.insert(dev);
				const double now = dev->get(static_cast<size_t>(drive));
				bool half = false;
				const double next = satWatch_[dev].step(dist, now, dev->on(), s.role.toStdString(), dt, &half);
				if (next < 0.0)
					continue;
				glideDeviceParams(&s, static_cast<int>(pos), {{static_cast<size_t>(drive), next}}, 0.5f);
				blog(LOG_INFO, "[studio-mixer] saturation on '%s' over its limit (%.1f dB): drive %.1f -> %.1f dB",
				     s.name.toUtf8().constData(), static_cast<double>(dist), now, next);
				emit saturationLowered(s.id, next, half);
			}
		}
	for (auto it = satWatch_.begin(); it != satWatch_.end();)
		it = present.count(it->first) ? std::next(it) : satWatch_.erase(it);
}

/* The UI tick, every 33 ms while the desk runs. */
void Console::tick()
{
	if (!running())
		return;
	++tickCount_;
	const auto now = std::chrono::steady_clock::now();
	double dt = lastTick_.time_since_epoch().count() == 0 ? 0.033 : std::chrono::duration<double>(now - lastTick_).count();
	dt = std::clamp(dt, 0.0, 0.5);
	lastTick_ = now;

	bool active = false;
	/* Faders, pans and sends glide on the audio thread: the UI only watches. */
	for (auto *list : {&tracks_, &returns_, &outs_})
		for (auto &sp : *list)
			if (stripMoving(*sp->state))
				active = true;

	/* The outs: their level and mute are OBS's own. A glide steps the source
	   volume; a change we didn't make is the operator's (or OBS's mixer). */
	for (auto &op : outs_) {
		Strip &o = *op;
		if (!o.source)
			continue;
		const float db = outObsDb(&o); /* OBS's own volume: the desk's trim glides apart from it */
		const bool muted = outMuted(&o);
		if (o.outSeen) {
			if (std::fabs(db - o.outSeenDb) > 0.02f) {
				o.outGlide.active = false;
				o.state->volumeRate.store(0.0f);
				o.state->volumeTarget.store(o.state->volumeDb.load());
				o.state->controlGen[static_cast<size_t>(Control::Volume)].fetch_add(1);
				emit operatorTouch(o.id, static_cast<int>(Control::Volume), -1);
			}
			if (muted != o.outSeenMuted) {
				o.state->controlGen[static_cast<size_t>(Control::Mute)].fetch_add(1);
				emit operatorTouch(o.id, static_cast<int>(Control::Mute), -1);
			}
		}
		/* The trim glides on the audio thread; here only to know when it is there. */
		if (o.outGlide.active) {
			if (moving(o.state->volumeDb.load(), o.state->volumeTarget.load(), o.state->volumeRate.load()))
				active = true;
			else
				o.outGlide.active = false;
		}
		o.outSeenDb = outObsDb(&o);
		o.outSeenMuted = muted;
		o.outSeen = true;
	}

	if (!deviceGlides_.empty()) {
		stepDeviceGlides();
		active = true;
	}
	serviceGhosts();

	watchAccum_ += dt;
	if (watchAccum_ >= 0.2) {
		watchSaturation(watchAccum_);
		watchAccum_ = 0.0;
	}

	/* The widgets refresh on every tick while something moves, and once more
	   when it stops (they read the final values then). */
	if (active || glidesWere_)
		emit valuesChanged();
	if (active != glidesWere_) {
		glidesWere_ = active;
		emit glidesActive(active);
	}
}

/* ---------------------------------------------------------------- hand-off */

void Console::publish()
{
	if (!running())
		return;
	if (batch_ > 0) { /* one publish for the whole batch */
		batchPublish_ = true;
		return;
	}
	applyDcas(); /* tracks added, removed or reloaded: their DCAs again */
	auto graph = std::make_shared<Graph>();
	std::vector<obs_source_t *> inputs;
	auto add = [this](std::vector<Graph::Node> &nodes, std::vector<std::unique_ptr<Strip>> &strips) {
		for (auto &s : strips)
			nodes.push_back({s->state, audioRack(*s), s->source, s->stem});
	};
	add(graph->tracks, tracks_);
	add(graph->returns, returns_);
	add(graph->outs, outs_);
	/* The stem transport runs as long as the longest stem on the desk. */
	uint64_t stemFrames = 0;
	for (auto &t : tracks_)
		if (t->stem)
			stemFrames = std::max(stemFrames, t->stem->frames);
	stems::Transport::instance().setLength(stemFrames, static_cast<uint32_t>(sampleRate()));
	for (auto &t : tracks_)
		if (t->source)
			inputs.push_back(t->source->source);

	/* The audio thread reads children_ while it builds its render order: hold
	   the lock only to swap the list, and call libobs after letting go. */
	std::vector<obs_source_t *> before;
	{
		std::lock_guard<std::mutex> lock(childMutex_);
		before = children_;
		children_ = inputs;
	}
	for (obs_source_t *old : before)
		if (std::find(inputs.begin(), inputs.end(), old) == inputs.end())
			obs_source_remove_active_child(engine_, old);
	for (obs_source_t *now : inputs)
		if (std::find(before.begin(), before.end(), now) == before.end())
			obs_source_add_active_child(engine_, now);
	graph->latency.assign(graph->tracks.size(), 0);
	/* A graph the audio thread never took is freed here, on the UI thread:
	   only graphs it ran go through trash_ (at most one a block, so the
	   audio thread never grows it). */
	std::shared_ptr<Graph> unused;
	{
		std::lock_guard<std::mutex> lock(pendingMutex_);
		unused = std::move(pending_);
		pending_ = std::move(graph);
	}
}

void Console::enumChildren(obs_source_enum_proc_t cb, void *param)
{
	std::lock_guard<std::mutex> lock(childMutex_);
	for (obs_source_t *child : children_)
		cb(engine_, child, param);
}

/* ---------------------------------------------------------------- audio */

bool Console::render(uint32_t mixers, size_t channels, size_t rate)
{
	/* Never wait on the audio thread. renderMutex_ is only contended while
	   stop() takes the graph away; the swap lock, if busy, just means the
	   new graph starts next block. */
	std::unique_lock<std::mutex> renderLock(renderMutex_, std::try_to_lock);
	if (!renderLock.owns_lock())
		return false;
	if (pendingMutex_.try_lock()) {
		if (pending_) {
			if (live_)
				trash_.push_back(std::move(live_));
			live_ = std::move(pending_);
		}
		pendingMutex_.unlock();
	}
	if (!live_)
		return false;
	Graph &g = *live_;
	graphRan_.store(true, std::memory_order_relaxed);

#ifdef STUDIO_MIXER_HAVE_SSE
	/* Flush denormals while we run (tails decaying to nothing are slow otherwise). */
	const unsigned int csr = _mm_getcsr();
	_mm_setcsr(csr | 0x8040);
#endif

	constexpr size_t N = AUDIO_OUTPUT_FRAMES;
	int mix = -1;
	for (int m = 0; m < MAX_AUDIO_MIXES; ++m)
		if (mixers & (1u << m)) {
			mix = m;
			break;
		}

	/* The block starts at the earliest input's timestamp, as a scene does. */
	uint64_t ts = 0;
	for (auto &t : g.tracks) {
		if (!t.source || obs_source_audio_pending(t.source->source))
			continue;
		const uint64_t s = obs_source_get_audio_timestamp(t.source->source);
		if (s && (!ts || s < ts))
			ts = s;
	}
	const uint64_t duration = static_cast<uint64_t>(N) * 1000000000ull / rate;
	if (!ts) {
		/* No source to follow: the block after the one OBS mixed last. */
		const uint64_t tick = tickTs.load();
		ts = tick ? tick + duration : (lastTs_ ? lastTs_ + duration : 0);
		if (!ts) {
#ifdef STUDIO_MIXER_HAVE_SSE
			_mm_setcsr(csr);
#endif
			return false;
		}
	}
	lastTs_ = ts;
	blockTs.store(ts);

	/* The latency budget in samples, fixed for every strip (tracks, returns
	   and outs) and recomputed only when the rate changes, so one rack's
	   latency never moves another strip. */
	if (rate != budgetRate_) {
		budgetRate_ = rate;
		budgetSamples_ = std::min(static_cast<int>(static_cast<double>(rate) * kLatencyBudgetMs / 1000.0 + 0.5),
					  static_cast<int>(dsp::LineUp::kSize) - 1);
		for (auto *nodes : {&g.tracks, &g.returns, &g.outs})
			for (auto &n : *nodes)
				n.state->lineUp.reset();
	}
	/* Faders, pans and sends step toward their targets. The audio thread owns
	   the current values and publishes them for the UI. */
	{
		const double blockDt = static_cast<double>(N) / static_cast<double>(rate);
		auto step = [&](StripState &st, bool sends) {
			st.volSlot.advance(st.volumeDb, st.volumeTarget, st.volumeRate, blockDt);
			st.panSlot.advance(st.pan, st.panTarget, st.panRate, blockDt);
			if (sends)
				for (size_t r = 0; r < kMaxReturns; ++r)
					st.sendSlot[r].advance(st.send[r], st.sendTarget[r], st.sendRate[r], blockDt);
		};
		for (auto &t : g.tracks)
			step(*t.state, true);
		for (auto &r : g.returns)
			step(*r.state, false);
		/* An out's volumeDb is its trim (the desk's own, under OBS's volume). */
		for (auto &o : g.outs)
			o.state->volSlot.advance(o.state->volumeDb, o.state->volumeTarget, o.state->volumeRate, blockDt);
	}

	/* A rack fed nothing but digital silence for longer than its tails leaves
	   the (silent) block as it is, so an unused console costs next to nothing.
	   Latency still counts, so tracks stay lined up. */
	const int restBlocks = static_cast<int>(rate * kRestSeconds / N);
	auto runRack = [&](StripState &st, const std::vector<std::shared_ptr<dsp::Device>> &rack, float *l, float *r) {
		if (rack.empty()) {
			st.resting.store(false, std::memory_order_relaxed);
			return;
		}
		if (!silent(l, r, N))
			st.silentBlocks = 0;
		else if (st.silentBlocks < restBlocks)
			++st.silentBlocks;
		const bool resting = st.silentBlocks >= restBlocks && st.restOut && canRest(rack);
		st.resting.store(resting, std::memory_order_relaxed);
		if (resting)
			return;
		for (auto &d : rack) {
			d->process(l, r, static_cast<int>(N));
			if (dynamic_cast<const HostedDevice *>(d.get()))
				sanitize(l, r, N);
		}
		st.restOut = silent(l, r, N);
	};
	/* After a strip's rack has run: its latency against the budget, scheduled
	   so the line-up changes at the exact sample the changed audio arrives. */
	auto lineUpRack = [&](StripState &st, const std::vector<std::shared_ptr<dsp::Device>> &rack) {
		int lat = 0;
		for (auto &d : rack)
			lat += d->effectiveLatency();
		st.overBudget.store(st.lineUp.setRackLatency(lat, budgetSamples_), std::memory_order_relaxed);
		return lat;
	};

	const size_t nRet = std::min<size_t>(g.returns.size(), kMaxReturns);
	const size_t nOut = std::min<size_t>(g.outs.size(), kMaxOuts);
	std::memset(sendBuf_, 0, sizeof(sendBuf_));
	std::memset(outBuf_, 0, sizeof(outBuf_));

	bool trackSolo = false, returnSolo = false;
	for (auto &t : g.tracks)
		trackSolo = trackSolo || t.state->solo.load();
	for (auto &r : g.returns)
		returnSolo = returnSolo || r.state->solo.load();

	/* Stems: every one from the same playhead this block. */
	stems::Transport &transport = stems::Transport::instance();
	const bool stemsPlaying = transport.playing();
	const uint64_t stemFrom = transport.blockStart();
	const uint64_t stemLength = transport.length();
	const bool stemLoop = transport.loop();

	/* The Copilot runs this block (and knows the block's length). */
	const bool copilot = copilotOn_.load(std::memory_order_relaxed);
	if (rate != copilotRate_) {
		copilotCore_.prepare(static_cast<double>(rate), N);
		copilotRate_ = rate;
	}

	/* Inputs and racks. */
	/* Sized by publish() on the UI thread: nothing is allocated here. */
	std::vector<int> &latency = g.latency;
	for (size_t ti = 0; ti < g.tracks.size(); ++ti) {
		auto &t = g.tracks[ti];
		StripState &st = *t.state;
		std::memset(st.buf, 0, sizeof(st.buf));
		latency[ti] = 0;
		if (t.source && mix >= 0 && !obs_source_audio_pending(t.source->source)) {
			const uint64_t s = obs_source_get_audio_timestamp(t.source->source);
			const size_t pos = s > ts ? static_cast<size_t>((s - ts) * rate / 1000000000ull) : 0;
			if (s && pos < N && (obs_source_get_audio_mixers(t.source->source) & (1u << mix))) {
				struct obs_source_audio_mix in;
				obs_source_get_audio_mix(t.source->source, &in);
				const float *a = in.output[mix].data[0];
				const float *b = channels > 1 ? in.output[mix].data[1] : a;
				const int mode = st.inputChannels.load();
				if (mode == 1)
					b = a;
				else if (mode == 2)
					a = b;
				if (a && b) {
					std::memcpy(st.buf[0] + pos, a, (N - pos) * sizeof(float));
					std::memcpy(st.buf[1] + pos, b, (N - pos) * sizeof(float));
					sanitize(st.buf[0], st.buf[1], N);
				}
			}
		}
		if (st.tone.load()) {
			/* Test tone: 1 kHz at -18 dBFS, a soundcheck without a mic. */
			const double step = 2.0 * dsp::kPi * 1000.0 / static_cast<double>(rate);
			for (size_t i = 0; i < N; ++i) {
				const float v = static_cast<float>(0.12589254 * std::sin(st.tonePhase));
				st.buf[0][i] = st.buf[1][i] = v;
				st.tonePhase += step;
			}
			st.tonePhase = std::fmod(st.tonePhase, 2.0 * dsp::kPi);
		}
		if (t.stem && stemsPlaying)
			stems::readClip(*t.stem, stemFrom, N, stemLength, stemLoop, st.buf[0], st.buf[1]);
		/* The Analyzer hears the input before the rack (what Auto EQ corrects). */
		if (analysis::tapping.load(std::memory_order_relaxed)) {
			const uint64_t w = st.tapWritten.load(std::memory_order_relaxed);
			for (size_t i = 0; i < N; ++i) {
				const uint64_t at = (w + i) % StripState::kTapSize;
				st.tap[0][at].store(st.buf[0][i], std::memory_order_relaxed);
				st.tap[1][at].store(st.buf[1][i], std::memory_order_relaxed);
			}
			st.tapWritten.store(w + N, std::memory_order_release);
		}
		runRack(st, t.rack, st.buf[0], st.buf[1]);
		/* ...and after it, before the fader (the level the effects made). */
		if (analysis::tapping.load(std::memory_order_relaxed)) {
			const uint64_t w = st.postWritten.load(std::memory_order_relaxed);
			for (size_t i = 0; i < N; ++i) {
				const uint64_t at = (w + i) % StripState::kTapSize;
				st.postTap[0][at].store(st.buf[0][i], std::memory_order_relaxed);
				st.postTap[1][at].store(st.buf[1][i], std::memory_order_relaxed);
			}
			st.postWritten.store(w + N, std::memory_order_release);
		}
		/* The Copilot measures each track here too: after the rack, before the fader. */
		if (copilot)
			copilotCore_.measure(st.copilot, st.buf[0], st.buf[1], N);
		latency[ti] = lineUpRack(st, t.rack);
	}
	if (stemsPlaying)
		transport.advance(stemFrom, N);

	auto ramp = [](double from, double to, size_t i) { return from + (to - from) * (static_cast<double>(i + 1) / N); };
	auto raisePeak = [](std::atomic<float> &peak, float v) {
		if (v > peak.load())
			peak.store(v);
	};

	/* The Copilot: every track's automatic gain, once per block (it reacts
	   within this block or the next: under 50 ms). Off: each gain folds into
	   its fader once (the mix stays as it is), then stays 0. */
	if (copilot) {
		/* Just switched on: every track's fader base is taken again. */
		if (!copilotWasOn_)
			for (auto &t : g.tracks)
				t.state->copilot.baseSet = false;
		copilotCore_.aloneS = copilotAlone_.load(std::memory_order_relaxed);
		copilotCore_.frozen = copilotFrozen_.load(std::memory_order_relaxed);
		/* The rules cross in groups: a group written by one SetCopilot (seq even again) is taken whole in one
		   block, so two tracks given orders together start their fades in the same block. */
		auto readRules = [&g](std::vector<CopilotRule> &into) {
			into.resize(g.tracks.size());
			for (size_t ti = 0; ti < g.tracks.size(); ++ti) {
				StripState &st = *g.tracks[ti].state;
				CopilotRule &rule = into[ti];
				rule.managed = st.copilotManaged.load(std::memory_order_relaxed);
				rule.lead = st.copilotLead.load(std::memory_order_relaxed);
				rule.vocal = st.copilotVocal.load(std::memory_order_relaxed);
				rule.speech = st.copilotSpeech.load(std::memory_order_relaxed);
				rule.placeLu = st.copilotPlace.load(std::memory_order_relaxed);
				rule.fadeS = st.copilotFadeS.load(std::memory_order_relaxed);
				rule.fadeGen = st.copilotFadeGen.load(std::memory_order_relaxed);
				rule.rebaseGen = st.copilotRebaseGen.load(std::memory_order_relaxed);
				rule.handsOff = st.copilotHandsOff.load(std::memory_order_relaxed);
			}
		};
		const uint32_t seq = copilotSeq_.load(std::memory_order_acquire);
		if (copilotRules_.size() != g.tracks.size() || !copilotWasOn_)
			copilotSeenSeq_ = 0xffffffffu;
		if (!(seq & 1u) && seq != copilotSeenSeq_) {
			readRules(copilotRulesNew_);
			/* The profile and the phase are part of the group: read with the rules, applied with them. */
			const int profileNew = copilotProfile_.load(std::memory_order_relaxed);
			const int phaseNew = copilotPhase_.load(std::memory_order_relaxed);
			/* The data loads above must not move after the check below (matters off x86). */
			std::atomic_thread_fence(std::memory_order_acquire);
			if (copilotSeq_.load(std::memory_order_relaxed) == seq) {
				/* Keep each track's fader (read fresh below); a new set replaces the old. */
				copilotRules_.swap(copilotRulesNew_);
				copilotSeenSeq_ = seq;
				copilotCore_.profile = profileNew == 1 ? CopilotProfile::Assist : CopilotProfile::Engineer;
				copilotCore_.phase = phaseNew == 1 ? CopilotPhase::Between : CopilotPhase::Song;
			}
		}
		if (copilotRules_.size() != g.tracks.size())
			copilotRules_.resize(g.tracks.size());
		copilotStates_.clear();
		for (size_t ti = 0; ti < g.tracks.size(); ++ti) {
			StripState &st = *g.tracks[ti].state;
			copilotRules_[ti].faderDb = st.volumeDb.load(std::memory_order_relaxed);
			copilotRules_[ti].dcaDb = st.dcaDb.load(std::memory_order_relaxed);
			copilotRules_[ti].touchGen = st.controlGen[static_cast<size_t>(Control::Volume)].load(std::memory_order_relaxed);
			copilotStates_.push_back(&st.copilot);
		}
		/* Frozen (an Autopilot listen): the gains stay where they are. */
		if (!copilotFrozen_.load(std::memory_order_relaxed))
			copilotCore_.step(copilotRules_, copilotStates_);
		for (auto &t : g.tracks) {
			StripState &st = *t.state;
			st.autoDb.store(static_cast<float>(st.copilot.gainDb), std::memory_order_relaxed);
			st.copilotPlaying.store(st.copilot.playing, std::memory_order_relaxed);
			st.copilotLevel.store(static_cast<float>(st.copilot.slowDb), std::memory_order_relaxed);
			st.copilotTarget.store(static_cast<float>(st.copilot.targetDb), std::memory_order_relaxed);
			st.copilotFadeLeft.store(static_cast<float>(st.copilot.fadeLeftS), std::memory_order_relaxed);
			st.copilotFading.store(st.copilot.fading, std::memory_order_relaxed);
			st.copilotRangeHit.store(st.copilot.rangeHit, std::memory_order_relaxed);
			st.copilotSurge.store(st.copilot.surge, std::memory_order_relaxed);
			st.copilotAloneNow.store(st.copilot.alone, std::memory_order_relaxed);
			st.copilotWarm.store(st.copilot.warm, std::memory_order_relaxed);
			st.copilotPeakAvg.store(static_cast<float>(st.copilot.peakAvgDb), std::memory_order_relaxed);
			st.copilotTooLoud.store(st.copilot.tooLoud, std::memory_order_relaxed);
			st.copilotLoudIntended.store(st.copilot.loudIntended, std::memory_order_relaxed);
			const bool refShown = copilotCore_.profile == CopilotProfile::Assist && st.copilot.holdRefSet && st.copilot.warm;
			st.copilotRefDb.store(static_cast<float>(st.copilot.holdRef), std::memory_order_relaxed);
			st.copilotRefValid.store(refShown, std::memory_order_relaxed);
		}
	} else {
		for (auto &t : g.tracks) {
			StripState &st = *t.state;
			if (st.copilot.gainDb != 0.0) {
				/* The gain folds into the fader's target as well as its value,
				   so a glide in flight keeps going where it was going. */
				const float old = st.volumeDb.load();
				const float now = std::clamp(old + static_cast<float>(st.copilot.gainDb), -100.0f, 6.0f);
				st.volSlot.cur = st.volSlot.last = now;
				st.volumeDb.store(now);
				st.volumeTarget.store(std::clamp(st.volumeTarget.load() + (now - old), -100.0f, 6.0f));
				st.copilot.gainDb = 0.0;
				st.autoDb.store(0.0f, std::memory_order_relaxed);
			}
		}
	}

	copilotWasOn_ = copilot;

	/* Faders, pan, sends, routing. */
	for (size_t ti = 0; ti < g.tracks.size(); ++ti) {
		StripState &st = *g.tracks[ti].state;
		/* Lined up to the budget (the rack's latency was set after it ran). */
		st.lineUp.process(st.buf[0], st.buf[1], N);

		const bool muted = st.mute.load() || st.dcaMute.load();
		const bool direct = !muted && (trackSolo ? st.solo.load() : !returnSolo);
		const bool feeds = !muted && (!trackSolo || st.solo.load());
		double tl, tr;
		panGains(st.pan.load(), tl, tr);
		/* The track's fader plus its DCAs (theirs on top, never moving it) plus
		   the Copilot's automatic gain (the fader stays the operator's). */
		const double vol = fromDb(st.volumeDb.load() + st.dcaDb.load() +
					  (copilot ? static_cast<float>(st.copilot.gainDb) : 0.0f));
		const double gl = direct ? vol * tl : 0.0, gr = direct ? vol * tr : 0.0;
		const double fl = feeds ? vol * tl : 0.0, fr = feeds ? vol * tr : 0.0;
		const int o = nOut ? std::clamp(st.out.load(), 0, static_cast<int>(nOut) - 1) : 0;
		float peak[2] = {0, 0};
		const double gl0 = st.gain[0], gr0 = st.gain[1];
		/* The send uses the fader without the solo/direct switch (sends follow
		   mute and solo-in-place, not a soloed return). */
		std::array<double, kMaxReturns> sendTarget{};
		for (size_t r = 0; r < nRet; ++r)
			sendTarget[r] = fromDb(st.send[r].load());
		for (size_t i = 0; i < N; ++i) {
			const double l = st.buf[0][i], rr = st.buf[1][i];
			const double cl = ramp(gl0, gl, i), cr = ramp(gr0, gr, i);
			const float yl = static_cast<float>(l * cl), yr = static_cast<float>(rr * cr);
			if (nOut) {
				outBuf_[o][0][i] += yl;
				outBuf_[o][1][i] += yr;
			}
			peak[0] = std::max(peak[0], std::abs(yl));
			peak[1] = std::max(peak[1], std::abs(yr));
			for (size_t r = 0; r < nRet; ++r) {
				const double s = ramp(st.sendGain[r], sendTarget[r], i);
				if (s == 0.0)
					continue;
				sendBuf_[r][0][i] += static_cast<float>(l * fl * s);
				sendBuf_[r][1][i] += static_cast<float>(rr * fr * s);
			}
		}
		st.gain[0] = gl, st.gain[1] = gr;
		for (size_t r = 0; r < nRet; ++r)
			st.sendGain[r] = sendTarget[r];
		raisePeak(st.peak[0], peak[0]);
		raisePeak(st.peak[1], peak[1]);
	}

	/* Returns. */
	for (size_t r = 0; r < nRet; ++r) {
		StripState &st = *g.returns[r].state;
		std::memcpy(st.buf, sendBuf_[r], sizeof(st.buf));
		runRack(st, g.returns[r].rack, st.buf[0], st.buf[1]);
		/* A return is NOT lined up to the budget: the sends were taken after the
		   track's own line-up, so the budget is already in the wet signal and
		   delaying the return again would put the wet path a second budget
		   behind the dry one. The rack's own latency is only reported (a
		   return with latency is over budget while live, see overBudget). */
		{
			int lat = 0;
			for (auto &d : g.returns[r].rack)
				lat += d->effectiveLatency();
			st.overBudget.store(lat > 0, std::memory_order_relaxed); /* ("has latency"; overBudget() adds the live test) */
		}
		const bool audible = !st.mute.load() && (!returnSolo || st.solo.load());
		double tl, tr;
		panGains(st.pan.load(), tl, tr);
		const double vol = audible ? fromDb(st.volumeDb.load()) : 0.0;
		const int o = nOut ? std::clamp(st.out.load(), 0, static_cast<int>(nOut) - 1) : 0;
		float peak[2] = {0, 0};
		for (size_t i = 0; i < N; ++i) {
			const float yl = static_cast<float>(st.buf[0][i] * ramp(st.gain[0], vol * tl, i));
			const float yr = static_cast<float>(st.buf[1][i] * ramp(st.gain[1], vol * tr, i));
			if (nOut) {
				outBuf_[o][0][i] += yl;
				outBuf_[o][1][i] += yr;
			}
			peak[0] = std::max(peak[0], std::abs(yl));
			peak[1] = std::max(peak[1], std::abs(yr));
		}
		st.gain[0] = vol * tl, st.gain[1] = vol * tr;
		raisePeak(st.peak[0], peak[0]);
		raisePeak(st.peak[1], peak[1]);
	}

	/* Outputs: rack, then to OBS. Volume and mute are OBS's own on the source. */
	asio::Host *host = asio::Host::instance();
	const bool listenOut = host->listenReady();
	if (listenOut)
		std::memset(listenBuf_, 0, sizeof(listenBuf_));
	for (size_t oi = 0; oi < nOut; ++oi) {
		auto &out = g.outs[oi];
		StripState &st = *out.state;
		float *l = outBuf_[oi][0], *r = outBuf_[oi][1];
		runRack(st, out.rack, l, r);
		lineUpRack(st, out.rack);
		st.lineUp.process(l, r, N);
		/* The out's trim, ramped across the block per sample so a glide is smooth. */
		{
			const double g1 = fromDb(st.volumeDb.load());
			const double g0 = st.outTrimGain;
			if (g0 != 1.0 || g1 != 1.0)
				for (size_t i = 0; i < N; ++i) {
					const double gi = ramp(g0, g1, i);
					l[i] = static_cast<float>(l[i] * gi);
					r[i] = static_cast<float>(r[i] * gi);
				}
			st.outTrimGain = g1;
		}
		/* Nothing that isn't a number reaches OBS (or the stream). */
		sanitize(l, r, N);
		/* The Analyzer hears each out after its rack (the stream's loudness). */
		if (analysis::tapping.load(std::memory_order_relaxed)) {
			const uint64_t w = st.tapWritten.load(std::memory_order_relaxed);
			for (size_t i = 0; i < N; ++i) {
				const uint64_t at = (w + i) % StripState::kTapSize;
				st.tap[0][at].store(l[i], std::memory_order_relaxed);
				st.tap[1][at].store(r[i], std::memory_order_relaxed);
			}
			st.tapWritten.store(w + N, std::memory_order_release);
		}
		float peak[2] = {0, 0};
		for (size_t i = 0; i < N; ++i) {
			peak[0] = std::max(peak[0], std::abs(l[i]));
			peak[1] = std::max(peak[1], std::abs(r[i]));
		}
		raisePeak(st.peak[0], peak[0]);
		raisePeak(st.peak[1], peak[1]);
		if (!out.source)
			continue;
		if (listenOut && st.listen.load() && !obs_source_muted(out.source->source)) {
			/* Listen out of the interface: after OBS's fader, as OBS's own
			   monitoring would be (OBS filters on the output aren't heard). */
			const float vol = obs_source_get_volume(out.source->source);
			for (size_t i = 0; i < N; ++i) {
				listenBuf_[0][i] += l[i] * vol;
				listenBuf_[1][i] += r[i] * vol;
			}
		}

		struct obs_source_audio audio = {};
		if (channels == 1) {
			for (size_t i = 0; i < N; ++i)
				pushBuf_[0][i] = 0.5f * (l[i] + r[i]);
			audio.data[0] = reinterpret_cast<const uint8_t *>(pushBuf_[0]);
		} else {
			audio.data[0] = reinterpret_cast<const uint8_t *>(l);
			audio.data[1] = reinterpret_cast<const uint8_t *>(r);
			for (size_t ch = 2; ch < channels && ch < MAX_AUDIO_CHANNELS; ++ch) {
				std::memset(pushBuf_[ch], 0, sizeof(pushBuf_[ch]));
				audio.data[ch] = reinterpret_cast<const uint8_t *>(pushBuf_[ch]);
			}
		}
		audio.frames = static_cast<uint32_t>(N);
		audio.speakers = static_cast<enum speaker_layout>(channels);
		audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
		audio.samples_per_sec = static_cast<uint32_t>(rate);
		audio.timestamp = ts;
		obs_source_output_audio(out.source->source, &audio);
	}
	/* Silence too, so the interface's Listen stays in step with OBS. */
	if (listenOut)
		host->pushListen(listenBuf_[0], listenBuf_[1], N);

#ifdef STUDIO_MIXER_HAVE_SSE
	_mm_setcsr(csr);
#endif
	/* The engine adds nothing to OBS's mix itself: the outputs carry it. */
	return false;
}

/* ---------------------------------------------------------------- wiring */

namespace {

void saveCallback(obs_data_t *data, bool saving, void *)
{
	Console::instance()->onSave(data, saving);
}

} // namespace

void initConsole()
{
	static obs_source_info engine = {};
	engine.id = kEngineId;
	engine.type = OBS_SOURCE_TYPE_INPUT;
	/* Composite, like a scene: libobs refuses a composite that also says AUDIO,
	   and renders a composite's audio_render without it. No VIDEO: nothing is drawn. */
	engine.output_flags = OBS_SOURCE_COMPOSITE | OBS_SOURCE_CAP_DISABLED;
	engine.get_name = engineName;
	engine.create = engineCreate;
	engine.destroy = engineDestroy;
	engine.audio_render = engineRender;
	engine.enum_active_sources = engineEnum;
	engine.enum_all_sources = engineEnum;
	obs_register_source(&engine);

	static obs_source_info out = {};
	out.id = kOutId;
	out.type = OBS_SOURCE_TYPE_INPUT;
	out.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DO_NOT_DUPLICATE;
	out.get_name = outName;
	out.create = outCreate;
	out.destroy = outDestroy;
	out.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT;
	obs_register_source(&out);

	registerFilterCarrier();
	asio::registerInputSource();
	channels::registerInputSource();
	audio::registerInputSource();
	Console::instance();
	QObject::connect(asio::Host::instance(), &asio::Host::stateChanged, Console::instance(),
			 []() { Console::instance()->listenRouteChanged(); });
	obs_frontend_add_save_callback(saveCallback, nullptr);
	obs_frontend_add_preload_callback(preloadCallback, nullptr);
	signal_handler_connect(obs_get_signal_handler(), "source_create", sourceCreated, nullptr);
}

void shutdownConsole()
{
	signal_handler_disconnect(obs_get_signal_handler(), "source_create", sourceCreated, nullptr);
	obs_frontend_remove_preload_callback(preloadCallback, nullptr);
	releaseHeld();
	obs_frontend_remove_save_callback(saveCallback, nullptr);
	/* The console stopped at EXIT, so no device holds a plug-in now. */
	releaseVst3Modules();
}

} // namespace studiomixer::console
