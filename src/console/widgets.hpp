/*
Studio Mixer: controls for the Mixing Console: a knob, a fader with its
meter, a gain-reduction bar, and a parameter control made from a device's
parameter description. Keyboard: arrows and Page keys move, Home/End go to
the ends, double-click (or Delete) resets; Shift drags finely.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QPushButton>
#include <QWidget>

#include <functional>
#include <memory>

class QComboBox;

namespace studiomixer::console {

/* Position 0…1 ↔ value, for linear and log parameters. */
double toPos(const dsp::ParamInfo &info, double value);
double fromPos(const dsp::ParamInfo &info, double pos);
QString formatValue(const dsp::ParamInfo &info, double value);
/* A level as the look writes it: "−3.0 dB", "−∞ dB". */
QString dbText(float db);

/* Every upright strip, the Sound Desk's and the Audio Mixer's, so they line
   up when one sits over the other: two 48px send knobs and the padding. */
constexpr int kStripWidth = 104;

class Knob : public QWidget {
	Q_OBJECT

public:
	Knob(const dsp::ParamInfo &info, QWidget *parent = nullptr);
	void setValue(double value); /* no signal */
	double value() const { return value_; }
	void setColor(const QColor &color);
	QSize sizeHint() const override { return {56, 62}; }

signals:
	void valueChanged(double value);

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	void mouseDoubleClickEvent(QMouseEvent *) override;
	void wheelEvent(QWheelEvent *) override;
	void keyPressEvent(QKeyEvent *) override;

private:
	void moveBy(double deltaPos);
	void commit(double value);

	dsp::ParamInfo info_;
	double value_;
	double dragPos_ = 0;
	QPoint dragFrom_;
	QColor color_;
};

/* A fader with a stereo peak meter beside it: upright (meter on the right)
   or lying flat (meter underneath, louder to the right). dB from kSilentDb
   (shown as -inf) to +6. */
class Fader : public QWidget {
	Q_OBJECT

public:
	explicit Fader(QWidget *parent = nullptr);
	void setDb(float db); /* no signal */
	float db() const { return db_; }
	/* Linear peaks 0…1+ per side, for the meter. */
	void setLevels(float left, float right);
	void setHorizontal(bool horizontal);
	QSize sizeHint() const override { return horizontal_ ? QSize(180, 38) : QSize(44, 180); }
	QSize minimumSizeHint() const override { return horizontal_ ? QSize(110, 34) : QSize(40, 110); }

	static double dbToPos(float db);
	static float posToDb(double pos);

signals:
	void dbChanged(float db);

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	void mouseDoubleClickEvent(QMouseEvent *) override;
	void wheelEvent(QWheelEvent *) override;
	void keyPressEvent(QKeyEvent *) override;

private:
	QRect track() const;
	void commit(float db);
	void paintFlat(QPainter &p);

	bool horizontal_ = false;
	float db_ = 0.0f;
	float level_[2] = {0, 0};
	float hold_[2] = {0, 0};
	int holdTicks_[2] = {0, 0};
	double dragStartPos_ = 0;
	int dragStartY_ = 0;
	int dragStartX_ = 0;
};

/* Gain reduction, 0 to 24 dB, filling down from the top. */
class ReductionMeter : public QWidget {
public:
	explicit ReductionMeter(QWidget *parent = nullptr) : QWidget(parent) {}
	void setReduction(float db);
	QSize sizeHint() const override { return {10, 80}; }

protected:
	void paintEvent(QPaintEvent *) override;

private:
	float db_ = 0;
};

/* A round button that reads as a state: Mute (red), Solo, Monitor, a
   device's switch setting (blue). */
QPushButton *stateButton(const QString &label, const QString &tip, const char *role, QWidget *parent);
/* A device's round on/off button, blue while on. */
QPushButton *powerButton(QWidget *parent);

/* A control for one device parameter: a knob, a drop-down or a toggle.
   `onChange` runs after the device is set. */
QWidget *paramControl(const std::shared_ptr<dsp::Device> &device, size_t index, QWidget *parent,
		      std::function<void()> onChange = {});
/* Re-reads the value a control made by paramControl shows. */
void refreshParamControl(QWidget *control);

QString consoleStyle();

} // namespace studiomixer::console
