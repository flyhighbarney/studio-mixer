/*
Studio Mixer: Auto Mix runs on the desk (leases, the checked plan, the journal and the Undo stack).
Plan: docs/AUTO_MIX_DESIGN.md, rules S2-S7, S9.
UI thread only. The limits themselves live in plan-limits.hpp (Qt-free, tested offline).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "automation.hpp"

#include "console.hpp"
#include "plan-limits.hpp"
#include "../hub.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <map>

namespace studiomixer::console {

using planlimits::Mode;

namespace {

constexpr qint64 kLeaseMs = 15000;          /* a run is revoked after this long without a heartbeat */
constexpr qint64 kFreezeMs = 120000;        /* a Copilot freeze with no run lifts by itself */
constexpr qint64 kConfirmMs = 120000;       /* the operator's yes to a live build stays good this long */
constexpr double kFaderRamp = 1.5;          /* automation's default glides (seconds) when a plan gives none */
constexpr double kPanRamp = 1.0;
constexpr double kSendRamp = 1.0;
constexpr double kUndoParamRamp = 2.0;
constexpr int kUndoDepth = 5;
constexpr int kSnapshots = 10;
constexpr size_t kMaxItems = 600;
constexpr double kMaxRamp = 60.0;
constexpr double kMaxStart = 120.0;
constexpr const char *kSaveKey = "studio_mixer_automation";

qint64 nowMs()
{
	return QDateTime::currentMSecsSinceEpoch();
}

/* An item with its strip and effect found and its value brought into range. */
struct Resolved {
	PlanItem item; /* item.strip is the strip's id */
	std::shared_ptr<dsp::Device> device;
	size_t param = 0;
	double value = 0.0;
	Control control = Control::Volume;
	QString label;
};

Strip *resolveStrip(Console *c, const QString &ref)
{
	if (ref.isEmpty())
		return nullptr;
	if (Strip *s = c->byId(ref))
		return s;
	Strip *found = nullptr;
	for (auto *list : {&c->tracks(), &c->returns(), &c->outs()})
		for (auto &s : *list)
			if (s->name == ref) {
				if (found)
					return nullptr; /* two strips with that name: not a safe guess */
				found = s.get();
			}
	return found;
}

int rackPos(const Strip &s, const dsp::Device *d)
{
	for (size_t i = 0; i < s.rack.size(); ++i)
		if (s.rack[i].get() == d)
			return static_cast<int>(i);
	return -1;
}

double destination(float value, float target, float rate)
{
	return rate > 0.0f ? target : value;
}

/* A control's value as it will rest (a glide in flight counts at its destination). */
double stripValue(Console *c, const Strip *s, Control ctl)
{
	const StripState &st = *s->state;
	switch (ctl) {
	case Control::Volume:
		if (s->kind == Kind::Out)
			return s->outGlide.active ? s->outGlide.target : c->outVolumeDb(s);
		return destination(st.volumeDb.load(), st.volumeTarget.load(), st.volumeRate.load());
	case Control::Pan:
		return destination(st.pan.load(), st.panTarget.load(), st.panRate.load());
	case Control::Send0:
	case Control::Send1:
	case Control::Send2:
	case Control::Send3: {
		const size_t r = static_cast<size_t>(ctl) - static_cast<size_t>(Control::Send0);
		return destination(st.send[r].load(), st.sendTarget[r].load(), st.sendRate[r].load());
	}
	default:
		return 0.0;
	}
}

QString controlKey(const Strip *s, Control ctl)
{
	return s->id + QStringLiteral("|c") + QString::number(static_cast<int>(ctl));
}

QString deviceKey(const Strip *s, const dsp::Device *d)
{
	return s->id + QStringLiteral("|d") + QString::number(reinterpret_cast<quintptr>(d));
}

bool near(double a, double b)
{
	return std::abs(a - b) <= 0.05 + 0.005 * std::abs(b);
}

QString prettyType(const char *type)
{
	const QString t = QString::fromLatin1(type);
	if (t == QLatin1String("eq8"))
		return QStringLiteral("EQ");
	QString out = t;
	if (!out.isEmpty())
		out[0] = out[0].toUpper();
	return out;
}

/* "Keys: EQ band 3 gain", "Lead: fader", "Keys: send 2". */
QString describe(const Strip &s, const PlanItem &it, const dsp::Device *dev, size_t param)
{
	if (it.what == QLatin1String("volume"))
		return s.name + QStringLiteral(": fader");
	if (it.what == QLatin1String("pan"))
		return s.name + QStringLiteral(": pan");
	if (it.what == QLatin1String("send"))
		return s.name + QStringLiteral(": send %1").arg(it.send + 1);
	if (!dev)
		return s.name + QStringLiteral(": effect %1").arg(it.device + 1);
	if (it.what == QLatin1String("on"))
		return s.name + QStringLiteral(": %1 on/off").arg(prettyType(dev->type()));
	int band = 0;
	std::string field;
	if (planlimits::parseEqParam(it.param.toStdString(), &band, &field))
		return s.name + QStringLiteral(": EQ band %1 %2").arg(band + 1).arg(QString::fromStdString(field));
	const auto &info = dev->params();
	return s.name + QStringLiteral(": %1 %2")
		.arg(prettyType(dev->type()), param < info.size() ? QString::fromStdString(info[param].name) : it.param);
}

planlimits::EqBands readBands(const dsp::Device &d, const std::map<size_t, double> &over)
{
	planlimits::EqBands bands{};
	auto val = [&](const std::string &id, double fallback) {
		const int i = d.find(id);
		if (i < 0)
			return fallback;
		const auto it = over.find(static_cast<size_t>(i));
		return it != over.end() ? it->second : d.get(static_cast<size_t>(i));
	};
	for (size_t n = 0; n < bands.size(); ++n) {
		const std::string p = "a" + std::to_string(n + 1) + "_";
		bands[n].on = val(p + "on", 0.0) > 0.5;
		bands[n].type = static_cast<int>(std::lround(val(p + "type", 3.0)));
		bands[n].freq = val(p + "freq", 1000.0);
		bands[n].gain = val(p + "gain", 0.0);
		bands[n].q = val(p + "q", 0.71);
	}
	return bands;
}

} // namespace

/* ---------------------------------------------------------------- private state */

struct Automation::Impl {
	QString collection;
	uint32_t baseRevision = 0;
	int ownDepth = 0;
	bool confirmedLive = false;
	qint64 confirmedAt = 0;
	bool runConfirmedLive = false;
	bool snapshotTaken = false;
	uint64_t entryId = 0;
	uint64_t nextEntryId = 1;
	QSet<QString> touchedControls;
	QSet<quintptr> touchedDevices;
	QHash<QString, uint32_t> baseGen;
	/* Staged batches with ids that are never reused (a stale timer can't commit a later batch). */
	planlimits::BatchBook<Resolved> batches;
	QHash<QString, QString> singers;
	qint64 frozenSince = 0;
	/* Items the operator moved after the plan was checked: named in the progress line. */
	QStringList lateSkipped;
};

Automation::OwnStructure::OwnStructure()
{
	++Automation::instance()->d_->ownDepth;
}

Automation::OwnStructure::~OwnStructure()
{
	Automation *a = Automation::instance();
	if (--a->d_->ownDepth == 0 && a->token_)
		a->d_->baseRevision = Console::instance()->structureRevision();
}

namespace {
Automation *g_instance = nullptr;
}

Automation *Automation::instance()
{
	if (!g_instance)
		g_instance = new Automation();
	return g_instance;
}

Automation::Automation() : d_(new Impl)
{
	Console *c = Console::instance();
	leaseTimer_.setInterval(1000);
	connect(&leaseTimer_, &QTimer::timeout, this, [this]() {
		if (token_) {
			/* A run its client has ended keeps the desk until its last batch commits: no heartbeat is due. */
			if (ending_)
				maybeFinishEnding();
			else if (nowMs() - lastBeat_ > kLeaseMs)
				revoke(QStringLiteral("The run went quiet (no heartbeat for 15 s)"), false);
			else
				checkStructure();
		} else if (d_->frozenSince && nowMs() - d_->frozenSince > kFreezeMs) {
			Console::instance()->setCopilotFrozen(false);
			d_->frozenSince = 0;
		}
	});
	leaseTimer_.start();

	/* The operator wins (S3): what they touch, a run leaves alone from then on. */
	connect(c, &Console::operatorTouch, this, [this](QString stripId, int control, int devicePos) {
		if (!token_)
			return;
		Console *con = Console::instance();
		Strip *s = con->byId(stripId);
		if (!s)
			return;
		if (control >= 0) {
			d_->touchedControls.insert(controlKey(s, static_cast<Control>(control)));
		} else if (devicePos >= 0 && devicePos < static_cast<int>(s->rack.size())) {
			d_->touchedDevices.insert(reinterpret_cast<quintptr>(s->rack[static_cast<size_t>(devicePos)].get()));
		}
	});
	/* A rack edit that isn't the run's own revokes it (S6). */
	connect(c, &Console::changed, this, [this]() { checkStructure(); });
	connect(c, &Console::runningChanged, this, [this](bool running) {
		if (running)
			return;
		revoke(QStringLiteral("The desk stopped"), false);
		if (!undo_.isEmpty()) {
			undo_.clear();
			emit undoChanged();
		}
	});
	connect(Hub::instance(), &Hub::frontendEvent, this, [this](int event) {
		switch (event) {
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		case OBS_FRONTEND_EVENT_EXIT:
			revoke(QStringLiteral("The scene collection changed"), false);
			if (!undo_.isEmpty()) {
				undo_.clear();
				emit undoChanged();
			}
			d_->singers.clear();
			d_->collection.clear();
			break;
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		case OBS_FRONTEND_EVENT_FINISHED_LOADING:
			d_->collection = collection();
			break;
		default:
			break;
		}
	});
	d_->collection = collection();
}

Automation::~Automation() = default;

QString Automation::collection() const
{
	char *name = obs_frontend_get_current_scene_collection();
	const QString s = QString::fromUtf8(name ? name : "");
	bfree(name);
	return s;
}

/* ---------------------------------------------------------------- leases */

uint64_t Automation::beginRun(const QString &client, const QString &kind, QString *why)
{
	auto refuse = [&](const QString &w) -> uint64_t {
		if (why)
			*why = w;
		return 0;
	};
	static const QStringList kinds = {QStringLiteral("build"), QStringLiteral("tweak"), QStringLiteral("copilot-fix"),
					  QStringLiteral("sounds"), QStringLiteral("undo")};
	if (!kinds.contains(kind))
		return refuse(QStringLiteral("unknown run kind \"%1\"").arg(kind));
	Console *c = Console::instance();
	if (!c->running())
		return refuse(QStringLiteral("the Sound Desk isn't running (no scene collection loaded?)"));
	if (token_ && !ending_ && nowMs() - lastBeat_ > kLeaseMs)
		revoke(QStringLiteral("The run went quiet (no heartbeat for 15 s)"), false);
	if (token_)
		return refuse(QStringLiteral("another run holds the desk (%1: %2)").arg(client_, kind_));
	bool confirmed = false;
	if (kind == QLatin1String("build")) {
		/* The operator's yes is consumed here, once, and then binds to this run's token for its whole
		   length (runConfirmedLive); it is never looked at again, so it can't lapse mid-run. */
		const bool yes = d_->confirmedLive && nowMs() - d_->confirmedAt < kConfirmMs;
		d_->confirmedLive = false;
		if (c->live() && !yes)
			return refuse(QStringLiteral("OBS is live: mixing from scratch needs the operator's yes on the desk "
						     "(use the Copilot's live fix instead)"));
		confirmed = yes;
	}
	token_ = nextToken_++;
	ending_ = false;
	kind_ = kind;
	client_ = client;
	lastBeat_ = nowMs();
	d_->baseRevision = c->structureRevision();
	d_->runConfirmedLive = confirmed;
	d_->snapshotTaken = false;
	d_->entryId = 0;
	d_->touchedControls.clear();
	d_->touchedDevices.clear();
	d_->baseGen.clear();
	d_->batches.clear();
	d_->lateSkipped.clear();
	emit runChanged();
	return token_;
}

bool Automation::heartbeat(uint64_t token)
{
	if (!owns(token))
		return false;
	if (ending_)
		return true; /* its client has ended it: the desk finishes the staged items on its own */
	if (nowMs() - lastBeat_ > kLeaseMs) {
		revoke(QStringLiteral("The run went quiet (no heartbeat for 15 s)"), false);
		return false;
	}
	lastBeat_ = nowMs();
	return true;
}

void Automation::endRun(uint64_t token)
{
	endRunPending(token);
}

int Automation::endRunPending(uint64_t token)
{
	if (!owns(token))
		return -1;
	const int pending = pendingItems();
	if (pending <= 0) {
		finishRun(QString(), false, false);
		return 0;
	}
	if (!ending_) {
		ending_ = true;
		emit runChanged();
	}
	return pending;
}

/* The last staged batch of an ended run has committed: now the run ends. */
void Automation::maybeFinishEnding()
{
	if (token_ && ending_ && pendingItems() == 0)
		finishRun(QString(), false, false);
}

/* An ended run (ending_) is no longer valid for new writes; it only finishes what it staged. */
bool Automation::valid(uint64_t token) const
{
	return owns(token) && !ending_;
}

bool Automation::busy() const
{
	return token_ != 0;
}

QString Automation::runKind() const
{
	return token_ ? kind_ : QString();
}

QString Automation::runClient() const
{
	return token_ ? client_ : QString();
}

void Automation::confirmLiveBuild()
{
	d_->confirmedLive = true;
	d_->confirmedAt = nowMs();
}

void Automation::revoke(const QString &reason, bool undoApplied)
{
	if (!token_)
		return;
	finishRun(reason, undoApplied, true);
}

void Automation::releaseFor(const QString &client)
{
	if (token_ && client_ == client)
		finishRun(QString(), false, false);
}

void Automation::checkStructure()
{
	if (!token_ || d_->ownDepth > 0)
		return;
	if (Console::instance()->structureRevision() != d_->baseRevision)
		revoke(QStringLiteral("The rack was edited by hand"), false);
}

void Automation::cancelPending()
{
	d_->batches.clear(); /* a timer that fires later finds no batch with its id, even after a new plan is staged */
}

int Automation::pendingItems() const
{
	return static_cast<int>(d_->batches.pendingItems());
}

void Automation::finishRun(const QString &why, bool undoApplied, bool revoked)
{
	if (!token_)
		return;
	const QString kind = kind_;
	const int notApplied = pendingItems();
	/* A "build" that is stopped part way leaves a half-made mix: put it back as it was. */
	if (revoked && notApplied > 0 && kind == QLatin1String("build"))
		undoApplied = true;
	cancelPending();
	bool undone = false;
	bool leaveUndo = false;
	QStringList skipped;
	if (d_->entryId) {
		for (int i = 0; i < undo_.size(); ++i) {
			if (undo_[i].id != d_->entryId)
				continue;
			if (undoApplied && !undo_[i].journal.empty()) {
				QString w;
				undone = undoEntry(undo_[i], true, &skipped, &w);
				if (undone) {
					undo_.removeAt(i);
					emit undoChanged();
				}
			}
			leaveUndo = !undone && !undo_.isEmpty() && i < undo_.size() && !undo_[i].journal.empty();
			break;
		}
	}
	token_ = 0;
	ending_ = false;
	kind_.clear();
	client_.clear();
	d_->entryId = 0;
	d_->runConfirmedLive = false;
	d_->touchedControls.clear();
	d_->touchedDevices.clear();
	d_->baseGen.clear();
	if (d_->frozenSince) {
		Console::instance()->setCopilotFrozen(false);
		d_->frozenSince = 0;
	}
	emit runChanged();
	if (revoked) {
		const QString head = notApplied > 0 ? QStringLiteral("%1: %2 changes not applied").arg(why).arg(notApplied) : why;
		reportProgress(kind,
			       undone ? QStringLiteral("%1; put back as it was").arg(head)
				      : (leaveUndo ? QStringLiteral("%1; what it did so far can be undone").arg(head) : head),
			       -1.0, undone ? QStringLiteral("done") : QStringLiteral("failed"), leaveUndo);
	}
}

void Automation::reportProgress(const QString &kind, const QString &text, double fraction, const QString &state,
				bool undoOffer)
{
	emit progress(kind, text, fraction, state, undoOffer);
}

/* ---------------------------------------------------------------- Copilot freeze, singers, requests */

void Automation::setCopilotFrozen(bool frozen)
{
	Console::instance()->setCopilotFrozen(frozen);
	d_->frozenSince = frozen ? nowMs() : 0;
}

QString Automation::singer(const QString &stripId) const
{
	return d_->singers.value(stripId);
}

void Automation::setSinger(const QString &stripId, const QString &singer)
{
	if (singer.isEmpty())
		d_->singers.remove(stripId);
	else
		d_->singers.insert(stripId, singer);
	Console::instance()->touched(true); /* saves the collection soon */
}

void Automation::restoreSinger(const QString &stripId, const QString &singer)
{
	d_->singers.insert(stripId, singer);
}

void Automation::requestAdjustByEar(const QString &stripId, const QString &word, const QString &amount)
{
	emit adjustByEarRequested(stripId, word, amount);
}

bool Automation::mayChangeStructure(uint64_t token, QString *why) const
{
	if (token == 0)
		return true; /* the operator */
	if (!valid(token)) {
		if (why)
			*why = QStringLiteral("this run is no longer valid (stopped, switched or timed out)");
		return false;
	}
	if (kind_ != QLatin1String("build")) {
		if (why)
			*why = QStringLiteral("only mixing from scratch may add, remove or move effects (a live fix, a tweak or "
					      "a request never does, plan S9)");
		return false;
	}
	return true;
}

/* ---------------------------------------------------------------- crash-recovery snapshot */

QString Automation::saveSnapshot()
{
	obs_data_t *desk = Console::instance()->saveDesk();
	if (!desk)
		return QString();
	char *dirC = obs_module_config_path("recovery");
	if (!dirC) {
		obs_data_release(desk);
		return QString();
	}
	const QString dir = QString::fromUtf8(dirC);
	bfree(dirC);
	QDir().mkpath(dir);
	QString safe = d_->collection.isEmpty() ? collection() : d_->collection;
	for (QChar &ch : safe)
		if (!ch.isLetterOrNumber() && ch != QLatin1Char('-') && ch != QLatin1Char(' '))
			ch = QLatin1Char('_');
	if (safe.isEmpty())
		safe = QStringLiteral("desk");
	const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
	QString path = dir + QLatin1Char('/') + safe + QLatin1Char('-') + stamp + QStringLiteral(".json");
	for (int n = 2; QFileInfo::exists(path); ++n)
		path = dir + QLatin1Char('/') + safe + QLatin1Char('-') + stamp + QLatin1Char('-') + QString::number(n) +
		       QStringLiteral(".json");
	const bool ok = obs_data_save_json(desk, path.toUtf8().constData());
	obs_data_release(desk);
	if (!ok)
		return QString();
	/* The last ten stay. */
	const QFileInfoList files = QDir(dir).entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Time);
	for (int i = kSnapshots; i < files.size(); ++i)
		QFile::remove(files[i].absoluteFilePath());
	return path;
}

/* ---------------------------------------------------------------- the plan */

bool Automation::applyPlan(uint64_t token, const std::vector<PlanItem> &items, const QString &label, bool live,
			   QString *why, QStringList *skipped)
{
	auto refuse = [&](const QString &w) {
		if (why)
			*why = w;
		return false;
	};
	if (!valid(token))
		return refuse(QStringLiteral("this run is no longer valid (stopped, switched or timed out)"));
	Console *c = Console::instance();
	if (!c->running()) {
		revoke(QStringLiteral("The desk stopped"), false);
		return refuse(QStringLiteral("the Sound Desk isn't running"));
	}
	checkStructure();
	if (!valid(token))
		return refuse(QStringLiteral("the rack was edited by hand: this run was revoked"));
	lastBeat_ = nowMs();

	/* The mode follows the run's kind (the client's `live` flag only ever makes it stricter). */
	const bool effLive = live || c->live();
	Mode mode;
	if (kind_ == QLatin1String("build")) {
		if (effLive && !d_->runConfirmedLive)
			return refuse(QStringLiteral("OBS is live: mixing from scratch needs the operator's yes on the desk"));
		mode = effLive ? Mode::BuildLive : Mode::Build;
	} else if (kind_ == QLatin1String("tweak") || kind_ == QLatin1String("copilot-fix")) {
		mode = Mode::Tweak;
	} else if (kind_ == QLatin1String("sounds")) {
		mode = Mode::Sounds;
	} else {
		return refuse(QStringLiteral("a \"%1\" run doesn't apply plans").arg(kind_));
	}
	if (items.size() > kMaxItems)
		return refuse(QStringLiteral("a plan has at most %1 items").arg(kMaxItems));

	/* 1. Check every item before anything changes (S2). The first violation refuses the whole plan. */
	std::vector<Resolved> resolved;
	resolved.reserve(items.size());
	std::map<std::pair<Strip *, int>, std::map<size_t, double>> eqOver;
	for (size_t n = 0; n < items.size(); ++n) {
		const PlanItem &it = items[n];
		const QString at = QStringLiteral("item %1").arg(n + 1);
		Resolved r;
		r.item = it;
		Strip *s = resolveStrip(c, it.strip);
		if (!s)
			return refuse(QStringLiteral("%1: no strip \"%2\"").arg(at, it.strip));
		r.item.strip = s->id;
		const std::string what = it.what.toStdString();
		if (!planlimits::whatAllowed(what, mode))
			return refuse(QStringLiteral("%1: \"%2\" is not allowed in a %3 run").arg(at, it.what, kind_));
		if (!std::isfinite(it.value))
			return refuse(QStringLiteral("%1: the value isn't a number").arg(at));
		if (!std::isfinite(it.ramp) || it.ramp < 0.0 || it.ramp > kMaxRamp)
			return refuse(QStringLiteral("%1: ramp must be 0-60 s").arg(at));
		if (!std::isfinite(it.start) || it.start < 0.0 || it.start > kMaxStart)
			return refuse(QStringLiteral("%1: start must be 0-120 s").arg(at));

		if (it.what == QLatin1String("volume")) {
			if (it.value < -100.0 || it.value > 6.0)
				return refuse(QStringLiteral("%1: a fader goes from -100 to 6 dB").arg(at));
			r.control = Control::Volume;
			r.value = it.value;
		} else if (it.what == QLatin1String("pan")) {
			if (it.value < -1.0 || it.value > 1.0)
				return refuse(QStringLiteral("%1: a pan goes from -1 to 1").arg(at));
			if (s->kind == Kind::Out)
				return refuse(QStringLiteral("%1: an out has no pan").arg(at));
			r.control = Control::Pan;
			r.value = it.value;
		} else if (it.what == QLatin1String("send")) {
			if (it.send < 0 || it.send >= kMaxReturns)
				return refuse(QStringLiteral("%1: no such send").arg(at));
			if (s->kind == Kind::Out)
				return refuse(QStringLiteral("%1: an out has no sends").arg(at));
			if (it.value < -100.0 || it.value > 6.0)
				return refuse(QStringLiteral("%1: a send goes from -100 to 6 dB").arg(at));
			r.control = static_cast<Control>(static_cast<int>(Control::Send0) + it.send);
			r.value = it.value;
			const planlimits::Verdict v = planlimits::checkSend(stripValue(c, s, r.control), it.value, mode);
			if (!v.ok)
				return refuse(QStringLiteral("%1: %2").arg(at, QString::fromStdString(v.why)));
		} else if (it.what == QLatin1String("param") || it.what == QLatin1String("on")) {
			if (it.device < 0 || it.device >= static_cast<int>(s->rack.size()))
				return refuse(QStringLiteral("%1: %2 has no effect %3").arg(at, s->name).arg(it.device + 1));
			r.device = s->rack[static_cast<size_t>(it.device)];
			const std::string type = r.device->type();
			if (it.what == QLatin1String("on")) {
				if (!(std::abs(it.value) < 1e-9 || std::abs(it.value - 1.0) < 1e-9))
					return refuse(QStringLiteral("%1: on/off is 0 or 1").arg(at));
				r.value = it.value;
			} else {
				const std::string id = it.param.toStdString();
				const int p = r.device->find(id);
				if (p < 0)
					return refuse(QStringLiteral("%1: %2 has no parameter \"%3\"").arg(at, QString::fromStdString(type), it.param));
				if (!planlimits::paramAllowed(type, id, mode))
					return refuse(QStringLiteral("%1: \"%2\" of %3 is not allowed in a %4 run%5")
							      .arg(at, it.param, QString::fromStdString(type), kind_,
								   planlimits::isLatencyParam(id) && effLive
									   ? QStringLiteral(" (it would change latency while live)")
									   : QString()));
				const dsp::ParamInfo &pi = r.device->params()[static_cast<size_t>(p)];
				if (it.value < pi.min - 1e-9 || it.value > pi.max + 1e-9)
					return refuse(QStringLiteral("%1: %2 goes from %3 to %4").arg(at, it.param).arg(pi.min).arg(pi.max));
				r.param = static_cast<size_t>(p);
				r.value = (pi.scale == dsp::Scale::Enum || pi.scale == dsp::Scale::Toggle) ? std::round(it.value)
													      : std::clamp(it.value, pi.min, pi.max);
				const planlimits::Verdict v =
					planlimits::checkScalar(type, id, r.device->get(r.param), r.value, mode);
				if (!v.ok)
					return refuse(QStringLiteral("%1: %2").arg(at, QString::fromStdString(v.why)));
				if (type == "eq8" && (mode == Mode::Tweak || mode == Mode::Sounds))
					eqOver[{s, it.device}][r.param] = r.value;
			}
		} else {
			return refuse(QStringLiteral("%1: unknown item \"%2\"").arg(at, it.what));
		}
		r.label = describe(*s, it, r.device.get(), r.param);
		resolved.push_back(std::move(r));
	}
	/* The EQ's own rules need the whole result: every band, the 9 dB cap, the lead's presence. */
	for (const auto &e : eqOver) {
		Strip *s = e.first.first;
		const dsp::Device &d = *s->rack[static_cast<size_t>(e.first.second)];
		const planlimits::EqBands before = readBands(d, {});
		const planlimits::EqBands after = readBands(d, e.second);
		const int sc = d.find("scale");
		const double scale = sc >= 0 ? d.get(static_cast<size_t>(sc)) / 100.0 : 1.0;
		planlimits::Verdict v = planlimits::checkEqBands(before, after, mode);
		if (v.ok)
			v = planlimits::checkEqResult(before, after, mode, s->role == QLatin1String("lead-vocal"), scale);
		if (!v.ok)
			return refuse(QStringLiteral("%1: %2").arg(s->name, QString::fromStdString(v.why)));
	}

	/* 2. What the operator has touched during this run stays as they left it (S3). */
	std::vector<Resolved> keep;
	keep.reserve(resolved.size());
	for (Resolved &r : resolved) {
		Strip *s = c->byId(r.item.strip);
		bool touchedNow;
		if (r.device) {
			const QString key = deviceKey(s, r.device.get());
			const uint32_t gen = r.device->generation();
			const uint32_t base = d_->baseGen.value(key, gen);
			d_->baseGen.insert(key, base);
			touchedNow = gen != base || d_->touchedDevices.contains(reinterpret_cast<quintptr>(r.device.get()));
		} else {
			const QString key = controlKey(s, r.control);
			const uint32_t gen = c->controlGeneration(s, r.control);
			const uint32_t base = d_->baseGen.value(key, gen);
			d_->baseGen.insert(key, base);
			touchedNow = gen != base || d_->touchedControls.contains(key);
		}
		if (touchedNow) {
			if (skipped)
				*skipped << r.label;
			continue;
		}
		keep.push_back(std::move(r));
	}
	if (keep.empty())
		return true;

	/* 3. Everything is checked: save a recovery snapshot (once per run), open the Undo entry, commit. */
	if (!d_->snapshotTaken) {
		saveSnapshot();
		d_->snapshotTaken = true;
	}
	bool haveEntry = false;
	for (const UndoEntry &e : undo_)
		if (d_->entryId && e.id == d_->entryId)
			haveEntry = true;
	if (!haveEntry) {
		UndoEntry e;
		e.id = d_->nextEntryId++;
		e.label = label.isEmpty() ? QStringLiteral("Auto Mix") : label;
		e.client = client_;
		e.when = QDateTime::currentDateTime();
		e.collection = collection();
		undo_.prepend(e);
		d_->entryId = e.id;
		while (undo_.size() > kUndoDepth)
			undo_.removeLast();
	}

	/* One batch per start time; the ones at 0 go in now, the others on timers that carry the batch's own id. */
	std::map<double, uint64_t> index;
	std::vector<std::pair<uint64_t, double>> made;
	for (Resolved &r : keep) {
		auto at = index.find(r.item.start);
		if (at == index.end()) {
			const uint64_t id = d_->batches.add(r.item.start);
			at = index.emplace(r.item.start, id).first;
			made.emplace_back(id, r.item.start);
		}
		d_->batches.find(at->second)->items.push_back(std::move(r));
	}
	d_->lateSkipped.clear();
	for (const auto &m : made) {
		if (m.second <= 0.0)
			continue;
		const uint64_t id = m.first, tok = token;
		QTimer::singleShot(static_cast<int>(m.second * 1000.0), this, [this, id, tok]() { commitBatch(id, tok); });
	}
	for (const auto &m : made)
		if (m.second <= 0.0 && owns(token))
			commitBatch(m.first, token);
	if (skipped)
		*skipped << d_->lateSkipped;
	d_->lateSkipped.clear();
	return true;
}

void Automation::commitBatch(uint64_t batchId, uint64_t token)
{
	if (!owns(token))
		return;
	Console *c = Console::instance();
	if (!c->running())
		return;
	checkStructure();
	if (!owns(token))
		return;
	/* A batch that was cancelled (or already committed) has no such id any more. */
	auto *batch = d_->batches.take(batchId);
	if (!batch)
		return;
	/* The run's client ended it: this may have been its last batch. */
	struct Finish {
		Automation *a;
		~Finish() { a->maybeFinishEnding(); }
	} finish{this};
	UndoEntry *entry = nullptr;
	for (UndoEntry &e : undo_)
		if (e.id == d_->entryId)
			entry = &e;
	if (!entry)
		return;
	const qint64 now = nowMs();

	struct Group {
		Strip *strip;
		int pos;
		std::vector<std::pair<size_t, double>> values;
		double ramp;
	};
	std::map<std::pair<const dsp::Device *, double>, Group> groups;
	QStringList left;
	for (Resolved &r : batch->items) {
		Strip *s = c->byId(r.item.strip);
		if (!s) {
			left << r.label;
			continue;
		}
		JournalEntry je;
		je.item = r.item;
		je.item.value = r.value;
		je.label = r.label;
		if (r.device) {
			const int pos = rackPos(*s, r.device.get());
			const bool touchedNow = d_->touchedDevices.contains(reinterpret_cast<quintptr>(r.device.get())) ||
						r.device->generation() != d_->baseGen.value(deviceKey(s, r.device.get()), r.device->generation());
			if (pos < 0 || touchedNow) {
				left << r.label;
				continue;
			}
			je.device = r.device;
			je.gen = r.device->generation();
			if (r.item.what == QLatin1String("on")) {
				je.before = r.device->on() ? 1.0 : 0.0;
				je.settleMs = now + 400;
				r.device->setOn(r.value > 0.5); /* the device crossfades it itself */
			} else {
				je.param = r.param;
				je.before = r.device->get(r.param);
				je.settleMs = now + static_cast<qint64>(r.item.ramp * 1000.0) + 300;
				Group &g = groups[{r.device.get(), r.item.ramp}];
				g.strip = s;
				g.pos = pos;
				g.ramp = r.item.ramp;
				g.values.emplace_back(r.param, r.value);
			}
		} else {
			const QString key = controlKey(s, r.control);
			const bool touchedNow = d_->touchedControls.contains(key) ||
						c->controlGeneration(s, r.control) != d_->baseGen.value(key, c->controlGeneration(s, r.control));
			if (touchedNow) {
				left << r.label;
				continue;
			}
			je.gen = c->controlGeneration(s, r.control);
			je.before = stripValue(c, s, r.control);
			const double defRamp = r.control == Control::Volume ? kFaderRamp : (r.control == Control::Pan ? kPanRamp : kSendRamp);
			const double ramp = r.item.ramp > 0.0 ? r.item.ramp : defRamp;
			je.settleMs = now + static_cast<qint64>(ramp * 1000.0) + 300;
			c->setControl(s, r.control, static_cast<float>(r.value), static_cast<float>(ramp));
		}
		entry->journal.push_back(std::move(je));
	}
	for (auto &g : groups)
		c->glideDeviceParams(g.second.strip, g.second.pos, g.second.values, static_cast<float>(g.second.ramp));
	c->touched(false);
	if (!left.isEmpty()) {
		d_->lateSkipped << left;
		reportProgress(kind_, QStringLiteral("Left alone, you moved them: %1").arg(left.join(QStringLiteral(", "))), -1.0,
			       QStringLiteral("working"), false);
	}
	emit undoChanged();
	emit runChanged();
}

/* ---------------------------------------------------------------- Undo */

bool Automation::undo(int index, QStringList *skipped, QString *why)
{
	auto refuse = [&](const QString &w) {
		if (why)
			*why = w;
		return false;
	};
	if (index < 0 || index >= undo_.size())
		return refuse(QStringLiteral("nothing to undo"));
	if (!Console::instance()->running())
		return refuse(QStringLiteral("the Sound Desk isn't running"));
	UndoEntry &entry = undo_[index];
	if (token_) {
		/* A run may take back its own work (the no-harm check); nothing else while it goes. */
		if (entry.id != d_->entryId)
			return refuse(QStringLiteral("a run is going (%1): wait for it to end").arg(kind_));
		cancelPending();
	}
	const uint64_t id = entry.id;
	const QString label = entry.label;
	if (!undoEntry(entry, false, skipped, why))
		return false;
	for (int i = 0; i < undo_.size(); ++i)
		if (undo_[i].id == id) {
			undo_.removeAt(i);
			break;
		}
	if (token_ && d_->entryId == id)
		d_->entryId = 0;
	emit undoChanged();
	emit runChanged();
	/* The pill says it (plan 5.1): the offer is spent, so no Undo of the undo. */
	const int left = skipped ? static_cast<int>(skipped->size()) : 0;
	reportProgress(QStringLiteral("undo"),
		       left > 0 ? QStringLiteral("Undone: %1 (%2 left alone)").arg(label).arg(left)
				: QStringLiteral("Undone: %1").arg(label),
		       -1.0, QStringLiteral("done"), false);
	maybeFinishEnding();
	return true;
}

bool Automation::undoEntry(UndoEntry &e, bool force, QStringList *skipped, QString *why)
{
	(void)force; /* a stopped run and a later Undo are treated alike: values mid-ramp don't count as moved */
	Console *c = Console::instance();
	if (!c->running()) {
		if (why)
			*why = QStringLiteral("the Sound Desk isn't running");
		return false;
	}
	if (e.collection != collection()) {
		if (why)
			*why = QStringLiteral("it belongs to another scene collection");
		return false;
	}
	const qint64 now = nowMs();
	struct Group {
		Strip *strip;
		int pos;
		std::vector<std::pair<size_t, double>> values;
	};
	std::map<const dsp::Device *, Group> groups;
	/* Parameters already put back in this Undo (their value changes on the UI tick, not now). */
	std::map<std::pair<const dsp::Device *, size_t>, double> restoredTo;
	auto skip = [&](const QString &label, const QString &reason) {
		if (skipped)
			*skipped << (label + QStringLiteral(": ") + reason);
	};
	for (auto it = e.journal.rbegin(); it != e.journal.rend(); ++it) {
		JournalEntry &je = *it;
		Strip *s = c->byId(je.item.strip);
		if (!s) {
			skip(je.label, QStringLiteral("its strip is gone"));
			continue;
		}
		const bool settling = now < je.settleMs;
		const QString &what = je.item.what;
		if (what == QLatin1String("volume") || what == QLatin1String("pan") || what == QLatin1String("send")) {
			const Control ctl = what == QLatin1String("volume") ? Control::Volume
					    : what == QLatin1String("pan")  ? Control::Pan
									    : static_cast<Control>(static_cast<int>(Control::Send0) + je.item.send);
			if (c->controlGeneration(s, ctl) != je.gen) {
				skip(je.label, QStringLiteral("you moved it"));
				continue;
			}
			if (!settling && !near(stripValue(c, s, ctl), je.item.value)) {
				skip(je.label, QStringLiteral("it is no longer where the run left it"));
				continue;
			}
			const double defRamp = ctl == Control::Volume ? kFaderRamp : (ctl == Control::Pan ? kPanRamp : kSendRamp);
			c->setControl(s, ctl, static_cast<float>(je.before), static_cast<float>(std::max(je.item.ramp, defRamp)));
			je.gen = c->controlGeneration(s, ctl);
			continue;
		}
		const std::shared_ptr<dsp::Device> dev = je.device.lock();
		const int pos = dev ? rackPos(*s, dev.get()) : -1;
		if (!dev || pos < 0) {
			skip(je.label, QStringLiteral("the effect is no longer in the rack"));
			continue;
		}
		if (dev->generation() != je.gen) {
			skip(je.label, QStringLiteral("you changed this effect"));
			continue;
		}
		if (what == QLatin1String("on")) {
			if (!settling && dev->on() != (je.item.value > 0.5)) {
				skip(je.label, QStringLiteral("it is no longer where the run left it"));
				continue;
			}
			dev->setOn(je.before > 0.5);
			continue;
		}
		const auto key = std::make_pair(static_cast<const dsp::Device *>(dev.get()), je.param);
		const auto done = restoredTo.find(key);
		const double current = done != restoredTo.end() ? done->second : dev->get(je.param);
		if (!settling && !near(current, je.item.value)) {
			skip(je.label, QStringLiteral("it is no longer where the run left it"));
			continue;
		}
		restoredTo[key] = je.before;
		Group &g = groups[dev.get()];
		g.strip = s;
		g.pos = pos;
		/* A parameter written twice in a run ends at the earliest "before". */
		bool replaced = false;
		for (auto &v : g.values)
			if (v.first == je.param) {
				v.second = je.before;
				replaced = true;
			}
		if (!replaced)
			g.values.emplace_back(je.param, je.before);
	}
	for (auto &g : groups)
		c->glideDeviceParams(g.second.strip, g.second.pos, g.second.values, static_cast<float>(kUndoParamRamp));
	c->touched(false);
	return true;
}

/* ---------------------------------------------------------------- scene collection hook (singers) */

namespace {

void saveCallback(obs_data_t *data, bool saving, void *)
{
	Automation *a = Automation::instance();
	if (saving) {
		Console *c = Console::instance();
		obs_data_array_t *list = obs_data_array_create();
		for (auto &s : c->tracks()) {
			const QString name = a->singer(s->id);
			if (name.isEmpty())
				continue;
			obs_data_t *o = obs_data_create();
			obs_data_set_string(o, "id", s->id.toUtf8().constData());
			obs_data_set_string(o, "singer", name.toUtf8().constData());
			obs_data_array_push_back(list, o);
			obs_data_release(o);
		}
		if (obs_data_array_count(list) > 0) {
			obs_data_t *obj = obs_data_create();
			obs_data_set_array(obj, "singers", list);
			obs_data_set_obj(data, kSaveKey, obj);
			obs_data_release(obj);
		} else {
			obs_data_erase(data, kSaveKey);
		}
		obs_data_array_release(list);
		return;
	}
	obs_data_t *obj = obs_data_get_obj(data, kSaveKey);
	if (!obj)
		return;
	obs_data_array_t *list = obs_data_get_array(obj, "singers");
	for (size_t i = 0; list && i < obs_data_array_count(list); ++i) {
		obs_data_t *o = obs_data_array_item(list, i);
		const QString id = QString::fromUtf8(obs_data_get_string(o, "id"));
		const QString name = QString::fromUtf8(obs_data_get_string(o, "singer"));
		if (!id.isEmpty() && !name.isEmpty())
			a->restoreSinger(id, name);
		obs_data_release(o);
	}
	obs_data_array_release(list);
	obs_data_release(obj);
}

} // namespace

void initAutomation()
{
	Automation::instance();
	obs_frontend_add_save_callback(saveCallback, nullptr);
}

void shutdownAutomation()
{
	obs_frontend_remove_save_callback(saveCallback, nullptr);
	if (g_instance) {
		g_instance->revoke(QStringLiteral("OBS is closing"), false);
		delete g_instance;
		g_instance = nullptr;
	}
}

} // namespace studiomixer::console
