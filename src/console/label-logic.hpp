/*
Studio Mixer: the small decisions behind track labels, the Autopilot's start and the OBS log's
repeat limit. Plain functions with no widgets and no OBS, so the offline UI test program
(tests/ui) checks every case; the desk (console-window.cpp, auto-mix.cpp) only acts on what
they return.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QHash>
#include <QString>
#include <QStringList>

#include <iterator>

namespace studiomixer::console {

/* What switching to Autopilot does first (plan §0.2), decided from two facts alone: whether the tracks
   have racks, and whether OBS is live (streaming or recording). */
enum class StartPlan {
	TakeOver,           /* racks on the tracks: take the mix over as it is */
	SetUpDesk,          /* no racks, not live: the start-up order runs by itself (automix.py --mode start) */
	TakeOverNeedsSetup, /* no racks, live: take over, never build; the status line says to set up at rehearsal */
};
inline StartPlan planAutopilotStart(bool tracksHaveRacks, bool live)
{
	if (tracksHaveRacks)
		return StartPlan::TakeOver;
	return live ? StartPlan::TakeOverNeedsSetup : StartPlan::SetUpDesk;
}

/* The desk has racks to take over: at least half of the tracks have an effect. A desk with no tracks has
   nothing to build, so it counts as "has racks" (the runner just waits for the desk). */
inline bool deskHasRacks(int tracks, int tracksWithRack)
{
	return tracks <= 0 || tracksWithRack * 2 >= tracks;
}

/* Whether the runner (Copilot or Autopilot) comes back after a one-shot run that had stopped it (a start-up or a
   starting sound). It resumes only after a clean end: exit code 0 and a "done" line. A run the operator stopped has
   been put back by the desk, so the runner of the mode the switch returned to resumes too. Anything else leaves the
   runner stopped, and the status line says "Needs you" with a Try again button (decision D13). */
enum class RunnerAfterRun {
	Resume,
	StayStopped,
};
inline RunnerAfterRun runnerAfterRun(bool stoppedByUs, bool crashed, int exitCode, bool sawDoneLine)
{
	if (stoppedByUs)
		return RunnerAfterRun::Resume;
	return !crashed && exitCode == 0 && sawDoneLine ? RunnerAfterRun::Resume : RunnerAfterRun::StayStopped;
}

/* Whether the last end a one-shot run reported counts as "ended well" for runnerAfterRun: "done", or "needs-you" (the
   run finished and left a note, for example "Built, but 2 changes were not applied"). A failed run does not. The owner
   switched the Autopilot on, so a note must not silently stop it (PM decision, 2026-11-27). */
inline bool runEndedWell(const QString &endState)
{
	return endState == QLatin1String("done") || endState == QLatin1String("needs-you");
}

/* A run of the tools that changes the desk and so must not have the runner beside it (kinds of AutoMixBar::start). */
inline bool isDeskRunKind(const QString &kind)
{
	return kind == QLatin1String("autopilot") || kind == QLatin1String("build") || kind == QLatin1String("preset");
}

/* The arrow keys in the label picker's grid: the new focus index (focus only; Space and Enter choose). Left and Right
   step one icon (no wrap), Up and Down one row; Down from a short last row's neighbour lands on the last icon; Home
   and End go to the first and the last icon. Returns the current index when there is nowhere to go. */
enum class PickerKey { Left, Right, Up, Down, Home, End };
inline int pickerMove(int current, int count, int columns, PickerKey key)
{
	if (count <= 0 || columns <= 0)
		return -1;
	if (current < 0 || current >= count)
		return 0;
	switch (key) {
	case PickerKey::Left:
		return current > 0 ? current - 1 : current;
	case PickerKey::Right:
		return current + 1 < count ? current + 1 : current;
	case PickerKey::Up:
		return current - columns >= 0 ? current - columns : current;
	case PickerKey::Down:
		if (current + columns < count)
			return current + columns;
		/* The row below is shorter and has no icon under this column: go to its last one. */
		return current / columns < (count - 1) / columns ? count - 1 : current;
	case PickerKey::Home:
		return 0;
	case PickerKey::End:
		return count - 1;
	}
	return current;
}

/* What giving a track a role does to its sound (plan §3.2). */
enum class LabelPreset {
	Nothing,       /* no role, or nothing to do */
	LabelOnlyLive, /* OBS is live and the rack is empty: only the label changes; effects wait (a needs-you line) */
	UseShipped,    /* run the shipped role preset (automix.py --mode preset): label, rack and the 0 dB / start fader */
	AskSaved,      /* the user saved a sound for this role and the rack is empty: ask Use / Shipped sound / Just the label */
	AskReplace,    /* the rack already has effects: ask "Replace your effects?" (the default keeps them) */
};
inline LabelPreset planLabelPreset(bool hasRole, bool handsOff, bool rackEmpty, bool live, bool savedExists)
{
	if (!hasRole)
		return LabelPreset::Nothing;
	/* Never any change of effects or faders while OBS is live: only the label. */
	if (live)
		return rackEmpty && !handsOff ? LabelPreset::LabelOnlyLive : LabelPreset::Nothing;
	/* AUX and presentation audio have no effects: the preset only puts the fader at 0 dB. */
	if (handsOff)
		return LabelPreset::UseShipped;
	if (!rackEmpty)
		return LabelPreset::AskReplace;
	return savedExists ? LabelPreset::AskSaved : LabelPreset::UseShipped;
}

/* The preset store's name of a role's saved sound. */
inline QString savedSoundName(const QString &role)
{
	return QStringLiteral("role-") + role;
}

/* What a strip's label control shows. */
enum class LabelShow {
	None,      /* no role and no suggestion: the "?" icon in the warning colour */
	Suggested, /* no role, the name suggests one: its icon dimmed, with Accept and Change */
	Set,       /* a role: its icon */
};
inline LabelShow planStripLabel(const QString &role, const QString &suggestion)
{
	if (!role.isEmpty())
		return LabelShow::Set;
	return suggestion.isEmpty() ? LabelShow::None : LabelShow::Suggested;
}

/* How many tracks have no role (the "Needs you: label N tracks" line). */
inline int countUnlabelled(const QStringList &roles)
{
	int n = 0;
	for (const QString &r : roles)
		if (r.isEmpty())
			++n;
	return n;
}

/* The same line goes to the OBS log at most once in an interval (10 s): the Copilot repeats itself. */
class RepeatLimiter {
public:
	explicit RepeatLimiter(qint64 intervalMs = 10000) : interval_(intervalMs) {}
	/* True when the line may be logged at nowMs (milliseconds on any steady clock). */
	bool allow(const QString &line, qint64 nowMs)
	{
		auto it = last_.find(line);
		if (it != last_.end() && nowMs - it.value() < interval_)
			return false;
		if (last_.size() > 256) {
			/* Forget the old lines: the table never grows without end. */
			for (auto i = last_.begin(); i != last_.end();)
				i = nowMs - i.value() >= interval_ ? last_.erase(i) : std::next(i);
		}
		last_.insert(line, nowMs);
		return true;
	}

private:
	qint64 interval_;
	QHash<QString, qint64> last_;
};

} // namespace studiomixer::console
