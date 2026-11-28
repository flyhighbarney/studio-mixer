/*
Studio Mixer: Auto Mix runs on the desk. A run (the Autopilot, the Copilot's
live fix, "Sounds…", an Undo) holds a lease, writes through one checked plan,
and leaves a journal so it can be undone without touching anything else.
Plan: docs/AUTO_MIX_DESIGN.md, rules S2-S7.
UI thread only, except where noted.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QDateTime>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <vector>

#include "../dsp/device.hpp"

namespace studiomixer::console {

struct Strip;

/* One change of a plan. `what` is "volume", "pan", "send" (with `send`),
   "param" (with `device` and `param`, the parameter id) or "on" (with
   `device`; value 0 or 1). `ramp` and `start` are in seconds: an item starts
   `start` seconds after the plan is applied and glides over `ramp`. */
struct PlanItem {
	QString strip; /* the strip's id */
	QString what;
	int send = -1;
	int device = -1;
	QString param;
	double value = 0.0;
	double ramp = 0.0;
	double start = 0.0;
};

/* One control as a run left it, for Undo. */
struct JournalEntry {
	PlanItem item;    /* what was written (value = after) */
	double before = 0.0;
	QString label;    /* shown when Undo skips it: "Keys: EQ band 3 gain" */
	/* Added by automation.cpp: which effect and parameter it was (an effect that has left the rack is
	   skipped), the control's operator generation when it was written (a touch since makes Undo skip
	   it), and when its ramp settles (milliseconds since the epoch; Undo within it ignores the value
	   check). */
	std::weak_ptr<dsp::Device> device;
	size_t param = 0;
	uint32_t gen = 0;
	qint64 settleMs = 0;
};

/* One run that can be undone. */
struct UndoEntry {
	uint64_t id = 0;
	QString label;  /* "Tweak live", "Sam: Boxy, a bit" */
	QString client; /* "desk", or the websocket client's name */
	QDateTime when;
	QString collection; /* the scene collection it belongs to */
	std::vector<JournalEntry> journal;
};

class Automation : public QObject {
	Q_OBJECT

public:
	static Automation *instance();

	/* Leases (S6). kind: "build", "tweak", "copilot-fix", "sounds", "undo".
	   0 (and why) when another run holds the desk or the console isn't
	   running. A lease expires after 15 s without a heartbeat. */
	uint64_t beginRun(const QString &client, const QString &kind, QString *why);
	bool heartbeat(uint64_t token);
	void endRun(uint64_t token);
	/* EndRun from a client: items of the plan not started yet are NOT dropped. With some pending the run
	   keeps its lease (no heartbeat needed) until the last batch has committed, then ends by itself, and
	   no new plan is accepted. Returns the number of items still pending (0: the run ended now), or -1
	   when the token isn't the current run. */
	int endRunPending(uint64_t token);
	/* The run has been ended by its client but still has staged items to commit. */
	bool ending() const { return ending_; }
	bool valid(uint64_t token) const;
	/* Revokes the current run (Stop, a collection switch, the desk stopping,
	   an operator rack edit) and cancels the items not started yet. With
	   undoApplied (the default: this is the Stop button) what the run already
	   did is undone, ramped; the automatic revocations (a collection switch,
	   a rack edit, a lapsed lease) pass false and leave it for the Undo stack. */
	void revoke(const QString &reason, bool undoApplied = true);
	/* The same, spelled for the Stop button. */
	void stop() { revoke(QStringLiteral("Stopped"), true); }
	/* The desk stopped the process that holds this run (the Copilot/Autopilot runner, on a mode change or Off):
	   its lease ends now, quietly, keeping what it applied, instead of timing out 15 s later as "went quiet". */
	void releaseFor(const QString &client);
	/* The operator said yes to mixing from scratch while OBS is live (the
	   dialog of plan 5.3): the next "build" run may start while live (one
	   shot, valid for 2 minutes). A websocket client can't call this. */
	void confirmLiveBuild();
	bool busy() const;
	QString runKind() const;
	QString runClient() const;

	/* Checks the whole plan first (S2, S5), then journals and commits it in
	   one go on this thread, each item at its start time. live: the live
	   limits (plan §3.2) and no latency parameters (S9); kind "sounds" uses
	   the request limits (§8b.2). False (and why) changes nothing. Controls
	   the operator touched during this run are skipped and named. */
	bool applyPlan(uint64_t token, const std::vector<PlanItem> &items, const QString &label, bool live,
		       QString *why, QStringList *skipped);
	/* Items of the current plan not started yet (a Stop cancels them). */
	int pendingItems() const;

	/* The Undo stack (5 per scene collection), newest first. */
	const QList<UndoEntry> &undoStack() const { return undo_; }
	/* Replays entry i backwards as one ramped plan; skips (and names)
	   controls whose value is no longer the run's "after". */
	bool undo(int index, QStringList *skipped, QString *why);

	/* A drag is running (rack drag and drop): structural remote requests wait. */
	bool dragActive() const { return drag_; }
	void setDragActive(bool on) { drag_ = on; }

	/* The run's own structural changes (remote AddDevice, RemoveDevice, MoveDevice, AddReturn with its
	   token): wrap the Console call in one so it doesn't count as an operator rack edit. */
	struct OwnStructure {
		OwnStructure();
		~OwnStructure();
		OwnStructure(const OwnStructure &) = delete;
		OwnStructure &operator=(const OwnStructure &) = delete;
	};

	/* Whether the run may add, remove or move effects now: only a "build" run, and only while a plan's
	   rules allow (plan S9: nothing structural by a live fix, a request or a Tweak). */
	bool mayChangeStructure(uint64_t token, QString *why) const;

	/* Holds the Copilot's automatic gains still (a listen). Lifted when the run ends or is revoked, and
	   by itself after 2 minutes with no run. */
	void setCopilotFrozen(bool frozen);

	/* The singer of a track (a name; "" for none): kept with the scene collection. */
	QString singer(const QString &stripId) const;
	void setSinger(const QString &stripId, const QString &singer);
	/* Loading the collection: the same without saving it again. */
	void restoreSinger(const QString &stripId, const QString &singer);

	/* "Sounds..." on a strip (a fixed word, "bit" or "clearly"): the desk only forwards it; the
	   AutoMixBar turns it into a Python run (tools/automix/sounds.py). Remote AdjustByEar calls this. */
	void requestAdjustByEar(const QString &stripId, const QString &word, const QString &amount);
	/* The scene collection's name, as the Undo stack knows it. */
	QString collection() const;
	/* Saves the desk to the recovery folder (a crash-recovery snapshot; the last 10 are kept). Done by
	   applyPlan before the first change of a run; callable on its own. Returns the file, or "". */
	QString saveSnapshot();

signals:
	/* A run started, ended, was revoked, or its progress changed. */
	void runChanged();
	void undoChanged();
	/* A remote client (or the desk) asked for an adjustment by ear: stripId is the strip's id. */
	void adjustByEarRequested(QString strip, QString word, QString amount);
	/* A message for the status pill (plan §5.1). state: "listening",
	   "working", "done", "failed", "needs-you". fraction < 0: none. */
	void progress(QString kind, QString text, double fraction, QString state, bool undo);

public:
	/* For the Python tools' @progress lines and the desk's own runs. */
	void reportProgress(const QString &kind, const QString &text, double fraction, const QString &state,
			    bool undoOffer);

private:
	Automation();
	~Automation() override;
	friend void initAutomation();
	friend void shutdownAutomation();
	/* Implementation-private state lives in automation.cpp. */
	struct Impl;
	std::unique_ptr<Impl> d_;
	void commitBatch(uint64_t batchId, uint64_t token);
	bool owns(uint64_t token) const { return token != 0 && token == token_; }
	void maybeFinishEnding();
	void cancelPending();
	bool undoEntry(UndoEntry &entry, bool force, QStringList *skipped, QString *why);
	void checkStructure();
	void finishRun(const QString &why, bool undoApplied, bool revoked);
	QList<UndoEntry> undo_;
	bool drag_ = false;
	bool ending_ = false;
	uint64_t token_ = 0;
	uint64_t nextToken_ = 1;
	qint64 lastBeat_ = 0;
	QString kind_, client_;
	QTimer leaseTimer_;
};

void initAutomation();
void shutdownAutomation();

} // namespace studiomixer::console
