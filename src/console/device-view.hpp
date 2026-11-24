/*
Studio Mixer: devices in the Mixing Console: the rack (a row of device
panels in signal order, left to right), and each device's own window,
opened with one click on the panel.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "console.hpp"
#include "widgets.hpp"

#include <QFrame>
#include <QLabel>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <map>

class QBoxLayout;
class QHBoxLayout;
class QScrollArea;

namespace studiomixer::dsp {
class Eq8;
class Compressor;
} // namespace studiomixer::dsp

namespace studiomixer::console {

QColor bandColor(int band);
QString deviceTitle(const std::shared_ptr<dsp::Device> &device);

/* The EQ's response: a log-frequency grid, the curve, and a handle per band.
   Interactive: drag a handle (frequency and gain), wheel for Q, click to
   pick, double-click to switch a band on or off. */
class EqCurve : public QWidget {
	Q_OBJECT

public:
	EqCurve(std::shared_ptr<dsp::Device> eq, bool interactive, QWidget *parent = nullptr);
	void setSet(int set);
	int set() const { return set_; }
	void setSelected(int band);
	int selected() const { return selected_; }
	QSize sizeHint() const override { return interactive_ ? QSize(560, 220) : QSize(200, 92); }

signals:
	void bandPicked(int band);
	void edited();
	void clicked();

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	void mouseReleaseEvent(QMouseEvent *) override;
	void mouseDoubleClickEvent(QMouseEvent *) override;
	void wheelEvent(QWheelEvent *) override;

private:
	double xOf(double hz) const;
	double hzOf(double x) const;
	double yOf(double db) const;
	double dbOf(double y) const;
	QPointF handle(int band) const;
	int hit(const QPointF &p) const;
	dsp::Eq8 *eq() const;

	std::shared_ptr<dsp::Device> device_;
	bool interactive_;
	int set_ = 0;
	int selected_ = -1;
	int dragging_ = -1;
};

/* Compressor: the static curve, with the level now as a dot. */
class TransferCurve : public QWidget {
public:
	TransferCurve(std::shared_ptr<dsp::Device> comp, QWidget *parent = nullptr);
	QSize sizeHint() const override { return {200, 200}; }

protected:
	void paintEvent(QPaintEvent *) override;

private:
	std::shared_ptr<dsp::Device> device_;
};

/* A device's own window. */
class DeviceWindow : public QWidget {
	Q_OBJECT

public:
	DeviceWindow(std::shared_ptr<dsp::Device> device, const QString &stripName, QWidget *parent);
	std::shared_ptr<dsp::Device> device() const { return device_; }
	void refresh();

protected:
	void showEvent(QShowEvent *) override;
	void hideEvent(QHideEvent *) override;

private:
	void buildEq(QWidget *body);
	void buildGeneric(QWidget *body);
	void buildHosted(QWidget *body);
	void tick();

	std::shared_ptr<dsp::Device> device_;
	std::vector<QWidget *> controls_;
	QTimer timer_;
	ReductionMeter *reduction_ = nullptr;
	QLabel *readout_ = nullptr;
	TransferCurve *transfer_ = nullptr;
	EqCurve *curve_ = nullptr;
	QLabel *hosted_ = nullptr; /* a hosted filter's plug-in name */
	QLabel *latency_ = nullptr;
	int refreshCount_ = 0;
};

/* Opens (or raises) the window for a device. */
void openDeviceWindow(const std::shared_ptr<dsp::Device> &device, const QString &stripName, QWidget *parent);
/* Open if it isn't, closed if it is: a device's name in the rack. */
void toggleDeviceWindow(const std::shared_ptr<dsp::Device> &device, const QString &stripName, QWidget *parent);
/* Closes the windows of devices that aren't in this strip's rack (another
   channel was picked). */
void closeDeviceWindowsNotOf(const Strip *strip);
/* Closes windows whose device is no longer in the console. */
void closeStaleDeviceWindows();
void setDeviceWindowsEnabled(bool enabled);

/* One device in the rack. */
class DevicePanel : public QFrame {
	Q_OBJECT

public:
	/* Compact: a slim chip, its power button and name (which opens the
	   device's window); move and remove on right-click. Else the full panel. */
	DevicePanel(Strip *strip, int position, bool compact, QWidget *parent);
	void tick();

protected:
	void contextMenuEvent(QContextMenuEvent *event) override;

private:
	Strip *strip_;
	int position_;
	std::shared_ptr<dsp::Device> device_;
	std::vector<QWidget *> controls_;
	ReductionMeter *reduction_ = nullptr;
	EqCurve *curve_ = nullptr;
	QPushButton *power_ = nullptr;
	QPushButton *title_ = nullptr;
	QLabel *hosted_ = nullptr;
	int ticks_ = 0;
};

/* The rack of the selected strip, with an Add tile at the end. */
class RackView : public QWidget {
	Q_OBJECT

public:
	explicit RackView(QWidget *parent = nullptr);
	void setStrip(Strip *strip);
	Strip *strip() const { return strip_; }
	void tick();
	/* Full: each device's panel, left to right. Chips: the devices as name
	   chips, top to bottom beside the strips, or in a row under them (a
	   narrow Console). */
	enum class Mode { Full, ChipColumn, ChipRow };
	void setMode(Mode mode);
	Mode mode() const { return mode_; }

private:
	void rebuild();

	Strip *strip_ = nullptr;
	Mode mode_ = Mode::Full;
	QLabel *title_;
	QPushButton *presets_ = nullptr;
	QScrollArea *scroll_;
	QWidget *row_;
	QBoxLayout *rowLayout_;
	std::vector<DevicePanel *> panels_;
};

} // namespace studiomixer::console
