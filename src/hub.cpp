/*
Church Control: one place that turns OBS frontend events into a Qt signal.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "hub.hpp"

#include <QEvent>
#include <QMetaObject>
#include <QWidget>

Hub *Hub::instance()
{
	static Hub hub;
	return &hub;
}

void Hub::start()
{
	if (started_)
		return;
	obs_frontend_add_event_callback(onEvent, this);
	signal_handler_connect(obs_get_signal_handler(), "source_rename", onRename, this);
	if (auto *main = static_cast<QWidget *>(obs_frontend_get_main_window())) {
		main->installEventFilter(this);
		minimized_ = main->isMinimized();
	}
	started_ = true;
}

void Hub::stop()
{
	if (!started_)
		return;
	obs_frontend_remove_event_callback(onEvent, this);
	signal_handler_disconnect(obs_get_signal_handler(), "source_rename", onRename, this);
	/* The main window's filter goes with the window; at unload it may be gone. */
	started_ = false;
}

void Hub::onEvent(enum obs_frontend_event event, void *data)
{
	auto *hub = static_cast<Hub *>(data);
	const int value = static_cast<int>(event);
	/* Most events already arrive on the UI thread; queue the rest there. */
	QMetaObject::invokeMethod(hub, [hub, value]() { emit hub->frontendEvent(value); }, Qt::AutoConnection);
}

void Hub::onRename(void *data, calldata_t *)
{
	auto *hub = static_cast<Hub *>(data);
	if (hub->renamePending_.exchange(true))
		return;
	QMetaObject::invokeMethod(
		hub,
		[hub]() {
			hub->renamePending_ = false;
			emit hub->sourceRenamed();
		},
		Qt::QueuedConnection);
}

bool Hub::eventFilter(QObject *watched, QEvent *event)
{
	if (event->type() == QEvent::WindowStateChange) {
		const bool now = static_cast<QWidget *>(watched)->isMinimized();
		if (now != minimized_) {
			minimized_ = now;
			emit minimizedChanged(now);
		}
	}
	return false;
}

SignalWatch::SignalWatch(std::vector<const char *> signalNames, QObject *parent)
	: QObject(parent),
	  names_(std::move(signalNames))
{
}

SignalWatch::~SignalWatch()
{
	disconnectAll();
}

void SignalWatch::watch(obs_source_t *source)
{
	if (source && weak_ && obs_weak_source_references_source(weak_, source))
		return;
	disconnectAll();
	if (!source)
		return;
	weak_ = obs_source_get_weak_source(source);
	signal_handler_t *handler = obs_source_get_signal_handler(source);
	for (const char *name : names_)
		signal_handler_connect(handler, name, onSignal, this);
}

void SignalWatch::disconnectAll()
{
	if (!weak_)
		return;
	/* A source that is already gone took its signal handler with it. */
	if (obs_source_t *source = obs_weak_source_get_source(weak_)) {
		signal_handler_t *handler = obs_source_get_signal_handler(source);
		for (const char *name : names_)
			signal_handler_disconnect(handler, name, onSignal, this);
		obs_source_release(source);
	}
	obs_weak_source_release(weak_);
	weak_ = nullptr;
}

void SignalWatch::onSignal(void *data, calldata_t *)
{
	auto *watch = static_cast<SignalWatch *>(data);
	if (watch->pending_.exchange(true))
		return;
	/* Dropped by Qt if the watch is deleted before it runs. */
	QMetaObject::invokeMethod(
		watch,
		[watch]() {
			watch->pending_ = false;
			emit watch->changed();
		},
		Qt::QueuedConnection);
}
