/*
Studio Mixer: the mixing console window.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "console-window.hpp"

#include "../asio/asio-host.hpp"
#include "../interface/audio-interface.hpp"
#include "../interface/audio-settings.hpp"
#include "../wasapi/channel-capture.hpp"
#include "../mixer-style.hpp"
#include "../hub.hpp"
#include "../panel-docks.hpp"
#include "../presets/preset-menu.hpp"
#include "../protection.hpp"

#include <QApplication>
#include <QCloseEvent>
#include <QColorDialog>
#include <QContextMenuEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QScrollArea>
#include <QVBoxLayout>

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

StripWidget::StripWidget(Kind kind, int index, QWidget *parent) : QFrame(parent), kind_(kind), index_(index)
{
	Strip *s = strip();
	setProperty("console", "strip");
	setFixedWidth(kStripWidth);
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(kGapS, kGapM, kGapS, kGapM);
	layout->setSpacing(kGapS);

	auto *bar = new QFrame(this);
	bar->setFixedHeight(4);
	bar->setStyleSheet(QStringLiteral("background: %1; border-radius: 2px;").arg(s->color.name()));
	layout->addWidget(bar);

	name_ = new QLabel(s->name, this);
	name_->setProperty("console", "title");
	name_->setToolTip(text("Console.StripTip"));
	layout->addWidget(name_);

	if (kind == Kind::Track) {
		input_ = new RouteButton(this);
		input_->setProperty("console", "route");
		input_->setFullText(inputText());
		input_->setFocusPolicy(Qt::TabFocus);
		input_->setAccessibleName(text("Console.Input"));
		connect(input_, &QPushButton::clicked, this, &StripWidget::showInputMenu);
		layout->addWidget(input_);
	}
	if (kind != Kind::Out) {
		output_ = new RouteButton(this);
		output_->setProperty("console", "route");
		output_->setFullText(outputText());
		output_->setFocusPolicy(Qt::TabFocus);
		output_->setAccessibleName(text("Console.Output"));
		connect(output_, &QPushButton::clicked, this, &StripWidget::showOutputMenu);
		layout->addWidget(output_);
	} else {
		auto *to = new QLabel(text("Console.ToObs"), this);
		to->setProperty("console", "caption");
		to->setToolTip(text("Console.ToObsTip"));
		to->setWordWrap(true);
		layout->addWidget(to);
	}

	if (kind == Kind::Track) {
		const int nRet = static_cast<int>(Console::instance()->returns().size());
		auto *sends = new QHBoxLayout();
		sends->setSpacing(0);
		for (int r = 0; r < nRet && r < kMaxReturns; ++r) {
			auto *k = new Knob(sendInfo(r), this);
			k->setFixedSize(48, 58);
			k->setColor(kMuted);
			k->setAccessibleName(text("Console.SendTo").arg(QChar('A' + r)));
			k->setValue(s->state->send[static_cast<size_t>(r)].load());
			connect(k, &Knob::valueChanged, this, [this, r](double v) {
				if (Strip *st = strip()) {
					st->state->send[static_cast<size_t>(r)] = static_cast<float>(v);
					Console::instance()->touched();
				}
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
	}
	if (kind != Kind::Out) {
		pan_ = new Knob(kPan, this);
		pan_->setValue(s->state->pan.load() * 100.0);
		connect(pan_, &Knob::valueChanged, this, [this](double v) {
			if (Strip *st = strip()) {
				st->state->pan = static_cast<float>(v / 100.0);
				Console::instance()->touched();
			}
		});
		layout->addWidget(pan_, 0, Qt::AlignHCenter);
	}

	fader_ = new Fader(this);
	fader_->setDb(kind == Kind::Out ? Console::instance()->outVolumeDb(s) : s->state->volumeDb.load());
	connect(fader_, &Fader::dbChanged, this, [this](float db) {
		Strip *st = strip();
		if (!st)
			return;
		if (kind_ == Kind::Out)
			Console::instance()->setOutVolumeDb(st, db);
		else
			st->state->volumeDb = db;
		Console::instance()->touched();
	});
	layout->addWidget(fader_, 1, Qt::AlignHCenter);
	db_ = new QLabel(this);
	db_->setProperty("console", "value");
	db_->setAlignment(Qt::AlignCenter);
	layout->addWidget(db_);

	auto *buttons = new QHBoxLayout();
	buttons->setSpacing(8);
	buttons->addStretch(1);
	mute_ = stateButton(QStringLiteral("M"), text("Console.Mute"), "mute", this);
	mute_->setChecked(kind == Kind::Out ? Console::instance()->outMuted(s) : s->state->mute.load());
	connect(mute_, &QPushButton::toggled, this, [this](bool on) {
		Strip *st = strip();
		if (!st)
			return;
		if (kind_ == Kind::Out)
			Console::instance()->setOutMuted(st, on);
		else
			st->state->mute = on;
		Console::instance()->touched();
	});
	buttons->addWidget(mute_);
	if (kind != Kind::Out) {
		solo_ = stateButton(QStringLiteral("S"), text("Console.Solo"), "solo", this);
		solo_->setChecked(s->state->solo.load());
		connect(solo_, &QPushButton::toggled, this, [this](bool on) {
			if (Strip *st = strip()) {
				st->state->solo = on;
				Console::instance()->touched();
			}
		});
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

Strip *StripWidget::strip() const
{
	return Console::instance()->strip(kind_, index_);
}

QString StripWidget::inputText() const
{
	const Strip *s = strip();
	if (!s || s->input.type == Input::None)
		return text("Console.FromNamed").arg(text("Console.NoInput"));
	/* An interface channel names its own channels. */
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
	menu.popup(menuPos(input_));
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
				output_->setFullText(outputText());
				Console::instance()->touched();
			}
		});
	}
	menu.popup(menuPos(output_));
}

void StripWidget::startRename()
{
	if (refuseIfLocked())
		return;
	auto *edit = new QLineEdit(name_->text(), this);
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
	if (kind_ == Kind::Track) {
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
	if (++ticks_ % 6 != 0)
		return;
	/* Values that change elsewhere (OBS's mixer for outs). */
	const float db = kind_ == Kind::Out ? Console::instance()->outVolumeDb(s) : s->state->volumeDb.load();
	if (!fader_->underMouse() || !(QApplication::mouseButtons() & Qt::LeftButton))
		fader_->setDb(db);
	db_->setText(dbText(db));
	const bool muted = kind_ == Kind::Out ? Console::instance()->outMuted(s) : s->state->mute.load();
	if (mute_->isChecked() != muted) {
		const QSignalBlocker block(mute_);
		mute_->setChecked(muted);
	}
	if (monitor_) {
		const bool cue = Console::instance()->outMonitored(s);
		if (monitor_->isChecked() != cue) {
			const QSignalBlocker block(monitor_);
			monitor_->setChecked(cue);
		}
	}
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
	tracksLayout_->setSpacing(6);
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
		rebuild();
	});
}

void ConsoleWindow::rebuild()
{
	for (StripWidget *w : strips_)
		w->deleteLater();
	strips_.clear();
	while (QLayoutItem *item = tracksLayout_->takeAt(0))
		delete item;
	while (QLayoutItem *item = busLayout_->takeAt(0))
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
			auto *w = new StripWidget(kind, i, into->parentWidget());
			connect(w, &StripWidget::picked, this, &ConsoleWindow::select);
			strips_.push_back(w);
			into->addWidget(w);
		}
	};
	add(Kind::Track, tracksLayout_);
	tracksLayout_->addStretch(1);
	add(Kind::Return, busLayout_);
	add(Kind::Out, busLayout_);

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
	if (rack_->strip() != s)
		rack_->setStrip(s);
	else
		rack_->setStrip(s); /* the rack itself may have changed */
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
	rack_->tick();
	/* About every 2 s: OBS's own sources can be muted or unmuted elsewhere. */
	if (++ticks_ % 60 == 0)
		refreshInterface();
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
	/* Narrow: name chips in a row under the strips. Small: name chips in a
	   slim column beside them. Large enough: each device's full panel beside
	   them. A little give either way, so a size at the edge doesn't flip
	   back and forth. */
	using Mode = RackView::Mode;
	const Mode now = rack_->mode();
	const int giveW = now == Mode::ChipRow ? 40 : -40;
	const int give = now == Mode::Full ? -40 : 40;
	Mode mode = Mode::Full;
	if (width() < kStackBelowWidth + giveW)
		mode = Mode::ChipRow;
	else if (width() < kFullRackWidth + give || height() < kFullRackHeight + give)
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

void ConsoleWindow::showEvent(QShowEvent *e)
{
	QWidget::showEvent(e);
	if (!Hub::instance()->minimized())
		timer_.start();
	emit openChanged(true);
}

void ConsoleWindow::hideEvent(QHideEvent *e)
{
	QWidget::hideEvent(e);
	timer_.stop();
	emit openChanged(false);
	/* Its panel was closed (or hidden behind a tab). */
	QTimer::singleShot(0, this, [this]() { remember(); });
}

void initConsoleWindow()
{
	addPanelDock(kConsoleDockId, "Console.Title", ConsoleWindow::instance());
}

} // namespace studiomixer::console
