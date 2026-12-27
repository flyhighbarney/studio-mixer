/*
Studio Mixer: the Auto Mix controls (auto-mix.hpp).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "auto-mix.hpp"

#include "../analysis/roles.hpp"
#include "../mixer-style.hpp"
#include "../motion.hpp"
#include "../presets/preset-menu.hpp"
#include "../presets/preset-store.hpp"
#include "automation.hpp"
#include "console.hpp"
#include "widgets.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <obs.h>
#include <util/config-file.h>

#include <QAccessible>
#include <QApplication>
#include <QActionGroup>
#include <QButtonGroup>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPaintEvent>
#include <QPainter>
#include <QProcessEnvironment>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QKeyEvent>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QVariantAnimation>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>

namespace studiomixer::console {

namespace {

/* The mode switch's keys. A Qt radio group selects as the arrow keys move, so a volunteer arrowing past
   Copilot or Autopilot would switch the mode mid-service. Here the arrows only move the focus; Space,
   Enter or a click chooses. */
class ModeSwitchKeys : public QObject {
public:
	ModeSwitchKeys(QAbstractButton *const (&buttons)[3], QObject *parent) : QObject(parent), buttons_(buttons) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event->type() != QEvent::KeyPress)
			return QObject::eventFilter(watched, event);
		auto *key = static_cast<QKeyEvent *>(event);
		int at = -1;
		for (int i = 0; i < 3; ++i)
			if (buttons_[i] == watched)
				at = i;
		if (at < 0)
			return QObject::eventFilter(watched, event);
		switch (key->key()) {
		case Qt::Key_Left:
		case Qt::Key_Up:
		case Qt::Key_Right:
		case Qt::Key_Down: {
			const int step = (key->key() == Qt::Key_Left || key->key() == Qt::Key_Up) ? -1 : 1;
			for (int n = 1; n < 3; ++n) {
				QAbstractButton *next = buttons_[(at + step * n + 3) % 3];
				if (next && next->isEnabled()) {
					next->setFocus(Qt::TabFocusReason);
					break;
				}
			}
			return true;
		}
		case Qt::Key_Return:
		case Qt::Key_Enter:
			if (buttons_[at]->isEnabled())
				buttons_[at]->click();
			return true;
		default:
			return QObject::eventFilter(watched, event);
		}
	}

private:
	QAbstractButton *const (&buttons_)[3];
};

constexpr const char *kSection = "StudioMixer";
constexpr const char *kLegacyCopilotKey = "CopilotOn";
constexpr const char *kModeKey = "AutoMode";

/* The three modes, in switch order: id (saved), label key, tooltip key. */
struct ModeInfo {
	const char *id;
	const char *key;
	const char *tipKey;
};
constexpr ModeInfo kModes[] = {
	{"off", "Auto.Mode.Off", "Auto.Mode.OffTip"},
	{"copilot", "Auto.Mode.Copilot", "Auto.Mode.CopilotTip"},
	{"autopilot", "Auto.Mode.Autopilot", "Auto.Mode.AutopilotTip"},
};

int modeIndex(const QString &id)
{
	for (int i = 0; i < 3; ++i)
		if (id == QLatin1String(kModes[i].id))
			return i;
	return -1;
}

/* A start from scratch (Full or Build) is running: not a Sounds or Remember run. */
bool isStartRun(const QProcess *p)
{
	if (!p || p->state() == QProcess::NotRunning)
		return false;
	const QString kind = p->property("kind").toString();
	return kind == QLatin1String("autopilot") || kind == QLatin1String("build");
}

/* A one-shot run that changes the desk (a start, Full, Build or a starting sound) is alive: the runner stays
   stopped beside it and comes back when it ends. */
bool isDeskRun(const QProcess *p)
{
	return p && p->state() != QProcess::NotRunning && isDeskRunKind(p->property("kind").toString());
}

/* Most of the tracks have something in their rack (a normal Sunday), so the Autopilot has a desk to take over. */
bool tracksHaveRacks()
{
	int total = 0, withRack = 0;
	for (auto &t : Console::instance()->tracks()) {
		++total;
		if (!t->rack.empty())
			++withRack;
	}
	return deskHasRacks(total, withRack);
}

QPointer<AutoMixBar> theBar;

/* The saved mode, read once and kept (saveMode changes it): the strips ask for it on every refresh. */
QString cachedMode;

config_t *config()
{
	return obs_frontend_get_user_config();
}

/* The styles, in menu order: id for the tool, locale key for the name. */
struct StyleInfo {
	const char *id;
	const char *key;
};
constexpr StyleInfo kStyles[] = {
	{"church-acoustic", "Auto.Style.ChurchAcoustic"}, {"church-rock", "Auto.Style.ChurchRock"},
	{"modern-worship", "Auto.Style.ModernWorship"},
	{"rock", "Auto.Style.Rock"},                      {"gospel-acoustic", "Auto.Style.GospelAcoustic"},
	{"pop", "Auto.Style.Pop"},                        {"indie", "Auto.Style.Indie"},
};

QString styleName(const QString &id)
{
	for (const auto &s : kStyles)
		if (id == QLatin1String(s.id))
			return text(s.key);
	return id;
}

/* The Auto Mix tools: the plug-in's data folder (automix/). */
QString toolsDir()
{
	char *p = obs_module_file("automix");
	const QString dir = p ? QString::fromUtf8(p) : QString();
	bfree(p);
	return QFileInfo(dir + QStringLiteral("/automix.py")).exists() ? dir : QString();
}

/* Python: the user's choice (StudioMixer AutomixPython), else the private Python the setup installs beside the
   tools (data/python, with numpy and scipy), else the py launcher, else python on the PATH (not the Store's stub
   that only opens the Store). */
QStringList python()
{
	const char *chosen = config_get_string(config(), kSection, "AutomixPython");
	if (chosen && *chosen)
		return {QString::fromUtf8(chosen)};
	char *bundled = obs_module_file("python/python.exe");
	const QString own = bundled ? QFileInfo(QString::fromUtf8(bundled)).absoluteFilePath() : QString();
	bfree(bundled);
	if (!own.isEmpty() && QFileInfo::exists(own))
		return {own};
	const QString py = QStandardPaths::findExecutable(QStringLiteral("py"));
	if (!py.isEmpty())
		return {py, QStringLiteral("-3")};
	for (const char *name : {"python3", "python"}) {
		const QString exe = QStandardPaths::findExecutable(QString::fromLatin1(name));
		if (!exe.isEmpty() && !exe.contains(QStringLiteral("WindowsApps"), Qt::CaseInsensitive))
			return {exe};
	}
	return {};
}

/* Where Autopilot Build leaves the places it built, for the Copilot. */
QString placesPath()
{
	char *p = obs_module_config_path("build-places.json");
	/* Absolute: in portable mode the path is relative to OBS's folder, and Python runs elsewhere. */
	const QString path = p ? QFileInfo(QString::fromUtf8(p)).absoluteFilePath() : QString();
	bfree(p);
	if (!path.isEmpty())
		QDir().mkpath(QFileInfo(path).absolutePath());
	return path;
}

QString targetsFile()
{
	const char *t = config_get_string(config(), kSection, "AutomixTargets");
	return t && *t && QFileInfo::exists(QString::fromUtf8(t)) ? QString::fromUtf8(t) : QString();
}

/* obs-websocket's port and password, from its own settings. */
bool websocket(int &port, QString &password, bool &enabled)
{
	obs_module_t *m = obs_get_module("obs-websocket");
	if (!m)
		return false;
	char *path = obs_module_get_config_path(m, "config.json");
	if (!path)
		return false;
	obs_data_t *d = obs_data_create_from_json_file(path);
	bfree(path);
	if (!d)
		return false;
	obs_data_set_default_int(d, "server_port", 4455);
	obs_data_set_default_bool(d, "server_enabled", false);
	port = static_cast<int>(obs_data_get_int(d, "server_port"));
	enabled = obs_data_get_bool(d, "server_enabled");
	password = obs_data_get_bool(d, "auth_required") ? QString::fromUtf8(obs_data_get_string(d, "server_password"))
							 : QString();
	obs_data_release(d);
	return true;
}

bool isWorking(const QString &state)
{
	return state == QLatin1String("working") || state == QLatin1String("listening");
}

bool isTerminal(const QString &state)
{
	return state == QLatin1String("done") || state == QLatin1String("failed") || state == QLatin1String("needs-you");
}

/* The tools may say "needs" for a line that needs you. */
QString normalState(const QString &state)
{
	return state == QLatin1String("needs") ? QStringLiteral("needs-you") : state;
}

QString clockText(const QDateTime &t)
{
	return t.toString(QStringLiteral("HH:mm:ss"));
}

/* A line of the tools to OBS's log: the same line at most once in 10 s (a runner that repeats itself would
   fill the log). */
void logAuto(const QString &line)
{
	static RepeatLimiter limiter(10000);
	const qint64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
						   std::chrono::steady_clock::now().time_since_epoch())
						   .count();
	if (limiter.allow(line, now))
		blog(LOG_INFO, "[studio-mixer] auto mix: %s", line.toUtf8().constData());
}

QString needsLabelText(int n)
{
	return n == 1 ? text("Auto.Pill.NeedsLabel1") : text("Auto.Pill.NeedsLabelN").arg(n);
}

} // namespace

QString resolveAutoMode(const QString &savedMode, bool hasLegacy, bool legacyOn)
{
	if (modeIndex(savedMode) >= 0)
		return savedMode;
	if (hasLegacy && !legacyOn)
		return QStringLiteral("off");
	return QStringLiteral("copilot");
}

/* ---------------------------------------------------------------- the pill */

/* The status pill: a dot (it pulses only while something works), a short
   text, and a progress ring when there is a fraction. Fixed in size, so a
   longer message never moves what is beside it (plan §5.1: a reserved slot). */
class StatusPill : public QPushButton {
public:
	enum class Tone { Neutral, Good, Warn, Bad, Off };
	static constexpr int kWide = 276;

	explicit StatusPill(QWidget *parent) : QPushButton(parent)
	{
		/* Up to 276 px wide, and it gives way in a narrow dock (the text elides). */
		setFixedHeight(kControlM + 4);
		setMinimumWidth(120);
		setMaximumWidth(kWide);
		setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
		setFocusPolicy(Qt::TabFocus);
		setAccessibleName(studiomixer::text("Auto.Pill.Name"));
		pulse_.setStartValue(0.0);
		pulse_.setEndValue(1.0);
		pulse_.setDuration(2 * motion::kPulse);
		pulse_.setLoopCount(-1);
		pulse_.setEasingCurve(QEasingCurve::Linear);
		connect(&pulse_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
			phase_ = v.toDouble();
			update();
		});
	}

	void setMessage(const QString &message, Tone tone, double fraction, bool working, const QString &hint)
	{
		const bool same = message == message_ && tone == tone_ && fraction == fraction_ && working == working_ &&
				  hint == hint_;
		message_ = message;
		tone_ = tone;
		fraction_ = fraction;
		working_ = working;
		hint_ = hint;
		setToolTip(hint.isEmpty() ? message : message + QStringLiteral("\n") + hint);
		/* The accessible name is the message the pill shows. */
		setAccessibleName(message);
		setAccessibleDescription(studiomixer::text("Auto.Pill.Tip"));
		syncPulse();
		if (!same)
			update();
	}

	QSize sizeHint() const override { return QSize(kWide, kControlM + 4); }
	QSize minimumSizeHint() const override { return QSize(120, kControlM + 4); }

protected:
	void showEvent(QShowEvent *e) override
	{
		QPushButton::showEvent(e);
		syncPulse();
	}
	void hideEvent(QHideEvent *e) override
	{
		QPushButton::hideEvent(e);
		syncPulse();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		const QRectF r = QRectF(rect()).adjusted(1, 1, -1, -1);
		const qreal radius = r.height() / 2;
		const QColor bg = isDown() ? kPanel : underMouse() ? kHover : kControl;
		QColor edge = Qt::transparent;
		if (tone_ == Tone::Warn)
			edge = kYellow;
		else if (tone_ == Tone::Bad)
			edge = kLive;
		p.setBrush(bg);
		p.setPen(edge == QColor(Qt::transparent) ? QPen(Qt::NoPen) : QPen(edge, 2));
		p.drawRoundedRect(r, radius, radius);

		QColor dot = kBlue;
		switch (tone_) {
		case Tone::Good:
			dot = kGood;
			break;
		case Tone::Warn:
			dot = kYellow;
			break;
		case Tone::Bad:
			dot = kLive;
			break;
		case Tone::Off:
			dot = kDisabled;
			break;
		case Tone::Neutral:
			break;
		}
		const QPointF c(15.0, height() / 2.0);
		if (pulsing()) {
			/* A gentle breath: the halo widens and fades once a second. */
			const double level = 0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * phase_);
			QColor halo = dot;
			halo.setAlphaF(0.55 * (1.0 - level));
			p.setPen(Qt::NoPen);
			p.setBrush(halo);
			p.drawEllipse(c, 4.0 + 4.0 * level, 4.0 + 4.0 * level);
		}
		p.setPen(Qt::NoPen);
		p.setBrush(dot);
		p.drawEllipse(c, 4.0, 4.0);

		const bool ring = fraction_ >= 0.0;
		const int right = ring ? width() - 32 : width() - 12;
		QFont f = font();
		f.setPixelSize(kTextMeta);
		p.setFont(f);
		p.setPen(tone_ == Tone::Off ? kMuted : kText);
		const QRect box(28, 0, std::max(0, right - 28), height());
		p.drawText(box, Qt::AlignVCenter | Qt::AlignLeft,
			   QFontMetrics(f).elidedText(message_, Qt::ElideRight, box.width()));
		if (ring) {
			const QRectF rr(width() - 28, (height() - 14) / 2.0, 14, 14);
			p.setBrush(Qt::NoBrush);
			p.setPen(QPen(kHover, 2.5, Qt::SolidLine, Qt::RoundCap));
			p.drawEllipse(rr);
			p.setPen(QPen(kBlue, 2.5, Qt::SolidLine, Qt::RoundCap));
			p.drawArc(rr, 90 * 16, static_cast<int>(-std::clamp(fraction_, 0.0, 1.0) * 360 * 16));
		}
		if (hasFocus())
			paintFocusRing(this, 1, radius);
	}

private:
	bool pulsing() const { return working_ && motion::enabled() && isVisible(); }
	void syncPulse()
	{
		const bool want = pulsing();
		if (want && pulse_.state() != QAbstractAnimation::Running)
			pulse_.start();
		else if (!want && pulse_.state() == QAbstractAnimation::Running)
			pulse_.stop();
	}

	QString message_, hint_;
	Tone tone_ = Tone::Off;
	double fraction_ = -1.0;
	bool working_ = false;
	double phase_ = 0.0;
	QVariantAnimation pulse_;
};

/* ---------------------------------------------------------------- the bar */

AutoMixBar::AutoMixBar(QWidget *parent) : QWidget(parent)
{
	theBar = this;
	/* Two rows are made, the second empty: a narrow dock wraps the status line and its buttons into it. */
	outer_ = new QVBoxLayout(this);
	outer_->setContentsMargins(0, 0, 0, 0);
	outer_->setSpacing(4);
	row1_ = new QHBoxLayout();
	row1_->setSpacing(6);
	row2_ = new QHBoxLayout();
	row2_->setSpacing(6);
	outer_->addLayout(row1_);
	outer_->addLayout(row2_);
	auto *l = row1_;
	label_ = new QLabel(text("Auto.Label"), this);
	label_->setProperty("console", "caption");
	l->addWidget(label_);

	auto button = [this, l](const QString &tip) {
		auto *b = new QPushButton(this);
		b->setProperty("console", "toolbar");
		b->setFocusPolicy(Qt::TabFocus);
		b->setToolTip(tip);
		l->addWidget(b);
		return b;
	};

	/* The mode: Off | Copilot | Autopilot, one exclusive switch (saved). The old CopilotOn is migrated once. */
	{
		const char *saved = config_get_string(config(), kSection, kModeKey);
		const bool hasLegacy = config_has_user_value(config(), kSection, kLegacyCopilotKey);
		mode_ = resolveAutoMode(saved ? QString::fromUtf8(saved) : QString(), hasLegacy,
					hasLegacy && config_get_bool(config(), kSection, kLegacyCopilotKey));
		if (!saved || modeIndex(QString::fromUtf8(saved)) < 0) {
			config_set_string(config(), kSection, kModeKey, mode_.toUtf8().constData());
			if (hasLegacy)
				config_remove_value(config(), kSection, kLegacyCopilotKey);
			config_save_safe(config(), "tmp", nullptr);
		}
	}
	modeBox_ = new QWidget(this);
	modeBox_->setAccessibleName(text("Auto.Mode.Name"));
	auto *modeLayout = new QHBoxLayout(modeBox_);
	modeLayout->setContentsMargins(0, 0, 0, 0);
	modeLayout->setSpacing(4);
	auto *modeGroup = new QButtonGroup(modeBox_);
	modeGroup->setExclusive(true);
	auto *modeKeys = new ModeSwitchKeys(modeButtons_, modeBox_);
	for (int i = 0; i < 3; ++i) {
		/* Radio buttons in an exclusive group: one Tab stop, the arrow keys move between them, and a
		   screen reader says "radio button, n of 3". Styled like the toolbar buttons (widgets.cpp). */
		auto *b = new QRadioButton(text(kModes[i].key), modeBox_);
		b->setProperty("console", "mode");
		b->setFocusPolicy(Qt::TabFocus);
		b->setToolTip(text(kModes[i].tipKey));
		/* The accessible name is the visible label; the longer sentence is the description. */
		b->setAccessibleName(text(kModes[i].key));
		b->setAccessibleDescription(text(kModes[i].tipKey));
		modeGroup->addButton(b);
		modeLayout->addWidget(b);
		modeButtons_[i] = b;
		b->installEventFilter(modeKeys);
		const QString id = QString::fromLatin1(kModes[i].id);
		connect(b, &QAbstractButton::clicked, this, [this, id]() { selectMode(id); });
	}
	syncSwitch();
	l->addWidget(modeBox_);

	/* Style */
	config_set_default_string(config(), kSection, "AutoStyle", "church-acoustic");
	style_ = button(text("Auto.StyleTip"));
	auto *styleMenu = new QMenu(style_);
	auto *group = new QActionGroup(styleMenu);
	for (const auto &s : kStyles) {
		QAction *a = styleMenu->addAction(text(s.key));
		a->setCheckable(true);
		a->setData(QString::fromLatin1(s.id));
		group->addAction(a);
		a->setChecked(style() == QLatin1String(s.id));
	}
	connect(group, &QActionGroup::triggered, this, [this](QAction *a) {
		config_set_string(config(), kSection, "AutoStyle", a->data().toString().toUtf8().constData());
		config_save_safe(config(), "tmp", nullptr);
		refresh();
		/* The runner follows the new style without a restart (it keeps its state). */
		tellRunner(QStringLiteral("style ") + a->data().toString());
	});
	styleMenu->addSeparator();
	QAction *learned = styleMenu->addAction(text("Auto.Learned"));
	connect(learned, &QAction::triggered, this, [this]() {
		const QString file = QFileDialog::getOpenFileName(this, text("Auto.Learned"), QString(),
								  QStringLiteral("JSON (*.json)"));
		config_set_string(config(), kSection, "AutomixTargets", file.toUtf8().constData());
		config_save_safe(config(), "tmp", nullptr);
		refresh();
		/* The learned levels changed: the runner reads them again, without a restart. */
		tellRunner(file.isEmpty() ? QStringLiteral("targets -") : QStringLiteral("targets ") + file);
	});
	style_->setMenu(styleMenu);
	reserveStyleWidth();

	/* The pill, and its actions in a reserved slot beside it. */
	pill_ = new StatusPill(this);
	connect(pill_, &QPushButton::clicked, this, [this]() { openPopover(); });
	l->addWidget(pill_);
	auto small = [this, l](const QString &label, const QString &tip) {
		auto *b = new QPushButton(label, this);
		b->setProperty("console", "toolbar");
		b->setFocusPolicy(Qt::TabFocus);
		b->setToolTip(tip);
		b->setAccessibleName(tip.isEmpty() ? label : tip);
		l->addWidget(b);
		return b;
	};
	action_ = small(text("Auto.StopRun"), QString());
	/* The slot holds "Stop" or "Try again": room for the longer, so the bar never changes width between them. */
	{
		action_->ensurePolished();
		action_->setText(text("Auto.TryAgain"));
		const int wide = action_->sizeHint().width();
		action_->setText(text("Auto.StopRun"));
		action_->setMinimumWidth(std::max(wide, action_->sizeHint().width()));
	}
	QSizePolicy keep = action_->sizePolicy();
	keep.setRetainSizeWhenHidden(true);
	action_->setSizePolicy(keep);
	connect(action_, &QPushButton::clicked, this, [this]() {
		if (websocketOff_ && !(run_.valid && isWorking(run_.state)))
			openWebsocketSettings();
		else if (actionIsRetry_)
			retryRunner();
		else
			stopRun();
	});
	close_ = small(QString(), text("Auto.Close"));
	close_->setIcon(icon("close", kText, 12));
	close_->setIconSize(QSize(12, 12));
	close_->setFixedWidth(34);
	close_->setSizePolicy(keep);
	connect(close_, &QPushButton::clicked, this, [this]() {
		run_ = Msg{};
		closeTimer_.stop();
		refreshPill();
	});
	action_->hide();
	close_->hide();

	/* ⋯: the rare actions, out of the way. */
	more_ = new QPushButton(QStringLiteral("⋯"), this);
	more_->setProperty("console", "toolbar");
	more_->setFocusPolicy(Qt::TabFocus);
	more_->setToolTip(text("Auto.More.Tip"));
	more_->setAccessibleName(text("Auto.More.Name"));
	more_->setAccessibleDescription(text("Auto.More.Tip"));
	l->addWidget(more_);
	auto *moreMenu = new QMenu(more_);
	moreMenu->setToolTipsVisible(true);
	auto *startMenu = moreMenu->addMenu(text("Auto.StartAgain"));
	startMenu->setToolTipsVisible(true);
	QAction *full = startMenu->addAction(text("Auto.Full"));
	QAction *build = startMenu->addAction(text("Auto.Build"));
	startAgainAction_ = startMenu->menuAction();
	fixToneAction_ = moreMenu->addAction(text("Auto.FixTone"));
	rememberAction_ = moreMenu->addAction(QString());
	connect(full, &QAction::triggered, this, [this]() { runAutopilot("full"); });
	connect(build, &QAction::triggered, this, [this]() { runAutopilot("build"); });
	connect(fixToneAction_, &QAction::triggered, this, [this]() { fixToneNow(); });
	connect(rememberAction_, &QAction::triggered, this, [this]() { rememberFix(); });
	connect(moreMenu, &QMenu::aboutToShow, this, [this, full, build]() {
		const bool busy = running() || Automation::instance()->busy();
		const bool live = Console::instance()->live();
		/* Not while live (it would change the stream's sound under the congregation), and not during a run.
		   A disabled item cannot take focus, so its own text says why. */
		startAgainAction_->setEnabled(!busy && !live);
		startAgainAction_->setText(text("Auto.StartAgain") +
					   (live   ? QStringLiteral(" ") + text("Auto.StartAgain.NotLive")
					    : busy ? QStringLiteral(" ") + text("Auto.StartAgain.NotBusy")
						   : QString()));
		startAgainAction_->setToolTip(live ? text("Auto.StartAgainLive") : busy ? text("Auto.Busy") : text("Auto.StartAgainTip"));
		for (QAction *a : {full, build})
			a->setEnabled(!busy && !live);
		const bool autopilot = mode_ == QLatin1String("autopilot");
		const bool deskUp = Console::instance()->running();
		fixToneAction_->setEnabled(!busy && autopilot && deskUp);
		fixToneAction_->setText(text("Auto.FixTone") +
					(!autopilot ? QStringLiteral(" ") + text("Auto.FixTone.OnlyAutopilot")
					 : busy     ? QStringLiteral(" ") + text("Auto.FixTone.NotBusy")
					 : !deskUp  ? QStringLiteral(" ") + text("Auto.FixTone.DeskOff")
						    : QString()));
		fixToneAction_->setToolTip(autopilot ? text("Auto.FixToneTip") : text("Auto.FixToneOnlyAutopilot"));
		rememberAction_->setVisible(!rememberFor_.isEmpty());
		rememberAction_->setText(text("Auto.Remember").arg(rememberFor_));
		rememberAction_->setToolTip(text("Auto.RememberTip"));
		rememberAction_->setEnabled(!busy);
	});
	more_->setMenu(moreMenu);

	closeTimer_.setSingleShot(true);
	closeTimer_.setInterval(8000);
	connect(&closeTimer_, &QTimer::timeout, this, [this]() {
		/* "Done" closes by itself after 8 s, unless it holds an Undo. */
		if (run_.valid && run_.state == QLatin1String("done") && !run_.undo) {
			run_ = Msg{};
			refreshPill();
		}
	});
	pendingTimer_.setInterval(1000);
	connect(&pendingTimer_, &QTimer::timeout, this, [this]() { checkPending(); });
	copilotRetry_.setSingleShot(true);
	connect(&copilotRetry_, &QTimer::timeout, this, [this]() {
		if (wantRunner() && Console::instance()->running())
			startCopilot();
	});

	Automation *automation = Automation::instance();
	connect(automation, &Automation::progress, this, &AutoMixBar::onProgress);
	connect(automation, &Automation::runChanged, this, &AutoMixBar::onRunChanged);
	connect(automation, &Automation::undoChanged, this, &AutoMixBar::onRunChanged);
	/* The websocket's "adjust by ear" request. */
	connect(automation, &Automation::adjustByEarRequested, this, &AutoMixBar::onAdjustByEar);

	/* The runner (Copilot or Autopilot) starts with the desk, and follows it
	   (a collection switch stops the desk, and with it the Copilot). */
	connect(Console::instance(), &Console::runningChanged, this, [this](bool running) {
		if (!running) {
			stopCopilot();
			chip_ = Msg{};
			refreshPill();
			return;
		}
		copilotTries_ = 0;
		/* Give obs-websocket a moment to be up. */
		copilotRetry_.start(3000);
		refreshPill();
	});
	/* Labels change with the desk's structure (a role, a rename, a new track): the status line counts again. */
	connect(Console::instance(), &Console::changed, this, [this]() { refreshPill(); });
	/* After OBS restarts with Autopilot on, it takes the desk over as it is: never a rebuild. */
	if (wantRunner() && Console::instance()->running())
		copilotRetry_.start(3000);
	refresh();
}

AutoMixBar::~AutoMixBar()
{
	/* Never leave a tool moving faders after the desk is gone, and never wait
	   for it: the processes are killed and let go (plan §9). A QProcess that is
	   still running must not be destroyed with its parent, so each is detached
	   from it first and left to the operating system. */
	copilotRetry_.stop();
	pendingTimer_.stop();
	closeTimer_.stop();
	const bool copilotWasRunning = copilotRun_ && copilotRun_->state() != QProcess::NotRunning;
	for (QProcess *p : findChildren<QProcess *>(QString(), Qt::FindDirectChildrenOnly)) {
		if (p->state() == QProcess::NotRunning)
			continue;
		p->disconnect();
		p->setParent(nullptr);
		p->kill();
	}
	if (copilotWasRunning)
		Console::instance()->setCopilotOn(false);
	if (theBar == this)
		theBar = nullptr;
}

AutoMixBar *AutoMixBar::instance()
{
	return theBar;
}

QString AutoMixBar::currentMode()
{
	/* Read from the settings once; saveMode keeps it current (the strips ask on every refresh). */
	if (cachedMode.isEmpty()) {
		const char *saved = config_get_string(config(), kSection, kModeKey);
		const bool hasLegacy = config_has_user_value(config(), kSection, kLegacyCopilotKey);
		cachedMode = resolveAutoMode(saved ? QString::fromUtf8(saved) : QString(), hasLegacy,
					     hasLegacy && config_get_bool(config(), kSection, kLegacyCopilotKey));
	}
	return cachedMode;
}

bool AutoMixBar::runningAutopilot()
{
	/* The engine's own profile (0 engineer = Autopilot, 1 assist = Copilot), as GetCopilot reports it. */
	return Console::instance()->copilotProfile() == 0;
}

/* The Small desk: the bar loses its "Auto:" label and the style its prefix. */
void AutoMixBar::setCompact(bool compact)
{
	if (compact == compact_)
		return;
	compact_ = compact;
	label_->setVisible(!compact);
	reserveStyleWidth();
	refresh();
	updateWrap();
}

/* Reserve the widest style name, so choosing one never moves the buttons beside it. */
void AutoMixBar::reserveStyleWidth()
{
	int widest = 0;
	style_->ensurePolished();
	const QString current = style_->text();
	for (const auto &st : kStyles) {
		style_->setText(compact_ ? text(st.key) : text("Auto.Style").arg(text(st.key)));
		widest = std::max(widest, style_->sizeHint().width());
	}
	style_->setText(current);
	style_->setMinimumWidth(widest);
}

/* The width the bar wants on one row (the window's section layout asks for it) and the least it can
   shrink to: its two rows side by side, the status line and its buttons wrapped under the switch. */
int AutoMixBar::fullWidth() const
{
	int w = 0, n = 0;
	for (const QWidget *c : {static_cast<const QWidget *>(label_), static_cast<const QWidget *>(modeBox_),
				 static_cast<const QWidget *>(style_), static_cast<const QWidget *>(pill_),
				 static_cast<const QWidget *>(action_), static_cast<const QWidget *>(close_),
				 static_cast<const QWidget *>(more_)}) {
		if (c->isHidden() && c != action_ && c != close_)
			continue; /* the two Stop slots keep their room when hidden */
		w += c->sizeHint().width();
		++n;
	}
	return w + 6 * std::max(0, n - 1);
}

QSize AutoMixBar::sizeHint() const
{
	/* Always the one-row width, so the window's layout never flips with the bar's own wrapping. */
	return QSize(fullWidth(), outer_->sizeHint().height());
}

QSize AutoMixBar::minimumSizeHint() const
{
	int row1 = 0, n1 = 0, row2 = 0, n2 = 0;
	for (const QWidget *c : {static_cast<const QWidget *>(label_), static_cast<const QWidget *>(modeBox_),
				 static_cast<const QWidget *>(style_)}) {
		if (c->isHidden())
			continue;
		row1 += c->sizeHint().width();
		++n1;
	}
	for (const QWidget *c : {static_cast<const QWidget *>(pill_), static_cast<const QWidget *>(action_),
				 static_cast<const QWidget *>(close_), static_cast<const QWidget *>(more_)}) {
		row2 += c == pill_ ? c->minimumSizeHint().width() : c->sizeHint().width();
		++n2;
	}
	row1 += 6 * std::max(0, n1 - 1);
	row2 += 6 * std::max(0, n2 - 1);
	return QSize(std::max(row1, row2), outer_->minimumSize().height());
}

void AutoMixBar::resizeEvent(QResizeEvent *e)
{
	QWidget::resizeEvent(e);
	updateWrap();
}

/* Too narrow for one row: the status line and its buttons go to a second row; wide enough again, back. */
void AutoMixBar::updateWrap()
{
	const bool wrap = width() < fullWidth();
	if (wrap == wrapped_)
		return;
	wrapped_ = wrap;
	QHBoxLayout *to = wrap ? row2_ : row1_;
	for (QWidget *w : {static_cast<QWidget *>(pill_), static_cast<QWidget *>(action_), static_cast<QWidget *>(close_),
			   static_cast<QWidget *>(more_)}) {
		row1_->removeWidget(w);
		row2_->removeWidget(w);
		to->addWidget(w);
	}
	updateGeometry();
}

bool AutoMixBar::running() const
{
	return autopilotRun_ && autopilotRun_->state() != QProcess::NotRunning;
}

QString AutoMixBar::style() const
{
	const char *s = config_get_string(config(), kSection, "AutoStyle");
	return s && *s ? QString::fromUtf8(s) : QStringLiteral("church-acoustic");
}

void AutoMixBar::refresh()
{
	style_->setText(compact_ ? styleName(style()) : text("Auto.Style").arg(styleName(style())));
	const char *t = config_get_string(config(), kSection, "AutomixTargets");
	style_->setToolTip(text("Auto.StyleTip") +
			   (t && *t ? QStringLiteral("\n") + text("Auto.LearnedFrom").arg(QFileInfo(QString::fromUtf8(t)).fileName())
				    : QString()));
	refreshPill();
}

/* ---------------------------------------------------------------- messages */

void AutoMixBar::announce(const QString &message)
{
	if (message.isEmpty() || message == lastAlert_)
		return;
	lastAlert_ = message;
	/* A screen reader reads the pill's name: set to the message, then an announcement. Never QAccessible::Alert: on
	   Windows Qt plays the system sound (SystemAsterisk, the "Windows beep") for every Alert, so the desk beeped at
	   each new Auto Mix status (owner, 2026-11-27). An announcement is read out the same way, silently. */
	pill_->setAccessibleName(message);
	QAccessibleAnnouncementEvent event(pill_, message);
	event.setPoliteness(QAccessible::AnnouncementPoliteness::Polite);
	QAccessible::updateAccessibility(&event);
}

void AutoMixBar::say(const QString &kind, const QString &message, const QString &state, bool undo)
{
	Automation::instance()->reportProgress(kind, message, -1.0, state, undo);
}

int AutoMixBar::undoIndexOf(uint64_t id)
{
	if (!id)
		return -1;
	const auto &stack = Automation::instance()->undoStack();
	for (int i = 0; i < stack.size(); ++i)
		if (stack[i].id == id)
			return i;
	return -1;
}

void AutoMixBar::syncUndoOffer()
{
	if (!run_.valid || !run_.undo)
		return;
	const auto &stack = Automation::instance()->undoStack();
	if (run_.undoId && undoIndexOf(run_.undoId) < 0) {
		/* Its run was undone (here, in the list, or by a client) or has dropped off the stack: the offer goes. */
		run_.undo = false;
		run_.undoId = 0;
	} else if (!run_.undoId && !stack.isEmpty()) {
		/* The offer belongs to the run that just ended: the newest entry of the stack. */
		run_.undoId = stack.first().id;
	}
}

void AutoMixBar::onProgress(QString kind, QString message, double fraction, QString state, bool undo)
{
	++progressCount_;
	Msg m;
	m.valid = true;
	m.kind = kind;
	m.text = message;
	m.state = state;
	m.fraction = fraction;
	m.undo = undo;
	m.remember = lastRemember_;
	if (!lastRemember_.isEmpty())
		rememberFor_ = lastRemember_;
	const bool isChip = kind == QLatin1String("copilot");
	/* A move that waits is told in the pill only while no run has it; it is not a run. */
	const bool takesPill = !isChip && (m.stoppable() || !run_.valid || !run_.stoppable());
	const Msg before = isChip ? chip_ : (takesPill ? run_ : Msg{});
	const bool changed = !before.valid || before.text != m.text || before.state != m.state;
	const bool news = changed && (!isWorking(m.state) || !before.valid || before.state != m.state);
	if (news) {
		history_.prepend({QDateTime::currentDateTime(), m.text, m.state});
		while (history_.size() > 30)
			history_.removeLast();
	}
	if (isChip) {
		chip_ = m;
		if (isWorking(m.state) || m.state == QLatin1String("done"))
			copilotFailed_ = false;
		/* The runner's own line wins over the "set up at rehearsal" advice. */
	} else if (takesPill) {
		run_ = m;
		closeTimer_.stop();
		if (m.undo) {
			const auto &stack = Automation::instance()->undoStack();
			run_.undoId = stack.isEmpty() ? 0 : stack.first().id;
		}
		/* Neutral progress closes 8 s after "Done"; yellow and red stay until closed; an Undo offer stays. */
		if (m.state == QLatin1String("done") && !m.undo)
			closeTimer_.start();
	}
	/* Screen readers hear a change of state and every end, not each step of a run. */
	if (news && (isChip || takesPill))
		announce(m.text);
	refreshPill();
	updatePopover();
}

void AutoMixBar::onRunChanged()
{
	syncUndoOffer();
	refreshPill();
	updatePopover();
}

QString AutoMixBar::idleText() const
{
	if (!wantRunner())
		return text("Auto.Pill.Off");
	if (!Console::instance()->running())
		return text("Auto.Pill.Waiting").arg(text(kModes[std::max(0, modeIndex(mode_))].key));
	if (mode_ == QLatin1String("autopilot"))
		return text("Auto.Pill.HoldingAutopilot");
	return text("Auto.Pill.Watching");
}

QString AutoMixBar::summary() const
{
	if (!run_.valid)
		return QString();
	if (isWorking(run_.state))
		return text("Auto.Summary.Working").arg(run_.text);
	if (run_.state == QLatin1String("needs-you") || run_.state == QLatin1String("failed"))
		return run_.text;
	return QString();
}

void AutoMixBar::refreshPill()
{
	using Tone = StatusPill::Tone;
	Msg m;
	Tone tone = Tone::Neutral;
	/* Racks appeared (a rehearsal set the desk up): the advice is spent. */
	if (needsSetup_ && (mode_ != QLatin1String("autopilot") || tracksHaveRacks()))
		setNeedsSetup(false);
	if (run_.valid) {
		m = run_;
	} else if (wantRunner() || (pendingAutopilot_ && chip_.valid)) {
		if (chip_.valid) {
			m = chip_;
		} else {
			m.valid = true;
			m.text = idleText();
			m.state = QStringLiteral("done");
		}
	} else {
		m.valid = true;
		m.text = text("Auto.Pill.Off");
		m.state = QStringLiteral("off");
		tone = Tone::Off;
	}
	if (m.state == QLatin1String("done"))
		tone = Tone::Good;
	else if (m.state == QLatin1String("needs-you"))
		tone = Tone::Warn;
	else if (m.state == QLatin1String("failed"))
		tone = Tone::Bad;
	/* Tracks with no label: the line says so when nothing else needs you, and the activity list notes it once. */
	const int unlabelled = labelAdviceOn() ? unlabelledTracks() : 0;
	if (unlabelled != unlabelled_) {
		unlabelled_ = unlabelled;
		if (unlabelled > 0) {
			history_.prepend({QDateTime::currentDateTime(), needsLabelText(unlabelled), QStringLiteral("needs-you")});
			while (history_.size() > 30)
				history_.removeLast();
			updatePopover();
		}
	}
	const bool labelAdvice = unlabelled > 0 && !run_.valid && !isWorking(m.state) &&
							 m.state != QLatin1String("failed") && m.state != QLatin1String("needs-you");
	if (labelAdvice) {
		m.text = needsLabelText(unlabelled);
		m.state = QStringLiteral("needs-you");
		tone = Tone::Warn;
	}
	/* The advice to set the desk up stays on the line, whatever the runner says, until racks appear. */
	const bool setupAdvice = needsSetup_ && !run_.valid && mode_ == QLatin1String("autopilot");
	if (setupAdvice) {
		m.text += text("Auto.Pill.SetupSuffix");
		if (tone == Tone::Good)
			tone = Tone::Warn;
	}
	const bool working = isWorking(m.state);
	const bool rememberOffer = run_.valid && !run_.remember.isEmpty();
	/* Undo lives in the activity list only: the line points there. */
	QString hint = rememberOffer ? text("Auto.RememberHint").arg(run_.remember) : QString();
	if (labelAdvice)
		hint += (hint.isEmpty() ? QString() : QStringLiteral("\n")) + text("Auto.Pill.NeedsLabelHint");
	if (run_.valid && run_.undo && !isWorking(run_.state))
		hint += (hint.isEmpty() ? QString() : QStringLiteral("\n")) + text("Auto.UndoHint");
	else if (setupAdvice)
		hint += (hint.isEmpty() ? QString() : QStringLiteral("\n")) + text("Auto.Pill.NeedsSetup");
	pill_->setMessage(m.text, tone, working ? m.fraction : -1.0, working, hint);

	const bool runShown = run_.valid;
	const bool stopOffer = runShown && isWorking(run_.state) && run_.stoppable();
	/* The bar's one button is Stop (a run's Stop puts back what it changed); Undo is in the activity list. */
	/* The runner failed: the same slot offers "Try again". */
	const bool socketOffer = websocketOff_ && !stopOffer;
	const bool retryOffer = copilotFailed_ && !stopOffer && !socketOffer && wantRunner();
	actionIsRetry_ = retryOffer;
	action_->setVisible(stopOffer || retryOffer || socketOffer);
	const char *key = socketOffer ? "Auto.SocketOn" : retryOffer ? "Auto.TryAgain" : "Auto.StopRun";
	const char *tip = socketOffer ? "Auto.SocketOnTip" : retryOffer ? "Auto.TryAgainTip" : "Auto.StopRunTip";
	const QString actionText = text(key);
	action_->setText(actionText);
	action_->setAccessibleName(actionText);
	action_->setAccessibleDescription(text(tip));
	action_->setToolTip(text(tip));
	action_->setEnabled(stopOffer || retryOffer || socketOffer);
	close_->setVisible(runShown && !stopOffer);

	const QString s = summary();
	if (s != lastSummary_) {
		lastSummary_ = s;
		emit summaryChanged(s);
	}
	/* The window lays its sections out again when the bar wants another width. */
	const int w = sizeHint().width();
	if (w != lastWidth_) {
		lastWidth_ = w;
		emit contentChanged();
		if (isVisible())
			updateWrap();
	}
}

bool AutoMixBar::labelAdviceOn() const
{
	return wantRunner() && Console::instance()->running();
}

int AutoMixBar::unlabelledTracks() const
{
	/* A track with no input is not in use: it needs no label. */
	QStringList roles;
	for (auto &t : Console::instance()->tracks())
		if (t->input.type != Input::None)
			roles << t->role;
	return countUnlabelled(roles);
}

void AutoMixBar::setNeedsSetup(bool needs)
{
	if (needs == needsSetup_)
		return;
	needsSetup_ = needs;
	if (needs) {
		/* A standing "needs you" item in the activity list too, not only the status line. */
		history_.prepend({QDateTime::currentDateTime(), text("Auto.Pill.NeedsSetup"), QStringLiteral("needs-you")});
		while (history_.size() > 30)
			history_.removeLast();
		updatePopover();
	}
}

/* ---------------------------------------------------------------- the popover */

void AutoMixBar::openPopover()
{
	if (popover_) {
		popover_->close();
		return;
	}
	auto *frame = new QFrame(this, Qt::Popup);
	frame->setAttribute(Qt::WA_DeleteOnClose, true);
	frame->setProperty("console", "popover");
	frame->setAccessibleName(text("Auto.Details.Name"));
	popover_ = frame;
	buildPopover();
	updatePopover();
	frame->adjustSize();
	QPoint at = pill_->mapToGlobal(QPoint(0, pill_->height() + 4));
	const QScreen *scr = QGuiApplication::screenAt(at);
	const QRect screen = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);
	at.setX(std::clamp(at.x(), screen.left(), std::max(screen.left(), screen.right() - frame->width())));
	if (at.y() + frame->height() > screen.bottom())
		at.setY(pill_->mapToGlobal(QPoint(0, 0)).y() - frame->height() - 4);
	frame->move(at);
	frame->show();
}

/* The popover's widgets are made once; updatePopover() changes them in place, so a button that has the
   focus keeps it while a run reports progress. */
void AutoMixBar::buildPopover()
{
	QFrame *frame = popover_;
	pop_ = Popover{};
	auto *layout = new QVBoxLayout(frame);
	layout->setContentsMargins(12, 10, 12, 12);
	layout->setSpacing(8);
	frame->setFixedWidth(400);

	pop_.title = new QLabel(frame);
	pop_.title->setProperty("console", "title");
	pop_.title->setWordWrap(true);
	pop_.title->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(pop_.title);
	pop_.who = new QLabel(frame);
	pop_.who->setProperty("console", "caption");
	layout->addWidget(pop_.who);
	pop_.bar = new QProgressBar(frame);
	pop_.bar->setRange(0, 1000);
	pop_.bar->setTextVisible(false);
	pop_.bar->setFixedHeight(4);
	layout->addWidget(pop_.bar);

	auto *actions = new QHBoxLayout();
	actions->setSpacing(6);
	auto action = [frame, actions](const QString &label) {
		auto *b = new QPushButton(label, frame);
		b->setProperty("console", "toolbar");
		actions->addWidget(b);
		return b;
	};
	pop_.stop = action(text("Auto.StopRun"));
	connect(pop_.stop, &QPushButton::clicked, this, [this]() { stopRun(); });
	pop_.remember = action(QString());
	pop_.remember->setToolTip(text("Auto.RememberTip"));
	connect(pop_.remember, &QPushButton::clicked, this, [this]() { rememberFix(); });
	actions->addStretch(1);
	layout->addLayout(actions);

	/* One activity list: what Auto Mix said and what it changed, newest first. */
	auto *head = new QLabel(text("Auto.Activity"), frame);
	head->setProperty("console", "caption");
	head->setToolTip(text("Auto.Activity.Tip"));
	head->setAccessibleDescription(text("Auto.Activity.Tip"));
	layout->addWidget(head);
	auto *scroll = new QScrollArea(frame);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	scroll->setMaximumHeight(240);
	scroll->setMinimumHeight(120);
	pop_.list = new QWidget(scroll);
	auto *il = new QVBoxLayout(pop_.list);
	il->setContentsMargins(0, 0, 0, 0);
	il->setSpacing(4);
	scroll->setWidget(pop_.list);
	layout->addWidget(scroll, 1);
}

void AutoMixBar::updatePopover()
{
	QFrame *frame = popover_;
	if (!frame || !pop_.title)
		return;
	const Msg m = run_.valid ? run_ : chip_;
	pop_.title->setText(m.valid ? m.text : idleText());
	const bool busy = running() || Automation::instance()->busy();
	pop_.who->setText(text("Auto.StartedBy").arg(Automation::instance()->runClient()));
	pop_.who->setVisible(Automation::instance()->busy());
	const bool showBar = m.valid && m.fraction >= 0 && isWorking(m.state);
	pop_.bar->setVisible(showBar);
	if (showBar)
		pop_.bar->setValue(static_cast<int>(std::clamp(m.fraction, 0.0, 1.0) * 1000));

	const bool stopOffer = run_.valid && isWorking(run_.state) && run_.stoppable();
	pop_.stop->setVisible(stopOffer);
	const bool rememberOffer = run_.valid && !run_.remember.isEmpty();
	pop_.remember->setVisible(rememberOffer);
	pop_.remember->setText(text("Auto.Remember").arg(run_.remember));
	pop_.remember->setEnabled(!running());

	/* The activity: the changes (each with its Undo) and the messages, newest first. */
	struct Row {
		QDateTime when;
		QString text, state;
		uint64_t undoId = 0;
		QString label;
	};
	QList<Row> rows;
	for (const UndoEntry &e : Automation::instance()->undoStack()) {
		const QString who = e.client.isEmpty() || e.client == QLatin1String("desk")
					    ? e.label
					    : QStringLiteral("%1 (%2)").arg(e.label, e.client);
		rows.append({e.when, text("Auto.Activity.Changed").arg(who), QStringLiteral("change"), e.id, e.label});
	}
	for (const HistoryRow &h : history_)
		rows.append({h.when, h.text, h.state, 0, QString()});
	std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.when > b.when; });

	QString signature = busy ? QStringLiteral("busy\n") : QStringLiteral("idle\n");
	for (const Row &r : rows)
		signature += QStringLiteral("%1|%2|%3|%4\n").arg(r.when.toMSecsSinceEpoch()).arg(r.text, r.state).arg(r.undoId);
	if (signature == pop_.listSignature)
		return;
	pop_.listSignature = signature;

	/* Rebuilt only when something changed; a focused Undo gets its focus back. */
	uint64_t focusId = 0;
	if (QWidget *f = QApplication::focusWidget())
		if (pop_.list->isAncestorOf(f))
			focusId = f->property("undoId").toULongLong();
	QScrollArea *scroll =
		qobject_cast<QScrollArea *>(pop_.list->parentWidget() ? pop_.list->parentWidget()->parentWidget() : nullptr);
	const int scrolled = scroll ? scroll->verticalScrollBar()->value() : 0;
	auto *il = static_cast<QVBoxLayout *>(pop_.list->layout());
	while (QLayoutItem *item = il->takeAt(0)) {
		if (QLayout *sub = item->layout()) {
			while (QLayoutItem *inner = sub->takeAt(0)) {
				if (QWidget *w = inner->widget()) {
					w->hide();
					w->deleteLater();
				}
				delete inner;
			}
		}
		if (QWidget *w = item->widget()) {
			w->hide();
			w->deleteLater();
		}
		delete item;
	}
	if (rows.isEmpty()) {
		auto *none = new QLabel(text("Auto.NoActivity"), pop_.list);
		none->setProperty("console", "caption");
		il->addWidget(none);
	}
	QPushButton *refocus = nullptr;
	for (const Row &r : rows) {
		auto *row = new QHBoxLayout();
		row->setSpacing(6);
		auto *when = new QLabel(clockText(r.when), pop_.list);
		when->setProperty("console", "caption");
		/* A mark before the words, so the tone is never colour alone. */
		QString mark = QStringLiteral("· ");
		if (r.state == QLatin1String("failed"))
			mark = text("Auto.Mark.Failed");
		else if (r.state == QLatin1String("needs-you"))
			mark = text("Auto.Mark.NeedsYou");
		else if (r.state == QLatin1String("done"))
			mark = text("Auto.Mark.Done");
		else if (r.state == QLatin1String("change"))
			mark = text("Auto.Mark.Change");
		auto *what = new QLabel(mark + r.text, pop_.list);
		what->setWordWrap(true);
		what->setTextInteractionFlags(Qt::TextSelectableByMouse);
		if (r.state == QLatin1String("failed"))
			what->setStyleSheet(QStringLiteral("color: %1;").arg(kLive.name()));
		else if (r.state == QLatin1String("needs-you"))
			what->setStyleSheet(QStringLiteral("color: %1;").arg(kYellow.name()));
		row->addWidget(when);
		row->addWidget(what, 1);
		if (r.undoId) {
			auto *undo = new QPushButton(text("Auto.Undo"), pop_.list);
			undo->setProperty("console", "toolbar");
			undo->setProperty("undoId", static_cast<qulonglong>(r.undoId));
			undo->setAccessibleName(text("Auto.Undo"));
			undo->setAccessibleDescription(text("Auto.UndoOf").arg(r.label));
			undo->setToolTip(text("Auto.UndoOf").arg(r.label));
			undo->setEnabled(!busy);
			const uint64_t id = r.undoId;
			connect(undo, &QPushButton::clicked, this, [this, id]() { undoRun(undoIndexOf(id)); });
			row->addWidget(undo);
			if (focusId && id == focusId && undo->isEnabled())
				refocus = undo;
		}
		il->addLayout(row);
	}
	il->addStretch(1);
	if (refocus)
		refocus->setFocus();
	if (scroll)
		scroll->verticalScrollBar()->setValue(scrolled);
	frame->adjustSize();
}

/* ---------------------------------------------------------------- processes */

QProcess *AutoMixBar::start(const QStringList &args, const QString &what, const QString &kind, bool takesStyle)
{
	const QString dir = toolsDir();
	if (dir.isEmpty()) {
		say(kind, text("Auto.NoTools"), "needs-you");
		return nullptr;
	}
	QStringList cmd = python();
	if (cmd.isEmpty()) {
		say(kind, text("Auto.NoPython"), "needs-you");
		return nullptr;
	}
	int port = 4455;
	QString password;
	bool enabled = false;
	if (!websocket(port, password, enabled) || !enabled) {
		websocketOff_ = true;
		say(kind, text("Auto.NoWebsocket"), "needs-you");
		return nullptr;
	}
	if (websocketOff_) {
		websocketOff_ = false;
		refreshPill();
	}
	const bool background = kind == QLatin1String("copilot");
	auto *p = new QProcess(this);
	p->setProperty("kind", kind);
	p->setWorkingDirectory(dir);
	p->setProcessChannelMode(QProcess::MergedChannels);
	QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
	env.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
	/* The plug-in folder is admin-only (ProgramData): no byte-code caches written beside the tools. */
	env.insert(QStringLiteral("PYTHONDONTWRITEBYTECODE"), QStringLiteral("1"));
	env.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
	if (!password.isEmpty())
		env.insert(QStringLiteral("OBS_WEBSOCKET_PASSWORD"), password); /* never on the command line */
	p->setProcessEnvironment(env);

	/* Lines are read whole: a read can end in the middle of one, so the bytes
	   are held until their newline arrives (plan §5.1). */
	auto buffer = std::make_shared<QByteArray>();
	auto sawProgress = std::make_shared<bool>(false);
	auto sawTerminal = std::make_shared<bool>(false);
	QPointer<AutoMixBar> self(this);
	auto lineOut = [self, p, background, sawProgress, sawTerminal, kind](const QString &raw) {
		if (!self)
			return;
		/* A line from a runner that is no longer the current one (it was stopped for a new one) is ignored. */
		if ((background ? self->copilotRun_.data() : self->autopilotRun_.data()) != p)
			return;
		QString line = raw;
		if (line.endsWith(QLatin1Char('\r')))
			line.chop(1);
		const QString trimmed = line.trimmed();
		if (trimmed.isEmpty())
			return;
		if (trimmed.startsWith(QLatin1String("@progress"))) {
			const QString ended = self->handleLine(trimmed, sawProgress.get(), sawTerminal.get());
			/* The last end the tool reported decides whether the run counts as done (D13). */
			if (!ended.isEmpty() && !background)
				p->setProperty("sawDone", runEndedWell(ended));
			return;
		}
		/* A line redrawn with \r is progress for the screen only; a finished line goes to the log. */
		if (!line.contains(QLatin1Char('\r')))
			logAuto(trimmed);
		if (!*sawProgress && !background) {
			const QStringList parts = line.split(QLatin1Char('\r'), Qt::SkipEmptyParts);
			if (!parts.isEmpty())
				self->say(kind, parts.last().trimmed(), "working");
		}
	};
	connect(p, &QProcess::readyRead, this, [p, buffer, lineOut]() {
		buffer->append(p->readAll());
		int nl;
		while ((nl = buffer->indexOf('\n')) >= 0) {
			const QString line = QString::fromUtf8(buffer->left(nl));
			buffer->remove(0, nl + 1);
			lineOut(line);
		}
	});
	connect(p, &QProcess::finished, this,
		[this, p, what, kind, background, buffer, lineOut, sawTerminal](int code, QProcess::ExitStatus status) {
			if (!buffer->isEmpty()) {
				lineOut(QString::fromUtf8(*buffer));
				buffer->clear();
			}
			const bool stoppedByUs = p->property("stopping").toBool();
			if (background) {
				/* Only the current runner's end counts: a stopped old one must not switch the new one off. */
				if (copilotRun_.data() == p)
					/* CrashExit there means "stopped by us"; a real crash is an error to come back from. */
					copilotEnded(status == QProcess::CrashExit ? 1 : code,
						     stoppedByUs ? QProcess::CrashExit : QProcess::NormalExit);
			} else {
				if (stoppedByUs || status == QProcess::CrashExit)
					say(kind, text("Auto.Stopped").arg(what), "done");
				else if (!*sawTerminal)
					say(kind, code == 0 ? text("Auto.Done").arg(what) : text("Auto.Failed").arg(what).arg(code),
					    code == 0 ? "done" : "failed");
				else if (code != 0 && run_.state != QLatin1String("failed") && run_.state != QLatin1String("needs-you"))
					say(kind, text("Auto.Failed").arg(what).arg(code), "failed");
			}
			p->deleteLater();
			refresh();
		});
	const QString program = cmd.takeFirst();
	/* The bundled Python runs isolated and ignores PYTHON* variables: UTF-8, unbuffered and no byte-code as options too. */
	cmd << QStringLiteral("-X") << QStringLiteral("utf8") << QStringLiteral("-u") << QStringLiteral("-B");
	cmd << args << QStringLiteral("--port") << QString::number(port);
	if (takesStyle)
		cmd << QStringLiteral("--style") << style();
	/* Opened for writing too: the desk sends the runner its one-line commands on stdin (tweak-now ...). */
	p->start(program, cmd, QIODevice::ReadWrite);
	if (!background)
		say(kind, text("Auto.Starting").arg(what), "working");
	return p;
}

QString AutoMixBar::handleLine(const QString &line, bool *sawProgress, bool *sawTerminal)
{
	const QByteArray json = line.mid(static_cast<int>(strlen("@progress"))).trimmed().toUtf8();
	QJsonParseError err;
	const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject()) {
		blog(LOG_WARNING, "[studio-mixer] auto mix: a malformed progress line was ignored: %s",
		     line.left(200).toUtf8().constData());
		return QString();
	}
	const QJsonObject o = doc.object();
	QString state = normalState(o.value(QStringLiteral("state")).toString(QStringLiteral("working")));
	if (!isWorking(state) && !isTerminal(state))
		state = QStringLiteral("working");
	const QString kind = o.value(QStringLiteral("kind")).toString(QStringLiteral("auto"));
	const QString message = o.value(QStringLiteral("text")).toString();
	if (message.isEmpty())
		return QString();
	const QJsonValue f = o.value(QStringLiteral("fraction"));
	const double fraction = f.isDouble() ? std::clamp(f.toDouble(), 0.0, 1.0) : -1.0;
	if (kind != QLatin1String("copilot"))
		logAuto(message);
	*sawProgress = true;
	if (kind != QLatin1String("copilot") && isTerminal(state))
		*sawTerminal = true;
	/* The singer a "Remember for …" button is offered for travels beside the report. */
	lastRemember_ = o.value(QStringLiteral("remember")).toString();
	Automation::instance()->reportProgress(kind, message, fraction, state, o.value(QStringLiteral("undo")).toBool());
	lastRemember_.clear();
	/* The state of a run's own end ("done", "failed", "needs-you"), else empty. */
	return kind != QLatin1String("copilot") && isTerminal(state) ? state : QString();
}

/* ---------------------------------------------------------------- Autopilot */

void AutoMixBar::runAutopilot(const QString &mode)
{
	if (running() || Automation::instance()->busy())
		return;
	/* Never from scratch while OBS streams or records: it would change the stream's sound under the
	   congregation. The menu says so (its item is off while live); this only guards a stray call. */
	if (Console::instance()->live()) {
		say("autopilot", text("Auto.StartAgainLive"), "needs-you");
		return;
	}
	startAutopilot(mode);
}

void AutoMixBar::startAutopilot(const QString &mode)
{
	if (running() || Automation::instance()->busy())
		return;
	/* A start from scratch is the Autopilot's job: whichever start runs, the Autopilot runner follows it. */
	/* "start" is the start-up order (plan §0.2): it listens 20 s; "full" and "build" listen 30 s. */
	const bool startUp = mode == QLatin1String("start");
	QStringList args = {QStringLiteral("automix.py"), QStringLiteral("--mode"), mode, QStringLiteral("--learn"),
			    startUp ? QStringLiteral("20") : QStringLiteral("30"), QStringLiteral("--apply")};
	const QString t = targetsFile();
	if (!t.isEmpty())
		args << QStringLiteral("--targets") << t;
	const QString places = placesPath();
	if (mode == QLatin1String("build")) {
		/* Its ears: the desk records every track for 20 s after the racks are set. */
		args << QStringLiteral("--capture") << QStringLiteral("20");
		if (!places.isEmpty())
			args << QStringLiteral("--places-out") << places;
	} else if (!places.isEmpty()) {
		QFile::remove(places); /* a new mix: the last build's places no longer hold */
	}
	/* The runner pauses while the start works (its gains fold into the faders, so nothing jumps) and comes
	   back, as the Autopilot, on what the start set: the new racks, Build's places, the style and the targets. */
	stopCopilot();
	pendingAutopilot_ = false;
	pendingTimer_.stop();
	setNeedsSetup(false);
	rememberFor_.clear();
	/* Stop on this run goes back to the mode the switch was on. */
	modeBeforeStart_ = mode_;
	saveMode(QStringLiteral("autopilot"));
	const QString what = startUp ? text("Auto.Start") : mode == QLatin1String("build") ? text("Auto.Build") : text("Auto.Full");
	run_ = Msg{};
	/* Kind "build" gives the start-up run the banner (the progress of a set-up); "autopilot" is Full's. */
	autopilotRun_ = start(args, what, mode == QLatin1String("full") ? QStringLiteral("autopilot") : QStringLiteral("build"));
	if (autopilotRun_) {
		QProcess *p = autopilotRun_;
		connect(p, &QProcess::finished, this,
			[this, p](int code, QProcess::ExitStatus status) { afterDeskRun(p, code, status, true); });
	} else {
		/* Nothing ran (no websocket, tools or Python): the desk is as it was, and so is the switch, so the
		   next press on Autopilot sets the desk up. */
		if (modeIndex(modeBeforeStart_) >= 0)
			saveMode(modeBeforeStart_);
		startCopilot();
	}
	refresh();
}

/* A start or a starting sound has ended (its own handler in start() has said done or failed). The runner it stopped
   comes back only after a clean end: exit code 0 and a "done" line. After a failure the desk was put back by the tool
   (or never changed), the runner stays stopped, the status line says "Needs you" and Try again starts it. A failed
   start also returns the switch to the mode it was on before (decision D13). */
void AutoMixBar::afterDeskRun(QProcess *p, int code, QProcess::ExitStatus status, bool wasStart)
{
	const bool stopped = p->property("stopping").toBool();
	const bool done = p->property("sawDone").toBool();
	if (runnerAfterRun(stopped, status == QProcess::CrashExit, code, done) == RunnerAfterRun::Resume) {
		if (wantRunner())
			startCopilot();
		return;
	}
	if (wasStart && modeIndex(modeBeforeStart_) >= 0)
		saveMode(modeBeforeStart_);
	setNeedsSetup(false);
	if (wantRunner()) {
		say("copilot", text(wasStart ? "Auto.RunnerPausedStart" : "Auto.RunnerPausedPreset"), "needs-you");
		copilotFailed_ = true; /* the one button becomes Try again */
		refresh();
	}
}

/* OBS's own "WebSocket Server Settings" (obs-websocket's item in the Tools menu): found by its text, so the
   operator ticks Enable in OBS's dialog. Auto Mix tries again by itself a moment later. */
void AutoMixBar::openWebsocketSettings()
{
	auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
	if (!main)
		return;
	for (QAction *a : main->findChildren<QAction *>()) {
		const QString t = a->text().remove(QLatin1Char('&'));
		if (t.contains(QStringLiteral("WebSocket"), Qt::CaseInsensitive) && !a->menu()) {
			a->trigger();
			return;
		}
	}
	QMessageBox::information(this, text("Auto.SocketOn"), text("Auto.NoWebsocket"));
}

void AutoMixBar::stopRun()
{
	/* Stop on a start from scratch (Full or Build) puts back what it changed (the desk's side:
	   Automation::revoke) and returns the switch to the mode it was on before: it is not a way to
	   end up in Autopilot by accident. */
	if (isStartRun(autopilotRun_)) {
		const QString back = modeIndex(modeBeforeStart_) >= 0 ? modeBeforeStart_ : QStringLiteral("copilot");
		autopilotRun_->setProperty("stopping", true);
		autopilotRun_->kill();
		saveMode(back);
		setNeedsSetup(false);
		chip_ = Msg{};
		copilotFailed_ = false;
		copilotTries_ = 0;
		/* The runner for that mode starts when the killed run has ended (startAutopilot's handler). */
	} else if (autopilotRun_ && autopilotRun_->state() != QProcess::NotRunning) {
		autopilotRun_->setProperty("stopping", true);
		autopilotRun_->kill();
	}
	if (Automation::instance()->busy())
		Automation::instance()->stop();
	refresh();
}

void AutoMixBar::undoRun(int index)
{
	if (index < 0) {
		/* The run's entry is gone (undone already, or off the stack): no offer stays. */
		syncUndoOffer();
		refreshPill();
		updatePopover();
		return;
	}
	const auto &stack = Automation::instance()->undoStack();
	const QString label = index < stack.size() ? stack[index].label : QString();
	const int seen = progressCount_;
	QStringList skipped;
	QString why;
	if (!Automation::instance()->undo(index, &skipped, &why)) {
		say("undo", why.isEmpty() ? text("Auto.UndoFailed") : why, "needs-you");
		return;
	}
	/* Its offer is spent. The desk says "Undone" itself; if it did not, the pill does. */
	if (run_.valid && run_.undo) {
		run_.undo = false;
		run_.undoId = 0;
	}
	if (!skipped.isEmpty())
		say("undo", text("Auto.UndoSkipped").arg(skipped.join(QStringLiteral(", "))), "needs-you");
	else if (progressCount_ == seen)
		say("undo", text("Auto.Undone").arg(label), "done");
	refreshPill();
	updatePopover();
}

void AutoMixBar::rememberFix()
{
	if (running())
		return;
	/* Only this action stores a correction (rule P4: ask before a choice becomes a rule). */
	rememberFor_.clear();
	run_ = Msg{};
	autopilotRun_ = start({QStringLiteral("sounds.py"), QStringLiteral("--remember")}, text("Auto.RememberRun"),
			      QStringLiteral("sounds"), false);
	refresh();
}

void AutoMixBar::onAdjustByEar(QString strip, QString word, QString amount)
{
	adjustByEar(strip, word, amount);
}

void AutoMixBar::adjustByEar(const QString &stripId, const QString &word, const QString &amount)
{
	if (running() || Automation::instance()->busy()) {
		say("sounds", text("Auto.Busy"), "needs-you");
		return;
	}
	Console *c = Console::instance();
	Strip *s = c->byId(stripId);
	if (!s) /* a websocket client may name it */
		for (auto &t : c->tracks())
			if (t->name == stripId)
				s = t.get();
	QStringList args = {QStringLiteral("sounds.py"), QStringLiteral("--strip"),  s ? s->id : stripId,
			    QStringLiteral("--word"),    word,                           QStringLiteral("--amount"),
			    amount,                      QStringLiteral("--client"),     QStringLiteral("desk")};
	const QString singer = s ? Automation::instance()->singer(s->id) : QString();
	if (!singer.isEmpty())
		args << QStringLiteral("--singer") << singer;
	const QString t = targetsFile();
	if (!t.isEmpty())
		args << QStringLiteral("--targets") << t;
	run_ = Msg{};
	autopilotRun_ =
		start(args, text("Auto.SoundsRun").arg(s ? s->name : stripId, word), QStringLiteral("sounds"), false);
	refresh();
}

/* ---------------------------------------------------------------- Copilot */

/* The switch shows the saved mode (no signal comes of it: the buttons only change their look). */
void AutoMixBar::syncSwitch()
{
	const int at = modeIndex(mode_);
	if (at >= 0) {
		/* In an exclusive group, checking the new one unchecks the old. */
		if (modeButtons_[at] && !modeButtons_[at]->isChecked()) {
			const QSignalBlocker block(modeButtons_[at]);
			modeButtons_[at]->setChecked(true);
		}
		return;
	}
	for (auto *b : modeButtons_)
		if (b && b->isChecked() && b->group()) {
			const QSignalBlocker block(b);
			b->group()->setExclusive(false);
			b->setChecked(false);
			b->group()->setExclusive(true);
		}
}

void AutoMixBar::saveMode(const QString &mode)
{
	mode_ = mode;
	cachedMode = mode;
	config_set_string(config(), kSection, kModeKey, mode.toUtf8().constData());
	config_save_safe(config(), "tmp", nullptr);
	syncSwitch();
}

/* A click on the switch. Autopilot starts by the table of plan §0.2: racks, take over; no racks and not live,
   the start-up order runs by itself (no question), then the runner; no racks and live, take over and never
   build. While another run is busy the click waits for it, and then the same table applies. */
void AutoMixBar::selectMode(const QString &mode)
{
	/* Any click replaces an earlier Autopilot click that was waiting. */
	if (pendingAutopilot_) {
		pendingAutopilot_ = false;
		pendingTimer_.stop();
		chip_ = Msg{};
	}
	if (mode == mode_) {
		/* The same mode again: the way to try again after "stopped with an error". */
		if (copilotFailed_)
			retryRunner();
		syncSwitch();
		return;
	}
	if (mode == QLatin1String("autopilot")) {
		if (running() || Automation::instance()->busy()) {
			pendingAutopilot_ = true;
			pendingTimer_.start();
			syncSwitch(); /* the switch stays where it was until the other run is over */
			say("copilot", text("Auto.WaitingToStart"), "working");
			return;
		}
		const StartPlan plan = planAutopilotStart(tracksHaveRacks(), Console::instance()->live());
		if (plan == StartPlan::SetUpDesk) {
			/* The start-up order, then the runner (startAutopilot ends in the runner). */
			runAutopilot(QStringLiteral("start"));
			return;
		}
		setNeedsSetup(plan == StartPlan::TakeOverNeedsSetup);
	} else {
		setNeedsSetup(false);
	}
	applyMode(mode);
}

/* Every second while an Autopilot click waits: when the other run is over, the start table applies. */
void AutoMixBar::checkPending()
{
	if (!pendingAutopilot_) {
		pendingTimer_.stop();
		return;
	}
	if (running() || Automation::instance()->busy())
		return;
	pendingAutopilot_ = false;
	pendingTimer_.stop();
	chip_ = Msg{};
	selectMode(QStringLiteral("autopilot"));
}

void AutoMixBar::retryRunner()
{
	copilotTries_ = 0;
	copilotFailed_ = false;
	chip_ = Msg{};
	startCopilot();
	refresh();
}

void AutoMixBar::applyMode(const QString &mode)
{
	/* Leaving Autopilot while a start from scratch runs: Stop (it puts back what it changed). */
	if (mode != QLatin1String("autopilot") && isStartRun(autopilotRun_))
		stopRun();
	saveMode(mode);
	copilotTries_ = 0;
	chip_ = Msg{};
	copilotFailed_ = false;
	tweakOnce_ = false;
	if (!wantRunner()) {
		setNeedsSetup(false);
		stopCopilot(); /* its gains fold into the faders */
	} else if (!isStartRun(autopilotRun_)) {
		/* A start from scratch that is still running starts the runner itself when it ends. */
		stopCopilot();
		startCopilot();
	}
	refresh();
}

/* ---------------------------------------------------------------- labels and starting sounds */

/* A track was given a role. What its sound does is decided by planLabelPreset (label-logic.hpp, tested offline);
   this only carries it out. */
void AutoMixBar::roleSet(const QString &stripId, const QString &role)
{
	AutoMixBar *bar = theBar;
	Console *c = Console::instance();
	Strip *s = c->byId(stripId);
	if (!bar || !s || s->kind != Kind::Track || role.isEmpty())
		return;
	const bool saved = presets::exists(presets::Kind::Rack, QString(), savedSoundName(role));
	switch (planLabelPreset(true, analysis::isHandsOffRole(role), s->rack.empty(), c->live(), saved)) {
	case LabelPreset::Nothing:
		return;
	case LabelPreset::LabelOnlyLive:
		/* Never an effect or a fader while OBS is live: the label is all that changes. */
		bar->say("preset", text("Auto.Label.LiveWait"), "needs-you");
		return;
	case LabelPreset::UseShipped:
		bar->runShippedPreset(stripId);
		return;
	case LabelPreset::AskSaved:
		bar->askSavedSound(stripId, role);
		return;
	case LabelPreset::AskReplace:
		bar->askReplaceEffects(stripId, role, saved);
		return;
	}
}

/* The shipped starting sound: the tool gives the track its role's rack and its start fader (hands-off roles: 0 dB).
   With replace the tool itself clears the old effects inside the same run (one Undo, rolled back if anything fails):
   this side never touches the rack. The runner is stopped for the run and comes back after a clean end. */
void AutoMixBar::runShippedPreset(const QString &stripId, bool replace)
{
	Strip *s = Console::instance()->byId(stripId);
	if (!s)
		return;
	if (running() || Automation::instance()->busy()) {
		say("preset", text("Auto.Label.Busy"), "needs-you");
		return;
	}
	QStringList args = {QStringLiteral("automix.py"), QStringLiteral("--mode"),  QStringLiteral("preset"),
			    QStringLiteral("--track"),    s->id,                     QStringLiteral("--apply")};
	if (replace)
		args << QStringLiteral("--replace");
	/* The runner holds a copy of the desk and rides this track: it waits until the starting sound is in. */
	stopCopilot();
	run_ = Msg{};
	autopilotRun_ = start(args, text("Auto.PresetRun").arg(s->name), QStringLiteral("preset"));
	if (autopilotRun_) {
		QProcess *p = autopilotRun_;
		connect(p, &QProcess::finished, this,
			[this, p](int code, QProcess::ExitStatus status) { afterDeskRun(p, code, status, false); });
	} else {
		startCopilot(); /* nothing ran: the desk is as it was */
	}
	refresh();
}

/* Carries out the answer: the saved sound (a rack preset) or the shipped one. The desk may have changed while a
   question was open, so the track is found again, and live is asked again. */
void AutoMixBar::startSound(const QString &stripId, const QString &role, bool saved, bool replace)
{
	Console *c = Console::instance();
	Strip *s = c->byId(stripId);
	if (!s || s->role != role)
		return;
	if (c->live()) {
		say("preset", text("Auto.Label.LiveWait"), "needs-you");
		return;
	}
	const bool handsOff = analysis::isHandsOffRole(role);
	/* Effects are only ever replaced after the question said so. */
	if (!s->rack.empty() && !replace && !handsOff)
		return;
	if (saved) {
		QStringList skipped;
		QString why;
		const bool ok = presets::loadRack(s, savedSoundName(role), &skipped, &why);
		say("preset",
			ok ? text("Auto.Label.Loaded").arg(s->name, analysis::roleName(role))
			   : text("Auto.Label.LoadFailed").arg(analysis::roleName(role), why),
			ok ? "done" : "needs-you");
		return;
	}
	/* The old effects (the question said yes) are replaced by the tool inside its own run: --replace. */
	runShippedPreset(stripId, replace && !s->rack.empty() && !handsOff);
}

/* "Use your saved sound for <role>?" [Use] [Shipped sound] [Just the label]. Not exec(): the desk may rebuild. */
void AutoMixBar::askSavedSound(const QString &stripId, const QString &role)
{
	auto *box = new QMessageBox(window());
	box->setAttribute(Qt::WA_DeleteOnClose, true);
	box->setIcon(QMessageBox::Question);
	box->setWindowTitle(text("Auto.Label.UseSavedTitle"));
	box->setText(text("Auto.Label.UseSaved").arg(analysis::roleName(role)));
	box->setInformativeText(text("Auto.Label.UseSavedDetail"));
	QPushButton *use = box->addButton(text("Auto.Label.Use"), QMessageBox::AcceptRole);
	QPushButton *shipped = box->addButton(text("Auto.Label.Shipped"), QMessageBox::ActionRole);
	QPushButton *just = box->addButton(text("Auto.Label.JustLabel"), QMessageBox::RejectRole);
	box->setDefaultButton(use);
	box->setEscapeButton(just);
	QPointer<AutoMixBar> self(this);
	connect(box, &QMessageBox::buttonClicked, this, [self, stripId, role, use, shipped](QAbstractButton *b) {
		if (!self)
			return;
		if (b == use)
			self->startSound(stripId, role, true, false);
		else if (b == shipped)
			self->startSound(stripId, role, false, false);
	});
	box->open();
}

/* "Replace your effects?" The default keeps them. */
void AutoMixBar::askReplaceEffects(const QString &stripId, const QString &role, bool saved)
{
	Strip *s = Console::instance()->byId(stripId);
	if (!s)
		return;
	auto *box = new QMessageBox(window());
	box->setAttribute(Qt::WA_DeleteOnClose, true);
	box->setIcon(QMessageBox::Question);
	box->setWindowTitle(text("Auto.Label.ReplaceTitle"));
	box->setText(text("Auto.Label.Replace"));
	box->setInformativeText(text("Auto.Label.ReplaceDetail").arg(s->name, analysis::roleName(role)));
	QPushButton *replace = box->addButton(text("Auto.Label.ReplaceYes"), QMessageBox::AcceptRole);
	QPushButton *keep = box->addButton(text("Auto.Label.ReplaceNo"), QMessageBox::RejectRole);
	box->setDefaultButton(keep);
	box->setEscapeButton(keep);
	QPointer<AutoMixBar> self(this);
	connect(box, &QMessageBox::buttonClicked, this, [self, stripId, role, saved, replace](QAbstractButton *b) {
		if (self && b == replace)
			self->startSound(stripId, role, saved, true);
	});
	box->open();
}

void AutoMixBar::rememberSound(const QString &stripId)
{
	Strip *s = Console::instance()->byId(stripId);
	if (!s || s->role.isEmpty() || s->rack.empty() || analysis::isHandsOffRole(s->role))
		return;
	const QString role = s->role;
	const QString saveName = savedSoundName(role);
	auto save = [stripId, role, saveName]() {
		Strip *now = Console::instance()->byId(stripId);
		if (!now || now->role != role)
			return;
		QString why;
		const bool ok = presets::saveRack(now, saveName, &why);
		if (AutoMixBar *bar = theBar)
			bar->say("preset",
					 ok ? text("Role.Remembered").arg(analysis::roleName(role))
						: text("Role.RememberFailed").arg(analysis::roleName(role), why),
					 ok ? "done" : "needs-you");
	};
	if (!presets::exists(presets::Kind::Rack, QString(), saveName)) {
		save();
		return;
	}
	auto *box = new QMessageBox(theBar ? theBar->window() : nullptr);
	box->setAttribute(Qt::WA_DeleteOnClose, true);
	box->setIcon(QMessageBox::Question);
	box->setWindowTitle(text("Preset.Title"));
	box->setText(text("Role.RememberAsk").arg(analysis::roleName(role)));
	box->setInformativeText(text("Role.RememberAskDetail").arg(analysis::roleName(role)));
	QPushButton *replace = box->addButton(text("Role.RememberReplace"), QMessageBox::AcceptRole);
	QPushButton *cancel = box->addButton(QMessageBox::Cancel);
	box->setDefaultButton(cancel);
	box->setEscapeButton(cancel);
	connect(box, &QMessageBox::buttonClicked, box, [save, replace](QAbstractButton *b) {
		if (b == replace)
			save();
	});
	box->open();
}

/* "Fix the tone now" (Autopilot only): one tone step on every track at once. The running runner is told on
   its stdin, so it keeps what it knows of the song (adopted levels, the tone budgets, give-ups). */
void AutoMixBar::fixToneNow()
{
	if (mode_ != QLatin1String("autopilot") || running() || Automation::instance()->busy())
		return;
	if (tellRunner(QStringLiteral("tweak-now"))) {
		say("copilot", text("Auto.FixToneAsked"), "done");
		return;
	}
	/* No runner yet (it is starting): the next start takes the step first thing. */
	tweakOnce_ = true;
	startCopilot();
	refresh();
}

bool AutoMixBar::tellRunner(const QString &command)
{
	if (!copilotRun_ || copilotRun_->state() != QProcess::Running || copilotRun_->property("stopping").toBool())
		return false;
	copilotRun_->write(command.toUtf8() + '\n');
	return true;
}

void AutoMixBar::stopCopilot()
{
	copilotRetry_.stop();
	Console::instance()->setCopilotOn(false); /* its gains fold into the faders */
	if (copilotRun_ && copilotRun_->state() != QProcess::NotRunning) {
		copilotRun_->setProperty("stopping", true);
		copilotRun_->kill();
		/* Not waited for (the window must not freeze): a start that follows waits for it to end. */
	}
	/* The runner's live-fix run ends with it: no stale lease to time out and block the next runner. */
	Automation::instance()->releaseFor(QStringLiteral("copilot"));
	/* And a "working…" line it left on the pill (a listen, a fix) is no longer true. A desk run's banner stays. */
	if (run_.valid && isWorking(run_.state) && !isDeskRun(autopilotRun_))
		run_ = Msg{};
}

void AutoMixBar::startCopilot()
{
	if (!wantRunner() || !Console::instance()->running())
		return;
	/* A start or a starting sound is going: the runner waits and comes back when that run ends (afterDeskRun). */
	if (isDeskRun(autopilotRun_))
		return;
	if (copilotRun_ && copilotRun_->state() != QProcess::NotRunning) {
		/* The old one was stopped and is still ending: start again in a moment, never silently nothing. */
		if (copilotRun_->property("stopping").toBool())
			copilotRetry_.start(250);
		return;
	}
	/* The Autopilot is the engineer (it also keeps the tone: --live-fix); the Copilot is the assistant. */
	const bool autopilot = mode_ == QLatin1String("autopilot");
	QStringList cargs = {QStringLiteral("copilot.py"), QStringLiteral("--role"),
			     autopilot ? QStringLiteral("autopilot") : QStringLiteral("assist"), QStringLiteral("--apply")};
	if (autopilot)
		cargs << QStringLiteral("--live-fix");
	if (autopilot && tweakOnce_)
		cargs << QStringLiteral("--tweak-now");
	tweakOnce_ = false;
	const QString t = targetsFile();
	if (!t.isEmpty())
		cargs << QStringLiteral("--targets") << t;
	const QString places = placesPath();
	if (!places.isEmpty() && QFileInfo::exists(places))
		cargs << QStringLiteral("--places") << places; /* the mix Autopilot Build made */
	copilotRun_ = start(cargs, text(kModes[std::max(0, modeIndex(mode_))].key), QStringLiteral("copilot"));
	runnerClock_.start();
	if (!copilotRun_ && ++copilotTries_ < 5) {
		/* Not startable (no Python, no websocket): the pill says what to do; try again in a while. */
		copilotRetry_.start(10000);
	}
	refresh();
}

void AutoMixBar::copilotEnded(int code, QProcess::ExitStatus status)
{
	Console::instance()->setCopilotOn(false);
	if (!wantRunner() || !Console::instance()->running() || status == QProcess::CrashExit) {
		/* Stopped by us (off, a style change, the desk stopping). */
		return;
	}
	/* It ended by itself: obs-websocket may not have been up yet. Try again a few times (counted afresh once a
	   runner has worked for a minute: a long service never uses them up). */
	if (runnerClock_.isValid() && runnerClock_.elapsed() > 60000)
		copilotTries_ = 0;
	chip_ = Msg{};
	if (code != 0 && ++copilotTries_ < 5) {
		say("copilot", text("Auto.CopilotRetry").arg(10), "needs-you");
		copilotRetry_.start(10000);
	} else if (code != 0) {
		copilotFailed_ = true; /* pressing the mode again tries again */
		say("copilot", text("Auto.CopilotStopped"), "failed");
	}
}

} // namespace studiomixer::console
