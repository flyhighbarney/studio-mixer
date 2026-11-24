/*
Studio Mixer: the Mixing Console window. Channel strips in a row (audio
tracks, then returns, then outputs with the Master last), each with input,
output, sends, pan, fader and meter, mute and solo; below, the selected
strip's rack. Opened from the top bar's Console button.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "console.hpp"
#include "device-view.hpp"
#include "widgets.hpp"
#include "../mixer-style.hpp"

#include <QFrame>
#include <QLabel>
#include <QPointer>
#include <QTimer>
#include <QWidget>

class QBoxLayout;
class QHBoxLayout;
class QScrollArea;

namespace studiomixer::console {

/* A strip's From or To button: a menu button that shortens its text with
   "…" to fit, keeping the whole text as its tooltip. */
class RouteButton : public MenuButton {
public:
	explicit RouteButton(QWidget *parent) : MenuButton(parent) {}
	void setFullText(const QString &full);

protected:
	void resizeEvent(QResizeEvent *event) override;

private:
	void fit();
	QString full_;
};

class StripWidget : public QFrame {
	Q_OBJECT

public:
	StripWidget(Kind kind, int index, QWidget *parent);
	void tick();
	void setSelected(bool selected);
	void setLocked(bool locked);
	Kind kind() const { return kind_; }
	int index() const { return index_; }

signals:
	void picked(Kind kind, int index);

protected:
	void mousePressEvent(QMouseEvent *) override;
	void contextMenuEvent(QContextMenuEvent *) override;

private:
	Strip *strip() const;
	void showInputMenu();
	void showOutputMenu();
	void startRename();
	QString inputText() const;
	QString outputText() const;

	Kind kind_;
	int index_;
	QLabel *name_ = nullptr;
	RouteButton *input_ = nullptr;
	RouteButton *output_ = nullptr;
	Fader *fader_ = nullptr;
	QLabel *db_ = nullptr;
	QPushButton *mute_ = nullptr;
	QPushButton *solo_ = nullptr;
	QPushButton *monitor_ = nullptr;
	std::vector<Knob *> sends_;
	Knob *pan_ = nullptr;
	int ticks_ = 0;
};

class ConsoleWindow : public QWidget {
	Q_OBJECT

public:
	static ConsoleWindow *instance();
	/* The window if it exists, never a new one (OBS may be closing). */
	static ConsoleWindow *existing();
	bool isOpen() const { return isVisible(); }
	void setOpen(bool open);

signals:
	void openChanged(bool open);

protected:
	void showEvent(QShowEvent *) override;
	void resizeEvent(QResizeEvent *) override;
	void hideEvent(QHideEvent *) override;

private:
	explicit ConsoleWindow(QWidget *parent);
	void rebuild();
	void scheduleRebuild();
	void select(Kind kind, int index);
	void tick();
	void applyLock(bool locked);
	void remember();
	/* The audio interface's name and state, and where Listen goes. */
	void refreshInterface();

	QWidget *toolbar_;
	MenuButton *interface_ = nullptr;
	QLabel *status_ = nullptr;
	QLabel *empty_;
	QScrollArea *tracksScroll_;
	QWidget *tracksRow_;
	QHBoxLayout *tracksLayout_;
	QWidget *busRow_;
	QHBoxLayout *busLayout_;
	RackView *rack_;
	QBoxLayout *bodyLayout_ = nullptr;
	QWidget *rackPanel_ = nullptr;
	std::vector<StripWidget *> strips_;
	Kind selKind_ = Kind::Track;
	QString selId_;
	QTimer timer_;
	bool rebuildPending_ = false;
	bool quitting_ = false;
	int ticks_ = 0;
};

void initConsoleWindow();
/* Opens the audio interface saved in OBS's settings (once OBS has loaded). */
void openSavedInterface();

} // namespace studiomixer::console
