/*
Studio Mixer: the mixing console window.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "auto-mix.hpp"
#include "console-window.hpp"

#include "../analysis/roles.hpp"
#include "../asio/asio-host.hpp"
#include "../interface/audio-interface.hpp"
#include "../interface/audio-settings.hpp"
#include "../wasapi/channel-capture.hpp"
#include "../mixer-style.hpp"
#include "../hub.hpp"
#include "../panel-docks.hpp"
#include "../presets/preset-menu.hpp"
#include "../motion.hpp"
#include "../protection.hpp"
#include "automation.hpp"

#include <QApplication>
#include <QCloseEvent>
#include <QColorDialog>
#include <QContextMenuEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QButtonGroup>
#include <QPainter>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QDockWidget>

#include <obs-frontend-api.h>
#include <util/config-file.h>

#include <algorithm>
#include <cstring>

namespace studiomixer::console {

namespace {

constexpr const char *kSection = "StudioMixer";
constexpr const char *kOpenKey = "ConsoleWindow";
constexpr const char *kListenKey = "AsioListen";

QMainWindow *mainWindow()
{
	return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

config_t *config()
{
	return obs_frontend_get_user_config();
}

/* The rack shows each device's full panel only with this much room; below
   it the devices are name chips (a small window, a Quad quarter). Narrower
   still (Studio's sound column), the chips go in a row under the strips. */
constexpr int kFullRackWidth = 1400;
constexpr int kFullRackHeight = 480;
constexpr int kStackBelowWidth = 900;
/* The compact rack's column. */
constexpr int kChipColumn = 240;

dsp::ParamInfo sendInfo(int r)
{
	return {"send", std::string(1, static_cast<char>('A' + r)), kSilentDb, 6, kSilentDb, "dB"};
}

const dsp::ParamInfo kPan = {"pan", "Pan", -100, 100, 0, ""};

} // namespace

/* ---------------------------------------------------------------- StripWidget */

StripWidget::StripWidget(Kind kind, int index, Density density, QWidget *parent)
	: QFrame(parent),
	  kind_(kind),
	  index_(index),
	  density_(density)
{
	Strip *s = strip();
	setProperty("console", "strip");
	setFixedWidth(stripWidth(density));
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(kGapS, kGapM, kGapS, kGapM);
	layout->setSpacing(kGapS);
	const bool expanded = density == Density::Expanded;
	const bool small = density == Density::Small;

	auto *bar = new QFrame(this);
	bar->setFixedHeight(4);
	bar->setStyleSheet(QStringLiteral("background: %1; border-radius: 2px;").arg(s->color.name()));
	layout->addWidget(bar);

	name_ = new ElidedLabel(s->name, this);
	name_->setProperty("console", "title");
	name_->setToolTip(s->name + QStringLiteral("\n") + text("Console.StripTip"));
	layout->addWidget(name_);

	if (kind != Kind::Out) {
		/* The role as an icon button at every density (its tag is the tooltip and the accessible name). A
		   track with no role whose name suggests one shows that icon dimmed, with a tick to accept it. */
		role_ = new RoleLabel(small ? 22 : 26, this);
		role_->setLabel(s->role, kind == Kind::Track && s->role.isEmpty() ? analysis::suggestRole(s->name) : QString());
		role_->onPick = [this](const QString &id) { chooseRole(id); };
		layout->addWidget(role_);
	}

	if (kind == Kind::Track && expanded) {
		input_ = new RouteButton(this);
		input_->setProperty("console", "route");
		input_->setFullText(inputText());
		input_->setFocusPolicy(Qt::TabFocus);
		input_->setAccessibleName(text("Console.Input"));
		connect(input_, &QPushButton::clicked, this, &StripWidget::showInputMenu);
		layout->addWidget(input_);
	}
	if (kind != Kind::Out && expanded) {
		output_ = new RouteButton(this);
		output_->setProperty("console", "route");
		output_->setFullText(outputText());
		output_->setFocusPolicy(Qt::TabFocus);
		output_->setAccessibleName(text("Console.Output"));
		connect(output_, &QPushButton::clicked, this, &StripWidget::showOutputMenu);
		layout->addWidget(output_);
	} else if (kind == Kind::Out && expanded) {
		auto *to = new QLabel(text("Console.ToObs"), this);
		to->setProperty("console", "caption");
		to->setToolTip(text("Console.ToObsTip"));
		to->setWordWrap(true);
		layout->addWidget(to);
	}

	const int nRet = static_cast<int>(Console::instance()->returns().size());
	if (kind == Kind::Track && expanded) {
		auto *sends = new QHBoxLayout();
		sends->setSpacing(0);
		for (int r = 0; r < nRet && r < kMaxReturns; ++r) {
			auto *k = new Knob(sendInfo(r), this);
			k->setFixedSize(48, 58);
			k->setColor(kMuted);
			k->setAccessibleName(text("Console.SendTo").arg(QChar('A' + r)));
			k->setValue(s->state->send[static_cast<size_t>(r)].load());
			connect(k, &Knob::valueChanged, this, [this, r](double v) {
				byHand(static_cast<Control>(static_cast<int>(Control::Send0) + r), static_cast<float>(v));
			});
			sends_.push_back(k);
			sends->addWidget(k);
		}
		if (nRet > 2) {
			/* Four sends don't fit side by side: two rows. */
			auto *grid = new QGridLayout();
			grid->setSpacing(0);
			for (size_t i = 0; i < sends_.size(); ++i)
				grid->addWidget(sends_[i], static_cast<int>(i / 2), static_cast<int>(i % 2));
			layout->addLayout(grid);
		} else {
			layout->addLayout(sends);
		}
	} else if (kind == Kind::Track && density == Density::Compact && nRet > 0) {
		/* Compact: the sends wait behind a popup. */
		sendsButton_ = new QPushButton(text("Console.Sends"), this);
		sendsButton_->setProperty("console", "route");
		sendsButton_->setFocusPolicy(Qt::TabFocus);
		sendsButton_->setToolTip(text("Console.SendsTip"));
		sendsButton_->setAccessibleName(text("Console.SendsTip"));
		connect(sendsButton_, &QPushButton::clicked, this, &StripWidget::showSends);
		layout->addWidget(sendsButton_);
	}
	if (kind != Kind::Out) {
		pan_ = new Knob(kPan, this);
		pan_->setValue(s->state->pan.load() * 100.0);
		pan_->setAccessibleName(text("Console.PanOf").arg(s->name));
		if (small) {
			pan_->setCompact(true);
			pan_->setFixedSize(30, 30);
		}
		connect(pan_, &Knob::valueChanged, this,
			[this](double v) { byHand(Control::Pan, static_cast<float>(v / 100.0)); });
		layout->addWidget(pan_, 0, Qt::AlignHCenter);
	}

	fader_ = new Fader(this);
	fader_->setAccessibleName(text("Console.VolumeOf").arg(s->name));
	fader_->setDb(kind == Kind::Out ? Console::instance()->outVolumeDb(s) : s->state->volumeDb.load());
	connect(fader_, &Fader::dbChanged, this, [this](float db) { byHand(Control::Volume, db); });
	layout->addWidget(fader_, 1, Qt::AlignHCenter);
	if (!small) {
		db_ = new QLabel(this);
		db_->setProperty("console", "value");
		db_->setAlignment(Qt::AlignCenter);
		layout->addWidget(db_);
	}

	if (small) {
		/* Levels only: a dot appears while the strip is muted or soloed, so a hidden solo can't be missed. */
		auto *dots = new QWidget(this);
		dots->setFixedHeight(12);
		auto *dl = new QHBoxLayout(dots);
		dl->setContentsMargins(0, 0, 0, 0);
		dl->setSpacing(6);
		dl->addStretch(1);
		/* The dot is a button: clicking it clears the mute or the solo. */
		auto dot = [this, dots, dl](const char *kindProp, const QString &name, Control control) {
			auto *d = new QPushButton(dots);
			d->setProperty("console", "dot");
			d->setProperty("dot", kindProp);
			d->setFixedSize(10, 10);
			d->setFocusPolicy(Qt::TabFocus);
			d->setCursor(Qt::PointingHandCursor);
			d->setAccessibleName(name);
			d->setToolTip(name);
			d->hide();
			connect(d, &QPushButton::clicked, this, [this, control]() { byHand(control, 0.0f); });
			dl->addWidget(d);
			return d;
		};
		muteDot_ = dot("mute", text("Console.MutedClick"), Control::Mute);
		if (kind != Kind::Out)
			soloDot_ = dot("solo", text("Console.SoloedClick"), Control::Solo);
		dl->addStretch(1);
		layout->addWidget(dots);
	} else {
		auto *buttons = new QHBoxLayout();
		buttons->setSpacing(8);
		buttons->addStretch(1);
		mute_ = stateButton(QStringLiteral("M"), text("Console.Mute"), "mute", this);
		mute_->setChecked(kind == Kind::Out ? Console::instance()->outMuted(s) : s->state->mute.load());
		connect(mute_, &QPushButton::toggled, this, [this](bool on) { byHand(Control::Mute, on ? 1.0f : 0.0f); });
		buttons->addWidget(mute_);
		if (kind != Kind::Out) {
			solo_ = stateButton(QStringLiteral("S"), text("Console.Solo"), "solo", this);
			solo_->setChecked(s->state->solo.load());
			connect(solo_, &QPushButton::toggled, this, [this](bool on) { byHand(Control::Solo, on ? 1.0f : 0.0f); });
			buttons->addWidget(solo_);
		} else {
			monitor_ = stateButton(QString(), text("Console.CueTip"), "monitor", this);
			monitor_->setIcon(toggleIcon("headphones", kText, kInk, 14));
			monitor_->setIconSize(QSize(14, 14));
			monitor_->setChecked(Console::instance()->outMonitored(s));
			connect(monitor_, &QPushButton::toggled, this, [this](bool on) {
				Strip *st = strip();
				if (!st)
					return;
				/* Every check (feedback, OBS's Desktop Audio echo) is in one place,
				   shared with Studio UI's Audio Mixer. Its questions run event loops
				   in which this strip's widget may be rebuilt away. */
				QPointer<StripWidget> self(this);
				const bool now = Console::instance()->requestListen(st, on, window());
				if (!self)
					return;
				if (now != on) {
					const QSignalBlocker block(monitor_);
					monitor_->setChecked(now);
				}
			});
			buttons->addWidget(monitor_);
		}
		buttons->addStretch(1);
		layout->addLayout(buttons);
	}
	refreshValues(true);
}

void StripWidget::byHand(Control control, float value)
{
	Strip *st = strip();
	if (!st)
		return;
	Console *c = Console::instance();
	/* The one write path, then the operator's mark: an Auto Mix run leaves this control alone. */
	c->setControl(st, control, value, 0.0f);
	c->operatorTouched(st, control);
}

bool StripWidget::muted() const
{
	const Strip *s = strip();
	return s && (kind_ == Kind::Out ? Console::instance()->outMuted(s) : s->state->mute.load());
}

bool StripWidget::soloed() const
{
	const Strip *s = strip();
	return s && kind_ != Kind::Out && s->state->solo.load();
}

void StripWidget::setGliding(bool gliding)
{
	if (gliding == gliding_)
		return;
	gliding_ = gliding;
	if (!gliding)
		refreshValues(true); /* the screen reader hears where it ended up */
}

void StripWidget::showSends()
{
	if (sendsPopup_) {
		sendsPopup_->close();
		return;
	}
	Strip *s = strip();
	if (!s)
		return;
	auto *pop = new QFrame(this, Qt::Popup);
	pop->setAttribute(Qt::WA_DeleteOnClose, true);
	pop->setProperty("console", "popover");
	pop->setAccessibleName(text("Console.SendsTip"));
	sendsPopup_ = pop;
	auto *grid = new QGridLayout(pop);
	grid->setContentsMargins(8, 8, 8, 8);
	grid->setSpacing(0);
	const int nRet = static_cast<int>(Console::instance()->returns().size());
	auto knobs = std::make_shared<std::vector<QPointer<Knob>>>();
	QPointer<StripWidget> self(this);
	for (int r = 0; r < nRet && r < kMaxReturns; ++r) {
		auto *k = new Knob(sendInfo(r), pop);
		k->setFixedSize(48, 58);
		k->setColor(kMuted);
		k->setAccessibleName(text("Console.SendTo").arg(QChar('A' + r)));
		k->setValue(s->state->send[static_cast<size_t>(r)].load());
		connect(k, &Knob::valueChanged, this, [self, r](double v) {
			if (self)
				self->byHand(static_cast<Control>(static_cast<int>(Control::Send0) + r), static_cast<float>(v));
		});
		knobs->push_back(k);
		grid->addWidget(k, r / 2, r % 2);
	}
	/* The popup follows the sends while it is open (an Auto Mix run may move them). */
	auto *timer = new QTimer(pop);
	timer->setInterval(100);
	const QString id = s->id;
	connect(timer, &QTimer::timeout, pop, [knobs, id]() {
		Strip *st = Console::instance()->byId(id);
		if (!st)
			return;
		for (size_t r = 0; r < knobs->size(); ++r) {
			Knob *k = (*knobs)[r];
			if (k && !(k->underMouse() && (QApplication::mouseButtons() & Qt::LeftButton)))
				k->setValue(st->state->send[r].load());
		}
	});
	timer->start();
	pop->adjustSize();
	pop->move(sendsButton_->mapToGlobal(QPoint(0, sendsButton_->height() + 4)));
	pop->show();
}

namespace {

/* The automatic gain's small label: "A+1.2" while the Autopilot holds it, "C+2.0" for the Copilot. */
QString autoGainLabel(float autoDb)
{
	/* By the profile the engine runs now, not the saved mode (they differ while a runner starts or ends). */
	const bool autopilot = AutoMixBar::runningAutopilot();
	return text(autopilot ? "Auto.Strip.Autopilot" : "Auto.Strip.Copilot")
		.arg(QString::asprintf("%+.1f", static_cast<double>(autoDb)));
}

QString autoGainTip(float autoDb)
{
	const bool autopilot = AutoMixBar::runningAutopilot();
	return text(autopilot ? "Auto.StripTip.Autopilot" : "Auto.StripTip.Copilot")
		.arg(QString::asprintf("%+.1f", static_cast<double>(autoDb)));
}

} // namespace

void StripWidget::refreshValues(bool announce)
{
	Strip *s = strip();
	if (!s)
		return;
	Console *c = Console::instance();
	/* Not under the hand that is dragging it. */
	auto held = [](QWidget *w) { return w->underMouse() && (QApplication::mouseButtons() & Qt::LeftButton); };
	const float db = kind_ == Kind::Out ? c->outVolumeDb(s) : s->state->volumeDb.load();
	if (!held(fader_))
		fader_->setDb(db, announce);
	if (pan_ && !held(pan_))
		pan_->setValue(s->state->pan.load() * 100.0, announce);
	for (size_t r = 0; r < sends_.size(); ++r)
		if (!held(sends_[r]))
			sends_[r]->setValue(s->state->send[r].load(), announce);
	if (!db_ && name_) {
		/* Small has no value line: the Copilot's gain goes in the name's tooltip (and its screen-reader description). */
		const float autoDb = kind_ == Kind::Track && c->copilotOn() ? s->state->autoDb.load() : 0.0f;
		QString tip = s->name + QStringLiteral("\n") + text("Console.StripTip");
		if (std::abs(autoDb) >= 0.05f)
			tip += QStringLiteral("\n") + autoGainTip(autoDb);
		if (name_->toolTip() != tip)
			name_->setToolTip(tip);
	}
	if (db_) {
		const float autoDb = kind_ == Kind::Track && c->copilotOn() ? s->state->autoDb.load() : 0.0f;
		if (std::abs(autoDb) >= 0.05f) {
			db_->setText(dbText(db) + QStringLiteral(" ") + autoGainLabel(autoDb));
			db_->setToolTip(autoGainTip(autoDb));
		} else {
			db_->setText(dbText(db));
			db_->setToolTip(QString());
		}
	}
	const bool isMuted = muted();
	if (mute_ && mute_->isChecked() != isMuted) {
		const QSignalBlocker block(mute_);
		mute_->setChecked(isMuted);
	}
	if (muteDot_)
		muteDot_->setVisible(isMuted);
	const bool isSoloed = soloed();
	if (solo_ && solo_->isChecked() != isSoloed) {
		const QSignalBlocker block(solo_);
		solo_->setChecked(isSoloed);
	}
	if (soloDot_)
		soloDot_->setVisible(isSoloed);
	if (monitor_) {
		const bool cue = c->outMonitored(s);
		if (monitor_->isChecked() != cue) {
			const QSignalBlocker block(monitor_);
			monitor_->setChecked(cue);
		}
	}
}

Strip *StripWidget::strip() const
{
	return Console::instance()->strip(kind_, index_);
}

QString StripWidget::inputText() const
{
	const Strip *s = strip();
	if (!s || s->input.type == Input::None)
		return text("Console.FromNamed").arg(text("Console.NoInput"));
	/* An interface channel names its own channels; a stem, its file. */
	if (s->input.type == Input::Stem)
		return text("Console.FromNamed").arg(s->stem ? s->input.label : text("Stems.Missing").arg(s->input.label));
	if ((s->input.type == Input::Asio || s->input.type == Input::Channels || s->input.type == Input::Ext) &&
	    s->input.channels == 0)
		return text("Console.FromNamed").arg(s->input.label);
	static const char *chans[] = {"1/2", "1", "2"};
	return text("Console.FromNamed")
		.arg(QStringLiteral("%1 · %2").arg(s->input.label.isEmpty() ? text("Console.Default") : s->input.label,
						    QString::fromLatin1(chans[std::clamp(s->input.channels, 0, 2)])));
}

QString StripWidget::outputText() const
{
	const Strip *s = strip();
	auto &outs = Console::instance()->outs();
	const int o = s ? std::clamp(s->state->out.load(), 0, std::max(0, static_cast<int>(outs.size()) - 1)) : 0;
	return text("Console.ToNamed").arg(o < static_cast<int>(outs.size()) ? outs[static_cast<size_t>(o)]->name : QString());
}

/* ---------------------------------------------------------------- RouteButton */

void RouteButton::setFullText(const QString &full)
{
	if (full == full_)
		return;
	full_ = full;
	setToolTip(full);
	fit();
}

void RouteButton::resizeEvent(QResizeEvent *event)
{
	MenuButton::resizeEvent(event);
	fit();
}

void RouteButton::fit()
{
	/* The style's padding (6 left, 22 right for the chevron) and border. */
	const int room = std::max(0, width() - 6 - 22 - 4);
	setText(fontMetrics().elidedText(full_, Qt::ElideRight, room));
}

void StripWidget::showInputMenu()
{
	if (refuseIfLocked())
		return;
	Strip *s = strip();
	if (!s)
		return;
	/* On the heap and without exec(), like the strip's own menu. */
	auto *menuPtr = new QMenu(window());
	menuPtr->setAttribute(Qt::WA_DeleteOnClose, true);
	QMenu &menu = *menuPtr;
	QPointer<StripWidget> self(this);
	const QString id = s->id;
	auto choose = [self, id](Input in) {
		Strip *st = self ? Console::instance()->byId(id) : nullptr;
		if (!st)
			return;
		QWidget *top = self->window();
		in.channels = st->input.channels;
		Console *c = Console::instance();
		if (c->feedbackRisk(in)) {
			QMessageBox::warning(top, text("Console.FeedbackTitle"), text("Console.FeedbackInput"));
			return;
		}
		const QStringList twice = Console::alsoInObs(in);
		if (!twice.isEmpty()) {
			QMessageBox box(QMessageBox::Warning, text("Console.TwiceTitle"),
					text("Console.Twice").arg(twice.join(QStringLiteral(", "))), QMessageBox::NoButton, top);
			QPushButton *use = box.addButton(text("Console.TwiceUse"), QMessageBox::AcceptRole);
			box.setDefaultButton(box.addButton(QMessageBox::Cancel));
			box.exec();
			if (box.clickedButton() != use)
				return;
			/* The question ran its own event loop: the desk may have changed. */
			st = Console::instance()->byId(id);
			if (!st)
				return;
		}
		c->setInput(st, in);
	};
	QAction *none = menu.addAction(text("Console.NoInput"));
	none->setCheckable(true);
	none->setChecked(s->input.type == Input::None);
	connect(none, &QAction::triggered, this, [choose]() { choose(Input{}); });
	/* A recorded stem (WAV), played from the desk's transport. */
	QAction *stem = menu.addAction(s->input.type == Input::Stem ? text("Stems.InputNamed").arg(s->input.label)
								     : text("Stems.Input"));
	stem->setCheckable(true);
	stem->setChecked(s->input.type == Input::Stem);
	connect(stem, &QAction::triggered, this, [this, choose]() {
		const QString file = QFileDialog::getOpenFileName(window(), text("Stems.Pick"), QString(),
								  text("Stems.Filter"));
		if (file.isEmpty())
			return;
		Input in;
		in.type = Input::Stem;
		in.device = file;
		in.label = QFileInfo(file).fileName();
		choose(in);
	});
	QAction *tone = menu.addAction(text("Console.InputTone"));
	tone->setCheckable(true);
	tone->setChecked(s->input.type == Input::Tone);
	connect(tone, &QAction::triggered, this, [choose]() {
		Input in;
		in.type = Input::Tone;
		in.label = text("Console.Tone");
		choose(in);
	});
	/* The audio interface's inputs first, like a DAW's Ext. In: 1, 2, 3/4… */
	{
		audio::Interface *iface = audio::Interface::instance();
		/* A heading row (this theme draws menu sections as bare lines). */
		menu.addSeparator();
		menu.addAction(iface->isOpen() ? text("Audio.ExtInNamed").arg(iface->deviceName()) : text("Audio.ExtInNone"))
			->setEnabled(false);
		for (const Input &in : Console::available(Input::Ext)) {
			QAction *a = menu.addAction(in.label);
			a->setCheckable(true);
			a->setChecked(s->input.type == Input::Ext && s->input.device == in.device);
			connect(a, &QAction::triggered, this, [choose, in]() { choose(in); });
		}
		menu.addAction(text("Audio.Open"), this, [this]() { audio::showAudioSettings(window()); });
		menu.addSeparator();
	}
	const std::pair<Input::Type, const char *> groups[] = {
		{Input::Device, "Console.InputDevices"}, {Input::Desktop, "Console.InputDesktop"}, {Input::App, "Console.InputApps"}};
	for (const auto &[type, key] : groups) {
		QMenu *sub = menu.addMenu(text(key));
		const std::vector<Input> list = Console::available(type);
		if (list.empty())
			sub->addAction(text("Console.NoneFound"))->setEnabled(false);
		for (const Input &in : list) {
			QAction *a = sub->addAction(in.label);
			a->setCheckable(true);
			a->setChecked(s->input.type == type && s->input.device == in.device);
			connect(a, &QAction::triggered, this, [choose, in]() { choose(in); });
		}
		/* A DAW on an ASIO driver plays past Windows: it isn't in these lists. */
		if (type == Input::App) {
			sub->addSeparator();
			sub->addAction(text("Asio.AppHint"))->setEnabled(false);
		}
	}
	/* Left/right only is for a Windows device's stereo pair; an interface's
	   inputs are picked one by one (In 1, In 2) or as a pair (In 1/2). */
	const bool perInput = s->input.type == Input::Ext || s->input.type == Input::Asio ||
			      s->input.type == Input::Channels;
	if (!perInput) {
		menu.addSeparator();
		menu.addSection(text("Console.Channels"));
	}
	static const char *chanKeys[] = {"Console.Stereo", "Console.LeftOnly", "Console.RightOnly"};
	for (int c = 0; c < 3 && !perInput; ++c) {
		QAction *a = menu.addAction(text(chanKeys[c]));
		a->setCheckable(true);
		a->setChecked(s->input.channels == c);
		connect(a, &QAction::triggered, this, [this, c]() {
			Strip *st = strip();
			if (!st)
				return;
			Input in = st->input;
			in.channels = c;
			Console::instance()->setInput(st, in);
		});
	}
	menu.popup(menuPos(input_ ? static_cast<QWidget *>(input_) : static_cast<QWidget *>(this)));
}

void StripWidget::showOutputMenu()
{
	if (refuseIfLocked())
		return;
	Strip *s = strip();
	if (!s)
		return;
	auto *menuPtr = new QMenu(window());
	menuPtr->setAttribute(Qt::WA_DeleteOnClose, true);
	QMenu &menu = *menuPtr;
	auto &outs = Console::instance()->outs();
	for (int o = 0; o < static_cast<int>(outs.size()); ++o) {
		QAction *a = menu.addAction(outs[static_cast<size_t>(o)]->name);
		a->setCheckable(true);
		a->setChecked(s->state->out.load() == o);
		connect(a, &QAction::triggered, this, [this, o]() {
			if (Strip *st = strip()) {
				st->state->out = o;
				if (output_)
					output_->setFullText(outputText());
				Console::instance()->touched();
			}
		});
	}
	menu.popup(menuPos(output_ ? static_cast<QWidget *>(output_) : static_cast<QWidget *>(this)));
}

void StripWidget::startRename()
{
	if (refuseIfLocked())
		return;
	auto *edit = new QLineEdit(name_->fullText(), this);
	edit->setGeometry(name_->geometry());
	edit->selectAll();
	edit->show();
	edit->setFocus();
	auto done = [this, edit]() {
		if (Strip *s = strip())
			Console::instance()->rename(s, edit->text());
		edit->deleteLater();
	};
	connect(edit, &QLineEdit::editingFinished, this, done);
}

void StripWidget::chooseRole(const QString &id)
{
	if (refuseIfLocked())
		return;
	Strip *s = strip();
	if (!s || s->role == id)
		return;
	const QString stripId = s->id;
	const Kind kind = s->kind;
	Console::instance()->setRole(s, id);
	/* The desk is rebuilt on the next turn of the event loop: what follows finds the strip again by its id. */
	if (kind == Kind::Track)
		AutoMixBar::roleSet(stripId, id);
}

void StripWidget::startSinger()
{
	Strip *s = strip();
	if (!s)
		return;
	/* Not exec(): the desk may rebuild under a nested event loop. */
	auto *dialog = new QInputDialog(window());
	dialog->setAttribute(Qt::WA_DeleteOnClose, true);
	dialog->setWindowTitle(text("Console.Singer"));
	dialog->setLabelText(text("Console.SingerAsk").arg(s->name));
	dialog->setTextValue(stripSinger(s));
	const QString id = s->id;
	connect(dialog, &QInputDialog::textValueSelected, this, [id](const QString &name) {
		if (Strip *st = Console::instance()->byId(id))
			setStripSinger(st, name);
	});
	dialog->open();
}

void StripWidget::mousePressEvent(QMouseEvent *e)
{
	emit picked(kind_, index_);
	QFrame::mousePressEvent(e);
}

void StripWidget::contextMenuEvent(QContextMenuEvent *e)
{
	emit picked(kind_, index_);
	/* On the heap and without exec(): the desk may rebuild while the menu is
	   open (a desk preset through obs-websocket, an interface plugged in),
	   and a strip deleted under its own menu.exec() crashes on return. The
	   actions' context is this strip, so they go with it. */
	auto *menuPtr = new QMenu(window());
	menuPtr->setAttribute(Qt::WA_DeleteOnClose, true);
	QMenu &menu = *menuPtr;
	menu.setToolTipsVisible(true);
	if (density_ == Density::Small) {
		/* The Small strip has no M and S buttons: they are here (and its dot clears them). */
		QAction *mute = menu.addAction(text("Console.Mute"));
		mute->setCheckable(true);
		mute->setChecked(muted());
		connect(mute, &QAction::triggered, this, [this](bool on) { byHand(Control::Mute, on ? 1.0f : 0.0f); });
		if (kind_ != Kind::Out) {
			QAction *solo = menu.addAction(text("Console.Solo"));
			solo->setCheckable(true);
			solo->setChecked(soloed());
			connect(solo, &QAction::triggered, this, [this](bool on) { byHand(Control::Solo, on ? 1.0f : 0.0f); });
		}
		menu.addSeparator();
	}
	menu.addAction(text("Console.Rename"), this, &StripWidget::startRename);
	menu.addAction(text("Console.Colour"), this, [this]() {
		if (refuseIfLocked())
			return;
		Strip *s = strip();
		/* The dialog runs its own event loop, in which this strip may go: it
		   belongs to the window, and the strip is found again afterwards. */
		const QString id = s ? s->id : QString();
		const QColor c = QColorDialog::getColor(s ? s->color : kBlue, window(), text("Console.Colour"));
		if (Strip *now = c.isValid() ? Console::instance()->byId(id) : nullptr)
			Console::instance()->setColor(now, c);
	});
	if (density_ != Density::Expanded) {
		/* The route buttons are only on the Expanded strip: they live here too. */
		if (kind_ == Kind::Track)
			menu.addAction(text("Console.Input"), this, &StripWidget::showInputMenu);
		if (kind_ != Kind::Out)
			menu.addAction(text("Console.Output"), this, &StripWidget::showOutputMenu);
	}
	if (kind_ != Kind::Out) {
		/* What the track is: its tag on the strip, and Auto EQ's rules. */
		QMenu *roles = menu.addMenu(text("Console.Role"));
		const Strip *cur = strip();
		const QString now = cur ? cur->role : QString();
		auto addRole = [&](const QString &id, const QString &label) {
			QAction *a = roles->addAction(label);
			a->setCheckable(true);
			a->setChecked(now == id);
			connect(a, &QAction::triggered, this, [this, id]() { chooseRole(id); });
		};
		addRole(QString(), text("Console.RoleNone"));
		roles->addSeparator();
		for (const analysis::Role &r : analysis::roles()) {
			const QString id = QString::fromLatin1(r.id);
			addRole(id, QStringLiteral("%1  (%2)").arg(analysis::roleName(id), QString::fromLatin1(r.tag)));
		}
	}
	if (kind_ == Kind::Track) {
		/* What this track sounds like, kept as the starting sound for the next one given the same role. */
		const Strip *own = strip();
		if (own && !own->role.isEmpty() && !analysis::isHandsOffRole(own->role)) {
			const QString roleName = analysis::roleName(own->role);
			const QString ownId = own->id;
			QAction *remember = menu.addAction(
				text(own->rack.empty() ? "Role.RememberNoRack" : "Role.Remember").arg(roleName), this,
				[ownId, this]() { AutoMixBar::rememberSound(ownId); });
			remember->setEnabled(!own->rack.empty());
			remember->setToolTip(text("Role.RememberTip").arg(roleName));
		}
		/* Who sings on it: corrections Auto Mix remembers follow the singer, never the channel (plan §8b.4). */
		const QString singer = stripSinger(strip());
		menu.addAction(singer.isEmpty() ? text("Console.Singer") : text("Console.SingerNamed").arg(singer), this,
			       &StripWidget::startSinger)
			->setToolTip(text("Console.SingerTip"));
		/* Tell Auto Mix what you hear (plan §8b.2): a word, then a bit or clearly. */
		QMenu *sounds = menu.addMenu(text("Sounds.Menu"));
		sounds->setToolTipsVisible(true);
		/* Not while a run is going (it would refuse), and "Remember" needs a singer first. */
		AutoMixBar *bar = AutoMixBar::instance();
		const bool busy = !bar || bar->running() || Automation::instance()->busy();
		sounds->menuAction()->setEnabled(!busy);
		sounds->menuAction()->setToolTip(busy ? text("Sounds.Busy") : singer.isEmpty() ? text("Sounds.NoSinger") : text("Sounds.Tip"));
		static const char *words[][2] = {{"boxy", "Sounds.Boxy"},   {"phone", "Sounds.Phone"}, {"muddy", "Sounds.Muddy"},
						 {"harsh", "Sounds.Harsh"}, {"dull", "Sounds.Dull"},   {"boomy", "Sounds.Boomy"},
						 {"wet", "Sounds.Wet"},     {"dry", "Sounds.Dry"},     {"buried", "Sounds.Buried"},
						 {"loud", "Sounds.Loud"}};
		const QString id = strip() ? strip()->id : QString();
		for (const auto &w : words) {
			QMenu *word = sounds->addMenu(text(w[1]));
			const QString wordId = QString::fromLatin1(w[0]);
			for (const char *amount : {"bit", "clearly"}) {
				const QString amountId = QString::fromLatin1(amount);
				word->addAction(text(amountId == QLatin1String("bit") ? "Sounds.ABit" : "Sounds.Clearly"), this,
						[id, wordId, amountId]() {
							if (AutoMixBar *bar = AutoMixBar::instance())
								bar->adjustByEar(id, wordId, amountId);
						});
			}
		}
		const int n = static_cast<int>(Console::instance()->tracks().size());
		QAction *left = menu.addAction(text("Console.MoveLeft"), this, [this]() {
			if (!refuseIfLocked())
				Console::instance()->moveStrip(Kind::Track, index_, index_ - 1);
		});
		left->setEnabled(index_ > 0);
		QAction *right = menu.addAction(text("Console.MoveRight"), this, [this]() {
			if (!refuseIfLocked())
				Console::instance()->moveStrip(Kind::Track, index_, index_ + 1);
		});
		right->setEnabled(index_ + 1 < n);
	}
	menu.addSeparator();
	const char *removeKey = kind_ == Kind::Track    ? "Console.RemoveTrack"
				: kind_ == Kind::Return ? "Console.RemoveReturn"
							: "Console.RemoveOut";
	QAction *del = menu.addAction(text(removeKey), this, [this]() {
		if (refuseIfLocked())
			return;
		const Kind k = kind_;
		const int i = index_;
		QTimer::singleShot(0, [k, i]() {
			Console::instance()->removeStrip(k, i);
			closeStaleDeviceWindows();
		});
	});
	del->setEnabled(!(kind_ == Kind::Out && index_ == 0));
	menu.popup(e->globalPos());
}

void StripWidget::setSelected(bool selected)
{
	setStyleProp(this, "selected", selected);
}

void StripWidget::setLocked(bool locked)
{
	if (input_)
		input_->setEnabled(!locked);
	if (output_)
		output_->setEnabled(!locked);
}

void StripWidget::tick()
{
	Strip *s = strip();
	if (!s)
		return;
	const float l = s->state->peak[0].exchange(0.0f), r = s->state->peak[1].exchange(0.0f);
	float scale = 1.0f;
	if (kind_ == Kind::Out && s->source) /* OBS's volume comes after the console's out */
		scale = obs_source_get_volume(s->source->source) * (Console::instance()->outMuted(s) ? 0.0f : 1.0f);
	fader_->setLevels(l * scale, r * scale);
	/* Values that change elsewhere (OBS's mixer for outs, Auto Mix, a glide): about five times a
	   second, and on every tick while a glide runs, so a moving fader is smooth (every 200 ms
	   with reduced motion: the sound still glides). */
	const int every = gliding_ ? (motion::enabled() ? 1 : 6) : 6;
	if (++ticks_ % every != 0)
		return;
	refreshValues(!gliding_);
}

/* ---------------------------------------------------------------- ConsoleWindow */

namespace {
QPointer<ConsoleWindow> theWindow;
}

ConsoleWindow *ConsoleWindow::existing()
{
	return theWindow;
}

ConsoleWindow *ConsoleWindow::instance()
{
	QPointer<ConsoleWindow> &window = theWindow;
	if (!window)
		window = new ConsoleWindow(mainWindow());
	return window;
}

ConsoleWindow::ConsoleWindow(QWidget *parent) : QWidget(parent)
{
	setObjectName("studioMixerConsole");
	setAttribute(Qt::WA_StyledBackground, true);
	setStyleSheet(consoleStyle());
	setWindowTitle(text("Console.Title"));

	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 10, 10, 10);
	layout->setSpacing(8);

	toolbar_ = new QWidget(this);
	auto *tb = new QHBoxLayout(toolbar_);
	tb->setContentsMargins(0, 0, 0, 0);
	tb->setSpacing(6);
	auto addButton = [this, tb](const char *key, const char *tipKey, auto &&action) {
		auto *b = new QPushButton(text(key), toolbar_);
		b->setProperty("console", "toolbar");
		b->setIcon(icon("plus", kText, 14));
		b->setIconSize(QSize(14, 14));
		b->setToolTip(text(tipKey));
		b->setFocusPolicy(Qt::TabFocus);
		connect(b, &QPushButton::clicked, this, [action]() {
			if (!refuseIfLocked())
				action();
		});
		tb->addWidget(b);
	};
	addButton("Console.AddTrack", "Console.AddTrackTip", []() { Console::instance()->addTrack(); });
	/* Stems: a track per WAV file, all played from the transport below. */
	addButton("Stems.Add", "Stems.AddTip", [this]() {
		Console::instance()->ensureRunning();
		const QStringList files =
			QFileDialog::getOpenFileNames(window(), text("Stems.PickMany"), QString(), text("Stems.Filter"));
		if (files.isEmpty())
			return;
		QString why;
		const auto made = Console::instance()->addStemTracks(std::vector<QString>(files.begin(), files.end()), &why);
		if (!why.isEmpty())
			QMessageBox::warning(window(), text("Stems.FailedTitle"), text("Stems.Failed").arg(why));
		if (!made.empty())
			stems::Transport::instance().toStart();
	});
	addButton("Console.AddReturn", "Console.AddReturnTip", []() { Console::instance()->addReturn(); });
	addButton("Console.AddOut", "Console.AddOutTip", []() { Console::instance()->addOut(); });
	/* Desk presets: the whole desk (tracks, effects, routing) saved and loaded. */
	auto *deskPresets = new MenuButton(text("Preset.DeskButton"), toolbar_);
	deskPresets->setObjectName("studioMixerDeskPresets");
	deskPresets->setProperty("console", "toolbar");
	deskPresets->setIcon(icon("preset", kText, 14));
	deskPresets->setIconSize(QSize(14, 14));
	deskPresets->setToolTip(text("Preset.DeskTip"));
	deskPresets->setAccessibleName(text("Preset.DeskButton"));
	deskPresets->setFocusPolicy(Qt::TabFocus);
	connect(deskPresets, &QPushButton::clicked, this, [this, deskPresets]() {
		Console::instance()->ensureRunning();
		/* On the heap and without exec(), like every menu here. */
		auto *menu = new QMenu(deskPresets);
		menu->setAttribute(Qt::WA_DeleteOnClose, true);
		presets::fillDeskMenu(menu, window());
		menu->popup(menuPos(deskPresets));
	});
	tb->addWidget(deskPresets);
	interface_ = new MenuButton(toolbar_);
	interface_->setProperty("console", "route");
	interface_->setMinimumWidth(180);
	interface_->setFocusPolicy(Qt::TabFocus);
	interface_->setToolTip(text("Asio.ButtonTip"));
	interface_->setAccessibleName(text("Asio.Button"));
	connect(interface_, &QPushButton::clicked, this, [this]() {
		if (!refuseIfLocked())
			audio::showAudioSettings(window());
	});
	tb->addWidget(interface_);
	/* The stem transport: shown while the desk has stems. */
	transport_ = new QWidget(toolbar_);
	auto *tl = new QHBoxLayout(transport_);
	tl->setContentsMargins(8, 0, 0, 0);
	tl->setSpacing(4);
	auto transportButton = [this, tl](const char *iconName, const char *tipKey, bool checkable) {
		auto *b = new QPushButton(transport_);
		b->setProperty("console", "toolbar");
		b->setIcon(icon(iconName, kText, 14));
		b->setIconSize(QSize(14, 14));
		b->setToolTip(text(tipKey));
		b->setAccessibleName(text(tipKey));
		b->setCheckable(checkable);
		b->setFocusPolicy(Qt::TabFocus);
		tl->addWidget(b);
		return b;
	};
	toStart_ = transportButton("left", "Stems.ToStart", false);
	play_ = transportButton("play", "Stems.Play", true);
	loop_ = transportButton("loop", "Stems.Loop", true);
	time_ = new QLabel(transport_);
	time_->setProperty("console", "caption");
	time_->setMinimumWidth(90);
	tl->addWidget(time_);
	connect(toStart_, &QPushButton::clicked, this, []() { stems::Transport::instance().toStart(); });
	connect(play_, &QPushButton::clicked, this, [this](bool on) {
		auto &t = stems::Transport::instance();
		on ? t.play() : t.stop();
		refreshTransport();
	});
	connect(loop_, &QPushButton::clicked, this, [](bool on) { stems::Transport::instance().setLoop(on); });
	tb->addWidget(transport_);
	refreshTransport();
	tb->addStretch(1);
	auto *hint = new QLabel(text("Console.Hint"), toolbar_);
	hint->setProperty("console", "caption");
	tb->addWidget(hint);
	layout->addWidget(toolbar_);
	/* Which interface runs, how fast, and where Listen is heard. */
	status_ = new QLabel(this);
	status_->setProperty("console", "caption");
	status_->setWordWrap(true);
	layout->addWidget(status_);
	connect(audio::Interface::instance(), &audio::Interface::changed, this, &ConsoleWindow::refreshInterface);

	/* The section bar: one view at a time (Tracks | DCAs | Returns), the size of the strips,
	   the effects, and the Auto Mix group with its status pill. On a narrow window the view
	   and size buttons go into a second row, and the Auto group keeps its own space. */
	{
		auto *rows = new QVBoxLayout();
		rows->setSpacing(6);
		sectionTop_ = new QHBoxLayout();
		sectionTop_->setSpacing(6);
		rows->addLayout(sectionTop_);
		sectionBottomRow_ = new QWidget(this);
		sectionBottom_ = new QHBoxLayout(sectionBottomRow_);
		sectionBottom_->setContentsMargins(0, 0, 0, 0);
		sectionBottom_->setSpacing(6);
		sectionBottomRow_->hide();
		rows->addWidget(sectionBottomRow_);

		viewBox_ = new QWidget(this);
		auto *vb = new QHBoxLayout(viewBox_);
		vb->setContentsMargins(0, 0, 0, 0);
		vb->setSpacing(6);
		auto *label = new QLabel(text("Desk.Show"), viewBox_);
		label->setProperty("console", "caption");
		vb->addWidget(label);
		auto *views = new QButtonGroup(this);
		views->setExclusive(true);
		auto viewButton = [this, vb, views](const char *tipKey, View view) {
			auto *b = new ViewButton(viewBox_);
			b->setProperty("console", "toolbar");
			b->setCheckable(true);
			b->setFocusPolicy(Qt::TabFocus);
			b->setToolTip(text(tipKey));
			views->addButton(b);
			vb->addWidget(b);
			connect(b, &QPushButton::clicked, this, [this, view]() { setView(view, true); });
			return b;
		};
		showTracks_ = viewButton("Desk.TracksTip", View::Tracks);
		showDcas_ = viewButton("Desk.DcasTip", View::Dcas);
		showReturns_ = viewButton("Desk.ReturnsTip", View::Returns);
		/* The saved view; an empty one falls back to Tracks once the desk is built. */
		const char *savedView = config_get_string(config(), kSection, "DeskView");
		const QString sv = savedView ? QString::fromUtf8(savedView) : QString();
		view_ = sv == QLatin1String("dcas") ? View::Dcas : sv == QLatin1String("returns") ? View::Returns : View::Tracks;
		(view_ == View::Dcas ? showDcas_ : view_ == View::Returns ? showReturns_ : showTracks_)->setChecked(true);

		vb->addSpacing(10);
		auto *sizeLabel = new QLabel(text("Desk.Size"), viewBox_);
		sizeLabel->setProperty("console", "caption");
		vb->addWidget(sizeLabel);
		auto *sizes = new QButtonGroup(this);
		sizes->setExclusive(true);
		const char *sizeKeys[3] = {"Desk.Small", "Desk.Compact", "Desk.Expanded"};
		const char *sizeTips[3] = {"Desk.SmallTip", "Desk.CompactTip", "Desk.ExpandedTip"};
		const Density order[3] = {Density::Small, Density::Compact, Density::Expanded};
		density_ = densityFromId(QString::fromUtf8(config_get_string(config(), kSection, "Density")));
		for (int i = 0; i < 3; ++i) {
			auto *b = new QPushButton(text(sizeKeys[i]), viewBox_);
			b->setProperty("console", "toolbar");
			b->setCheckable(true);
			b->setFocusPolicy(Qt::TabFocus);
			b->setToolTip(text(sizeTips[i]));
			b->setChecked(density_ == order[i]);
			sizes->addButton(b);
			vb->addWidget(b);
			densityButtons_[i] = b;
			const Density d = order[i];
			connect(b, &QPushButton::clicked, this, [this, d]() { setDensity(d, true); });
		}

		showEffects_ = new QPushButton(this);
		showEffects_->setProperty("console", "toolbar");
		showEffects_->setCheckable(true);
		showEffects_->setFocusPolicy(Qt::TabFocus);
		showEffects_->setToolTip(text("Desk.EffectsTip"));
		showEffects_->setText(text("Desk.Effects"));
		config_set_default_bool(config(), kSection, "ShowEffects", true);
		showEffects_->setChecked(config_get_bool(config(), kSection, "ShowEffects"));
		connect(showEffects_, &QPushButton::toggled, this, [this](bool on) {
			config_set_bool(config(), kSection, "ShowEffects", on);
			config_save_safe(config(), "tmp", nullptr);
			applySections();
		});
		sectionTop_->addWidget(viewBox_);
		sectionTop_->addWidget(showEffects_);
		sectionTop_->addStretch(1);
		/* Auto Mix: the style, the Autopilot, the Copilot and the status pill (auto-mix.hpp). */
		auto *autoBar = new AutoMixBar(this);
		autoBar_ = autoBar;
		autoBar->setCompact(density_ == Density::Small);
		connect(autoBar, &AutoMixBar::summaryChanged, this, [this](const QString &summary) {
			runSummary_ = summary;
			updateDockTitle();
		});
		/* The bar's width follows its content (a button shown, a longer label): lay the sections out again. */
		connect(autoBar, &AutoMixBar::contentChanged, this, [this]() { layoutSections(); });
		sectionTop_->addWidget(autoBar);
		layout->addLayout(rows);
	}

	/* Under the toolbar: the strips and the rack, scrolling up and down when
	   the panel is docked shorter than they need (the Quad layout). */
	auto *bodyScroll = new QScrollArea(this);
	bodyScroll->setWidgetResizable(true);
	bodyScroll->setFrameShape(QFrame::NoFrame);
	bodyScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	auto *body = new QWidget(bodyScroll);
	/* The strips and the rack side by side. */
	auto *bodyLayout = new QBoxLayout(QBoxLayout::LeftToRight, body);
	bodyLayout_ = bodyLayout;
	bodyLayout->setContentsMargins(0, 0, 0, 0);
	bodyLayout->setSpacing(8);
	bodyScroll->setWidget(body);
	layout->addWidget(bodyScroll, 1);

	empty_ = new QLabel(text("Console.NotReady"), this);
	empty_->setAlignment(Qt::AlignCenter);
	empty_->setProperty("console", "caption");
	bodyLayout->addWidget(empty_);

	auto *mixer = new QFrame(this);
	mixer->setProperty("console", "panel");
	auto *mixerLayout = new QHBoxLayout(mixer);
	mixerLayout->setContentsMargins(8, 8, 8, 8);
	mixerLayout->setSpacing(8);
	tracksScroll_ = new QScrollArea(mixer);
	tracksScroll_->setWidgetResizable(true);
	tracksScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	tracksRow_ = new QWidget(tracksScroll_);
	tracksLayout_ = new QHBoxLayout(tracksRow_);
	tracksLayout_->setContentsMargins(0, 0, 0, 0);
	tracksLayout_->setSpacing(12);
	/* Tracks, DCAs and returns scroll together, so none is ever squeezed out. */
	auto group = [this](QWidget *&w, QHBoxLayout *&l) {
		w = new QWidget(tracksRow_);
		l = new QHBoxLayout(w);
		l->setContentsMargins(0, 0, 0, 0);
		l->setSpacing(6);
		tracksLayout_->addWidget(w);
	};
	group(trackGroup_, trackGroupLayout_);
	group(dcaGroup_, dcaGroupLayout_);
	group(returnGroup_, returnGroupLayout_);
	/* An empty view says so (and offers the way out) instead of showing nothing. */
	emptyView_ = new QWidget(tracksRow_);
	auto *emptyLayout = new QHBoxLayout(emptyView_);
	emptyLayout->setContentsMargins(12, 0, 0, 0);
	emptyLayout->setSpacing(10);
	emptyViewText_ = new QLabel(emptyView_);
	emptyViewText_->setProperty("console", "caption");
	emptyLayout->addWidget(emptyViewText_);
	emptyViewAdd_ = new QPushButton(text("Desk.AddReturn"), emptyView_);
	emptyViewAdd_->setProperty("console", "toolbar");
	emptyViewAdd_->setIcon(icon("plus", kText, 14));
	emptyViewAdd_->setIconSize(QSize(14, 14));
	emptyViewAdd_->setFocusPolicy(Qt::TabFocus);
	connect(emptyViewAdd_, &QPushButton::clicked, this, []() {
		if (!refuseIfLocked())
			Console::instance()->addReturn();
	});
	emptyLayout->addWidget(emptyViewAdd_);
	emptyView_->hide();
	tracksLayout_->addWidget(emptyView_);
	tracksLayout_->addStretch(1);
	tracksScroll_->setWidget(tracksRow_);
	mixerLayout->addWidget(tracksScroll_, 1);
	busRow_ = new QWidget(mixer);
	busLayout_ = new QHBoxLayout(busRow_);
	busLayout_->setContentsMargins(0, 0, 0, 0);
	busLayout_->setSpacing(6);
	mixerLayout->addWidget(busRow_);
	bodyLayout->addWidget(mixer, 1);

	auto *rackPanel = new QFrame(this);
	rackPanel->setProperty("console", "panel");
	auto *rackLayout = new QVBoxLayout(rackPanel);
	rackLayout->setContentsMargins(0, 0, 0, 0);
	rack_ = new RackView(rackPanel);
	rackLayout->addWidget(rack_);
	bodyLayout->addWidget(rackPanel);
	rackPanel_ = rackPanel;

	timer_.setInterval(33);
	connect(&timer_, &QTimer::timeout, this, &ConsoleWindow::tick);
	/* Nobody sees the meters while OBS is minimised. */
	connect(Hub::instance(), &Hub::minimizedChanged, this, [this](bool minimized) {
		if (minimized)
			timer_.stop();
		else if (isVisible())
			timer_.start();
	});
	connect(Console::instance(), &Console::changed, this, &ConsoleWindow::scheduleRebuild);
	/* Values (faders, knobs, glide steps) never rebuild: the strips read them on the tick. A glide
	   makes the tick refresh them every time. */
	connect(Console::instance(), &Console::glidesActive, this, &ConsoleWindow::setGliding);
	connect(rack_, &RackView::dragFinished, this, &ConsoleWindow::dragFinished);
	/* Devices of a console that stopped (collection switch, exit) are gone. */
	connect(Console::instance(), &Console::runningChanged, this, [](bool running) {
		if (!running)
			closeStaleDeviceWindows();
	});
	connect(Protection::instance(), &Protection::lockChanged, this, &ConsoleWindow::applyLock);
	connect(Hub::instance(), &Hub::frontendEvent, this, [this](int event) {
		if (event == OBS_FRONTEND_EVENT_EXIT)
			quitting_ = true;
		/* Switched collection with the window open: start this one's console
		   (a new one if it has none), as opening the window would. */
		if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED && isVisible())
			QTimer::singleShot(0, this, []() { Console::instance()->ensureRunning(); });
		/* A collection that already has a console opens it as it was left;
		   one without never shows an empty panel OBS put back. */
		if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
			const char *open = config_get_string(config(), kSection, kOpenKey);
			if (!Console::instance()->running())
				showPanel(kConsoleDockId, this, false, {});
			else if (open && strcmp(open, "open") == 0)
				setOpen(true);
		}
	});
	rebuild();
	refreshInterface();
}

void ConsoleWindow::refreshInterface()
{
	audio::Interface *iface = audio::Interface::instance();
	asio::Host *host = asio::Host::instance();
	interface_->setText(iface->isOpen() ? iface->deviceName() : text("Audio.Button"));
	QString line;
	if (!iface->lastError().isEmpty()) {
		line = iface->lastError();
	} else if (iface->driver() == audio::Driver::Asio && host->isOpen()) {
		const double ms = host->bufferFrames() * 1000.0 / host->sampleRate();
		line = text("Asio.Status")
			       .arg(host->driver())
			       .arg(host->inputCount())
			       .arg(host->outputCount())
			       .arg(host->sampleRate() / 1000.0, 0, 'f', 1)
			       .arg(host->bufferFrames())
			       .arg(ms, 0, 'f', 1);
		if (host->listenOutput() >= 0 && !host->listenReady())
			line += QStringLiteral(" · ") + text("Asio.RateNote");
		/* A wrapper driver (ASIO4ALL) set to another device than the interface
		   gives fewer inputs than the interface has: say where to fix it. */
		for (const channels::DeviceInfo &d : channels::devices())
			if (d.channels > host->inputCount()) {
				line += QStringLiteral(" · ") +
					text("Asio.FewerInputs").arg(host->inputCount()).arg(d.name).arg(d.channels);
				break;
			}
	} else if (iface->driver() == audio::Driver::Shared) {
		line = iface->waiting() ? text("Audio.Waiting").arg(iface->deviceName())
					: text("Audio.StatusLine").arg(iface->deviceName()).arg(iface->inputCount());
	} else {
		line = text("Audio.StatusNone");
	}
	/* Anything that would put sound into the stream twice. */
	const QStringList twice = iface->alsoInObs();
	if (!twice.isEmpty())
		line += QStringLiteral(" · ") + text("Audio.Twice").arg(twice.join(QStringLiteral(", ")));
	line += QStringLiteral(" · ") + Console::instance()->listenRouteText();
	status_->setText(line);
	const bool warn = !iface->lastError().isEmpty() || iface->waiting() || !twice.isEmpty();
	status_->setStyleSheet(warn ? QStringLiteral("color: %1;").arg(kYellow.name()) : QString());
}

void openSavedInterface()
{
	config_set_default_int(config(), kSection, kListenKey, -1);
	asio::Host::instance()->setListenOutput(static_cast<int>(config_get_int(config(), kSection, kListenKey)));
	audio::Interface::instance()->openSaved();
}

void ConsoleWindow::scheduleRebuild()
{
	if (rebuildPending_)
		return;
	rebuildPending_ = true;
	QTimer::singleShot(0, this, [this]() {
		rebuildPending_ = false;
		/* A rack drag runs a nested event loop, and the widget being dragged must outlive it:
		   the rebuild waits for the drag to end (dragFinished). */
		if (Automation::instance()->dragActive()) {
			rebuildAfterDrag_ = true;
			return;
		}
		rebuild();
	});
}

void ConsoleWindow::dragFinished()
{
	if (rebuildAfterDrag_) {
		rebuildAfterDrag_ = false;
		scheduleRebuild();
	}
}

/* ---------------------------------------------------------------- DcaWidget */

DcaWidget::DcaWidget(const QString &id, Density density, QWidget *parent) : QFrame(parent), id_(id), density_(density)
{
	setProperty("console", "strip");
	setFixedWidth(stripWidth(density));
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(kGapS, kGapM, kGapS, kGapM);
	layout->setSpacing(kGapS);
	const bool small = density == Density::Small;

	auto *bar = new QFrame(this);
	bar->setFixedHeight(4);
	bar->setStyleSheet(QStringLiteral("background: %1; border-radius: 2px;").arg(kYellow.name()));
	layout->addWidget(bar);

	auto *name = new ElidedLabel(Console::dcaName(id), this);
	name->setProperty("console", "title");
	layout->addWidget(name);
	if (!small) {
		auto *tag = new QLabel(QStringLiteral("DCA"), this);
		tag->setProperty("console", "caption");
		layout->addWidget(tag);
		members_ = new QLabel(this);
		members_->setProperty("console", "caption");
		members_->setWordWrap(true);
		layout->addWidget(members_);
	}
	layout->addStretch(1);

	fader_ = new Fader(this);
	fader_->setAccessibleName(text("Console.DcaFader").arg(Console::dcaName(id)));
	for (const Dca &d : Console::instance()->dcas())
		if (d.id == id)
			fader_->setDb(d.db);
	connect(fader_, &Fader::dbChanged, this, [this](float db) {
		if (refuseIfLocked())
			return;
		Console::instance()->setDcaDb(id_, db);
	});
	layout->addWidget(fader_, 1, Qt::AlignHCenter);
	if (!small) {
		db_ = new QLabel(this);
		db_->setProperty("console", "value");
		db_->setAlignment(Qt::AlignCenter);
		layout->addWidget(db_);

		auto *buttons = new QHBoxLayout();
		buttons->addStretch(1);
		mute_ = stateButton(QStringLiteral("M"), text("Console.DcaMute"), "mute", this);
		connect(mute_, &QPushButton::toggled, this, [this](bool on) {
			if (refuseIfLocked())
				return;
			Console::instance()->setDcaMute(id_, on);
		});
		buttons->addWidget(mute_);
		buttons->addStretch(1);
		layout->addLayout(buttons);
	} else {
		/* Levels only: a dot while the DCA is muted. */
		auto *dots = new QWidget(this);
		dots->setFixedHeight(10);
		auto *dl = new QHBoxLayout(dots);
		dl->setContentsMargins(0, 0, 0, 0);
		dl->addStretch(1);
		muteDot_ = new QLabel(dots);
		muteDot_->setProperty("console", "dot");
		muteDot_->setProperty("dot", "mute");
		muteDot_->setFixedSize(8, 8);
		muteDot_->setAccessibleName(text("Console.Muted"));
		muteDot_->setToolTip(text("Console.Muted"));
		muteDot_->hide();
		dl->addWidget(muteDot_);
		dl->addStretch(1);
		layout->addWidget(dots);
	}
	ticks_ = 0;
	tick();
}

bool DcaWidget::muted() const
{
	for (const Dca &d : Console::instance()->dcas())
		if (d.id == id_)
			return d.mute;
	return false;
}

void DcaWidget::tick()
{
	if (++ticks_ % 6 != 1)
		return;
	Console *c = Console::instance();
	for (const Dca &d : c->dcas()) {
		if (d.id != id_)
			continue;
		if (!fader_->underMouse() || !(QApplication::mouseButtons() & Qt::LeftButton))
			fader_->setDb(d.db);
		if (db_)
			db_->setText(dbText(d.db));
		if (mute_ && mute_->isChecked() != d.mute) {
			const QSignalBlocker block(mute_);
			mute_->setChecked(d.mute);
		}
		if (muteDot_)
			muteDot_->setVisible(d.mute);
	}
	if (members_) {
		const QStringList names = c->dcaMembers(id_);
		members_->setText(text("Console.DcaMembers").arg(names.size()));
		members_->setToolTip(names.join(QStringLiteral(", ")));
	}
}

void ConsoleWindow::rebuild()
{
	if (Automation::instance()->dragActive()) {
		rebuildAfterDrag_ = true;
		return;
	}
	for (StripWidget *w : strips_)
		w->deleteLater();
	strips_.clear();
	for (DcaWidget *w : dcaStrips_)
		w->deleteLater();
	dcaStrips_.clear();
	for (QHBoxLayout *l : {trackGroupLayout_, dcaGroupLayout_, returnGroupLayout_, busLayout_})
		while (QLayoutItem *item = l->takeAt(0))
			delete item;

	Console *c = Console::instance();
	const bool running = c->running();
	empty_->setVisible(!running);
	toolbar_->setEnabled(running);
	if (!running) {
		rack_->setStrip(nullptr);
		return;
	}
	auto add = [this](Kind kind, QHBoxLayout *into) {
		auto &list = Console::instance()->list(kind);
		for (int i = 0; i < static_cast<int>(list.size()); ++i) {
			auto *w = new StripWidget(kind, i, kind == Kind::Out ? Density::Expanded : density_, into->parentWidget());
			connect(w, &StripWidget::picked, this, &ConsoleWindow::select);
			w->setGliding(gliding_);
			strips_.push_back(w);
			into->addWidget(w);
		}
	};
	add(Kind::Track, trackGroupLayout_);
	/* The DCAs that have tracks (by role), after the tracks; then the returns.
	   The outs (the Master) stay pinned on the right. */
	for (const Dca &d : c->dcas()) {
		if (c->dcaMembers(d.id).isEmpty())
			continue;
		auto *w = new DcaWidget(d.id, density_, dcaGroup_);
		dcaStrips_.push_back(w);
		dcaGroupLayout_->addWidget(w);
	}
	add(Kind::Return, returnGroupLayout_);
	add(Kind::Out, busLayout_);
	if (!viewResolved_) {
		/* A saved view that is empty falls back to Tracks (only when the desk first appears). */
		viewResolved_ = true;
		const bool empty = (view_ == View::Dcas && dcaStrips_.empty()) ||
				   (view_ == View::Returns && c->returns().empty());
		if (empty)
			setView(View::Tracks, false);
	}
	applySections();

	/* Keep the selection by id; the first track otherwise. */
	int index = -1;
	auto &l = c->list(selKind_);
	for (int i = 0; i < static_cast<int>(l.size()); ++i)
		if (l[static_cast<size_t>(i)]->id == selId_)
			index = i;
	if (index < 0) {
		selKind_ = c->tracks().empty() ? Kind::Out : Kind::Track;
		index = 0;
	}
	select(selKind_, index);
	applyLock(Protection::instance()->locked());
}

void ConsoleWindow::select(Kind kind, int index)
{
	Strip *s = Console::instance()->strip(kind, index);
	/* Another channel: the last one's device windows go. */
	if ((s ? s->id : QString()) != selId_)
		closeDeviceWindowsNotOf(s);
	selKind_ = kind;
	selId_ = s ? s->id : QString();
	for (StripWidget *w : strips_)
		w->setSelected(w->kind() == kind && w->index() == index);
	rack_->setStrip(s); /* also when it is the same one: the rack itself may have changed */
}

void ConsoleWindow::applyLock(bool locked)
{
	/* Faders, pan, sends, mute and solo stay in reach of a volunteer; the
	   setup (inputs, routing, devices, adding and removing) waits for the PIN. */
	for (StripWidget *w : strips_)
		w->setLocked(locked);
	rack_->setEnabled(!locked);
	setDeviceWindowsEnabled(!locked);
}

void ConsoleWindow::tick()
{
	for (StripWidget *w : strips_)
		w->tick();
	for (DcaWidget *w : dcaStrips_)
		w->tick();
	rack_->tick();
	++ticks_;
	/* A muted or soloed strip in a view you aren't looking at: a mark on that view's button. */
	if (ticks_ % 6 == 0)
		refreshHiddenMarks();
	/* About every 2 s: OBS's own sources can be muted or unmuted elsewhere. */
	if (ticks_ % 60 == 0)
		refreshInterface();
	/* The stem time, a few times a second. */
	if (ticks_ % 8 == 0)
		refreshTransport();
}

void ConsoleWindow::setGliding(bool gliding)
{
	if (gliding == gliding_)
		return;
	gliding_ = gliding;
	for (StripWidget *w : strips_)
		w->setGliding(gliding);
	rack_->setGliding(gliding);
}

void ConsoleWindow::refreshHiddenMarks()
{
	if (!showTracks_)
		return;
	bool muteT = false, soloT = false, muteR = false, soloR = false, muteD = false;
	for (StripWidget *w : strips_) {
		if (w->kind() == Kind::Track) {
			muteT = muteT || w->muted();
			soloT = soloT || w->soloed();
		} else if (w->kind() == Kind::Return) {
			muteR = muteR || w->muted();
			soloR = soloR || w->soloed();
		}
	}
	for (DcaWidget *w : dcaStrips_)
		muteD = muteD || w->muted();
	showTracks_->setMarks(view_ != View::Tracks && muteT, view_ != View::Tracks && soloT);
	showDcas_->setMarks(view_ != View::Dcas && muteD, false);
	showReturns_->setMarks(view_ != View::Returns && muteR, view_ != View::Returns && soloR);
}

void ConsoleWindow::setView(View view, bool save)
{
	view_ = view;
	if (save) {
		const char *id = view == View::Dcas ? "dcas" : view == View::Returns ? "returns" : "tracks";
		config_set_string(config(), kSection, "DeskView", id);
		config_save_safe(config(), "tmp", nullptr);
	}
	ViewButton *b = view == View::Dcas ? showDcas_ : view == View::Returns ? showReturns_ : showTracks_;
	if (!b->isChecked())
		b->setChecked(true);
	applySections();
	Console *c = Console::instance();
	if (!c->running())
		return;
	/* The rack follows the view: the selected return (or the first) in Returns, a track in Tracks. The
	   DCAs have no rack of their own, so it stays on its current strip and plug-in windows stay open. */
	if (view == View::Tracks && selKind_ == Kind::Return && !c->tracks().empty())
		select(Kind::Track, 0);
	else if (view == View::Returns && selKind_ == Kind::Track && !c->returns().empty())
		select(Kind::Return, 0);
	refreshHiddenMarks();
}

void ConsoleWindow::setDensity(Density density, bool save)
{
	const bool changed = density != density_;
	density_ = density;
	if (auto *bar = qobject_cast<AutoMixBar *>(autoBar_))
		bar->setCompact(density == Density::Small);
	if (save) {
		config_set_string(config(), kSection, "Density", densityId(density));
		config_save_safe(config(), "tmp", nullptr);
	}
	if (!changed)
		return;
	layoutRack();
	rebuild();
}

void ConsoleWindow::applySections()
{
	if (!showTracks_)
		return;
	Console *c = Console::instance();
	const int tracks = static_cast<int>(c->tracks().size());
	const int dcas = static_cast<int>(dcaStrips_.size());
	const int returns = static_cast<int>(c->returns().size());
	/* All three buttons stay, even at 0: an empty view must stay reachable. */
	showTracks_->setText(text("Desk.Tracks").arg(tracks));
	showDcas_->setText(text("Desk.Dcas").arg(dcas));
	showReturns_->setText(text("Desk.Returns").arg(returns));
	trackGroup_->setVisible(view_ == View::Tracks && tracks > 0);
	dcaGroup_->setVisible(view_ == View::Dcas && dcas > 0);
	returnGroup_->setVisible(view_ == View::Returns && returns > 0);
	const bool empty = (view_ == View::Tracks && tracks == 0) || (view_ == View::Dcas && dcas == 0) ||
			   (view_ == View::Returns && returns == 0);
	emptyView_->setVisible(empty);
	if (empty) {
		emptyViewText_->setText(text(view_ == View::Tracks ? "Desk.NoTracks"
					     : view_ == View::Dcas ? "Desk.NoDcas"
								   : "Desk.NoReturns"));
		emptyViewAdd_->setVisible(view_ == View::Returns);
	}
	rackPanel_->setVisible(showEffects_->isChecked());
	refreshHiddenMarks();
}

void ViewButton::setMarks(bool mute, bool solo)
{
	if (mute == mute_ && solo == solo_)
		return;
	mute_ = mute;
	solo_ = solo;
	/* The marks are part of what a screen reader hears. */
	QString extra;
	if (solo)
		extra += QStringLiteral(", ") + studiomixer::text("Console.SoloedHidden");
	if (mute)
		extra += QStringLiteral(", ") + studiomixer::text("Console.MutedHidden");
	setAccessibleName(text() + extra);
	update();
}

void ViewButton::paintEvent(QPaintEvent *e)
{
	QPushButton::paintEvent(e);
	if (!mute_ && !solo_)
		return;
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(QPen(kWindow, 1.5));
	qreal x = width() - 7.0;
	if (solo_) {
		p.setBrush(kBlue);
		p.drawEllipse(QPointF(x, 6.0), 4.0, 4.0);
		x -= 9.0;
	}
	if (mute_) {
		p.setBrush(kLive);
		p.drawEllipse(QPointF(x, 6.0), 4.0, 4.0);
	}
}

void ConsoleWindow::updateDockTitle()
{
	QDockWidget *dock = panelDock(kConsoleDockId);
	if (!dock)
		return;
	/* Closing the dock only hides it, and a run goes on: its state shows in the title. */
	const QString base = text("Console.Title");
	dock->setWindowTitle(!isVisible() && !runSummary_.isEmpty() ? base + QStringLiteral(" · ") + runSummary_ : base);
}

void ConsoleWindow::refreshTransport()
{
	if (!transport_)
		return;
	const auto &t = stems::Transport::instance();
	const bool any = t.length() > 0;
	transport_->setVisible(any);
	if (!any)
		return;
	if (play_->isChecked() != t.playing())
		play_->setChecked(t.playing());
	play_->setIcon(icon(t.playing() ? "square" : "play", kText, 14));
	play_->setToolTip(text(t.playing() ? "Stems.Stop" : "Stems.Play"));
	if (loop_->isChecked() != t.loop())
		loop_->setChecked(t.loop());
	auto mmss = [](double s) {
		const int whole = static_cast<int>(s);
		return QStringLiteral("%1:%2").arg(whole / 60).arg(whole % 60, 2, 10, QLatin1Char('0'));
	};
	time_->setText(QStringLiteral("%1 / %2").arg(mmss(t.positionSeconds()), mmss(t.lengthSeconds())));
}

void ConsoleWindow::setOpen(bool open)
{
	if (open)
		Console::instance()->ensureRunning();
	showPanel(kConsoleDockId, this, open, QSize(1180, 760));
	remember();
}

void ConsoleWindow::remember()
{
	if (quitting_)
		return;
	config_set_string(config(), kSection, kOpenKey, isVisible() ? "open" : "closed");
	config_save_safe(config(), "tmp", nullptr);
}

void ConsoleWindow::resizeEvent(QResizeEvent *e)
{
	QWidget::resizeEvent(e);
	layoutRack();
	layoutSections();
}

void ConsoleWindow::layoutRack()
{
	/* Narrow: name chips in a row under the strips. Small: name chips in a
	   slim column beside them. Large enough: each device's full panel beside
	   them. A little give either way, so a size at the edge doesn't flip
	   back and forth. The Small and Compact desks never use the full panels. */
	using Mode = RackView::Mode;
	const Mode now = rack_->mode();
	const int giveW = now == Mode::ChipRow ? 40 : -40;
	const int give = now == Mode::Full ? -40 : 40;
	Mode mode = Mode::Full;
	if (width() < kStackBelowWidth + giveW)
		mode = Mode::ChipRow;
	else if (width() < kFullRackWidth + give || height() < kFullRackHeight + give)
		mode = Mode::ChipColumn;
	if (mode == Mode::Full && density_ != Density::Expanded)
		mode = Mode::ChipColumn;
	if (mode == now && rackPanel_->property("placed").toBool())
		return;
	rackPanel_->setProperty("placed", true);
	rack_->setMode(mode);
	bodyLayout_->setDirection(mode == Mode::ChipRow ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
	if (mode == Mode::ChipColumn) {
		rackPanel_->setFixedWidth(kChipColumn);
	} else {
		rackPanel_->setMinimumWidth(0);
		rackPanel_->setMaximumWidth(QWIDGETSIZE_MAX);
	}
	bodyLayout_->setStretchFactor(rackPanel_, mode == Mode::Full ? 1 : 0);
	bodyLayout_->setAlignment(rackPanel_, mode == Mode::Full ? Qt::AlignTop : Qt::Alignment());
}

void ConsoleWindow::layoutSections()
{
	if (!viewBox_ || !sectionTop_ || !autoBar_)
		return;
	/* The Auto group (style, Autopilot, Copilot, the pill and its buttons) reserves its own width, so the
	   row never jumps with a message. A narrow dock moves the view buttons to a second row first, then the
	   Auto group (whose pill also gives way in a still narrower one). */
	const int autoWidth = autoBar_->sizeHint().width();
	const int rowWithAll = viewBox_->sizeHint().width() + showEffects_->sizeHint().width() + autoWidth + 40;
	const int rowWithoutView = showEffects_->sizeHint().width() + autoWidth + 40;
	const int level = width() >= rowWithAll ? 0 : width() >= rowWithoutView ? 1 : 2;
	if (level == sectionLevel_)
		return;
	sectionLevel_ = level;
	sectionTop_->removeWidget(viewBox_);
	sectionTop_->removeWidget(autoBar_);
	while (QLayoutItem *item = sectionBottom_->takeAt(0))
		delete item; /* the widgets stay: only their layout items go */
	if (level != 1)
		sectionTop_->insertWidget(0, viewBox_);
	if (level != 2)
		sectionTop_->addWidget(autoBar_);
	if (level == 1) {
		sectionBottom_->addWidget(viewBox_);
		sectionBottom_->addStretch(1);
	} else if (level == 2) {
		sectionBottom_->addWidget(autoBar_);
		sectionBottom_->addStretch(1);
	}
	sectionBottomRow_->setVisible(level != 0);
}

void ConsoleWindow::showEvent(QShowEvent *e)
{
	QWidget::showEvent(e);
	if (!Hub::instance()->minimized())
		timer_.start();
	emit openChanged(true);
	updateDockTitle();
	layoutSections();
}

void ConsoleWindow::hideEvent(QHideEvent *e)
{
	QWidget::hideEvent(e);
	timer_.stop();
	/* OBS is closing: this hide comes from the panel dock's own destructor, so the dock (and what listens
	   to openChanged) is half gone. Nothing to show or remember any more. */
	if (quitting_)
		return;
	emit openChanged(false);
	updateDockTitle();
	/* Its panel was closed (or hidden behind a tab). */
	QTimer::singleShot(0, this, [this]() { remember(); });
}

void initConsoleWindow()
{
	addPanelDock(kConsoleDockId, "Console.Title", ConsoleWindow::instance());
}

} // namespace studiomixer::console
