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
#include <cstdint>

class QBoxLayout;
class QHBoxLayout;
class QScrollArea;
class QDragEnterEvent;
class QDragMoveEvent;
class QDragLeaveEvent;
class QDropEvent;
class QMimeData;

namespace studiomixer::dsp {
class Eq8;
class Compressor;
} // namespace studiomixer::dsp

namespace studiomixer::console {

class RackView;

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
	/* The RTA: what goes into this EQ and what comes out, drawn behind the
	   curve (interactive views; on by default). */
	void setRta(bool on);
	bool rta() const { return rtaOn_; }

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
	void showEvent(QShowEvent *) override;
	void hideEvent(QHideEvent *) override;

private:
	void watch(bool on);
	void measureRta();
	double rtaY(double dbfs) const;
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
	/* RTA: smoothed dBFS per drawn point, in and out. */
	bool rtaOn_ = true;
	bool watching_ = false;
	QTimer rtaTimer_;
	std::vector<double> rtaIn_, rtaOut_;
	std::vector<float> tapIn_, tapOut_;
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
	/* glide: something is moving, so values refresh every tick. */
	void tick(bool glide = false);
	const dsp::Device *device() const { return device_.get(); }
	/* The rack this panel sits in (told when a drag from it ends). */
	void setRack(RackView *rack) { rack_ = rack; }
	void focusTitle();

protected:
	void contextMenuEvent(QContextMenuEvent *event) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	/* Drag and drop of the effect along its own rack (plan §8): the drag
	   carries the strip's id and the device's identity, nothing else. */
	void startDrag();

	QPointer<RackView> rack_;
	QPoint dragFrom_;
	bool dragging_ = false;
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
	/* A glide is running: the knobs refresh every tick (every 200 ms with reduced motion). */
	void setGliding(bool gliding) { gliding_ = gliding; }
	/* Moves an effect so it sits in `slot` (0 to the rack's size, before the effect now there),
	   after the current event has been handled and any drag has ended. Everything is looked up
	   again then; if the effect or the strip has gone, nothing happens. keepFocus puts the
	   keyboard focus back on the effect after the rack is rebuilt. */
	void moveDevice(const QString &stripId, quintptr device, int slot, bool keepFocus);
	/* Full: each device's panel, left to right. Chips: the devices as name
	   chips, top to bottom beside the strips, or in a row under them (a
	   narrow Console). */
	enum class Mode { Full, ChipColumn, ChipRow };
	void setMode(Mode mode);
	Mode mode() const { return mode_; }

signals:
	/* A drag of an effect ended (dropped or not): a rebuild held back during it may go ahead. */
	void dragFinished();

protected:
	void dragEnterEvent(QDragEnterEvent *) override;
	void dragMoveEvent(QDragMoveEvent *) override;
	void dragLeaveEvent(QDragLeaveEvent *) override;
	void dropEvent(QDropEvent *) override;

private:
	void rebuild();
	void tryMove(const QString &stripId, quintptr device, int slot, int tries);
	/* Where a drop at this point would land (0 to the rack's size), or -1 when it isn't ours. */
	int slotAt(const QPoint &pos) const;
	bool ours(const QMimeData *mime, quintptr *device) const;
	void showDropLine(int slot);
	void hideDropLine();

	Strip *strip_ = nullptr;
	Mode mode_ = Mode::Full;
	QLabel *title_;
	QPushButton *presets_ = nullptr;
	QScrollArea *scroll_;
	QWidget *row_;
	QBoxLayout *rowLayout_;
	std::vector<DevicePanel *> panels_;
	QFrame *dropLine_ = nullptr;
	bool gliding_ = false;
	quintptr focusAfter_ = 0; /* the effect that takes the focus after the next rebuild */
};

} // namespace studiomixer::console
