/*
Studio Mixer: a VST 3 plug-in as a console device.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "vst3-device.hpp"

#include "../mixer-style.hpp"
#include "../protection.hpp"
#include "console.hpp"
#include "vst3-editor.hpp"

#include <obs-module.h>
#include <obs.h>
#include <plugin-support.h>

#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/connectionproxy.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace studiomixer::console {

namespace {

constexpr int kFrames = AUDIO_OUTPUT_FRAMES;
/* The console lines tracks up within 8192 samples (its delay lines and the
   device bypass are that long). */
constexpr size_t kRing = 8192;
constexpr int kMaxLatency = static_cast<int>(kRing) - 1;

/* One parameter value crossing threads. */
struct ParamChange {
	ParamID id = 0;
	ParamValue value = 0.0;
};

/* Single producer, single consumer, never blocks or allocates. */
template<size_t N> class ChangeQueue {
public:
	bool push(const ParamChange &c)
	{
		const size_t w = write_.load(std::memory_order_relaxed);
		const size_t next = (w + 1) % N;
		if (next == read_.load(std::memory_order_acquire))
			return false;
		items_[w] = c;
		write_.store(next, std::memory_order_release);
		return true;
	}
	bool pop(ParamChange &c)
	{
		const size_t r = read_.load(std::memory_order_relaxed);
		if (r == write_.load(std::memory_order_acquire))
			return false;
		c = items_[r];
		read_.store((r + 1) % N, std::memory_order_release);
		return true;
	}
	/* Consumer side only. */
	void clear() { read_.store(write_.load(std::memory_order_acquire), std::memory_order_release); }

private:
	std::array<ParamChange, N> items_{};
	std::atomic<size_t> read_{0}, write_{0};
};

class MixerHostApplication : public HostApplication {
public:
	tresult PLUGIN_API getName(String128 name) override
	{
		const char16_t *ours = u"Studio Mixer";
		size_t i = 0;
		for (; ours[i] && i + 1 < 128; ++i)
			name[i] = static_cast<TChar>(ours[i]);
		name[i] = 0;
		return kResultOk;
	}
};

FUnknown *hostContext()
{
	static IPtr<MixerHostApplication> app = owned(new MixerHostApplication());
	return app.get();
}

/* The audio effects in a module (instruments have no place in a rack). */
std::vector<VST3::Hosting::ClassInfo> effects(const VST3::Hosting::Module::Ptr &module)
{
	std::vector<VST3::Hosting::ClassInfo> list;
	for (const auto &info : module->getFactory().classInfos()) {
		if (info.category() != kVstAudioEffectClass)
			continue;
		const auto &subs = info.subCategories();
		const bool instrument = std::find(subs.begin(), subs.end(), PlugType::kInstrument) != subs.end();
		const bool fx = std::find(subs.begin(), subs.end(), PlugType::kFx) != subs.end();
		if (instrument && !fx)
			continue;
		list.push_back(info);
	}
	return list;
}

QString utf8(const std::string &s)
{
	return QString::fromUtf8(s.c_str());
}

/* What the chooser learned about each module when it was loaded: its
   effects' names, none for instruments only (left out of the list). Kept in
   plugin_config/studio-mixer/vst3-plugins.json by path, with the time of
   the module's file, so a reinstalled plug-in is looked at afresh. */
struct Seen {
	qint64 stamp = 0;
	QStringList effects;
};

QString seenPath()
{
	char *path = obs_module_config_path("vst3-plugins.json");
	const QString out = QString::fromUtf8(path ? path : "");
	bfree(path);
	return out;
}

std::map<QString, Seen> &seen()
{
	static std::map<QString, Seen> list;
	static bool loaded = false;
	if (!loaded) {
		loaded = true;
		QFile file(seenPath());
		if (file.open(QIODevice::ReadOnly)) {
			const QJsonObject all = QJsonDocument::fromJson(file.readAll()).object();
			for (auto it = all.begin(); it != all.end(); ++it) {
				const QJsonObject entry = it.value().toObject();
				Seen s;
				s.stamp = entry.value(QLatin1String("stamp")).toInteger();
				for (const QJsonValue &name : entry.value(QLatin1String("effects")).toArray())
					s.effects << name.toString();
				list[it.key()] = s;
			}
		}
	}
	return list;
}

void saveSeen()
{
	QJsonObject all;
	for (const auto &[path, s] : seen()) {
		QJsonObject entry;
		entry[QLatin1String("stamp")] = s.stamp;
		entry[QLatin1String("effects")] = QJsonArray::fromStringList(s.effects);
		all[path] = entry;
	}
	const QString path = seenPath();
	QDir().mkpath(QFileInfo(path).absolutePath());
	QSaveFile file(path);
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(all).toJson(QJsonDocument::Compact));
		file.commit();
	}
}

/* A bundle (Name.vst3/Contents/x86_64-win/Name.vst3) by its folder. */
QString bundleRoot(const QString &path)
{
	QDir dir = QFileInfo(path).dir();
	if (dir.cdUp() && dir.dirName() == QLatin1String("Contents") && dir.cdUp() &&
	    dir.dirName().endsWith(QLatin1String(".vst3"), Qt::CaseInsensitive))
		return dir.path();
	return path;
}

/* When the module's code last changed. */
qint64 moduleStamp(const QString &path)
{
	const QFileInfo info(path);
	if (info.isDir())
		return QFileInfo(QStringLiteral("%1/Contents/x86_64-win/%2").arg(path, info.fileName()))
			.lastModified()
			.toMSecsSinceEpoch();
	return info.lastModified().toMSecsSinceEpoch();
}

/* Loaded modules stay loaded until OBS exits: loading some plug-ins (licence
   checks) is slow, and unloading code a plug-in may still run is worse. */
std::map<std::string, VST3::Hosting::Module::Ptr> &modules()
{
	static std::map<std::string, VST3::Hosting::Module::Ptr> list;
	return list;
}

VST3::Hosting::Module::Ptr openModule(const std::string &path, std::string &error)
{
	auto &cache = modules();
	if (auto it = cache.find(path); it != cache.end())
		return it->second;
	VST3::Hosting::Module::Ptr module = VST3::Hosting::Module::create(path, error);
	if (!module)
		return nullptr;
	module->getFactory().setHostContext(hostContext());
	cache.emplace(path, module);
	/* Remember what it holds, for the chooser. */
	const QString key = utf8(path);
	Seen s;
	s.stamp = moduleStamp(key);
	for (const auto &info : effects(module))
		s.effects << utf8(info.name());
	auto &known = seen();
	auto it = known.find(key);
	if (it == known.end() || it->second.stamp != s.stamp || it->second.effects != s.effects) {
		known[key] = s;
		saveSeen();
	}
	return module;
}

std::vector<QPointer<Vst3Editor>> &editors()
{
	static std::vector<QPointer<Vst3Editor>> list;
	return list;
}

} // namespace

/* The plug-in's calls back to the host, from its controller. Reference
   counted, one per loaded plug-in: the controller may hold it past close(),
   which only detaches it. */
class Handler : public U::Implements<U::Directly<IComponentHandler, IComponentHandler2>> {
public:
	explicit Handler(Vst3Device::Host *host) : host_(host) {}
	void detach() { host_.store(nullptr); }

	tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API performEdit(ParamID id, ParamValue value) override;
	tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API restartComponent(int32 flags) override;
	tresult PLUGIN_API setDirty(TBool state) override;
	tresult PLUGIN_API requestOpenEditor(FIDString) override { return kNotImplemented; }
	tresult PLUGIN_API startGroupEdit() override { return kResultOk; }
	tresult PLUGIN_API finishGroupEdit() override { return kResultOk; }

private:
	std::atomic<Vst3Device::Host *> host_;
};

struct Vst3Device::Host {

	/* The plug-in (UI thread). */
	VST3::Hosting::Module::Ptr module;
	QString path, name;
	std::string classId;
	IPtr<IComponent> component;
	IPtr<IAudioProcessor> processor;
	IPtr<IEditController> controller;
	bool single = false; /* component and controller are one object */
	IPtr<ConnectionProxy> componentLink, controllerLink;
	IPtr<Handler> handler;
	QPointer<Vst3Editor> editor;
	/* A saved plug-in that couldn't load (uninstalled): kept as it was, so
	   saving doesn't lose it. */
	std::string missing;
	QString missingName;
	QTimer timer;

	/* Held by process() (try_lock) and by the UI while it sets up. */
	std::mutex lock;
	bool processing = false;
	ProcessData data;
	ProcessContext context{};
	std::vector<AudioBusBuffers> inBuses, outBuses;
	std::vector<std::vector<Sample32 *>> inPtrs, outPtrs;
	std::vector<std::vector<float>> buffers;
	float *in[2] = {nullptr, nullptr}; /* main input bus: L, R (R null when mono) */
	float *out[2] = {nullptr, nullptr};
	ParameterChanges inChanges, outChanges;
	int32 changeCapacity = 0;

	ChangeQueue<2048> toProcessor;  /* window edits: UI → audio */
	ChangeQueue<2048> toController; /* meters: audio → UI */
	std::atomic<int32> restart{0};
	std::atomic<bool> dirty{false};
	/* The person edited a parameter in the plug-in's own window (performEdit):
	   the UI pump tells the console, which bumps the effect's generation so an
	   automatic run knows a hand has been at it. */
	std::atomic<bool> edited{false};

	/* Audio thread: the dry signal, delayed by the latency (Dry/Wet, and
	   whenever the plug-in can't run this block). */
	std::array<std::vector<float>, 2> dryRing;
	std::array<std::vector<float>, 2> dry;
	size_t dryPos = 0;
};

tresult PLUGIN_API Handler::performEdit(ParamID id, ParamValue value)
{
	Vst3Device::Host *host = host_.load();
	if (!host)
		return kResultFalse;
	host->toProcessor.push({id, value});
	host->dirty.store(true);
	host->edited.store(true);
	return kResultOk;
}

tresult PLUGIN_API Handler::restartComponent(int32 flags)
{
	/* Handled on the next pump (UI thread): it may come from anywhere. */
	if (Vst3Device::Host *host = host_.load())
		host->restart.fetch_or(flags);
	return kResultOk;
}

tresult PLUGIN_API Handler::setDirty(TBool state)
{
	Vst3Device::Host *host = host_.load();
	if (host && state)
		host->dirty.store(true);
	return kResultOk;
}

/* ---------------------------------------------------------------- Vst3Device */

Vst3Device::Vst3Device(const QString &stripName) : host_(std::make_unique<Host>()), stripName_(stripName)
{
	host_->timer.setInterval(40);
	QObject::connect(&host_->timer, &QTimer::timeout, [this]() { pump(); });
}

Vst3Device::~Vst3Device()
{
	close();
}

const std::vector<dsp::ParamInfo> &Vst3Device::params() const
{
	static const std::vector<dsp::ParamInfo> list = {
		{"dry_wet", "Dry/Wet", 0, 100, 100, "%", dsp::Scale::Linear, {}, true},
	};
	return list;
}

void Vst3Device::update(const std::vector<double> &v)
{
	mixTarget_ = v[0] / 100.0;
}

void Vst3Device::onPrepare()
{
	Host &h = *host_;
	for (int ch = 0; ch < 2; ++ch) {
		h.dryRing[ch].assign(kRing, 0.0f);
		h.dry[ch].assign(kFrames, 0.0f);
	}
	h.dryPos = 0;
	/* A new sample rate: set the plug-in up again. */
	if (h.processor) {
		QString error;
		std::lock_guard<std::mutex> lock(h.lock);
		if (!activate(error))
			obs_log(LOG_WARNING, "mixing console: VST 3 %s: %s", h.name.toUtf8().constData(),
				error.toUtf8().constData());
	}
}

void Vst3Device::onReset()
{
	for (auto &ring : host_->dryRing)
		std::fill(ring.begin(), ring.end(), 0.0f);
}

void Vst3Device::close()
{
	Host &h = *host_;
	h.timer.stop();
	if (h.editor)
		delete h.editor.data(); /* removes the view before its controller goes */
	{
		std::lock_guard<std::mutex> lock(h.lock);
		if (h.processing) {
			h.processor->setProcessing(false);
			h.component->setActive(false);
			h.processing = false;
		}
	}
	setLatency(0);
	if (h.controller)
		h.controller->setComponentHandler(nullptr);
	if (h.handler)
		h.handler->detach();
	h.handler = nullptr;
	if (h.componentLink)
		h.componentLink->disconnect();
	if (h.controllerLink)
		h.controllerLink->disconnect();
	h.componentLink = nullptr;
	h.controllerLink = nullptr;
	if (h.controller && !h.single)
		h.controller->terminate();
	if (h.component)
		h.component->terminate();
	h.processor = nullptr;
	h.controller = nullptr;
	h.component = nullptr;
	h.single = false;
	h.module = nullptr; /* still in the cache */
	h.path.clear();
	h.name.clear();
	h.classId.clear();
}

bool Vst3Device::open(const Vst3Choice &choice, const QByteArray *componentState, const QByteArray *controllerState,
		      QString &error)
{
	close();
	/* The plug-in's own code runs from here (it may show a dialog of its own). */
	const ForeignCall foreign;
	Host &h = *host_;
	std::string why;
	VST3::Hosting::Module::Ptr module = openModule(choice.path.toStdString(), why);
	if (!module) {
		error = text("Console.Vst3NoModule").arg(utf8(why));
		return false;
	}
	const auto classes = effects(module);
	const VST3::Hosting::ClassInfo *info = nullptr;
	for (const auto &c : classes)
		if (choice.classId.empty() || c.ID().toString() == choice.classId) {
			info = &c;
			break;
		}
	if (!info) {
		error = text("Console.Vst3NoEffect");
		return false;
	}

	const auto &factory = module->getFactory();
	IPtr<IComponent> component = factory.createInstance<IComponent>(info->ID());
	if (!component || component->initialize(hostContext()) != kResultOk) {
		error = text("Console.Vst3NoStart");
		return false;
	}
	IPtr<IEditController> controller;
	bool single = false;
	if (auto ec = U::cast<IEditController>(component)) {
		controller = ec;
		single = true;
	} else {
		TUID cid;
		if (component->getControllerClassId(cid) == kResultTrue) {
			controller = factory.createInstance<IEditController>(VST3::UID(cid));
			if (controller && controller->initialize(hostContext()) != kResultOk)
				controller = nullptr;
		}
	}
	IPtr<IAudioProcessor> processor = U::cast<IAudioProcessor>(component);
	if (!processor) {
		if (controller && !single)
			controller->terminate();
		component->terminate();
		error = text("Console.Vst3NoStart");
		return false;
	}

	h.module = module;
	h.component = component;
	h.processor = processor;
	h.controller = controller;
	h.single = single;
	h.path = choice.path;
	h.classId = info->ID().toString();
	h.name = utf8(info->name());
	if (controller && !single) {
		auto a = U::cast<IConnectionPoint>(component);
		auto b = U::cast<IConnectionPoint>(controller);
		if (a && b) {
			h.componentLink = owned(new ConnectionProxy(a));
			h.controllerLink = owned(new ConnectionProxy(b));
			h.componentLink->connect(b);
			h.controllerLink->connect(a);
		}
	}
	h.handler = owned(new Handler(&h));
	if (controller)
		controller->setComponentHandler(h.handler);

	/* Saved state: the processor's, then the controller learns it and gets
	   its own. */
	if (componentState && !componentState->isEmpty()) {
		MemoryStream stream(const_cast<char *>(componentState->constData()), componentState->size());
		component->setState(&stream);
	}
	if (controller) {
		MemoryStream stream;
		if (component->getState(&stream) == kResultOk) {
			stream.seek(0, IBStream::kIBSeekSet, nullptr);
			controller->setComponentState(&stream);
		}
		if (controllerState && !controllerState->isEmpty()) {
			MemoryStream own(const_cast<char *>(controllerState->constData()), controllerState->size());
			controller->setState(&own);
		}
	}

	const int32 params = controller ? controller->getParameterCount() : 0;
	h.changeCapacity = std::clamp(params, 16, 4096);
	h.inChanges.setMaxParameters(h.changeCapacity);
	h.outChanges.setMaxParameters(h.changeCapacity);
	ParamChange drop;
	while (h.toController.pop(drop)) {
	}
	h.restart.store(0);

	bool active;
	{
		std::lock_guard<std::mutex> lock(h.lock);
		active = activate(error);
	}
	if (!active) {
		close();
		return false;
	}
	h.missing.clear();
	h.missingName.clear();
	h.timer.start();
	obs_log(LOG_INFO, "mixing console: VST 3 '%s' loaded from %s, latency %d samples", h.name.toUtf8().constData(),
		h.path.toUtf8().constData(), latency());
	return true;
}

bool Vst3Device::activate(QString &error)
{
	Host &h = *host_;
	if (h.processing) {
		h.processor->setProcessing(false);
		h.component->setActive(false);
		h.processing = false;
	}
	if (h.processor->canProcessSampleSize(kSample32) != kResultTrue) {
		error = text("Console.Vst3NoFloat");
		return false;
	}
	const int32 nIn = h.component->getBusCount(kAudio, kInput);
	const int32 nOut = h.component->getBusCount(kAudio, kOutput);
	if (nOut < 1) {
		error = text("Console.Vst3NoOutput");
		return false;
	}

	/* Stereo main buses; the others as they are, and off. */
	std::vector<SpeakerArrangement> ins(static_cast<size_t>(nIn), SpeakerArr::kStereo);
	std::vector<SpeakerArrangement> outs(static_cast<size_t>(nOut), SpeakerArr::kStereo);
	for (int32 i = 1; i < nIn; ++i)
		h.processor->getBusArrangement(kInput, i, ins[static_cast<size_t>(i)]);
	for (int32 i = 1; i < nOut; ++i)
		h.processor->getBusArrangement(kOutput, i, outs[static_cast<size_t>(i)]);
	/* Refused: it keeps a layout of its own (mono, say); use that. */
	h.processor->setBusArrangements(nIn ? ins.data() : nullptr, nIn, outs.data(), nOut);
	for (int32 i = 0; i < nIn; ++i)
		h.processor->getBusArrangement(kInput, i, ins[static_cast<size_t>(i)]);
	for (int32 i = 0; i < nOut; ++i)
		h.processor->getBusArrangement(kOutput, i, outs[static_cast<size_t>(i)]);
	for (int32 i = 0; i < nIn; ++i)
		h.component->activateBus(kAudio, kInput, i, i == 0);
	for (int32 i = 0; i < nOut; ++i)
		h.component->activateBus(kAudio, kOutput, i, i == 0);
	for (BusDirection dir : {kInput, kOutput})
		for (int32 i = 0; i < h.component->getBusCount(kEvent, dir); ++i)
			h.component->activateBus(kEvent, dir, i, false);

	ProcessSetup setup{kRealtime, kSample32, kFrames, sampleRate_};
	if (h.processor->setupProcessing(setup) != kResultOk) {
		error = text("Console.Vst3NoActivate").arg(static_cast<int>(sampleRate_));
		return false;
	}

	/* A buffer for every channel of every bus; the plug-in reads the main
	   input and writes the main output, the rest are silence and scratch. */
	size_t total = 0;
	for (SpeakerArrangement a : ins)
		total += static_cast<size_t>(SpeakerArr::getChannelCount(a));
	for (SpeakerArrangement a : outs)
		total += static_cast<size_t>(SpeakerArr::getChannelCount(a));
	h.buffers.assign(total, std::vector<float>(kFrames, 0.0f));
	size_t next = 0;
	auto wire = [&](const std::vector<SpeakerArrangement> &arr, std::vector<AudioBusBuffers> &buses,
			std::vector<std::vector<Sample32 *>> &ptrs) {
		buses.assign(arr.size(), AudioBusBuffers{});
		ptrs.assign(arr.size(), {});
		for (size_t b = 0; b < arr.size(); ++b) {
			const int32 channels = SpeakerArr::getChannelCount(arr[b]);
			for (int32 c = 0; c < channels; ++c)
				ptrs[b].push_back(h.buffers[next++].data());
			buses[b].numChannels = channels;
			buses[b].silenceFlags = 0;
			buses[b].channelBuffers32 = channels ? ptrs[b].data() : nullptr;
		}
	};
	wire(ins, h.inBuses, h.inPtrs);
	wire(outs, h.outBuses, h.outPtrs);
	const size_t inMain = nIn ? h.inPtrs[0].size() : 0, outMain = h.outPtrs[0].size();
	if (outMain < 1) {
		error = text("Console.Vst3NoOutput");
		return false;
	}
	h.in[0] = inMain > 0 ? h.inPtrs[0][0] : nullptr;
	h.in[1] = inMain > 1 ? h.inPtrs[0][1] : nullptr;
	h.out[0] = h.outPtrs[0][0];
	h.out[1] = outMain > 1 ? h.outPtrs[0][1] : nullptr;

	h.data = ProcessData();
	h.data.processMode = kRealtime;
	h.data.symbolicSampleSize = kSample32;
	h.data.numSamples = kFrames;
	h.data.numInputs = nIn;
	h.data.numOutputs = nOut;
	h.data.inputs = nIn ? h.inBuses.data() : nullptr;
	h.data.outputs = h.outBuses.data();
	h.data.inputParameterChanges = &h.inChanges;
	h.data.outputParameterChanges = &h.outChanges;
	h.data.processContext = &h.context;
	h.context = ProcessContext{};
	h.context.state = ProcessContext::kTempoValid | ProcessContext::kTimeSigValid | ProcessContext::kContTimeValid;
	h.context.sampleRate = sampleRate_;
	h.context.tempo = 120.0;
	h.context.timeSigNumerator = 4;
	h.context.timeSigDenominator = 4;

	if (h.component->setActive(true) != kResultOk) {
		error = text("Console.Vst3NoActivate").arg(static_cast<int>(sampleRate_));
		return false;
	}
	h.processor->setProcessing(true); /* many return kNotImplemented */
	h.processing = true;

	const int lat = static_cast<int>(h.processor->getLatencySamples());
	if (lat > kMaxLatency)
		obs_log(LOG_WARNING, "mixing console: VST 3 '%s' reports %d samples of latency; lined up to %d only",
			h.name.toUtf8().constData(), lat, kMaxLatency);
	setLatency(std::clamp(lat, 0, kMaxLatency));
	/* Restart requests made while it activated are answered by this. */
	h.restart.store(0);
	return true;
}

void Vst3Device::render(float *left, float *right, int frames)
{
	Host &h = *host_;
	if (frames <= 0 || frames > kFrames || h.dryRing[0].empty())
		return;
	const size_t n = static_cast<size_t>(frames);
	const size_t lat = static_cast<size_t>(std::clamp(latency(), 0, kMaxLatency));
	float *io[2] = {left, right};
	for (int ch = 0; ch < 2; ++ch) {
		float *ring = h.dryRing[ch].data();
		float *dry = h.dry[ch].data();
		for (size_t i = 0; i < n; ++i) {
			const size_t p = (h.dryPos + i) % kRing;
			ring[p] = io[ch][i];
			dry[i] = ring[(p + kRing - lat) % kRing];
		}
	}
	h.dryPos = (h.dryPos + n) % kRing;

	std::unique_lock<std::mutex> lock(h.lock, std::try_to_lock);
	if (!lock.owns_lock() || !h.processing) {
		/* Being set up: the dry signal, still lined up. */
		std::memcpy(left, h.dry[0].data(), n * sizeof(float));
		std::memcpy(right, h.dry[1].data(), n * sizeof(float));
		return;
	}
	if (h.in[0] && h.in[1]) {
		std::memcpy(h.in[0], left, n * sizeof(float));
		std::memcpy(h.in[1], right, n * sizeof(float));
	} else if (h.in[0]) {
		for (size_t i = 0; i < n; ++i)
			h.in[0][i] = 0.5f * (left[i] + right[i]);
	}

	/* Knobs moved in its window since the last block. */
	h.inChanges.clearQueue();
	ParamChange c;
	while (h.inChanges.getParameterCount() < h.changeCapacity && h.toProcessor.pop(c)) {
		int32 index = 0;
		if (IParamValueQueue *queue = h.inChanges.addParameterData(c.id, index))
			queue->addPoint(0, c.value, index);
	}
	h.outChanges.clearQueue();
	h.data.numSamples = frames;
	const tresult result = h.processor->process(h.data);
	h.context.projectTimeSamples += frames;
	h.context.continousTimeSamples += frames;

	/* What it reports back (meters, gain reduction) for its window. */
	const int32 count = h.outChanges.getParameterCount();
	for (int32 i = 0; i < count; ++i) {
		IParamValueQueue *queue = h.outChanges.getParameterData(i);
		const int32 points = queue ? queue->getPointCount() : 0;
		int32 offset = 0;
		ParamValue value = 0.0;
		if (points > 0 && queue->getPoint(points - 1, offset, value) == kResultTrue)
			h.toController.push({queue->getParameterId(), value});
	}

	if (result != kResultOk) {
		std::memcpy(left, h.dry[0].data(), n * sizeof(float));
		std::memcpy(right, h.dry[1].data(), n * sizeof(float));
		return;
	}
	const float *wl = h.out[0];
	const float *wr = h.out[1] ? h.out[1] : h.out[0];
	const double glide = 1.0 - dsp::onePole(0.02, sampleRate_);
	for (size_t i = 0; i < n; ++i) {
		mix_ += (mixTarget_ - mix_) * glide;
		const float dl = h.dry[0][i], dr = h.dry[1][i];
		left[i] = static_cast<float>(dl + (wl[i] - dl) * mix_);
		right[i] = static_cast<float>(dr + (wr[i] - dr) * mix_);
	}
}

void Vst3Device::pump()
{
	Host &h = *host_;
	ParamChange c;
	while (h.toController.pop(c))
		if (h.controller)
			h.controller->setParamNormalized(c.id, c.value);
	const int32 flags = h.restart.exchange(0);
	if (h.processor && (flags & (kReloadComponent | kIoChanged))) {
		/* A new bus layout: deactivate, set up again, reactivate. */
		QString error;
		std::lock_guard<std::mutex> lock(h.lock);
		if (!activate(error))
			obs_log(LOG_WARNING, "mixing console: VST 3 '%s' restart: %s", h.name.toUtf8().constData(),
				error.toUtf8().constData());
		else
			obs_log(LOG_INFO, "mixing console: VST 3 '%s' restarted, latency %d samples",
				h.name.toUtf8().constData(), latency());
	} else if (h.processor && (flags & kLatencyChanged)) {
		/* Ask again; the console lines up with the new value from the next block. */
		std::lock_guard<std::mutex> lock(h.lock);
		const int lat = std::clamp(static_cast<int>(h.processor->getLatencySamples()), 0, kMaxLatency);
		if (lat != latency()) {
			setLatency(lat);
			obs_log(LOG_INFO, "mixing console: VST 3 '%s' latency now %d samples", h.name.toUtf8().constData(),
				lat);
		}
	}
	if (h.edited.exchange(false))
		Console::instance()->deviceEdited(this);
	if (h.dirty.exchange(false))
		Console::instance()->touched();
}

/* ---------------------------------------------------------------- state */

std::string Vst3Device::saveExtra()
{
	Host &h = *host_;
	if (!h.component)
		return h.missing;
	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "path", h.path.toUtf8().constData());
	obs_data_set_string(data, "class", h.classId.c_str());
	obs_data_set_string(data, "name", h.name.toUtf8().constData());
	MemoryStream component;
	if (h.component->getState(&component) == kResultOk && component.getSize() > 0)
		obs_data_set_string(
			data, "component",
			QByteArray(component.getData(), static_cast<qsizetype>(component.getSize())).toBase64().constData());
	if (h.controller) {
		MemoryStream controller;
		if (h.controller->getState(&controller) == kResultOk && controller.getSize() > 0)
			obs_data_set_string(data, "controller",
					    QByteArray(controller.getData(), static_cast<qsizetype>(controller.getSize()))
						    .toBase64()
						    .constData());
	}
	const char *json = obs_data_get_json(data);
	std::string out = json ? json : "";
	obs_data_release(data);
	return out;
}

void Vst3Device::loadExtra(const std::string &json)
{
	if (json.empty())
		return;
	obs_data_t *data = obs_data_create_from_json(json.c_str());
	if (!data)
		return;
	Vst3Choice choice;
	choice.path = QString::fromUtf8(obs_data_get_string(data, "path"));
	choice.classId = obs_data_get_string(data, "class");
	choice.name = QString::fromUtf8(obs_data_get_string(data, "name"));
	const QByteArray component = QByteArray::fromBase64(obs_data_get_string(data, "component"));
	const QByteArray controller = QByteArray::fromBase64(obs_data_get_string(data, "controller"));
	obs_data_release(data);
	QString error;
	/* A desk or preset from elsewhere never loads code over the network. */
	const QString path = QDir::fromNativeSeparators(choice.path);
	const bool remote = path.startsWith(QLatin1String("//")) || path.startsWith(QLatin1String("/??/"));
	if (remote)
		error = QStringLiteral("a plug-in on a network path isn't loaded");
	if (remote || choice.path.isEmpty() || !open(choice, &component, &controller, error)) {
		Host &h = *host_;
		h.missing = json;
		h.missingName = choice.name;
		obs_log(LOG_WARNING, "mixing console: VST 3 '%s' not loaded: %s", choice.name.toUtf8().constData(),
			error.toUtf8().constData());
	}
}

/* ---------------------------------------------------------------- UI */

QString Vst3Device::typeName() const
{
	return text("Console.Vst3Type");
}

QString Vst3Device::detail() const
{
	const Host &h = *host_;
	if (h.component)
		return h.name;
	if (!h.missing.empty())
		return text("Console.Vst3Missing").arg(h.missingName);
	return {};
}

QString Vst3Device::note() const
{
	return text("Console.Vst3Note");
}

QString Vst3Device::presetIdentity() const
{
	const Host &h = *host_;
	if (h.component)
		return QString::fromStdString(h.classId);
	/* Not installed here: the class it was saved with. */
	if (!h.missing.empty()) {
		obs_data_t *data = obs_data_create_from_json(h.missing.c_str());
		const QString id = data ? QString::fromUtf8(obs_data_get_string(data, "class")) : QString();
		obs_data_release(data);
		return id;
	}
	return {};
}

void Vst3Device::openSettings(QWidget *parent)
{
	Vst3Choice choice;
	if (pick(parent, choice))
		load(choice, parent);
}

bool Vst3Device::load(const Vst3Choice &choice, QWidget *parent)
{
	QGuiApplication::setOverrideCursor(Qt::WaitCursor);
	QString error;
	const bool ok = open(choice, nullptr, nullptr, error);
	QGuiApplication::restoreOverrideCursor();
	if (!ok)
		QMessageBox::warning(parent, text("Console.Vst3FailTitle"),
				     QStringLiteral("%1\n\n%2").arg(choice.name, error));
	Console::instance()->touched(true);
	return ok;
}

void Vst3Device::openInterface(QWidget *parent)
{
	Host &h = *host_;
	if (!h.component) {
		openSettings(parent);
		return;
	}
	if (h.editor) {
		h.editor->show();
		h.editor->raise();
		h.editor->activateWindow();
		return;
	}
	/* Owned by the console window, not by a device window that may close. */
	QWidget *owner = parent ? parent->window() : nullptr;
	while (owner && owner->objectName() == QLatin1String("studioMixerDeviceWindow") && owner->parentWidget())
		owner = owner->parentWidget()->window();
	auto *editor = new Vst3Editor(h.controller.get(), QStringLiteral("%1 — %2").arg(h.name, stripName_), owner);
	if (!editor->ok()) {
		delete editor;
		QMessageBox::information(parent, text("Console.Vst3NoWindowTitle"), text("Console.Vst3NoWindow"));
		return;
	}
	h.editor = editor;
	auto &list = editors();
	list.erase(std::remove_if(list.begin(), list.end(), [](const QPointer<Vst3Editor> &e) { return e.isNull(); }),
		   list.end());
	list.push_back(editor);
	editor->setEnabled(!Protection::instance()->locked());
	if (owner) {
		const QRect r = owner->frameGeometry();
		editor->move(r.left() + 80, std::max(20, r.top() - 20));
	}
	editor->show();
	editor->raise();
	editor->activateWindow();
}

bool Vst3Device::pick(QWidget *parent, Vst3Choice &choice)
{
	QDialog dialog(parent);
	dialog.setWindowTitle(text("Console.Vst3PickTitle"));
	auto *layout = new QVBoxLayout(&dialog);
	auto *where = new QLabel(text("Console.Vst3PickFolders"), &dialog);
	where->setWordWrap(true);
	auto *search = new QLineEdit(&dialog);
	search->setPlaceholderText(text("Console.Vst3Search"));
	search->setAccessibleName(text("Console.Vst3Search"));
	search->setClearButtonEnabled(true);
	auto *list = new QListWidget(&dialog);
	list->setAccessibleName(text("Console.Vst3PickTitle"));
	list->setMinimumSize(420, 320);

	/* Bundles and single files, found without loading them; what a module
	   holds is known once it has been loaded. */
	int hidden = 0;
	for (const std::string &path : VST3::Hosting::Module::getModulePaths()) {
		const QString file = bundleRoot(utf8(path));
		const QFileInfo info(file);
		QString label = info.completeBaseName();
		const auto known = seen().find(file);
		if (known != seen().end() && known->second.stamp == moduleStamp(file)) {
			if (known->second.effects.isEmpty()) {
				++hidden;
				continue;
			}
			label = known->second.effects.join(QStringLiteral(", "));
		}
		const QString folder = info.dir().dirName();
		if (folder.compare(QLatin1String("VST3"), Qt::CaseInsensitive) != 0)
			label += QStringLiteral("  ·  %1").arg(folder);
		auto *item = new QListWidgetItem(label, list);
		item->setData(Qt::UserRole, file);
		item->setToolTip(QDir::toNativeSeparators(file));
	}
	list->sortItems();
	auto *empty = new QLabel(text("Console.Vst3NoneFound"), &dialog);
	empty->setVisible(list->count() == 0);
	auto *left = new QLabel(text("Console.Vst3Hidden").arg(hidden), &dialog);
	left->setWordWrap(true);
	left->setVisible(hidden > 0);
	auto *trust = new QLabel(text("Console.Vst3Trust"), &dialog);
	trust->setWordWrap(true);
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	buttons->button(QDialogButtonBox::Ok)->setEnabled(false);

	layout->addWidget(where);
	layout->addWidget(search);
	layout->addWidget(list, 1);
	layout->addWidget(empty);
	layout->addWidget(left);
	layout->addWidget(trust);
	layout->addWidget(buttons);

	QObject::connect(search, &QLineEdit::textChanged, &dialog, [list](const QString &t) {
		for (int i = 0; i < list->count(); ++i)
			list->item(i)->setHidden(!t.isEmpty() && !list->item(i)->text().contains(t, Qt::CaseInsensitive));
	});
	QObject::connect(list, &QListWidget::currentItemChanged, &dialog,
			 [buttons](QListWidgetItem *item) { buttons->button(QDialogButtonBox::Ok)->setEnabled(item); });
	QObject::connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	search->setFocus();
	if (dialog.exec() != QDialog::Accepted || !list->currentItem())
		return false;
	const QString path = list->currentItem()->data(Qt::UserRole).toString();

	/* Which effect in the file: loading it tells. */
	QGuiApplication::setOverrideCursor(Qt::WaitCursor);
	std::string why;
	VST3::Hosting::Module::Ptr module = openModule(path.toStdString(), why);
	const auto classes = module ? effects(module) : std::vector<VST3::Hosting::ClassInfo>();
	QGuiApplication::restoreOverrideCursor();
	if (!module) {
		QMessageBox::warning(parent, text("Console.Vst3FailTitle"), text("Console.Vst3NoModule").arg(utf8(why)));
		return false;
	}
	if (classes.empty()) {
		QMessageBox::information(parent, text("Console.Vst3FailTitle"), text("Console.Vst3NoEffect"));
		return false;
	}
	size_t index = 0;
	if (classes.size() > 1) {
		QStringList names;
		for (const auto &c : classes)
			names << utf8(c.name());
		bool ok = false;
		const QString name = QInputDialog::getItem(parent, text("Console.Vst3PickTitle"), text("Console.Vst3Classes"),
							   names, 0, false, &ok);
		if (!ok)
			return false;
		index = static_cast<size_t>(std::max<qsizetype>(0, names.indexOf(name)));
	}
	choice.path = path;
	choice.classId = classes[index].ID().toString();
	choice.name = utf8(classes[index].name());
	return true;
}

void releaseVst3Modules()
{
	modules().clear();
}

void setVst3EditorsEnabled(bool enabled)
{
	for (auto &editor : editors())
		if (editor)
			editor->setEnabled(enabled);
}

} // namespace studiomixer::console
