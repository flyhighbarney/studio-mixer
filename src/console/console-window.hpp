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
class QButtonGroup;
class QHBoxLayout;
class QScrollArea;
class QVBoxLayout;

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
	StripWidget(Kind kind, int index, Density density, QWidget *parent);
	void tick();
	/* A glide is running somewhere: the fader, pan and sends refresh every
	   tick meanwhile (every 200 ms with reduced motion), and the screen
	   reader's words follow when it ends. */
	void setGliding(bool gliding);
	/* The strip is muted or soloed (hidden views' marks). */
	bool muted() const;
	bool soloed() const;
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
	void showSends();
	void startRename();
	void startSinger();
	/* A role chosen from the picker, the menu or an Accept: the label changes, then the starting sound
	   (AutoMixBar::roleSet decides what, and asks first where it must). */
	void chooseRole(const QString &id);
	QString inputText() const;
	QString outputText() const;
	/* The operator's hands on a control: written through the console's one
	   path, then reported, so an Auto Mix run leaves it alone (plan S3). */
	void byHand(Control control, float value);
	/* Reads every value from the strip; announce false is a glide's step. */
	void refreshValues(bool announce);

	Kind kind_;
	int index_;
	Density density_;
	bool gliding_ = false;
	ElidedLabel *name_ = nullptr;
	QPushButton *muteDot_ = nullptr; /* Small: a dot only while muted or soloed; clicking it clears */
	QPushButton *soloDot_ = nullptr;
	QPushButton *sendsButton_ = nullptr; /* Compact: the sends behind a popup */
	QPointer<QFrame> sendsPopup_;
	RoleLabel *role_ = nullptr; /* the role's icon button; "?" without a role (tracks and returns) */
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

/* A DCA strip: one fader and mute over its member tracks (by role). It
   shows how many tracks it holds; the tracks' own faders don't move. */
class DcaWidget : public QFrame {
	Q_OBJECT

public:
	DcaWidget(const QString &id, Density density, QWidget *parent);
	void tick();
	QString id() const { return id_; }
	bool muted() const;

private:
	QString id_;
	Density density_;
	QLabel *muteDot_ = nullptr;
	QLabel *members_ = nullptr;
	Fader *fader_ = nullptr;
	QLabel *db_ = nullptr;
	QPushButton *mute_ = nullptr;
	int ticks_ = 0;
};

/* A view button on the section bar: a mark (a red dot for a muted strip, a
   blue one for a soloed strip) shows on it while such a strip is hidden in
   another view (plan §6: a hidden solo is a live mistake). */
class ViewButton : public QPushButton {
public:
	explicit ViewButton(QWidget *parent) : QPushButton(parent) {}
	void setMarks(bool mute, bool solo);

protected:
	void paintEvent(QPaintEvent *) override;

private:
	bool mute_ = false, solo_ = false;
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
	/* One view at a time (plan §6), and the size of the strips (§7). */
	enum class View { Tracks, Dcas, Returns };
	void setView(View view, bool save);
	void setDensity(Density density, bool save);
	void refreshHiddenMarks();
	/* A glide began or ended somewhere on the desk. */
	void setGliding(bool gliding);
	/* The rack's chips or panels, by the window's size and the density. */
	void layoutRack();
	/* The view and size buttons sit beside Effects, or in a second row. */
	void layoutSections();
	/* A rack drag ended: a rebuild held back during it may go ahead. */
	void dragFinished();
	/* The dock's title shows a run's state while the dock is hidden. */
	void updateDockTitle();
	/* The audio interface's name and state, and where Listen goes. */
	void refreshInterface();
	/* The stem transport: shown with stems on the desk; play state and time. */
	void refreshTransport();
	/* The section bar's choices: which groups of strips show, and the effects. */
	void applySections();

	QWidget *toolbar_;
	QWidget *transport_ = nullptr;
	QPushButton *toStart_ = nullptr;
	QPushButton *play_ = nullptr;
	QPushButton *loop_ = nullptr;
	QLabel *time_ = nullptr;
	MenuButton *interface_ = nullptr;
	QLabel *status_ = nullptr;
	QLabel *empty_;
	QScrollArea *tracksScroll_;
	QWidget *tracksRow_;
	QHBoxLayout *tracksLayout_; /* the groups below, side by side, scrolling */
	/* Groups in the scrolling row: tracks, then DCAs, then returns (each
	   can be hidden from the section bar); the outs stay pinned on the right. */
	QWidget *trackGroup_ = nullptr, *dcaGroup_ = nullptr, *returnGroup_ = nullptr;
	QHBoxLayout *trackGroupLayout_ = nullptr, *dcaGroupLayout_ = nullptr, *returnGroupLayout_ = nullptr;
	ViewButton *showTracks_ = nullptr, *showDcas_ = nullptr, *showReturns_ = nullptr;
	QPushButton *showEffects_ = nullptr;
	QPushButton *densityButtons_[3] = {nullptr, nullptr, nullptr};
	QWidget *viewBox_ = nullptr;
	QHBoxLayout *sectionTop_ = nullptr, *sectionBottom_ = nullptr;
	QWidget *sectionBottomRow_ = nullptr;
	QWidget *autoBar_ = nullptr;
	/* 0: everything on one row; 1: the view buttons on a second row; 2: the Auto group on it instead. */
	int sectionLevel_ = -1;
	QWidget *emptyView_ = nullptr;
	QLabel *emptyViewText_ = nullptr;
	QPushButton *emptyViewAdd_ = nullptr;
	View view_ = View::Tracks;
	bool viewResolved_ = false;
	Density density_ = Density::Expanded;
	bool gliding_ = false;
	bool rebuildAfterDrag_ = false;
	QString runSummary_;
	QWidget *busRow_;
	QHBoxLayout *busLayout_;
	RackView *rack_;
	QBoxLayout *bodyLayout_ = nullptr;
	QWidget *rackPanel_ = nullptr;
	std::vector<StripWidget *> strips_;
	std::vector<DcaWidget *> dcaStrips_;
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
