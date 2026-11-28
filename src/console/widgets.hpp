/*
Studio Mixer: controls for the Mixing Console: a knob, a fader with its
meter, a gain-reduction bar, and a parameter control made from a device's
parameter description. Keyboard: arrows and Page keys move, Home/End go to
the ends, double-click (or Delete) resets; Shift drags finely.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "../dsp/device.hpp"

#include <QLabel>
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

/* How much of a strip the Sound Desk draws (plan §7). It is only what you
   see: Auto Mix measures and controls everything either way (S11). */
enum class Density { Small, Compact, Expanded };
/* A strip's width: about 60, 80 and 104 px. */
int stripWidth(Density density);
/* Saved as StudioMixer/Density: "small", "compact" or "expanded". */
const char *densityId(Density density);
Density densityFromId(const QString &id);

struct Strip;
/* The operator touched an effect (a knob, its switch, an EQ handle): its
   automatic glides stop and its generation is bumped (plan S3). Does nothing
   for a device that is in no rack. */
void deviceTouchedByOperator(const dsp::Device *device);

/* The strip's singer, for corrections Auto Mix remembers only when asked
   (plan §8b.4). Kept in OBS's user settings per scene collection until the
   console saves it with the strip; "" when none is set. */
QString stripSinger(const Strip *strip);
void setStripSinger(const Strip *strip, const QString &singer);

/* A label that shortens its text with "…" to its width and keeps the whole
   text as its tooltip. */
class ElidedLabel : public QLabel {
public:
	explicit ElidedLabel(const QString &full, QWidget *parent = nullptr);
	void setFullText(const QString &full);
	QString fullText() const { return full_; }
	QSize minimumSizeHint() const override { return {8, QLabel::minimumSizeHint().height()}; }

protected:
	void resizeEvent(QResizeEvent *) override;

private:
	void fit();
	QString full_;
};

class Knob : public QWidget {
	Q_OBJECT

public:
	Knob(const dsp::ParamInfo &info, QWidget *parent = nullptr);
	/* No signal. announce false (a glide's steps) leaves the accessible
	   description alone, so a screen reader isn't flooded. */
	void setValue(double value, bool announce = true);
	double value() const { return value_; }
	void setColor(const QColor &color);
	/* A small dial without its name and value (the Small strip's pan). */
	void setCompact(bool compact);
	QSize sizeHint() const override { return compact_ ? QSize(30, 30) : QSize(56, 62); }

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
	bool compact_ = false;
	bool announced_ = false;
};

/* A fader with a stereo peak meter beside it: upright (meter on the right)
   or lying flat (meter underneath, louder to the right). dB from kSilentDb
   (shown as -inf) to +6. */
class Fader : public QWidget {
	Q_OBJECT

public:
	explicit Fader(QWidget *parent = nullptr);
	/* No signal. announce false (a glide's steps) moves the cap without
	   telling screen readers; the next setDb with announce does. */
	void setDb(float db, bool announce = true);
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
	bool announced_ = false;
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
void refreshParamControl(QWidget *control, bool announce = true);

/* A track's label on its strip: the role's icon as a button (a click opens the picker), the tag as tooltip and
   accessible name. A track with no role shows "?" in the warning colour; one whose name suggests a role shows
   that icon dimmed with a tick to accept it (the icon still opens the picker); AUX and presentation audio
   show a "0 dB" pin. Nothing is applied until a click: onPick runs with the chosen role ("" for no label). */
class RoleLabel : public QWidget {
public:
	RoleLabel(int iconPx, QWidget *parent);
	void setLabel(const QString &role, const QString &suggestion);
	std::function<void(const QString &)> onPick;

private:
	void openPicker();
	int iconPx_;
	QString role_;
	QPushButton *button_ = nullptr;
	QPushButton *accept_ = nullptr;
	QLabel *pin_ = nullptr;
};

QString consoleStyle();

} // namespace studiomixer::console
