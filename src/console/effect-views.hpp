/*
Studio Mixer: the displays in an effect's own window, above its knobs: the
Resonance spectrum with its cut, the Air response curve, the Gate's level
history and the Imager's vectorscope. Painted widgets in the console's
colours; each reads its effect through a small lock-free tap that only runs
while the display is on screen, and changes the effect only through
Device::set (the same path the knobs use).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QTimer>
#include <QWidget>

#include <memory>

namespace studiomixer::console {

/* The common part: a timer (about 30 frames a second) that runs only while
   the display is visible, and the tap's on/off that goes with it. */
class EffectDisplay : public QWidget {
	Q_OBJECT

public:
	QSize sizeHint() const override { return {560, 220}; }
	QSize minimumSizeHint() const override { return {440, 170}; }

signals:
	/* The display changed a parameter: the knobs should re-read. */
	void edited();

protected:
	EffectDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent);

	/* Tap on or off (UI thread), and the timer's tick: read the tap, update(). */
	virtual void watch(bool on) = 0;
	virtual void poll() = 0;

	/* A derived destructor calls this first, so a tap never stays on. */
	void stopWatching();
	int paramIndex(const char *id) const;
	double param(int index) const;
	/* Clamped to the parameter's range, then set like a knob does. */
	void setParam(int index, double value);

	void showEvent(QShowEvent *) override;
	void hideEvent(QHideEvent *) override;
	void focusInEvent(QFocusEvent *) override;
	void focusOutEvent(QFocusEvent *) override;

	std::shared_ptr<dsp::Device> device_;

private:
	QTimer timer_;
	bool watching_ = false;
};

/* The display for a device type ("resonance", "air", "gate", "imager"), or
   nullptr for any other. */
EffectDisplay *makeEffectDisplay(const std::shared_ptr<dsp::Device> &device, QWidget *parent);

} // namespace studiomixer::console
