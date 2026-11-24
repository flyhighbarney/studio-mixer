/*
Studio Mixer: requests through obs-websocket.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "remote.hpp"

#include "preset-menu.hpp"
#include "../mixer-style.hpp"
#include "../console/hosted-device.hpp"
#include "../third-party/obs-websocket-api.h"

#include <plugin-support.h>

#include <QApplication>
#include <QCoreApplication>
#include <QTimer>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

namespace studiomixer::presets {

using console::Console;
using console::Strip;

namespace {

constexpr const char *kVendor = "studio-mixer";

obs_websocket_vendor vendor = nullptr;
std::atomic<bool> closing{false};

struct Job {
	std::mutex mutex;
	std::condition_variable done;
	bool started = false;
	bool finished = false;
	/* The caller stopped waiting before it started: it must not happen later. */
	bool cancelled = false;
	obs_data_t *request = nullptr;
	obs_data_t *response = obs_data_create();
	~Job()
	{
		obs_data_release(request);
		obs_data_release(response);
	}
};

void fail(obs_data_t *out, const QString &why)
{
	obs_data_set_bool(out, "ok", false);
	obs_data_set_string(out, "error", why.toUtf8().constData());
}

using Work = std::function<void(obs_data_t *, obs_data_t *)>;

/* A remote job running now (UI thread only): another never runs inside it. */
int running = 0;

/* Whether a job may run now, on the UI thread. Not inside another job, nor
   while a plug-in's own code runs (it may run a native modal loop that still
   delivers our timers). A job that changes the desk also waits for any open
   dialog: its event loop would run the job inside whatever opened it (a
   question about Listen, a plug-in chooser), and a desk swapped under that
   code leaves it holding freed strips. Reading is fine meanwhile. */
bool mayRun(bool changes)
{
	if (running > 0 || console::ForeignCall::depth() > 0)
		return false;
	return !changes || !QApplication::activeModalWidget();
}

/* UI thread: does the job, or tries again in 100 ms. */
void attempt(std::shared_ptr<Job> job, Work fn, bool changes)
{
	{
		std::lock_guard<std::mutex> lock(job->mutex);
		if (job->cancelled)
			return;
		if (closing || mayRun(changes))
			job->started = true;
	}
	if (!job->started) {
		QTimer::singleShot(100, QCoreApplication::instance(), [job, fn, changes]() { attempt(job, fn, changes); });
		return;
	}
	if (!closing) {
		++running;
		fn(job->request, job->response);
		--running;
	} else {
		fail(job->response, QStringLiteral("OBS is closing"));
	}
	std::lock_guard<std::mutex> lock(job->mutex);
	job->finished = true;
	job->done.notify_all();
}

/* obs-websocket's thread: runs fn on the UI thread. It waits up to 10 s for
   the job to start, in slices so OBS closing ends the wait at once; one that
   has started is waited for to the end (its answer is the truth). The job
   owns copies of the request and the answer, so one the caller gave up on
   touches nothing of obs-websocket's, and is cancelled rather than run late. */
void onUi(obs_data_t *request, obs_data_t *response, Work fn, bool changes)
{
	QCoreApplication *app = QCoreApplication::instance();
	if (closing || !app) {
		fail(response, QStringLiteral("OBS is closing"));
		return;
	}
	auto job = std::make_shared<Job>();
	job->request = obs_data_create_from_json(obs_data_get_json(request));
	if (!job->request)
		job->request = obs_data_create();
	if (QThread::currentThread() == app->thread()) {
		/* Called on the UI thread itself (another plugin): waiting would never end. */
		if (!mayRun(changes)) {
			fail(response, QStringLiteral("busy: OBS is in the middle of something (a dialog?)"));
			return;
		}
		attempt(job, fn, changes);
	} else {
		QMetaObject::invokeMethod(app, [job, fn, changes]() { attempt(job, fn, changes); }, Qt::QueuedConnection);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		std::unique_lock<std::mutex> lock(job->mutex);
		while (!job->finished && !closing && (job->started || std::chrono::steady_clock::now() < deadline))
			job->done.wait_for(lock, std::chrono::milliseconds(100));
		if (!job->finished) {
			if (!job->started)
				job->cancelled = true;
			fail(response, closing ? QStringLiteral("OBS is closing")
					       : QStringLiteral("busy: OBS didn't take it within 10 s (is a dialog open?)"));
			return;
		}
	}
	obs_data_apply(response, job->response);
}

/* "strip": {"kind": "track" | "return" | "out", "index": 0…} */
Strip *stripOf(obs_data_t *req)
{
	obs_data_t *s = obs_data_get_obj(req, "strip");
	if (!s)
		return nullptr;
	const QString kind = QString::fromUtf8(obs_data_get_string(s, "kind"));
	const int index = static_cast<int>(obs_data_get_int(s, "index"));
	obs_data_release(s);
	const console::Kind k = kind == QLatin1String("return") ? console::Kind::Return
				 : kind == QLatin1String("out")  ? console::Kind::Out
								      : console::Kind::Track;
	if (kind != QLatin1String("track") && kind != QLatin1String("return") && kind != QLatin1String("out"))
		return nullptr;
	return Console::instance()->strip(k, index);
}

bool kindOf(obs_data_t *req, presets::Kind *kind, obs_data_t *out)
{
	if (kindFrom(QString::fromUtf8(obs_data_get_string(req, "kind")), kind))
		return true;
	fail(out, QStringLiteral("kind must be effect, rack or desk"));
	return false;
}

/* The preset key for kind effect: the given device's, else "type". */
QString typeOf(obs_data_t *req, Strip *s)
{
	const int at = static_cast<int>(obs_data_get_int(req, "device"));
	if (s && obs_data_has_user_value(req, "device") && at >= 0 && at < static_cast<int>(s->rack.size()))
		return presetKey(*s->rack[static_cast<size_t>(at)]);
	return QString::fromUtf8(obs_data_get_string(req, "type"));
}

void getDesk(obs_data_t *, obs_data_t *out)
{
	Console *c = Console::instance();
	obs_data_set_bool(out, "running", c->running());
	obs_data_set_string(out, "version", PLUGIN_VERSION);
	if (obs_data_t *desk = c->saveDesk()) {
		obs_data_set_obj(out, "desk", desk);
		obs_data_release(desk);
	}
	obs_data_set_bool(out, "ok", true);
}

void setDesk(obs_data_t *req, obs_data_t *out)
{
	Console::instance()->ensureRunning();
	obs_data_t *desk = obs_data_get_obj(req, "desk");
	QString why;
	const bool ok = desk && Console::instance()->applyDesk(desk, &why);
	obs_data_release(desk);
	if (ok)
		obs_data_set_bool(out, "ok", true);
	else
		fail(out, why.isEmpty() ? QStringLiteral("no desk") : why);
}

void savePreset(obs_data_t *req, obs_data_t *out)
{
	presets::Kind kind;
	if (!kindOf(req, &kind, out))
		return;
	const QString name = QString::fromUtf8(obs_data_get_string(req, "name"));
	QString why;
	bool ok = false;
	if (kind == presets::Kind::Desk)
		ok = saveDesk(name, &why);
	else if (kind == presets::Kind::Rack)
		ok = saveRack(stripOf(req), name, &why);
	else
		ok = saveEffect(stripOf(req), static_cast<int>(obs_data_get_int(req, "device")), name, &why);
	if (ok)
		obs_data_set_bool(out, "ok", true);
	else
		fail(out, why);
}

void loadPreset(obs_data_t *req, obs_data_t *out)
{
	presets::Kind kind;
	if (!kindOf(req, &kind, out))
		return;
	const QString name = QString::fromUtf8(obs_data_get_string(req, "name"));
	QString why;
	QStringList skipped;
	bool ok = false;
	if (kind == presets::Kind::Desk) {
		ok = loadDesk(name, &why);
	} else if (kind == presets::Kind::Rack) {
		Strip *s = stripOf(req);
		ok = s && loadRack(s, name, &skipped, &why);
		if (!s)
			why = text("Preset.NoStrip");
	} else {
		ok = loadEffect(stripOf(req), static_cast<int>(obs_data_get_int(req, "device")), name, &why);
	}
	if (!ok) {
		fail(out, why);
		return;
	}
	obs_data_set_bool(out, "ok", true);
	obs_data_array_t *list = obs_data_array_create();
	for (const QString &t : skipped) {
		obs_data_t *x = obs_data_create();
		obs_data_set_string(x, "type", t.toUtf8().constData());
		obs_data_array_push_back(list, x);
		obs_data_release(x);
	}
	obs_data_set_array(out, "skipped", list);
	obs_data_array_release(list);
}

void listPresets(obs_data_t *req, obs_data_t *out)
{
	presets::Kind kind;
	if (!kindOf(req, &kind, out))
		return;
	obs_data_array_t *names = obs_data_array_create();
	for (const Entry &e : list(kind, typeOf(req, stripOf(req)))) {
		obs_data_t *x = obs_data_create();
		obs_data_set_string(x, "name", e.name.toUtf8().constData());
		obs_data_set_string(x, "path", e.path.toUtf8().constData());
		obs_data_array_push_back(names, x);
		obs_data_release(x);
	}
	obs_data_set_array(out, "presets", names);
	obs_data_array_release(names);
	obs_data_set_string(out, "folder", folder(kind, typeOf(req, stripOf(req))).toUtf8().constData());
	obs_data_set_bool(out, "ok", true);
}

void removePreset(obs_data_t *req, obs_data_t *out)
{
	presets::Kind kind;
	if (!kindOf(req, &kind, out))
		return;
	if (presets::remove(kind, typeOf(req, stripOf(req)), QString::fromUtf8(obs_data_get_string(req, "name"))))
		obs_data_set_bool(out, "ok", true);
	else
		fail(out, text("Preset.Missing"));
}

/* {"strip", "device", "id", "value"} and/or {"on": bool}. */
void setParam(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	const int at = static_cast<int>(obs_data_get_int(req, "device"));
	if (!s || at < 0 || at >= static_cast<int>(s->rack.size())) {
		fail(out, text("Preset.NoEffect"));
		return;
	}
	auto &d = s->rack[static_cast<size_t>(at)];
	if (obs_data_has_user_value(req, "id")) {
		const int p = d->find(obs_data_get_string(req, "id"));
		if (p < 0) {
			fail(out, QStringLiteral("no such parameter"));
			return;
		}
		d->set(static_cast<size_t>(p), obs_data_get_double(req, "value"));
	}
	if (obs_data_has_user_value(req, "on"))
		d->setOn(obs_data_get_bool(req, "on"));
	Console::instance()->touched();
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", and any of "mute", "solo", "volume" (dB), "pan" (-1…1)}. An out's
   volume and mute are its OBS source's, as on the desk. */
void setStrip(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	if (!s) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	Console *c = Console::instance();
	const bool isOut = s->kind == console::Kind::Out;
	if (obs_data_has_user_value(req, "mute")) {
		if (isOut)
			c->setOutMuted(s, obs_data_get_bool(req, "mute"));
		else
			s->state->mute = obs_data_get_bool(req, "mute");
	}
	if (obs_data_has_user_value(req, "solo") && !isOut)
		s->state->solo = obs_data_get_bool(req, "solo");
	if (obs_data_has_user_value(req, "volume")) {
		const float db = std::clamp(static_cast<float>(obs_data_get_double(req, "volume")), -100.0f, 6.0f);
		if (isOut)
			c->setOutVolumeDb(s, db);
		else
			s->state->volumeDb = db;
	}
	if (obs_data_has_user_value(req, "pan"))
		s->state->pan = std::clamp(static_cast<float>(obs_data_get_double(req, "pan")), -1.0f, 1.0f);
	c->touched();
	emit c->changed();
	obs_data_set_bool(out, "ok", true);
}

template<void (*Fn)(obs_data_t *, obs_data_t *), bool Changes>
void request(obs_data_t *req, obs_data_t *res, void *)
{
	onUi(req, res, Fn, Changes);
}

struct Request {
	const char *type;
	obs_websocket_request_callback_function fn;
};

const Request kRequests[] = {
	{"GetDesk", request<getDesk, false>},
	{"SetDesk", request<setDesk, true>},
	{"SavePreset", request<savePreset, true>},
	{"LoadPreset", request<loadPreset, true>},
	{"ListPresets", request<listPresets, false>},
	{"RemovePreset", request<removePreset, true>},
	{"SetParam", request<setParam, true>},
	{"SetStrip", request<setStrip, true>},
};

} // namespace

void registerRemote()
{
	closing = false;
	vendor = obs_websocket_register_vendor(kVendor);
	if (!vendor) {
		obs_log(LOG_INFO, "obs-websocket not found: no remote requests");
		return;
	}
	for (const Request &r : kRequests)
		obs_websocket_vendor_register_request(vendor, r.type, r.fn, nullptr);
	obs_log(LOG_INFO, "remote requests ready (obs-websocket vendor '%s')", kVendor);
}

void unregisterRemote()
{
	closing = true;
	if (!vendor)
		return;
	for (const Request &r : kRequests)
		obs_websocket_vendor_unregister_request(vendor, r.type);
	vendor = nullptr;
}

} // namespace studiomixer::presets
