/*
Church Control: one place that turns OBS frontend events into a Qt signal.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QObject>

#include <obs-frontend-api.h>
#include <obs.h>

#include <atomic>
#include <vector>

class Hub : public QObject {
	Q_OBJECT

public:
	static Hub *instance();

	void start();
	void stop();

	/* OBS's main window is minimised: panels can skip their work. */
	bool minimized() const { return minimized_; }

signals:
	/* Always delivered on the UI thread. */
	void frontendEvent(int event);
	/* Any source or scene was renamed. UI thread, bursts merged into one. */
	void sourceRenamed();
	void minimizedChanged(bool minimized);

protected:
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	static void onEvent(enum obs_frontend_event event, void *data);
	static void onRename(void *data, calldata_t *params);
	bool started_ = false;
	bool minimized_ = false;
	std::atomic<bool> renamePending_ = false;
};

/* Listens to a few libobs signals on one source and reports them as one Qt
   signal on the UI thread, merging a burst into a single changed(). libobs
   calls back on any thread, so the callback only queues; nothing touches Qt
   there. Lets panels react to OBS instead of polling it. */
class SignalWatch : public QObject {
	Q_OBJECT

public:
	SignalWatch(std::vector<const char *> signalNames, QObject *parent = nullptr);
	~SignalWatch() override;

	/* Starts listening to this source (nullptr: stops). The same source again
	   is a no-op. */
	void watch(obs_source_t *source);

signals:
	void changed();

private:
	static void onSignal(void *data, calldata_t *params);
	void disconnectAll();

	std::vector<const char *> names_;
	obs_weak_source_t *weak_ = nullptr;
	std::atomic<bool> pending_ = false;
};
