/*
Studio Mixer: the Auto Mix controls on the Sound Desk's section bar.

  Auto [ Off | Copilot | Autopilot ]  one three-way switch, saved as
               StudioMixer/AutoMode ("off", "copilot" or "autopilot"; the
               default is "copilot"; the old CopilotOn is migrated once).
               Copilot is the assistant: it catches a surge or a voice alone
               and gives the level back to the fader (copilot.py --role
               assist). Autopilot is the sound engineer: it keeps the mix on
               the style's benchmarks until it is switched off (copilot.py
               --role autopilot --live-fix).
  Style ▾      the mix style, and "Use my own mix as the benchmark…"
  the status   one line (the pill): what Auto Mix is doing, in plain words;
               click it for the activity list, where each change has its Undo
               (the only Undo), and for "Remember for <singer>".
  ⋯            Start again from scratch… (Full / Build: rehearsal only),
               Fix the tone now (Autopilot only), Remember for <singer>.

Switching to Autopilot (plan §0.2): racks on the tracks, it takes the mix over
at once; no racks and not live, it sets the desk up by itself, with no
question (automix.py --mode start --learn 20 --apply: the start-up order G7),
then the runner takes over; no racks and live, it takes over and never builds.
Any start from scratch ends with the Autopilot runner on. After OBS restarts
with AutoMixBar's AutoMode=autopilot it takes over again, never rebuilds.
While the Autopilot or the Copilot is on, tracks with no label are counted in
the status line ("Needs you: label N tracks"), never blocking.

Labelling a track (the strip's icon, its menu, or the tick on a suggestion) can
give it a starting sound: roleSet decides (label-logic.hpp: planLabelPreset).

All of it runs the Auto Mix tools (tools/automix, shipped in the plug-in's
data folder as automix/) with Python, through obs-websocket: the port and
password come from obs-websocket's own settings, and the password reaches
the tool in its environment, never on its command line. The tools print
`@progress {json}` lines; the desk reads them a whole line at a time and
hands them to Automation::reportProgress, which the status line listens to.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "label-logic.hpp"

#include <QElapsedTimer>
#include <QDateTime>
#include <QList>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QWidget>

#include <cstdint>

class QAbstractButton;
class QBoxLayout;
class QFrame;
class QHBoxLayout;
class QLabel;
class QMessageBox;
class QResizeEvent;
class QVBoxLayout;
class QProgressBar;
class QPushButton;

namespace studiomixer::console {

class StatusPill;

/* The AutoMode to use at start: the saved one, else the old CopilotOn migrated (false: off, true or never set: copilot). */
QString resolveAutoMode(const QString &savedMode, bool hasLegacy, bool legacyOn);

class AutoMixBar : public QWidget {
	Q_OBJECT

public:
	explicit AutoMixBar(QWidget *parent);
	~AutoMixBar() override;
	/* The desk's bar, if it exists (the strip menu's "Sounds…" uses it). */
	static AutoMixBar *instance();
	/* "off", "copilot" or "autopilot" (the saved choice): the strips label their automatic gain A or C by it. */
	static QString currentMode();
	/* True while the engine runs the Autopilot's profile (not the Copilot's): the strips label their automatic
	   gain A or C by what is running, not by the saved choice. */
	static bool runningAutopilot();
	/* The Small desk size: a shorter bar (no "Auto:" label, the style without its prefix). */
	void setCompact(bool compact);

	/* "Sounds…" (plan §8b.2): tell Auto Mix what you hear on a strip. word is
	   one of boxy, phone, muddy, harsh, dull, boomy, wet, dry, buried, loud;
	   amount is "bit" or "clearly". */
	void adjustByEar(const QString &stripId, const QString &word, const QString &amount);
	/* A run is going (Stop is on offer), for the window's own use. */
	bool running() const;

	/* A track was given a role (the picker, the menu or an Accept): its starting sound, by plan §3.2. Rack
	   empty and not live: the user's saved sound for the role ("role-<role>" in the preset store) after one
	   question, else the shipped one (automix.py --mode preset --track <id> --apply); a rack with effects:
	   asks "Replace your effects?" (no is the default); live: only the label, and a needs-you line. */
	static void roleSet(const QString &stripId, const QString &role);
	/* "Remember my sound for <role>": the track's rack saved as "role-<role>" (asks before replacing one). */
	static void rememberSound(const QString &stripId);

	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;

signals:
	/* The bar's wanted width changed (a longer style name, a button shown): the window lays its sections out again. */
	void contentChanged();
	/* What to add to the dock's title while a run is going or waits for you
	   (the dock may be hidden); "" when there is nothing to say. */
	void summaryChanged(const QString &summary);

protected:
	void resizeEvent(QResizeEvent *e) override;

private slots:
	/* The websocket's AdjustByEar request (Automation::adjustByEarRequested). */
	void onAdjustByEar(QString strip, QString word, QString amount);
	void onProgress(QString kind, QString text, double fraction, QString state, bool undo);
	void onRunChanged();

private:
	struct Msg {
		bool valid = false;
		QString kind, text, state;
		double fraction = -1.0;
		bool undo = false;
		/* The Undo offer belongs to this entry of the Automation's stack (0 until it is seen there). */
		uint64_t undoId = 0;
		QString remember; /* the singer a "Remember for …" button is offered for */
		/* The Stop button is offered only for a run of the tools; a move that waits is not one. */
		bool stoppable() const { return kind != QLatin1String("move"); }
	};
	struct HistoryRow {
		QDateTime when;
		QString text, state;
	};
	/* The popover's widgets, made once and updated in place (so a focused button stays focused). */
	struct Popover {
		QPointer<QLabel> title, who;
		QPointer<QProgressBar> bar;
		QPointer<QPushButton> stop, remember;
		QPointer<QWidget> list;
		QString listSignature;
	};

	/* "full" or "build": mixing from scratch (rehearsal only: never while OBS is live). */
	void runAutopilot(const QString &mode);
	void startAutopilot(const QString &mode);
	/* The switch: a click on a mode (the start logic of plan §2.3), and the saved choice behind it. */
	void selectMode(const QString &mode);
	void applyMode(const QString &mode);
	void saveMode(const QString &mode);
	void fixToneNow();
	void syncSwitch();
	/* One line to the running runner's stdin (tweak-now, style <name>, targets <path>|-): false if none runs. */
	bool tellRunner(const QString &command);
	/* "Try again" after the runner failed. */
	void retryRunner();
	/* A click on Autopilot that waited for another run: apply the start table once that run is over. */
	void checkPending();
	/* The advice "set up the desk at rehearsal" is a standing needs-you item until racks appear. */
	void setNeedsSetup(bool needs);
	/* Tracks with no role while the Autopilot or the Copilot is on (they are left alone). */
	bool labelAdviceOn() const;
	int unlabelledTracks() const;
	/* The starting sound of a labelled track: the shipped one (a tool run) or the saved one (a rack preset). */
	void runShippedPreset(const QString &stripId, bool replace = false);
	void afterDeskRun(QProcess *p, int code, QProcess::ExitStatus status, bool wasStart);
	void startSound(const QString &stripId, const QString &role, bool saved, bool replace);
	void askSavedSound(const QString &stripId, const QString &role);
	void askReplaceEffects(const QString &stripId, const QString &role, bool saved);
	/* Narrow dock: the status line and its buttons wrap to a second row. */
	void updateWrap();
	int fullWidth() const;
	void reserveStyleWidth();
	bool wantRunner() const { return mode_ != QLatin1String("off"); }
	/* The runner process behind Copilot and Autopilot (copilot.py --role …). */
	void startCopilot();
	void stopCopilot();
	void copilotEnded(int code, QProcess::ExitStatus status);
	/* A tool process: python <script> <args>, its progress to the pill. */
	QProcess *start(const QStringList &args, const QString &what, const QString &kind, bool takesStyle = true);
	void say(const QString &kind, const QString &text, const QString &state, bool undo = false);
	QString handleLine(const QString &line, bool *sawProgress, bool *sawTerminal);
	void stopRun();
	void openWebsocketSettings();
	void undoRun(int index);
	/* The offer's own entry in the Automation's undo stack, by id (-1 if it is gone). */
	static int undoIndexOf(uint64_t id);
	/* The Undo offer of the message shown goes when its entry is gone or the desk is busy. */
	void syncUndoOffer();
	void rememberFix();
	void refresh();
	void refreshPill();
	void announce(const QString &text);
	void openPopover();
	void buildPopover();
	void updatePopover();
	QString style() const;
	QString summary() const;
	/* What the status line says when nothing else does: by mode, and whether the desk is up. */
	QString idleText() const;

	QPushButton *style_ = nullptr;
	QLabel *label_ = nullptr;
	QVBoxLayout *outer_ = nullptr;
	QHBoxLayout *row1_ = nullptr, *row2_ = nullptr;
	bool wrapped_ = false;
	bool compact_ = false;
	QWidget *modeBox_ = nullptr;
	QAbstractButton *modeButtons_[3] = {};
	QPushButton *more_ = nullptr;
	QAction *startAgainAction_ = nullptr, *fixToneAction_ = nullptr, *rememberAction_ = nullptr;
	StatusPill *pill_ = nullptr;
	QPushButton *action_ = nullptr;   /* Stop, or Try again */
	bool actionIsRetry_ = false;
	/* OBS's WebSocket server is off: the bar's button opens its settings (one tick to turn it on). */
	bool websocketOff_ = false;
	QPushButton *close_ = nullptr;
	QPointer<QFrame> popover_;
	Popover pop_;
	int lastWidth_ = 0;
	int progressCount_ = 0; /* every message seen (undoRun tells whether the desk answered) */
	bool copilotFailed_ = false;
	QPointer<QProcess> autopilotRun_;
	QPointer<QProcess> copilotRun_;
	QString mode_ = QStringLiteral("copilot");
	/* Autopilot took over without racks while live: the status line says to set the desk up at rehearsal. */
	bool needsSetup_ = false;
	/* The mode the switch was on before a start from scratch: Stop on that run goes back to it. */
	QString modeBeforeStart_;
	/* Autopilot was clicked while another run was busy: it starts when that run is over. */
	bool pendingAutopilot_ = false;
	QTimer pendingTimer_;
	/* Tracks with no role, as the status line last counted them. */
	int unlabelled_ = 0;
	/* The next runner start also asks for one tone step at once (--tweak-now). */
	bool tweakOnce_ = false;
	/* The singer "Remember for …" is offered for (kept after the message closes, for the ⋯ menu). */
	QString rememberFor_;
	bool copilotStopping_ = false;
	QElapsedTimer runnerClock_; /* since the runner last started */
	int copilotTries_ = 0;
	QTimer copilotRetry_;
	QTimer closeTimer_;
	/* A message of a run, and the Copilot's own chip. */
	Msg run_, chip_;
	QString lastRemember_;
	QList<HistoryRow> history_;
	QString lastSummary_;
	QString lastAlert_;
};

} // namespace studiomixer::console
