/*
Studio Mixer: requests through obs-websocket.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "remote.hpp"

#include "preset-menu.hpp"
#include "../analysis/analyzer.hpp"
#include "../mixer-style.hpp"
#include "../console/automation.hpp"
#include "../console/hosted-device.hpp"
#include "../stems/stem-player.hpp"
#include "../third-party/obs-websocket-api.h"

#include <plugin-support.h>

#include <QApplication>
#include <QCoreApplication>
#include <QStringList>
#include <QTimer>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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
	if (changes && console::Automation::instance()->dragActive())
		return false; /* a rack drag runs a nested event loop: structure waits */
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

/* A strip by its id, or by its name when only one strip has it (defined with the desk helpers below). */
Strip *stripByRef(const QString &ref);

/* "strip": {"kind": "track" | "return" | "out", "index": 0...} or a strip's id (or name) as text. */
Strip *stripOf(obs_data_t *req)
{
	const QString ref = QString::fromUtf8(obs_data_get_string(req, "strip"));
	if (!ref.isEmpty())
		return stripByRef(ref);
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

/* The saved desk plus what a run needs to know: per strip its singer and sends' indexes, per effect its
   generation (the operator's touches) and, for a saturator, its distortion meter; and the desk's structure
   revision and whether OBS is live. */
void augmentDesk(obs_data_t *desk)
{
	Console *c = Console::instance();
	auto *automation = console::Automation::instance();
	obs_data_set_int(desk, "structureRevision", c->structureRevision());
	obs_data_set_bool(desk, "live", c->live());
	auto each = [&](const char *key, std::vector<std::unique_ptr<Strip>> &strips, bool tracks) {
		obs_data_array_t *arr = obs_data_get_array(desk, key);
		for (size_t i = 0; arr && i < obs_data_array_count(arr) && i < strips.size(); ++i) {
			obs_data_t *o = obs_data_array_item(arr, i);
			const Strip &s = *strips[i];
			if (tracks)
				obs_data_set_string(o, "singer", automation->singer(s.id).toUtf8().constData());
			if (obs_data_array_t *sends = obs_data_get_array(o, "sends")) {
				for (size_t k = 0; k < obs_data_array_count(sends); ++k) {
					obs_data_t *x = obs_data_array_item(sends, k);
					obs_data_set_int(x, "index", static_cast<long long>(k));
					obs_data_release(x);
				}
				obs_data_array_release(sends);
			}
			if (obs_data_array_t *devs = obs_data_get_array(o, "devices")) {
				for (size_t j = 0; j < obs_data_array_count(devs) && j < s.rack.size(); ++j) {
					obs_data_t *d = obs_data_array_item(devs, j);
					obs_data_set_int(d, "generation", s.rack[j]->generation());
					const float dist = s.rack[j]->distortionDb();
					if (!std::isnan(dist))
						obs_data_set_double(d, "distortion_db", dist);
					obs_data_release(d);
				}
				obs_data_array_release(devs);
			}
			obs_data_release(o);
		}
		obs_data_array_release(arr);
	};
	each("tracks", c->tracks(), true);
	each("returns", c->returns(), false);
	each("outs", c->outs(), false);
}

/* A strip by its id, or by its name when only one strip has it. */
Strip *stripByRef(const QString &ref)
{
	Console *c = Console::instance();
	if (ref.isEmpty())
		return nullptr;
	if (Strip *s = c->byId(ref))
		return s;
	Strip *found = nullptr;
	for (auto *list : {&c->tracks(), &c->returns(), &c->outs()})
		for (auto &s : *list)
			if (s->name == ref) {
				if (found)
					return nullptr;
				found = s.get();
			}
	return found;
}

void getDesk(obs_data_t *, obs_data_t *out)
{
	Console *c = Console::instance();
	obs_data_set_bool(out, "running", c->running());
	obs_data_set_string(out, "version", PLUGIN_VERSION);
	obs_data_set_int(out, "structureRevision", c->structureRevision());
	obs_data_set_bool(out, "live", c->live());
	if (obs_data_t *desk = c->saveDesk()) {
		augmentDesk(desk);
		obs_data_set_obj(out, "desk", desk);
		obs_data_release(desk);
	}
	/* The DCAs with their members now (by role), for remote control. */
	obs_data_array_t *dcas = obs_data_array_create();
	for (const console::Dca &d : c->dcas()) {
		obs_data_t *o = obs_data_create();
		obs_data_set_string(o, "id", d.id.toUtf8().constData());
		obs_data_set_string(o, "name", Console::dcaName(d.id).toUtf8().constData());
		obs_data_set_double(o, "db", d.db);
		obs_data_set_bool(o, "mute", d.mute);
		obs_data_array_t *members = obs_data_array_create();
		for (const QString &n : c->dcaMembers(d.id)) {
			obs_data_t *m = obs_data_create();
			obs_data_set_string(m, "name", n.toUtf8().constData());
			obs_data_array_push_back(members, m);
			obs_data_release(m);
		}
		obs_data_set_array(o, "members", members);
		obs_data_array_release(members);
		obs_data_array_push_back(dcas, o);
		obs_data_release(o);
	}
	obs_data_set_array(out, "dcas", dcas);
	obs_data_array_release(dcas);
	obs_data_set_bool(out, "ok", true);
}

/* {"id": "bgv"…, "db" and/or "mute"}: a DCA's fader and mute. */
void setDca(obs_data_t *req, obs_data_t *out)
{
	Console *c = Console::instance();
	const QString id = QString::fromUtf8(obs_data_get_string(req, "id"));
	if (std::none_of(c->dcas().begin(), c->dcas().end(), [&](const console::Dca &d) { return d.id == id; })) {
		fail(out, QStringLiteral("no such DCA"));
		return;
	}
	if (obs_data_has_user_value(req, "db"))
		c->setDcaDb(id, static_cast<float>(obs_data_get_double(req, "db")));
	if (obs_data_has_user_value(req, "mute"))
		c->setDcaMute(id, obs_data_get_bool(req, "mute"));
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

uint64_t tokenOf(obs_data_t *req)
{
	return obs_data_has_user_value(req, "token") ? static_cast<uint64_t>(obs_data_get_int(req, "token")) : 0;
}

/* "origin": "copilot" marks a write by the Copilot (a machine, outside any plan): it is not the operator, so it
   does not stop glides, bump generations or count as a hand edit of the rack. Without an origin, an untokened
   write is the operator's. */
bool isCopilot(obs_data_t *req)
{
	return obs_data_has_user_value(req, "origin") &&
	       QString::fromUtf8(obs_data_get_string(req, "origin")) == QLatin1String("copilot");
}

/* A structural request: with a token it is the run's own (build runs only, never while a live fix, a tweak or a
   request holds the desk); without one it is the operator. `own` keeps the change from revoking the run. */
bool guardStructure(obs_data_t *req, obs_data_t *out, std::unique_ptr<console::Automation::OwnStructure> &own)
{
	const uint64_t token = tokenOf(req);
	if (!token) {
		if (isCopilot(req)) {
			/* The Copilot never changes the rack while OBS is live (S9) or while a run holds the desk. */
			if (Console::instance()->live()) {
				fail(out, QStringLiteral("the Copilot doesn't change the rack while OBS is live"));
				return false;
			}
			if (console::Automation::instance()->busy()) {
				fail(out, QStringLiteral("a run holds the desk: the Copilot waits"));
				return false;
			}
		}
		return true;
	}
	QString why;
	if (!console::Automation::instance()->mayChangeStructure(token, &why)) {
		fail(out, why);
		return false;
	}
	own = std::make_unique<console::Automation::OwnStructure>();
	return true;
}

void skippedInto(obs_data_t *out, const QStringList &skipped)
{
	obs_data_array_t *list = obs_data_array_create();
	for (const QString &t : skipped) {
		obs_data_t *x = obs_data_create();
		obs_data_set_string(x, "item", t.toUtf8().constData());
		obs_data_array_push_back(list, x);
		obs_data_release(x);
	}
	obs_data_set_array(out, "skipped", list);
	obs_data_array_release(list);
}

/* A run's write: one checked plan. A refusal answers ok:false with the reason. */
void runPlan(uint64_t token, const std::vector<console::PlanItem> &items, const QString &label, bool live, obs_data_t *out)
{
	QString why;
	QStringList skipped;
	if (!console::Automation::instance()->applyPlan(token, items, label, live, &why, &skipped)) {
		fail(out, why.isEmpty() ? QStringLiteral("the plan was refused") : why);
		return;
	}
	skippedInto(out, skipped);
	obs_data_set_bool(out, "ok", true);
}

console::PlanItem paramItem(const Strip &s, int device, const QString &id, double value, double ramp)
{
	console::PlanItem it;
	it.strip = s.id;
	it.what = QStringLiteral("param");
	it.device = device;
	it.param = id;
	it.value = value;
	it.ramp = ramp;
	return it;
}

console::PlanItem onItem(const Strip &s, int device, bool on)
{
	console::PlanItem it;
	it.strip = s.id;
	it.what = QStringLiteral("on");
	it.device = device;
	it.value = on ? 1.0 : 0.0;
	return it;
}

/* {"strip", "device", "id", "value"} and/or {"on": bool}; "token" makes it a run's write (checked like a plan). */
void setParam(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	const int at = static_cast<int>(obs_data_get_int(req, "device"));
	if (!s || at < 0 || at >= static_cast<int>(s->rack.size())) {
		fail(out, text("Preset.NoEffect"));
		return;
	}
	auto &d = s->rack[static_cast<size_t>(at)];
	const bool hasId = obs_data_has_user_value(req, "id");
	int p = -1;
	if (hasId) {
		p = d->find(obs_data_get_string(req, "id"));
		if (p < 0) {
			fail(out, QStringLiteral("no such parameter"));
			return;
		}
	}
	if (const uint64_t token = tokenOf(req)) {
		std::vector<console::PlanItem> items;
		if (hasId)
			items.push_back(paramItem(*s, at, QString::fromUtf8(obs_data_get_string(req, "id")),
						  obs_data_get_double(req, "value"), obs_data_get_double(req, "ramp")));
		if (obs_data_has_user_value(req, "on"))
			items.push_back(onItem(*s, at, obs_data_get_bool(req, "on")));
		runPlan(token, items, QStringLiteral("SetParam"), Console::instance()->live(), out);
		return;
	}
	if (hasId)
		d->set(static_cast<size_t>(p), obs_data_get_double(req, "value"));
	if (obs_data_has_user_value(req, "on"))
		d->setOn(obs_data_get_bool(req, "on"));
	Console *c = Console::instance();
	if (!isCopilot(req))
		c->operatorTouchedDevice(s, at); /* no token and no origin: this is the operator (S3) */
	c->touched();
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", "device", "values": {id: value, ...}, "on" (optional), "ramp" (optional), "token" (optional)}: one
   effect, many parameters in one go (Device::setMany). With a token it is a run's write, checked like a plan;
   without one it is the operator's. */
void setParams(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	const int at = static_cast<int>(obs_data_get_int(req, "device"));
	if (!s || at < 0 || at >= static_cast<int>(s->rack.size())) {
		fail(out, text("Preset.NoEffect"));
		return;
	}
	auto &d = s->rack[static_cast<size_t>(at)];
	std::vector<std::pair<size_t, double>> values;
	std::vector<std::pair<QString, double>> named;
	obs_data_t *obj = obs_data_get_obj(req, "values");
	bool bad = false;
	QString badId;
	for (obs_data_item_t *item = obj ? obs_data_first(obj) : nullptr; item; obs_data_item_next(&item)) {
		const char *id = obs_data_item_get_name(item);
		const int p = id ? d->find(id) : -1;
		if (p < 0) {
			bad = true;
			badId = QString::fromUtf8(id ? id : "");
			obs_data_item_release(&item);
			break;
		}
		values.emplace_back(static_cast<size_t>(p), obs_data_item_get_double(item));
		named.emplace_back(QString::fromUtf8(id), obs_data_item_get_double(item));
	}
	obs_data_release(obj);
	if (bad) {
		fail(out, QStringLiteral("no such parameter: %1").arg(badId));
		return;
	}
	if (const uint64_t token = tokenOf(req)) {
		std::vector<console::PlanItem> items;
		for (const auto &n : named)
			items.push_back(paramItem(*s, at, n.first, n.second, obs_data_get_double(req, "ramp")));
		if (obs_data_has_user_value(req, "on"))
			items.push_back(onItem(*s, at, obs_data_get_bool(req, "on")));
		runPlan(token, items, QStringLiteral("SetParams"), Console::instance()->live(), out);
		return;
	}
	d->setMany(values);
	if (obs_data_has_user_value(req, "on"))
		d->setOn(obs_data_get_bool(req, "on"));
	Console *c = Console::instance();
	if (!isCopilot(req))
		c->operatorTouchedDevice(s, at);
	c->touched();
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", and any of "mute", "solo", "volume" (dB), "pan" (-1...1), "role",
   "name", "singer", "sends" ([{"index", "db"}])}. An out's volume and mute are its OBS
   source's, as on the desk. With a "token", volume, pan and sends are a run's write (one checked plan);
   without one they are the operator's and stop any glide on that control. */
void setStrip(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	if (!s) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	Console *c = Console::instance();
	const bool isOut = s->kind == console::Kind::Out;
	const uint64_t token = tokenOf(req);
	if (token) {
		std::vector<console::PlanItem> items;
		auto add = [&](const char *what, double value, int send) {
			console::PlanItem it;
			it.strip = s->id;
			it.what = QString::fromLatin1(what);
			it.value = value;
			it.send = send;
			it.ramp = obs_data_get_double(req, "ramp");
			items.push_back(it);
		};
		if (obs_data_has_user_value(req, "volume"))
			add("volume", obs_data_get_double(req, "volume"), -1);
		if (obs_data_has_user_value(req, "pan"))
			add("pan", obs_data_get_double(req, "pan"), -1);
		if (obs_data_has_user_value(req, "sends") && !isOut) {
			obs_data_array_t *sends = obs_data_get_array(req, "sends");
			for (size_t k = 0; k < obs_data_array_count(sends); ++k) {
				obs_data_t *x = obs_data_array_item(sends, k);
				add("send", obs_data_get_double(x, "db"), static_cast<int>(obs_data_get_int(x, "index")));
				obs_data_release(x);
			}
			obs_data_array_release(sends);
		}
		if (!items.empty()) {
			QString why;
			QStringList skipped;
			if (!console::Automation::instance()->applyPlan(token, items, QStringLiteral("SetStrip"), c->live(), &why,
									&skipped)) {
				fail(out, why);
				return;
			}
		}
	} else {
		/* The Copilot (origin "copilot") is a machine: its writes are not the operator touching a control. */
		const bool machine = isCopilot(req);
		auto touch = [&](console::Control ctl) {
			if (!machine)
				c->operatorTouched(s, ctl);
		};
		if (obs_data_has_user_value(req, "mute")) {
			if (isOut)
				c->setOutMuted(s, obs_data_get_bool(req, "mute"));
			else
				s->state->mute = obs_data_get_bool(req, "mute");
			touch(console::Control::Mute);
		}
		if (obs_data_has_user_value(req, "solo") && !isOut) {
			s->state->solo = obs_data_get_bool(req, "solo");
			touch(console::Control::Solo);
		}
		if (obs_data_has_user_value(req, "volume")) {
			const float db = std::clamp(static_cast<float>(obs_data_get_double(req, "volume")), -100.0f, 6.0f);
			c->setControl(s, console::Control::Volume, db, 0.0f);
			touch(console::Control::Volume);
		}
		if (obs_data_has_user_value(req, "pan") && !isOut) {
			c->setControl(s, console::Control::Pan,
				      std::clamp(static_cast<float>(obs_data_get_double(req, "pan")), -1.0f, 1.0f), 0.0f);
			touch(console::Control::Pan);
		}
		/* "sends": [{"index", "db": -70 (off)...6}]: a track's sends to the returns. */
		if (obs_data_has_user_value(req, "sends") && !isOut) {
			obs_data_array_t *sends = obs_data_get_array(req, "sends");
			for (size_t k = 0; k < obs_data_array_count(sends); ++k) {
				obs_data_t *x = obs_data_array_item(sends, k);
				const long long at = obs_data_get_int(x, "index");
				if (at >= 0 && at < console::kMaxReturns) {
					const auto ctl = static_cast<console::Control>(static_cast<int>(console::Control::Send0) +
											static_cast<int>(at));
					c->setControl(s, ctl, std::clamp(static_cast<float>(obs_data_get_double(x, "db")), -100.0f, 6.0f), 0.0f);
					touch(ctl);
				}
				obs_data_release(x);
			}
			obs_data_array_release(sends);
		}
	}
	c->touched();
	emit c->changed();
	/* A new name (not for outs: theirs is their OBS source's). */
	if (obs_data_has_user_value(req, "name") && !isOut) {
		const QString name = QString::fromUtf8(obs_data_get_string(req, "name"));
		if (!name.isEmpty())
			c->rename(s, name);
	}
	/* A role ("" for none): structural (its tag on the strip, saved soon). */
	if (obs_data_has_user_value(req, "role") && !isOut)
		c->setRole(s, QString::fromUtf8(obs_data_get_string(req, "role")));
	/* The singer of a track (a name; "" for none), kept with the scene collection. */
	if (obs_data_has_user_value(req, "singer") && s->kind == console::Kind::Track)
		console::Automation::instance()->setSinger(s->id, QString::fromUtf8(obs_data_get_string(req, "singer")));
	obs_data_set_bool(out, "ok", true);
}

/* {"client", "kind": "build" | "tweak" | "copilot-fix" | "sounds" | "undo"} -> {"token"}. One run at a time. */
void beginRun(obs_data_t *req, obs_data_t *out)
{
	QString why;
	const uint64_t token = console::Automation::instance()->beginRun(
		QString::fromUtf8(obs_data_get_string(req, "client")), QString::fromUtf8(obs_data_get_string(req, "kind")), &why);
	if (!token) {
		fail(out, why);
		return;
	}
	obs_data_set_int(out, "token", static_cast<long long>(token));
	obs_data_set_bool(out, "ok", true);
}

/* {"token"} -> {"ok", "valid"}; ok:false when the desk no longer knows the run (revoked, expired). */
void heartbeat(obs_data_t *req, obs_data_t *out)
{
	const bool valid = console::Automation::instance()->heartbeat(tokenOf(req));
	obs_data_set_bool(out, "valid", valid);
	if (valid)
		obs_data_set_bool(out, "ok", true);
	else
		fail(out, QStringLiteral("the run was revoked, or its lease expired"));
}

/* {"token"} -> {"ok", "pending": N}. Staged items are not dropped: with N > 0 the desk keeps the run's lease until
   the last batch has committed, then ends the run itself. */
void endRun(obs_data_t *req, obs_data_t *out)
{
	const int pending = console::Automation::instance()->endRunPending(tokenOf(req));
	obs_data_set_int(out, "pending", std::max(pending, 0));
	obs_data_set_bool(out, "ok", true);
}

/* {"token", "label", "live", "items": [{"strip" (id, name or {"kind","index"}), "what": "volume" | "pan" |
   "send" | "param" | "on", "send", "device", "param", "value", "ramp", "start"}]} -> {"ok", "skipped": [{"item"}]}.
   The token is checked inside the UI job; the whole plan is checked first and refused as one. */
void applyPlanRequest(obs_data_t *req, obs_data_t *out)
{
	std::vector<console::PlanItem> items;
	obs_data_array_t *list = obs_data_get_array(req, "items");
	for (size_t k = 0; list && k < obs_data_array_count(list); ++k) {
		obs_data_t *x = obs_data_array_item(list, k);
		console::PlanItem it;
		it.strip = QString::fromUtf8(obs_data_get_string(x, "strip"));
		if (it.strip.isEmpty()) {
			if (Strip *sp = stripOf(x))
				it.strip = sp->id;
		}
		it.what = QString::fromUtf8(obs_data_get_string(x, "what"));
		it.send = obs_data_has_user_value(x, "send") ? static_cast<int>(obs_data_get_int(x, "send")) : -1;
		it.device = obs_data_has_user_value(x, "device") ? static_cast<int>(obs_data_get_int(x, "device")) : -1;
		it.param = QString::fromUtf8(obs_data_get_string(x, "param"));
		it.value = obs_data_has_user_value(x, "value") ? obs_data_get_double(x, "value") : std::nan("");
		it.ramp = obs_data_get_double(x, "ramp");
		it.start = obs_data_get_double(x, "start");
		items.push_back(it);
		obs_data_release(x);
	}
	obs_data_array_release(list);
	runPlan(tokenOf(req), items, QString::fromUtf8(obs_data_get_string(req, "label")), obs_data_get_bool(req, "live"), out);
}

/* {"index" (optional, 0 = the newest)} -> {"ok", "skipped": [{"item"}]}. */
void undoRequest(obs_data_t *req, obs_data_t *out)
{
	QString why;
	QStringList skipped;
	const int index = static_cast<int>(obs_data_get_int(req, "index"));
	if (!console::Automation::instance()->undo(index, &skipped, &why)) {
		fail(out, why.isEmpty() ? QStringLiteral("nothing to undo") : why);
		return;
	}
	skippedInto(out, skipped);
	obs_data_set_bool(out, "ok", true);
}

/* {} -> {"undo": [{"index", "id", "label", "client", "when", "items"}], "busy", "kind", "client"}. */
void getUndo(obs_data_t *, obs_data_t *out)
{
	auto *a = console::Automation::instance();
	obs_data_array_t *list = obs_data_array_create();
	int i = 0;
	for (const console::UndoEntry &e : a->undoStack()) {
		obs_data_t *o = obs_data_create();
		obs_data_set_int(o, "index", i++);
		obs_data_set_int(o, "id", static_cast<long long>(e.id));
		obs_data_set_string(o, "label", e.label.toUtf8().constData());
		obs_data_set_string(o, "client", e.client.toUtf8().constData());
		obs_data_set_string(o, "when", e.when.toString(Qt::ISODate).toUtf8().constData());
		obs_data_set_int(o, "items", static_cast<long long>(e.journal.size()));
		obs_data_array_push_back(list, o);
		obs_data_release(o);
	}
	obs_data_set_array(out, "undo", list);
	obs_data_array_release(list);
	obs_data_set_bool(out, "busy", a->busy());
	obs_data_set_string(out, "kind", a->runKind().toUtf8().constData());
	obs_data_set_string(out, "client", a->runClient().toUtf8().constData());
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", "word": boxy|phone|muddy|harsh|dull|boomy|wet|dry|buried|loud, "amount": bit|clearly}: "Sounds..." by
   websocket. The desk only passes it on (the AutoMixBar runs tools/automix/sounds.py); the answer is {"ok"}. */
void adjustByEar(obs_data_t *req, obs_data_t *out)
{
	static const QStringList words = {"boxy", "phone", "muddy", "harsh", "dull", "boomy", "wet", "dry", "buried", "loud"};
	Strip *s = stripOf(req);
	const QString word = QString::fromUtf8(obs_data_get_string(req, "word")).toLower();
	QString amount = QString::fromUtf8(obs_data_get_string(req, "amount")).toLower();
	if (amount.isEmpty())
		amount = QStringLiteral("bit");
	if (!s || s->kind == console::Kind::Out) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	if (!words.contains(word)) {
		fail(out, QStringLiteral("no such word (use %1)").arg(words.join(QStringLiteral(", "))));
		return;
	}
	if (amount != QLatin1String("bit") && amount != QLatin1String("clearly")) {
		fail(out, QStringLiteral("amount is \"bit\" or \"clearly\""));
		return;
	}
	console::Automation::instance()->requestAdjustByEar(s->id, word, amount);
	obs_data_set_bool(out, "ok", true);
}

/* The stem transport: {"action": "play" | "stop" | "start" (back to the
   start) | "seek" (with "seconds") | "state", "loop" (optional bool)} →
   {"playing", "loop", "position", "length" (seconds)}. */
void stemsTransport(obs_data_t *req, obs_data_t *out)
{
	auto &t = stems::Transport::instance();
	const QString action = QString::fromUtf8(obs_data_get_string(req, "action"));
	if (action == QLatin1String("play"))
		t.play();
	else if (action == QLatin1String("stop"))
		t.stop();
	else if (action == QLatin1String("start"))
		t.toStart();
	else if (action == QLatin1String("seek"))
		t.seekSeconds(obs_data_get_double(req, "seconds"));
	else if (!action.isEmpty() && action != QLatin1String("state")) {
		fail(out, QStringLiteral("unknown action: %1").arg(action));
		return;
	}
	if (obs_data_has_user_value(req, "loop"))
		t.setLoop(obs_data_get_bool(req, "loop"));
	obs_data_set_bool(out, "playing", t.playing());
	obs_data_set_bool(out, "loop", t.loop());
	obs_data_set_double(out, "position", t.positionSeconds());
	obs_data_set_double(out, "length", t.lengthSeconds());
	obs_data_set_bool(out, "ok", true);
}

/* {"tracks": [{"file": path, "name" (optional), "role" (optional)}, …],
   "replace": bool (remove every track first)} → {"added": n, "failed": text}.
   A track per stem, playing from the transport, which goes back to the start. */
void loadStems(obs_data_t *req, obs_data_t *out)
{
	Console *c = Console::instance();
	c->ensureRunning();
	if (!c->running()) {
		fail(out, QStringLiteral("the Sound Desk isn't running (no scene collection loaded?)"));
		return;
	}
	stems::Transport::instance().stop();
	if (obs_data_get_bool(req, "replace"))
		while (!c->tracks().empty())
			c->removeStrip(console::Kind::Track, static_cast<int>(c->tracks().size()) - 1);
	obs_data_array_t *list = obs_data_get_array(req, "tracks");
	int added = 0;
	QStringList failed;
	for (size_t i = 0; i < obs_data_array_count(list); ++i) {
		obs_data_t *item = obs_data_array_item(list, i);
		const QString file = QString::fromUtf8(obs_data_get_string(item, "file"));
		QString why;
		const auto made = c->addStemTracks({file}, &why);
		if (made.empty()) {
			failed << (why.isEmpty() ? file : why);
		} else {
			Strip *s = made.front();
			const QString name = QString::fromUtf8(obs_data_get_string(item, "name"));
			if (!name.isEmpty())
				c->rename(s, name);
			if (obs_data_has_user_value(item, "role"))
				c->setRole(s, QString::fromUtf8(obs_data_get_string(item, "role")));
			++added;
		}
		obs_data_release(item);
	}
	obs_data_array_release(list);
	stems::Transport::instance().toStart();
	obs_data_set_int(out, "added", added);
	obs_data_set_string(out, "failed", failed.join(QStringLiteral("\n")).toUtf8().constData());
	obs_data_set_double(out, "length", stems::Transport::instance().lengthSeconds());
	obs_data_set_bool(out, "ok", added > 0 || obs_data_array_count(list) == 0);
	if (added == 0 && !failed.isEmpty())
		obs_data_set_string(out, "error", failed.join(QStringLiteral("\n")).toUtf8().constData());
}

/* {"strip", "type" (a built-in effect: "eq8", "compressor", "limiter"…),
   "position" (optional, the end by default), "params" (optional: {id: value}, set before it is heard),
   "on" (optional, default true), "token" (a build run's own)} → {"device": its index}.
   Hosted plug-ins and OBS filters aren't added this way. */
void addDevice(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	if (!s) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	const std::string type = obs_data_get_string(req, "type");
	if (type.empty() || type.find(':') != std::string::npos || type == "vst3") {
		fail(out, QStringLiteral("only built-in effects can be added this way"));
		return;
	}
	const int position = obs_data_has_user_value(req, "position") ? static_cast<int>(obs_data_get_int(req, "position"))
								       : -1;
	std::unique_ptr<console::Automation::OwnStructure> own;
	if (!guardStructure(req, out, own))
		return;
	obs_data_t *params = obs_data_get_obj(req, "params");
	const bool on = obs_data_has_user_value(req, "on") ? obs_data_get_bool(req, "on") : true;
	auto d = Console::instance()->addDevice(s, type, position, params, on, true);
	obs_data_release(params);
	if (!d) {
		fail(out, QStringLiteral("no such effect, or the rack is full"));
		return;
	}
	const auto &rack = s->rack;
	const auto it = std::find(rack.begin(), rack.end(), d);
	obs_data_set_int(out, "device", static_cast<long long>(it - rack.begin()));
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", "device" (index)} → removes that effect from the rack. */
void removeDevice(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	if (!s) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	const long long at = obs_data_get_int(req, "device");
	if (at < 0 || at >= static_cast<long long>(s->rack.size())) {
		fail(out, QStringLiteral("no such device"));
		return;
	}
	std::unique_ptr<console::Automation::OwnStructure> own;
	if (!guardStructure(req, out, own))
		return;
	Console::instance()->removeDevice(s, static_cast<int>(at));
	obs_data_set_bool(out, "ok", true);
}

/* {"strip", "from", "to" (indexes in the rack)} → moves one effect. */
void moveDevice(obs_data_t *req, obs_data_t *out)
{
	Strip *s = stripOf(req);
	if (!s) {
		fail(out, text("Preset.NoStrip"));
		return;
	}
	const long long n = static_cast<long long>(s->rack.size());
	const long long from = obs_data_get_int(req, "from"), to = obs_data_get_int(req, "to");
	if (from < 0 || from >= n || to < 0 || to >= n) {
		fail(out, QStringLiteral("no such device"));
		return;
	}
	std::unique_ptr<console::Automation::OwnStructure> own;
	if (!guardStructure(req, out, own))
		return;
	Console::instance()->moveDevice(s, static_cast<int>(from), static_cast<int>(to));
	obs_data_set_bool(out, "ok", true);
}

/* {"name" (optional), "role" (optional)} → {"return": its index}: a new
   Return track (up to four). */
void addReturn(obs_data_t *req, obs_data_t *out)
{
	Console *c = Console::instance();
	std::unique_ptr<console::Automation::OwnStructure> own;
	if (!guardStructure(req, out, own))
		return;
	Strip *s = c->addReturn();
	if (!s) {
		fail(out, QStringLiteral("the desk already has the most returns"));
		return;
	}
	const QString name = QString::fromUtf8(obs_data_get_string(req, "name"));
	if (!name.isEmpty())
		c->rename(s, name);
	if (obs_data_has_user_value(req, "role"))
		c->setRole(s, QString::fromUtf8(obs_data_get_string(req, "role")));
	int index = 0;
	while (c->strip(console::Kind::Return, index) && c->strip(console::Kind::Return, index) != s)
		++index;
	obs_data_set_int(out, "return", index);
	obs_data_set_bool(out, "ok", true);
}

/* The Copilot's real-time engine. {"on" (optional), "alone_s" (optional),
   "tracks" (optional): [{"index", "managed", "place" (LU against the lead),
   "lead", "vocal", "hands_off" (optional: the engine never moves it), "fade_s" (optional, used once: a fade time for a new place, 1 s .. the cap of its size; it also
   moves a place inside the dead band), "rebase" (optional, once: take the track's fader now as its new base)}],
   "profile" ("engineer" | "assist"; kept as it is if absent, "engineer" at the start),
   "phase" ("song" | "between"; the same)} → GetCopilot's answer. The rules come
   from the Auto Mix tools; the engine holds the desk on them every audio block.
   All the tracks of one request cross to the audio thread together, so paired fades start in one block. */
void getCopilot(obs_data_t *req, obs_data_t *out);
void setCopilot(obs_data_t *req, obs_data_t *out)
{
	Console *c = Console::instance();
	obs_data_array_t *tracks = obs_data_get_array(req, "tracks");
	c->copilotRulesBegin();
	for (size_t k = 0; tracks && k < obs_data_array_count(tracks); ++k) {
		obs_data_t *x = obs_data_array_item(tracks, k);
		Strip *s = c->strip(console::Kind::Track, static_cast<int>(obs_data_get_int(x, "index")));
		if (s) {
			/* fade_s is used once, by the order that carries it (the counter tells the audio thread it is new). */
			const double fadeAsk = obs_data_has_user_value(x, "fade_s") ? obs_data_get_double(x, "fade_s") : 0.0;
			s->state->copilotFadeS.store(static_cast<float>(fadeAsk));
			if (fadeAsk > 0.0)
				s->state->copilotFadeGen.fetch_add(1, std::memory_order_relaxed);
			/* "rebase": true takes the track's fader now as its new base (once). */
			if (obs_data_get_bool(x, "rebase"))
				s->state->copilotRebaseGen.fetch_add(1, std::memory_order_relaxed);
			/* "hands_off": AUX and presentation audio: never given a gain, a range or a catch (never managed). */
			const bool handsOff = obs_data_get_bool(x, "hands_off");
			s->state->copilotHandsOff.store(handsOff);
			s->state->copilotManaged.store(!handsOff && obs_data_get_bool(x, "managed"));
			s->state->copilotPlace.store(static_cast<float>(obs_data_get_double(x, "place")));
			s->state->copilotLead.store(obs_data_get_bool(x, "lead"));
			s->state->copilotVocal.store(obs_data_get_bool(x, "vocal"));
			s->state->copilotSpeech.store(s->role == QLatin1String("speech"));
		}
		obs_data_release(x);
	}
	obs_data_array_release(tracks);
	if (obs_data_has_user_value(req, "profile"))
		c->setCopilotProfile(QString::fromUtf8(obs_data_get_string(req, "profile")) == QLatin1String("assist") ? 1 : 0);
	if (obs_data_has_user_value(req, "phase"))
		c->setCopilotPhase(QString::fromUtf8(obs_data_get_string(req, "phase")) == QLatin1String("between") ? 1 : 0);
	c->copilotRulesEnd();
	if (obs_data_has_user_value(req, "alone_s"))
		c->setCopilotAloneSeconds(obs_data_get_double(req, "alone_s"));
	if (obs_data_has_user_value(req, "on"))
		c->setCopilotOn(obs_data_get_bool(req, "on"));
	/* "frozen": hold the automatic gains still (a listen); a run ending lifts it. */
	if (obs_data_has_user_value(req, "frozen"))
		console::Automation::instance()->setCopilotFrozen(obs_data_get_bool(req, "frozen"));
	getCopilot(req, out);
}

/* {} → {"on", "frozen", "profile", "phase", "tracks": [{"index", "name", "auto_db", "level", "playing",
   "managed", "place", "lead", "fader_db", "target_db", "fading", "fade_left_s", "slow_db", "touched" (a counter of
   the operator's fader moves), "range_hit", "surge", "alone", "warm", "peak_avg_db" (3 s mean of the per-block
   sample peaks after gain and fader; -120 when it does not play), "too_loud", "loud_intended", "hands_off",
   "ref_db" (the set-level reference of the assist profile; absent when none)}], "structure_rev"}. */
void getCopilot(obs_data_t *, obs_data_t *out)
{
	Console *c = Console::instance();
	obs_data_set_bool(out, "on", c->copilotOn());
	obs_data_set_bool(out, "frozen", c->copilotFrozen());
	obs_data_set_string(out, "profile", c->copilotProfile() == 1 ? "assist" : "engineer");
	obs_data_set_string(out, "phase", c->copilotPhase() == 1 ? "between" : "song");
	obs_data_set_int(out, "structure_rev", static_cast<long long>(c->structureRevision()));
	const bool on = c->copilotOn();
	obs_data_array_t *list = obs_data_array_create();
	int i = 0;
	for (auto &sp : c->tracks()) {
		const console::StripState &st = *sp->state;
		obs_data_t *o = obs_data_create();
		obs_data_set_int(o, "index", i++);
		obs_data_set_string(o, "name", sp->name.toUtf8().constData());
		obs_data_set_double(o, "auto_db", st.autoDb.load());
		obs_data_set_double(o, "level", st.copilotLevel.load());
		obs_data_set_bool(o, "playing", st.copilotPlaying.load());
		obs_data_set_bool(o, "managed", st.copilotManaged.load());
		obs_data_set_double(o, "place", st.copilotPlace.load());
		obs_data_set_bool(o, "lead", st.copilotLead.load());
		/* The track bot's report. Off, nothing is held: the target is the gain (0) and no flag is up. */
		obs_data_set_double(o, "target_db", on ? st.copilotTarget.load() : st.autoDb.load());
		obs_data_set_bool(o, "fading", on && st.copilotFading.load());
		obs_data_set_double(o, "fade_left_s", on ? st.copilotFadeLeft.load() : 0.0);
		obs_data_set_double(o, "slow_db", st.copilotLevel.load());
		obs_data_set_int(o, "touched", st.controlGen[static_cast<size_t>(console::Control::Volume)].load());
		obs_data_set_double(o, "fader_db", st.volumeDb.load()); /* the fader as the engine uses it, from the same snapshot as "touched" */
		obs_data_set_bool(o, "range_hit", on && st.copilotRangeHit.load());
		obs_data_set_bool(o, "surge", on && st.copilotSurge.load());
		obs_data_set_bool(o, "alone", on && st.copilotAloneNow.load());
		obs_data_set_bool(o, "warm", on && st.copilotWarm.load());
		obs_data_set_double(o, "peak_avg_db", on ? st.copilotPeakAvg.load() : -120.0);
		obs_data_set_bool(o, "too_loud", on && st.copilotTooLoud.load());
		obs_data_set_bool(o, "loud_intended", on && st.copilotLoudIntended.load());
		obs_data_set_bool(o, "hands_off", st.copilotHandsOff.load());
		if (on && st.copilotRefValid.load())
			obs_data_set_double(o, "ref_db", st.copilotRefDb.load());
		obs_data_array_push_back(list, o);
		obs_data_release(o);
	}
	obs_data_set_array(out, "tracks", list);
	obs_data_array_release(list);
	obs_data_set_bool(out, "ok", true);
}

/* {"reset": true to start the long averages again} → the Analyzer's report
   (analysis/analyzer.hpp). The first request starts the Analyzer; it stops
   by itself 10 s after the last one. */
void getAnalysis(obs_data_t *req, obs_data_t *out)
{
	analysis::touch();
	if (obs_data_get_bool(req, "reset"))
		analysis::resetLong();
	analysis::report(out);
	obs_data_set_bool(out, "ok", true);
}

/* {"seconds": n, "folder": path, "tap": "post" (default: after each rack,
   before the fader) | "pre"} starts the recorder (Autopilot's virtual ears:
   every track to a WAV, nothing heard or changed; "outs": true records the outs too, what the stream hears,
   listed with "out": true); {} → its state
   (analysis::captureState). */
void captureTracks(obs_data_t *req, obs_data_t *out)
{
	const double seconds = obs_data_get_double(req, "seconds");
	if (seconds > 0) {
		const char *folder = obs_data_get_string(req, "folder");
		if (!folder || !*folder) {
			fail(out, QStringLiteral("CaptureTracks needs a folder"));
			return;
		}
		const char *tap = obs_data_get_string(req, "tap");
		analysis::startCapture(seconds, folder, !(tap && QString::fromUtf8(tap) == QLatin1String("pre")),
			       obs_data_get_bool(req, "outs"));
	}
	analysis::captureState(out);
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
	{"SetParams", request<setParams, true>},
	{"BeginRun", request<beginRun, false>},
	{"Heartbeat", request<heartbeat, false>},
	{"EndRun", request<endRun, false>},
	{"ApplyPlan", request<applyPlanRequest, true>},
	{"Undo", request<undoRequest, true>},
	{"GetUndo", request<getUndo, false>},
	{"AdjustByEar", request<adjustByEar, false>},
	{"SetStrip", request<setStrip, true>},
	{"AddDevice", request<addDevice, true>},
	{"RemoveDevice", request<removeDevice, true>},
	{"MoveDevice", request<moveDevice, true>},
	{"AddReturn", request<addReturn, true>},
	{"SetCopilot", request<setCopilot, true>},
	{"GetCopilot", request<getCopilot, false>},
	{"GetAnalysis", request<getAnalysis, false>},
	{"CaptureTracks", request<captureTracks, false>},
	{"SetDca", request<setDca, true>},
	{"Stems", request<stemsTransport, false>},
	{"LoadStems", request<loadStems, true>},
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
