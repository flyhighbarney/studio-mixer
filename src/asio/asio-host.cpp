/*
Studio Mixer: an ASIO audio interface for the mixing console.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#include "asio-host.hpp"

#include "../mixer-style.hpp"

#include <QMainWindow>
#include <QMetaObject>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>

/* Steinberg's ASIO SDK (common/, host/, host/pc/). */
#include "asiosys.h"
#include "asio.h"
#include "asiodrivers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

bool loadAsioDriver(char *name);
extern AsioDrivers *asioDrivers;

namespace studiomixer::asio {
namespace {

/* ---------------------------------------------------------------- samples */

inline float clampUnit(float v)
{
	return v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
}

/* The interface's samples (little-endian on Windows) to float, and back.
   An unknown format reads as silence and writes nothing. */
void toFloat(const void *src, int type, float *dst, int frames)
{
	switch (type) {
	case ASIOSTInt16LSB: {
		auto *s = static_cast<const int16_t *>(src);
		for (int i = 0; i < frames; ++i)
			dst[i] = static_cast<float>(s[i]) / 32768.0f;
		return;
	}
	case ASIOSTInt24LSB: {
		auto *s = static_cast<const uint8_t *>(src);
		for (int i = 0; i < frames; ++i, s += 3) {
			const int32_t v = static_cast<int32_t>((uint32_t(s[0]) << 8) | (uint32_t(s[1]) << 16) | (uint32_t(s[2]) << 24));
			dst[i] = static_cast<float>(v) / 2147483648.0f;
		}
		return;
	}
	case ASIOSTInt32LSB: {
		auto *s = static_cast<const int32_t *>(src);
		for (int i = 0; i < frames; ++i)
			dst[i] = static_cast<float>(s[i] / 2147483648.0);
		return;
	}
	case ASIOSTFloat32LSB:
		std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(frames));
		return;
	case ASIOSTFloat64LSB: {
		auto *s = static_cast<const double *>(src);
		for (int i = 0; i < frames; ++i)
			dst[i] = static_cast<float>(s[i]);
		return;
	}
	case ASIOSTInt32LSB16:
	case ASIOSTInt32LSB18:
	case ASIOSTInt32LSB20:
	case ASIOSTInt32LSB24: {
		const int bits = type == ASIOSTInt32LSB16 ? 16 : type == ASIOSTInt32LSB18 ? 18 : type == ASIOSTInt32LSB20 ? 20 : 24;
		const double scale = 1.0 / static_cast<double>(1 << (bits - 1));
		auto *s = static_cast<const int32_t *>(src);
		for (int i = 0; i < frames; ++i)
			dst[i] = static_cast<float>(s[i] * scale);
		return;
	}
	default:
		std::memset(dst, 0, sizeof(float) * static_cast<size_t>(frames));
	}
}

void fromFloat(const float *src, int type, void *dst, int frames)
{
	switch (type) {
	case ASIOSTInt16LSB: {
		auto *d = static_cast<int16_t *>(dst);
		for (int i = 0; i < frames; ++i)
			d[i] = static_cast<int16_t>(std::lrint(clampUnit(src[i]) * 32767.0f));
		return;
	}
	case ASIOSTInt24LSB: {
		auto *d = static_cast<uint8_t *>(dst);
		for (int i = 0; i < frames; ++i, d += 3) {
			const int32_t v = static_cast<int32_t>(std::lrint(clampUnit(src[i]) * 8388607.0f));
			d[0] = static_cast<uint8_t>(v);
			d[1] = static_cast<uint8_t>(v >> 8);
			d[2] = static_cast<uint8_t>(v >> 16);
		}
		return;
	}
	case ASIOSTInt32LSB: {
		auto *d = static_cast<int32_t *>(dst);
		for (int i = 0; i < frames; ++i)
			d[i] = static_cast<int32_t>(std::llrint(clampUnit(src[i]) * 2147483647.0));
		return;
	}
	case ASIOSTFloat32LSB:
		std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(frames));
		return;
	case ASIOSTFloat64LSB: {
		auto *d = static_cast<double *>(dst);
		for (int i = 0; i < frames; ++i)
			d[i] = src[i];
		return;
	}
	case ASIOSTInt32LSB16:
	case ASIOSTInt32LSB18:
	case ASIOSTInt32LSB20:
	case ASIOSTInt32LSB24: {
		const int bits = type == ASIOSTInt32LSB16 ? 16 : type == ASIOSTInt32LSB18 ? 18 : type == ASIOSTInt32LSB20 ? 20 : 24;
		const double scale = static_cast<double>((1 << (bits - 1)) - 1);
		auto *d = static_cast<int32_t *>(dst);
		for (int i = 0; i < frames; ++i)
			d[i] = static_cast<int32_t>(std::lrint(clampUnit(src[i]) * scale));
		return;
	}
	default:
		return;
	}
}

/* The formats toFloat and fromFloat handle: every PCM driver on Windows. A
   driver with any other (big-endian, DSD) isn't opened, so no buffer is ever
   written with the wrong sample size. */
bool supportedType(int type)
{
	switch (type) {
	case ASIOSTInt16LSB:
	case ASIOSTInt24LSB:
	case ASIOSTInt32LSB:
	case ASIOSTFloat32LSB:
	case ASIOSTFloat64LSB:
	case ASIOSTInt32LSB16:
	case ASIOSTInt32LSB18:
	case ASIOSTInt32LSB20:
	case ASIOSTInt32LSB24:
		return true;
	default:
		return false;
	}
}

size_t sampleBytes(int type)
{
	switch (type) {
	case ASIOSTInt16LSB:
		return 2;
	case ASIOSTInt24LSB:
		return 3;
	case ASIOSTFloat64LSB:
		return 8;
	default:
		return 4;
	}
}

/* ---------------------------------------------------------------- driver callbacks */

void bufferSwitch(long index, ASIOBool)
{
	Host::instance()->onBufferSwitch(index);
}

ASIOTime *bufferSwitchTimeInfo(ASIOTime *params, long index, ASIOBool)
{
	Host::instance()->onBufferSwitch(index);
	return params;
}

void sampleRateDidChange(ASIOSampleRate)
{
	QMetaObject::invokeMethod(Host::instance(), []() { Host::instance()->onReset(); }, Qt::QueuedConnection);
}

long asioMessage(long selector, long value, void *, double *)
{
	switch (selector) {
	case kAsioSelectorSupported:
		return value == kAsioResetRequest || value == kAsioEngineVersion || value == kAsioResyncRequest ||
		       value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo;
	case kAsioEngineVersion:
		return 2;
	case kAsioResetRequest:
		/* Its settings changed (buffer size, rate): open it again, on the UI thread. */
		QMetaObject::invokeMethod(Host::instance(), []() { Host::instance()->onReset(); }, Qt::QueuedConnection);
		return 1;
	case kAsioResyncRequest:
	case kAsioLatenciesChanged:
		return 1;
	case kAsioSupportsTimeInfo:
		return 0; /* bufferSwitch is enough */
	default:
		return 0;
	}
}

ASIOCallbacks callbacks = {bufferSwitch, sampleRateDidChange, asioMessage, bufferSwitchTimeInfo};

/* Counts a driver callback in progress, so stop() can wait for it. */
struct CallbackScope {
	explicit CallbackScope(std::atomic<int> &n) : n_(n) { n_.fetch_add(1); }
	~CallbackScope() { n_.fetch_sub(1); }
	std::atomic<int> &n_;
};

} // namespace

/* ---------------------------------------------------------------- Host */

Host *Host::instance()
{
	static auto *host = new Host();
	return host;
}

Host::Host()
{
	ring_[0].assign(kRing, 0.0f);
	ring_[1].assign(kRing, 0.0f);
	retry_ = new QTimer(this);
	retry_->setInterval(3000);
	connect(retry_, &QTimer::timeout, this, [this]() {
		if (running_.load() || retryDriver_.isEmpty()) {
			retry_->stop();
			return;
		}
		const QString name = retryDriver_;
		if (open(name)) {
			retry_->stop();
			retryDriver_.clear();
		} else {
			/* A driver can be slow to say no, on OBS's own thread: asked less and less often. */
			retry_->setInterval((std::min)(retry_->interval() * 3 / 2, 10000));
		}
	});
	watch_ = new QTimer(this);
	watch_->setInterval(1000);
	connect(watch_, &QTimer::timeout, this, [this]() { checkStalled(); });
	watch_->start();
}

void Host::keepTrying(const QString &driver)
{
	retryDriver_ = driver;
	retry_->start(3000);
}

void Host::checkStalled()
{
	if (!running_.load() || inControlPanel_) {
		watchStill_ = 0;
		return;
	}
	const uint64_t seen = buffersRun_.load();
	if (seen != watchSeen_) {
		watchSeen_ = seen;
		watchStill_ = 0;
		if (seen > 0)
			watchLimit_ = 3;
		return;
	}
	if (++watchStill_ < watchLimit_)
		return;
	obs_log(LOG_WARNING, "ASIO: %s has sent no sound for %d s; opening it again", driver_.toUtf8().constData(), watchStill_);
	watchStill_ = 0;
	watchSeen_ = 0;
	watchLimit_ = (std::min)(watchLimit_ * 2, 30);
	onReset();
}

QStringList Host::drivers()
{
	QStringList list;
	if (!asioDrivers)
		asioDrivers = new AsioDrivers();
	constexpr long kMax = 64;
	std::vector<std::array<char, 64>> storage(kMax);
	char *names[kMax];
	for (long i = 0; i < kMax; ++i) {
		storage[static_cast<size_t>(i)].fill(0);
		names[i] = storage[static_cast<size_t>(i)].data();
	}
	const long n = asioDrivers->getDriverNames(names, kMax);
	for (long i = 0; i < n; ++i)
		list << QString::fromLocal8Bit(names[i]);
	return list;
}

QString Host::inputName(int channel) const
{
	return channel >= 0 && channel < inputCount() ? inNames_[static_cast<size_t>(channel)] : QString();
}

QString Host::outputName(int channel) const
{
	return channel >= 0 && channel < outputCount() ? outNames_[static_cast<size_t>(channel)] : QString();
}

bool Host::open(const QString &name, QString *error)
{
	/* Quietly: the result below tells listeners once. */
	closeQuietly(false);
	/* Another driver picked (or this one again): no retrying an old one. */
	if (name != retryDriver_) {
		retry_->stop();
		retryDriver_.clear();
	}
	auto fail = [&](const QString &why) {
		/* The same reason again (a retry while the interface is away): logged once. */
		if (why != error_ || driverTried_ != name)
			obs_log(LOG_WARNING, "ASIO: %s: %s", name.toUtf8().constData(), why.toUtf8().constData());
		driverTried_ = name;
		error_ = why;
		if (error)
			*error = why;
		emit stateChanged();
		return false;
	};
	if (abandoned_)
		return fail(text("Asio.Stuck"));
	QByteArray local = name.toLocal8Bit();
	if (!loadAsioDriver(local.data()))
		return fail(text("Asio.CantLoad"));

	ASIODriverInfo info = {};
	info.asioVersion = 2;
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	info.sysRef = main ? reinterpret_cast<void *>(main->winId()) : nullptr;
	if (ASIOInit(&info) != ASE_OK) {
		/* The SDK's ASIOInit doesn't release a driver that failed. */
		if (asioDrivers)
			asioDrivers->removeCurrentDriver();
		const QString message = QString::fromLocal8Bit(info.errorMessage).trimmed();
		return fail(message.isEmpty() ? text("Asio.InUse") : text("Asio.InUseWith").arg(message));
	}

	long ni = 0, no = 0;
	long minSize = 0, maxSize = 0, preferred = 0, granularity = 0;
	if (ASIOGetChannels(&ni, &no) != ASE_OK || ni + no <= 0 ||
	    ASIOGetBufferSize(&minSize, &maxSize, &preferred, &granularity) != ASE_OK || preferred <= 0) {
		ASIOExit();
		return fail(text("Asio.NoChannels"));
	}

	/* OBS's rate when the interface can run at it; otherwise OBS resamples
	   the inputs, and Listen out of the interface is off. */
	const audio_t *audio = obs_get_audio();
	const double obsRate = audio ? static_cast<double>(audio_output_get_sample_rate(audio)) : 48000.0;
	if (ASIOCanSampleRate(obsRate) == ASE_OK)
		ASIOSetSampleRate(obsRate);
	ASIOSampleRate rate = 0;
	if (ASIOGetSampleRate(&rate) != ASE_OK || rate <= 0) {
		ASIOExit();
		return fail(text("Asio.NoClock"));
	}

	std::vector<QString> inNames, outNames;
	std::vector<int> inTypes, outTypes;
	for (long c = 0; c < ni + no; ++c) {
		ASIOChannelInfo ci = {};
		ci.channel = c < ni ? c : c - ni;
		ci.isInput = c < ni ? ASIOTrue : ASIOFalse;
		ASIOGetChannelInfo(&ci);
		if (!supportedType(static_cast<int>(ci.type))) {
			ASIOExit();
			return fail(text("Asio.Format").arg(static_cast<int>(ci.type)));
		}
		const QString shown = QString::fromLocal8Bit(ci.name).trimmed();
		(c < ni ? inNames : outNames).push_back(shown);
		(c < ni ? inTypes : outTypes).push_back(static_cast<int>(ci.type));
	}

	std::vector<unsigned char> buffers(sizeof(ASIOBufferInfo) * static_cast<size_t>(ni + no));
	auto *infos = reinterpret_cast<ASIOBufferInfo *>(buffers.data());
	for (long c = 0; c < ni + no; ++c) {
		infos[c].isInput = c < ni ? ASIOTrue : ASIOFalse;
		infos[c].channelNum = c < ni ? c : c - ni;
		infos[c].buffers[0] = infos[c].buffers[1] = nullptr;
	}
	if (ASIOCreateBuffers(infos, ni + no, preferred, &callbacks) != ASE_OK) {
		ASIOExit();
		return fail(text("Asio.InUse"));
	}

	/* Everything the driver thread reads is set before running_. */
	driver_ = name;
	rate_ = rate;
	rateMatches_ = std::abs(rate - obsRate) < 0.5;
	frames_ = static_cast<int>(preferred);
	inNames_ = std::move(inNames);
	outNames_ = std::move(outNames);
	inTypes_ = std::move(inTypes);
	outTypes_ = std::move(outTypes);
	outCount_ = static_cast<int>(no);
	buffers_ = std::move(buffers);
	in_.assign(static_cast<size_t>(ni), std::vector<float>(static_cast<size_t>(preferred), 0.0f));
	inPeak_.assign(static_cast<size_t>(ni), 0.0f);
	buffersRun_ = 0;
	listenScratch_[0].assign(static_cast<size_t>(preferred), 0.0f);
	listenScratch_[1].assign(static_cast<size_t>(preferred), 0.0f);
	listenTarget_ = std::max<size_t>(2048, 2 * static_cast<size_t>(preferred) + AUDIO_OUTPUT_FRAMES);
	postOutput_ = ASIOOutputReady() == ASE_OK;
	primed_ = false;

	/* Silence in both halves of every output before the driver plays them. */
	for (long c = ni; c < ni + no; ++c)
		for (int half = 0; half < 2; ++half)
			if (infos[c].buffers[half])
				std::memset(infos[c].buffers[half], 0,
					    sampleBytes(outTypes_[static_cast<size_t>(c - ni)]) * static_cast<size_t>(preferred));

	running_ = true;
	if (ASIOStart() != ASE_OK) {
		stop();
		clearState();
		return fail(text("Asio.InUse"));
	}
	error_.clear();
	obs_log(LOG_INFO, "ASIO: %s opened: %ld in, %ld out, %.0f Hz, %ld samples", name.toUtf8().constData(), ni, no,
		rate, preferred);
	/* Which device a wrapper driver (ASIO4ALL) really took shows in the names. */
	QStringList names;
	for (const QString &n : inNames_)
		names << n;
	obs_log(LOG_INFO, "ASIO: inputs: %s", names.join(QStringLiteral(" | ")).toUtf8().constData());
	emit stateChanged();
	return true;
}

void Host::stop()
{
	if (!running_.exchange(false))
		return;
	ASIOStop();
	/* Some drivers return from ASIOStop with a buffer still being filled. */
	for (int i = 0; i < 1000 && inCallback_.load() > 0; ++i)
		os_sleep_ms(1);
	if (inCallback_.load() > 0) {
		/* Still in its callback after a second: freeing its buffers (or the
		   driver) now would pull them from under it. Left as they are. */
		abandoned_ = true;
		obs_log(LOG_WARNING, "ASIO: %s didn't return from its callback; left open until OBS restarts",
			driver_.toUtf8().constData());
		return;
	}
	ASIODisposeBuffers();
	ASIOExit(); /* also releases the driver */
}

void Host::clearState()
{
	/* A stuck driver's callback may still read these: kept. */
	if (abandoned_) {
		driver_.clear();
		outCount_ = 0;
		return;
	}
	driver_.clear();
	outCount_ = 0;
	inNames_.clear();
	outNames_.clear();
	inTypes_.clear();
	outTypes_.clear();
	buffers_.clear();
	in_.clear();
}

void Host::closeQuietly(bool notify)
{
	const bool was = running_.load();
	stop();
	if (was) {
		QStringList peaks;
		for (size_t c = 0; c < inPeak_.size(); ++c)
			peaks << (inPeak_[c] > 0.0f ? QStringLiteral("%1").arg(20.0 * std::log10(inPeak_[c]), 0, 'f', 1)
						    : QStringLiteral("-inf"));
		obs_log(LOG_INFO, "ASIO: %s closed after %llu buffers; loudest input dBFS: %s", driver_.toUtf8().constData(),
			static_cast<unsigned long long>(buffersRun_.load()), peaks.join(QStringLiteral(", ")).toUtf8().constData());
	}
	clearState();
	if (was) {
		if (notify)
			emit stateChanged();
	}
}

void Host::close()
{
	retry_->stop();
	retryDriver_.clear();
	closeQuietly(true);
}

void Host::onReset()
{
	/* Never under the driver's own settings window: closing the driver
	   there would free it while its controlPanel() is still running. */
	if (inControlPanel_) {
		resetPending_ = true;
		return;
	}
	if (driver_.isEmpty())
		return;
	/* Usually the interface unplugged: it opens again once it's back. */
	const QString name = driver_;
	keepTrying(name);
	if (open(name)) {
		retry_->stop();
		retryDriver_.clear();
	}
}

void Host::showControlPanel()
{
	if (!running_.load())
		return;
	inControlPanel_ = true;
	ASIOControlPanel();
	inControlPanel_ = false;
	if (resetPending_) {
		resetPending_ = false;
		onReset();
	}
}

void Host::subscribe(const Subscriber &sub)
{
	std::lock_guard<std::mutex> lock(subMutex_);
	for (auto &s : subs_)
		if (s.source == sub.source) {
			s = sub;
			return;
		}
	subs_.push_back(sub);
}

void Host::unsubscribe(obs_source_t *source)
{
	std::lock_guard<std::mutex> lock(subMutex_);
	subs_.erase(std::remove_if(subs_.begin(), subs_.end(), [source](const Subscriber &s) { return s.source == source; }),
		    subs_.end());
}

void Host::setListenOutput(int first)
{
	listen_ = first;
	primed_ = false;
	emit stateChanged();
}

void Host::pushListen(const float *left, const float *right, size_t frames)
{
	const size_t w = writePos_.load(std::memory_order_relaxed);
	const size_t r = readPos_.load(std::memory_order_acquire);
	if (frames > kRing - (w - r))
		return; /* the interface isn't taking it (stopped): drop the block */
	for (size_t i = 0; i < frames; ++i) {
		ring_[0][(w + i) % kRing] = left[i];
		ring_[1][(w + i) % kRing] = right[i];
	}
	writePos_.store(w + frames, std::memory_order_release);
}

void Host::onBufferSwitch(long index)
{
	CallbackScope scope(inCallback_);
	if (!running_.load() || buffers_.empty())
		return;
	const int frames = frames_.load();
	const int ni = static_cast<int>(in_.size()), no = outCount_.load();
	auto *infos = reinterpret_cast<ASIOBufferInfo *>(buffers_.data());

	for (int c = 0; c < ni; ++c) {
		float *x = in_[static_cast<size_t>(c)].data();
		toFloat(infos[c].buffers[index], inTypes_[static_cast<size_t>(c)], x, frames);
		float &peak = inPeak_[static_cast<size_t>(c)];
		for (int i = 0; i < frames; ++i)
			peak = (std::max)(peak, std::abs(x[i])); /* windows.h has a max macro */
	}
	++buffersRun_;

	/* The first sample of this buffer was heard one buffer ago. */
	const double rate = rate_.load();
	const uint64_t ts = os_gettime_ns() - static_cast<uint64_t>(frames * 1000000000.0 / rate);
	/* Busy only while a track's input changes: that buffer is skipped. */
	if (subMutex_.try_lock()) {
		for (const Subscriber &s : subs_) {
			if (s.first < 0 || s.first >= ni)
				continue;
			const float *l = in_[static_cast<size_t>(s.first)].data();
			const float *r = s.count == 2 && s.first + 1 < ni ? in_[static_cast<size_t>(s.first + 1)].data() : l;
			struct obs_source_audio a = {};
			a.data[0] = reinterpret_cast<const uint8_t *>(l);
			a.data[1] = reinterpret_cast<const uint8_t *>(r);
			a.frames = static_cast<uint32_t>(frames);
			a.speakers = SPEAKERS_STEREO;
			a.format = AUDIO_FORMAT_FLOAT_PLANAR;
			a.samples_per_sec = static_cast<uint32_t>(rate);
			a.timestamp = ts;
			obs_source_output_audio(s.source, &a);
		}
		subMutex_.unlock();
	}

	/* Outputs: silence, and the Listen mix on its pair. The ring keeps about
	   listenTarget_ frames queued: on priming and whenever OBS has run more
	   than twice that ahead (its clock against the interface's), reading
	   starts again that far behind the newest audio. */
	const int lo = listenReady() ? listen_.load() : -1;
	bool have = false;
	if (lo >= 0) {
		const size_t target = listenTarget_;
		size_t r = readPos_.load(std::memory_order_relaxed);
		const size_t w = writePos_.load(std::memory_order_acquire);
		size_t avail = w - r;
		if ((!primed_.load() && avail >= target) || avail > 2 * target) {
			r = w - target;
			avail = target;
			primed_ = true;
		}
		if (primed_.load() && avail >= static_cast<size_t>(frames)) {
			for (int i = 0; i < frames; ++i) {
				listenScratch_[0][static_cast<size_t>(i)] = ring_[0][(r + static_cast<size_t>(i)) % kRing];
				listenScratch_[1][static_cast<size_t>(i)] = ring_[1][(r + static_cast<size_t>(i)) % kRing];
			}
			r += static_cast<size_t>(frames);
			have = true;
		} else {
			primed_ = false; /* ran dry: wait until there's a cushion again */
		}
		readPos_.store(r, std::memory_order_release);
	}
	for (int c = 0; c < no; ++c) {
		void *dst = infos[ni + c].buffers[index];
		const int type = outTypes_[static_cast<size_t>(c)];
		if (have && (c == lo || c == lo + 1))
			fromFloat(listenScratch_[c - lo].data(), type, dst, frames);
		else
			std::memset(dst, 0, sampleBytes(type) * static_cast<size_t>(frames));
	}
	if (postOutput_)
		ASIOOutputReady();
}

/* ---------------------------------------------------------------- the input source */

namespace {

struct InputData {
	obs_source_t *source;
};

const char *inputName(void *)
{
	return obs_module_text("Asio.InputType");
}

void inputUpdate(void *data, obs_data_t *settings)
{
	auto *d = static_cast<InputData *>(data);
	Subscriber sub;
	sub.source = d->source;
	sub.first = static_cast<int>(obs_data_get_int(settings, "first"));
	sub.count = obs_data_get_int(settings, "count") == 2 ? 2 : 1;
	Host::instance()->subscribe(sub);
}

void *inputCreate(obs_data_t *settings, obs_source_t *source)
{
	auto *d = new InputData{source};
	inputUpdate(d, settings);
	return d;
}

void inputDestroy(void *data)
{
	auto *d = static_cast<InputData *>(data);
	Host::instance()->unsubscribe(d->source);
	delete d;
}

void inputDefaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "first", 0);
	obs_data_set_default_int(settings, "count", 2);
}

} // namespace

void registerInputSource()
{
	static obs_source_info info = {};
	info.id = kInputId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	/* Only the console makes these (private), so it isn't in OBS's Add menu. */
	info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_CAP_DISABLED;
	info.get_name = inputName;
	info.create = inputCreate;
	info.destroy = inputDestroy;
	info.update = inputUpdate;
	info.get_defaults = inputDefaults;
	info.icon_type = OBS_ICON_TYPE_AUDIO_INPUT;
	obs_register_source(&info);
}

} // namespace studiomixer::asio
