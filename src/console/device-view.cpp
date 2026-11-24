/*
Studio Mixer: the Mixing Console's rack and device windows.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "device-view.hpp"

#include "../mixer-style.hpp"
#include "../dsp/compressor.hpp"
#include "../dsp/eq8.hpp"
#include "../presets/preset-menu.hpp"
#include "../protection.hpp"
#include "obs-filter-device.hpp"
#include "vst3-device.hpp"

#include <QComboBox>
#include <QContextMenuEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace studiomixer::console {

namespace {

constexpr double kMinHz = 20, kMaxHz = 20000, kRangeDb = 18;
const QColor kGrid{0x24, 0x24, 0x24};
const QColor kGridText{0x5A, 0x5A, 0x5A};

std::vector<QPointer<DeviceWindow>> &windows()
{
	static std::vector<QPointer<DeviceWindow>> list;
	return list;
}

bool hasGain(int type)
{
	/* Low Shelf, Bell, High Shelf */
	return type == 2 || type == 3 || type == 5;
}

QString deviceName(const std::string &type)
{
	return text(("Console.Device." + type).c_str());
}

} // namespace

QColor bandColor(int band)
{
	static const QColor colors[8] = {QColor(0xFF, 0x9F, 0x0A), QColor(0xFF, 0xC9, 0x3C), QColor(0x30, 0xD1, 0x58),
					 QColor(0x64, 0xD2, 0xFF), QColor(0x4D, 0x9D, 0xFF), QColor(0xBF, 0x5A, 0xF2),
					 QColor(0xFF, 0x64, 0x82), QColor(0xA2, 0x84, 0x5E)};
	return colors[std::clamp(band, 0, 7)];
}

QString deviceTitle(const std::shared_ptr<dsp::Device> &device)
{
	/* A hosted filter: its plug-in's name, else the filter's type. */
	if (auto *hosted = dynamic_cast<HostedDevice *>(device.get())) {
		const QString detail = hosted->detail();
		return detail.isEmpty() ? hosted->typeName() : detail;
	}
	return deviceName(device->type());
}

/* ---------------------------------------------------------------- EqCurve */

EqCurve::EqCurve(std::shared_ptr<dsp::Device> eq, bool interactive, QWidget *parent)
	: QWidget(parent),
	  device_(std::move(eq)),
	  interactive_(interactive)
{
	setMinimumSize(interactive ? QSize(420, 180) : QSize(180, 80));
	setMouseTracking(interactive);
	setCursor(interactive ? Qt::CrossCursor : Qt::PointingHandCursor);
	setAccessibleName(text("Console.EqCurve"));
}

dsp::Eq8 *EqCurve::eq() const
{
	return dynamic_cast<dsp::Eq8 *>(device_.get());
}

void EqCurve::setSet(int set)
{
	set_ = std::clamp(set, 0, 1);
	update();
}

void EqCurve::setSelected(int band)
{
	selected_ = band;
	update();
}

double EqCurve::xOf(double hz) const
{
	return std::log(hz / kMinHz) / std::log(kMaxHz / kMinHz) * (width() - 1);
}

double EqCurve::hzOf(double x) const
{
	return kMinHz * std::pow(kMaxHz / kMinHz, std::clamp(x / (width() - 1), 0.0, 1.0));
}

double EqCurve::yOf(double db) const
{
	return (0.5 - db / (2 * kRangeDb)) * (height() - 1);
}

double EqCurve::dbOf(double y) const
{
	return (0.5 - y / (height() - 1)) * 2 * kRangeDb;
}

QPointF EqCurve::handle(int b) const
{
	dsp::Eq8 *e = eq();
	const double hz = e->get(dsp::Eq8::index(set_, b, dsp::Eq8::Freq));
	const int type = static_cast<int>(e->get(dsp::Eq8::index(set_, b, dsp::Eq8::Type)));
	const double db = hasGain(type) ? e->get(dsp::Eq8::index(set_, b, dsp::Eq8::Gain)) : 0.0;
	return {xOf(hz), yOf(db)};
}

int EqCurve::hit(const QPointF &p) const
{
	int best = -1;
	double bestD = 12 * 12;
	for (int b = 0; b < dsp::Eq8::kBands; ++b) {
		const QPointF d = handle(b) - p;
		const double dd = d.x() * d.x() + d.y() * d.y();
		if (dd < bestD)
			bestD = dd, best = b;
	}
	return best;
}

void EqCurve::paintEvent(QPaintEvent *)
{
	dsp::Eq8 *e = eq();
	if (!e)
		return;
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.fillRect(rect(), kWindow);

	QFont f = font();
	f.setPixelSize(9);
	p.setFont(f);
	for (double hz : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0}) {
		const double x = xOf(hz);
		p.setPen(kGrid);
		p.drawLine(QPointF(x, 0), QPointF(x, height()));
		if (interactive_) {
			p.setPen(kGridText);
			p.drawText(QPointF(x + 3, height() - 4), hz >= 1000 ? QStringLiteral("%1k").arg(hz / 1000) : QString::number(hz));
		}
	}
	for (double db : {-12.0, -6.0, 0.0, 6.0, 12.0}) {
		const double y = yOf(db);
		p.setPen(db == 0.0 ? kRaised : kGrid);
		p.drawLine(QPointF(0, y), QPointF(width(), y));
		if (interactive_ && db != 0.0) {
			p.setPen(kGridText);
			p.drawText(QPointF(3, y - 2), QStringLiteral("%1").arg(db));
		}
	}

	/* The selected band on its own, shaded in its colour. */
	if (selected_ >= 0 && e->get(dsp::Eq8::index(set_, selected_, dsp::Eq8::On)) > 0.5) {
		QPainterPath area;
		area.moveTo(0, yOf(0));
		for (int x = 0; x < width(); x += 2)
			area.lineTo(x, yOf(dsp::gainToDb(std::abs(e->bandCurve(set_, selected_, hzOf(x))))));
		area.lineTo(width(), yOf(0));
		area.closeSubpath();
		QColor c = bandColor(selected_);
		c.setAlpha(50);
		p.fillPath(area, c);
	}

	QPainterPath curve;
	for (int x = 0; x < width(); x += 2) {
		const double db = std::clamp(dsp::gainToDb(std::abs(e->curve(set_, hzOf(x)))), -kRangeDb * 2, kRangeDb * 2);
		if (x == 0)
			curve.moveTo(x, yOf(db));
		else
			curve.lineTo(x, yOf(db));
	}
	p.setPen(QPen(isEnabled() ? kText : kMuted, interactive_ ? 2.0 : 1.5));
	p.setBrush(Qt::NoBrush);
	p.drawPath(curve);

	for (int b = 0; b < dsp::Eq8::kBands; ++b) {
		const bool on = e->get(dsp::Eq8::index(set_, b, dsp::Eq8::On)) > 0.5;
		const QPointF h = handle(b);
		const double r = interactive_ ? 8 : 4;
		QColor c = bandColor(b);
		if (!on)
			c.setAlpha(90);
		p.setPen(QPen(b == selected_ ? kText : c, b == selected_ ? 2 : 1.2));
		p.setBrush(on ? c : kWindow);
		p.drawEllipse(h, r, r);
		if (interactive_) {
			p.setPen(on ? kInk : c);
			QFont bf = font();
			bf.setPixelSize(kTextCaption);
			bf.setBold(true);
			p.setFont(bf);
			p.drawText(QRectF(h.x() - r, h.y() - r, 2 * r, 2 * r), Qt::AlignCenter, QString::number(b + 1));
		}
	}
}

void EqCurve::mousePressEvent(QMouseEvent *ev)
{
	if (!interactive_) {
		emit clicked();
		return;
	}
	const int b = hit(ev->position());
	if (b >= 0) {
		dragging_ = b;
		selected_ = b;
		emit bandPicked(b);
		update();
	}
}

void EqCurve::mouseMoveEvent(QMouseEvent *ev)
{
	if (!interactive_ || dragging_ < 0 || !(ev->buttons() & Qt::LeftButton))
		return;
	dsp::Eq8 *e = eq();
	const int b = dragging_;
	const auto fi = dsp::Eq8::index(set_, b, dsp::Eq8::Freq);
	e->set(fi, std::clamp(hzOf(ev->position().x()), 10.0, 22000.0));
	const int type = static_cast<int>(e->get(dsp::Eq8::index(set_, b, dsp::Eq8::Type)));
	if (hasGain(type))
		e->set(dsp::Eq8::index(set_, b, dsp::Eq8::Gain), std::clamp(dbOf(ev->position().y()), -15.0, 15.0));
	if (e->get(dsp::Eq8::index(set_, b, dsp::Eq8::On)) < 0.5)
		e->set(dsp::Eq8::index(set_, b, dsp::Eq8::On), 1);
	Console::instance()->touched();
	emit edited();
	update();
}

void EqCurve::mouseReleaseEvent(QMouseEvent *)
{
	dragging_ = -1;
}

void EqCurve::mouseDoubleClickEvent(QMouseEvent *ev)
{
	if (!interactive_)
		return;
	const int b = hit(ev->position());
	if (b < 0)
		return;
	dsp::Eq8 *e = eq();
	const auto oi = dsp::Eq8::index(set_, b, dsp::Eq8::On);
	e->set(oi, e->get(oi) > 0.5 ? 0 : 1);
	Console::instance()->touched();
	emit edited();
	update();
}

void EqCurve::wheelEvent(QWheelEvent *ev)
{
	if (!interactive_)
		return;
	int b = hit(ev->position());
	if (b < 0)
		b = selected_;
	if (b < 0)
		return;
	dsp::Eq8 *e = eq();
	const auto qi = dsp::Eq8::index(set_, b, dsp::Eq8::Q);
	e->set(qi, e->get(qi) * std::pow(1.12, ev->angleDelta().y() / 120.0));
	Console::instance()->touched();
	emit edited();
	update();
	ev->accept();
}

/* ---------------------------------------------------------------- TransferCurve */

TransferCurve::TransferCurve(std::shared_ptr<dsp::Device> comp, QWidget *parent)
	: QWidget(parent),
	  device_(std::move(comp))
{
	setMinimumSize(170, 170);
	setAccessibleName(text("Console.Transfer"));
}

void TransferCurve::paintEvent(QPaintEvent *)
{
	auto *c = dynamic_cast<dsp::Compressor *>(device_.get());
	if (!c)
		return;
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.fillRect(rect(), kWindow);
	constexpr double lo = -60, hi = 6;
	auto X = [&](double db) { return (db - lo) / (hi - lo) * (width() - 1); };
	auto Y = [&](double db) { return (1 - (db - lo) / (hi - lo)) * (height() - 1); };
	p.setPen(kGrid);
	for (double db : {-48.0, -36.0, -24.0, -12.0, 0.0}) {
		p.drawLine(QPointF(X(db), 0), QPointF(X(db), height()));
		p.drawLine(QPointF(0, Y(db)), QPointF(width(), Y(db)));
	}
	p.setPen(QPen(kRaised, 1, Qt::DashLine));
	p.drawLine(QPointF(X(lo), Y(lo)), QPointF(X(hi), Y(hi)));
	QPainterPath path;
	for (int i = 0; i <= 132; ++i) {
		const double in = lo + (hi - lo) * i / 132.0;
		const QPointF pt(X(in), Y(std::clamp(c->transfer(in), lo - 30, hi + 30)));
		if (i == 0)
			path.moveTo(pt);
		else
			path.lineTo(pt);
	}
	p.setPen(QPen(isEnabled() ? kBlue : kMuted, 2));
	p.drawPath(path);
	/* Threshold */
	p.setPen(QPen(kYellow, 1, Qt::DotLine));
	const double thr = c->get(dsp::Compressor::Threshold);
	p.drawLine(QPointF(X(thr), 0), QPointF(X(thr), height()));
	const float level = c->meter[1].load();
	if (level > lo) {
		p.setPen(Qt::NoPen);
		p.setBrush(kText);
		p.drawEllipse(QPointF(X(level), Y(c->transfer(level))), 4, 4);
	}
}

/* ---------------------------------------------------------------- DeviceWindow */

DeviceWindow::DeviceWindow(std::shared_ptr<dsp::Device> device, const QString &stripName, QWidget *parent)
	: QWidget(parent, Qt::Tool | Qt::WindowTitleHint | Qt::WindowCloseButtonHint),
	  device_(std::move(device))
{
	setObjectName("studioMixerDeviceWindow");
	setAttribute(Qt::WA_StyledBackground, true);
	setAttribute(Qt::WA_DeleteOnClose, true);
	setStyleSheet(consoleStyle());
	setWindowTitle(QStringLiteral("%1 — %2").arg(deviceTitle(device_), stripName));

	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(12, 12, 12, 12);
	layout->setSpacing(10);

	auto *head = new QHBoxLayout();
	auto *power = powerButton(this);
	power->setChecked(device_->on());
	connect(power, &QPushButton::toggled, this, [this](bool on) {
		device_->setOn(on);
		Console::instance()->touched();
	});
	auto *title = new QLabel(deviceTitle(device_), this);
	title->setProperty("console", "title");
	head->addWidget(power);
	head->addWidget(title);
	head->addStretch(1);
	/* This effect's presets: its settings saved by name, for any track. */
	auto *presetButton = new MenuButton(text("Preset.Menu"), this);
	presetButton->setObjectName("studioMixerEffectPresets");
	presetButton->setProperty("console", "toolbar");
	presetButton->setIcon(icon("preset", kText, 14));
	presetButton->setIconSize(QSize(14, 14));
	presetButton->setToolTip(text("Preset.EffectTip"));
	presetButton->setAccessibleName(text("Preset.EffectButton"));
	presetButton->setFocusPolicy(Qt::TabFocus);
	connect(presetButton, &QPushButton::clicked, this, [this, presetButton]() {
		auto *menu = new QMenu(presetButton);
		menu->setAttribute(Qt::WA_DeleteOnClose, true);
		presets::fillEffectMenu(menu, device_, this);
		menu->popup(menuPos(presetButton));
	});
	head->addWidget(presetButton);
	layout->addLayout(head);

	auto *body = new QWidget(this);
	layout->addWidget(body, 1);
	if (std::string(device_->type()) == "eq8")
		buildEq(body);
	else if (dynamic_cast<HostedDevice *>(device_.get()))
		buildHosted(body);
	else
		buildGeneric(body);

	timer_.setInterval(33);
	connect(&timer_, &QTimer::timeout, this, &DeviceWindow::tick);
	setEnabled(!Protection::instance()->locked());
}

void DeviceWindow::buildGeneric(QWidget *body)
{
	auto *outer = new QHBoxLayout(body);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->setSpacing(14);
	const std::string type = device_->type();
	if (type == "compressor" || type == "limiter") {
		auto *display = new QVBoxLayout();
		auto *meters = new QHBoxLayout();
		if (type == "compressor") {
			transfer_ = new TransferCurve(device_, body);
			meters->addWidget(transfer_);
		}
		reduction_ = new ReductionMeter(body);
		reduction_->setMinimumWidth(type == "limiter" ? 22 : 12);
		reduction_->setAccessibleName(text("Console.Reduction"));
		meters->addWidget(reduction_);
		display->addLayout(meters, 1);
		readout_ = new QLabel(body);
		readout_->setProperty("console", "value");
		display->addWidget(readout_);
		outer->addLayout(display);
	}
	auto *grid = new QGridLayout();
	grid->setHorizontalSpacing(8);
	grid->setVerticalSpacing(10);
	const auto &params = device_->params();
	const int columns = params.size() > 12 ? 6 : 5;
	for (size_t i = 0; i < params.size(); ++i) {
		QWidget *control = paramControl(device_, i, body, [this]() {
			if (transfer_)
				transfer_->update();
		});
		controls_.push_back(control);
		grid->addWidget(control, static_cast<int>(i) / columns, static_cast<int>(i) % columns);
	}
	outer->addLayout(grid, 1);
}

void DeviceWindow::buildHosted(QWidget *body)
{
	auto *hosted = static_cast<HostedDevice *>(device_.get());
	const bool vst3 = dynamic_cast<Vst3Device *>(hosted) != nullptr;
	auto *layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(10);
	auto *kind = new QLabel(hosted->typeName(), body);
	kind->setProperty("console", "caption");
	hosted_ = new QLabel(body);
	hosted_->setProperty("console", "title");
	layout->addWidget(kind);
	layout->addWidget(hosted_);

	auto *row = new QHBoxLayout();
	auto *choose = new QPushButton(text(hosted->isPlugin() ? "Console.ChoosePlugin" : "Console.FilterSettings"), body);
	choose->setFocusPolicy(Qt::TabFocus);
	choose->setToolTip(text(vst3 ? "Console.Vst3ChooseTip" : "Console.ChoosePluginTip"));
	connect(choose, &QPushButton::clicked, this, [this, hosted]() {
		if (!refuseIfLocked())
			hosted->openSettings(this);
	});
	row->addWidget(choose);
	if (hosted->isPlugin()) {
		auto *open = new QPushButton(text("Console.OpenPlugin"), body);
		open->setFocusPolicy(Qt::TabFocus);
		open->setToolTip(text("Console.OpenPluginTip"));
		connect(open, &QPushButton::clicked, this, [this, hosted]() { hosted->openInterface(this); });
		row->addWidget(open);
	}
	row->addStretch(1);
	for (size_t i = 0; i < device_->params().size(); ++i) {
		QWidget *control = paramControl(device_, i, body);
		controls_.push_back(control);
		row->addWidget(control);
	}
	layout->addLayout(row);
	latency_ = new QLabel(body);
	latency_->setProperty("console", "caption");
	latency_->setVisible(false);
	layout->addWidget(latency_);
	auto *note = new QLabel(hosted->note(), body);
	note->setProperty("console", "caption");
	note->setWordWrap(true);
	layout->addWidget(note);
	layout->addStretch(1);
	resize(520, 220);
}

void DeviceWindow::buildEq(QWidget *body)
{
	auto *layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(8);

	/* Globals: Mode, which channel set to edit, Adaptive Q, Scale, Output. */
	auto *top = new QHBoxLayout();
	auto *edit = new QComboBox(body);
	edit->setAccessibleName(text("Console.EqEdit"));
	auto refreshEdit = [this, edit]() {
		const int mode = static_cast<int>(device_->get(dsp::Eq8::Mode));
		const QSignalBlocker block(edit);
		edit->clear();
		if (mode == dsp::Eq8::Stereo) {
			edit->addItem(text("Console.EqBoth"));
		} else if (mode == dsp::Eq8::LeftRight) {
			edit->addItem(text("Console.EqLeft"));
			edit->addItem(text("Console.EqRight"));
		} else {
			edit->addItem(text("Console.EqMid"));
			edit->addItem(text("Console.EqSide"));
		}
		edit->setEnabled(mode != dsp::Eq8::Stereo);
		if (curve_) {
			if (mode == dsp::Eq8::Stereo)
				curve_->setSet(0);
			edit->setCurrentIndex(curve_->set());
		}
	};
	for (size_t i = 0; i < static_cast<size_t>(dsp::Eq8::kGlobals); ++i) {
		QWidget *control = paramControl(device_, i, body, [this, refreshEdit]() {
			refreshEdit();
			if (curve_)
				curve_->update();
		});
		controls_.push_back(control);
		top->addWidget(control);
		if (i == static_cast<size_t>(dsp::Eq8::Mode))
			top->addWidget(edit);
	}
	top->addStretch(1);
	layout->addLayout(top);

	curve_ = new EqCurve(device_, true, body);
	layout->addWidget(curve_, 1);

	/* Band picker and the picked band's controls. */
	auto *bands = new QHBoxLayout();
	std::vector<QPushButton *> pickers;
	for (int b = 0; b < dsp::Eq8::kBands; ++b) {
		auto *pick = new QPushButton(QString::number(b + 1), body);
		pick->setCheckable(true);
		pick->setAutoExclusive(true);
		pick->setFocusPolicy(Qt::TabFocus);
		pick->setProperty("console", "band");
		pick->setAccessibleName(text("Console.EqBand").arg(b + 1));
		pick->setStyleSheet(themed(QStringLiteral("QPushButton:checked { background: %1; color: @ink; }"))
					    .arg(bandColor(b).name()));
		pickers.push_back(pick);
		bands->addWidget(pick);
	}
	bands->addSpacing(12);
	auto *bandControls = new QHBoxLayout();
	bands->addLayout(bandControls);
	bands->addStretch(1);
	layout->addLayout(bands);

	auto showBand = [this, body, bandControls, pickers](int b) {
		/* Rebuild the five controls for band b of the set being edited. */
		while (QLayoutItem *item = bandControls->takeAt(0)) {
			if (QWidget *w = item->widget()) {
				controls_.erase(std::remove(controls_.begin(), controls_.end(), w), controls_.end());
				w->deleteLater();
			}
			delete item;
		}
		for (int k = 0; k < dsp::Eq8::kBandParams; ++k) {
			QWidget *control = paramControl(device_, dsp::Eq8::index(curve_->set(), b, static_cast<dsp::Eq8::BandParam>(k)),
							body, [this]() { curve_->update(); });
			controls_.push_back(control);
			bandControls->addWidget(control);
		}
		curve_->setSelected(b);
		const QSignalBlocker block(pickers[static_cast<size_t>(b)]);
		pickers[static_cast<size_t>(b)]->setChecked(true);
	};
	for (int b = 0; b < dsp::Eq8::kBands; ++b)
		connect(pickers[static_cast<size_t>(b)], &QPushButton::clicked, this, [showBand, b]() { showBand(b); });
	connect(curve_, &EqCurve::bandPicked, this, showBand);
	connect(curve_, &EqCurve::edited, this, [this]() {
		for (QWidget *c : controls_)
			refreshParamControl(c);
	});
	connect(edit, &QComboBox::activated, this, [this, showBand](int set) {
		curve_->setSet(set);
		showBand(std::max(0, curve_->selected()));
	});
	refreshEdit();
	showBand(2);
	resize(720, 460);
}

void DeviceWindow::refresh()
{
	for (QWidget *c : controls_)
		refreshParamControl(c);
	if (hosted_) {
		auto *hosted = static_cast<HostedDevice *>(device_.get());
		const QString detail = hosted->detail();
		hosted_->setText(detail.isEmpty() ? text(hosted->isPlugin() ? "Console.NoPlugin" : "Console.FilterReady")
						  : detail);
		/* What the console lines the other tracks up with. */
		const int lat = device_->latency();
		latency_->setText(text("Console.PluginLatency").arg(lat).arg(1000.0 * lat / audio_output_get_sample_rate(obs_get_audio()), 0, 'f', 1));
		latency_->setVisible(lat > 0);
		setWindowTitle(QStringLiteral("%1 — %2").arg(deviceTitle(device_), windowTitle().section(QStringLiteral(" — "), -1)));
	}
	if (curve_)
		curve_->update();
}

void DeviceWindow::tick()
{
	if (reduction_) {
		const float gr = device_->meter[0].load();
		reduction_->setReduction(gr);
		if (readout_) {
			readout_->setText(std::string(device_->type()) == "limiter"
						  ? text("Console.LimiterReadout").arg(-gr, 0, 'f', 1).arg(device_->meter[1].load(), 0, 'f', 1)
						  : text("Console.CompReadout").arg(-gr, 0, 'f', 1));
		}
	}
	if (transfer_)
		transfer_->update();
	/* Another view (the rack) may have changed a value. */
	if (++refreshCount_ % 10 == 0)
		refresh();
}

void DeviceWindow::showEvent(QShowEvent *e)
{
	QWidget::showEvent(e);
	refresh();
	timer_.start();
}

void DeviceWindow::hideEvent(QHideEvent *e)
{
	QWidget::hideEvent(e);
	timer_.stop();
}

void openDeviceWindow(const std::shared_ptr<dsp::Device> &device, const QString &stripName, QWidget *parent)
{
	auto &list = windows();
	list.erase(std::remove_if(list.begin(), list.end(), [](const QPointer<DeviceWindow> &w) { return w.isNull(); }),
		   list.end());
	for (auto &w : list)
		if (w->device() == device) {
			w->show();
			w->raise();
			w->activateWindow();
			return;
		}
	auto *w = new DeviceWindow(device, stripName, parent);
	list.push_back(w);
	if (parent) {
		/* Beside the console, cascading. */
		const QRect pr = parent->frameGeometry();
		const int n = static_cast<int>(list.size()) - 1;
		w->move(pr.left() + 60 + 28 * (n % 6), std::max(20, pr.top() - 40 + 28 * (n % 6)));
	}
	w->show();
	w->raise();
}

void toggleDeviceWindow(const std::shared_ptr<dsp::Device> &device, const QString &stripName, QWidget *parent)
{
	for (auto &w : windows())
		if (w && w->device() == device && w->isVisible()) {
			w->close();
			return;
		}
	openDeviceWindow(device, stripName, parent);
}

void closeDeviceWindowsNotOf(const Strip *strip)
{
	for (auto &w : windows()) {
		if (!w)
			continue;
		const bool ours = strip && std::find(strip->rack.begin(), strip->rack.end(), w->device()) != strip->rack.end();
		if (!ours)
			w->close();
	}
}

void closeStaleDeviceWindows()
{
	Console *c = Console::instance();
	for (auto &w : windows()) {
		if (!w)
			continue;
		bool found = false;
		for (Kind k : {Kind::Track, Kind::Return, Kind::Out})
			for (auto &s : c->list(k))
				for (auto &d : s->rack)
					found = found || d == w->device();
		if (!found)
			w->close();
	}
}

void setDeviceWindowsEnabled(bool enabled)
{
	for (auto &w : windows())
		if (w)
			w->setEnabled(enabled);
	setVst3EditorsEnabled(enabled);
}

/* ---------------------------------------------------------------- DevicePanel */

DevicePanel::DevicePanel(Strip *strip, int position, bool compact, QWidget *parent)
	: QFrame(parent),
	  strip_(strip),
	  position_(position),
	  device_(strip->rack[static_cast<size_t>(position)])
{
	setProperty("console", compact ? "chip" : "device");
	setProperty("off", !device_->on());
	setFixedHeight(compact ? 36 : 176);
	const std::string type = device_->type();

	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(8, 6, 8, 8);
	layout->setSpacing(6);

	auto *head = new QHBoxLayout();
	head->setSpacing(4);
	power_ = powerButton(this);
	power_->setChecked(device_->on());
	connect(power_, &QPushButton::toggled, this, [this](bool on) {
		if (refuseIfLocked()) {
			const QSignalBlocker block(power_);
			power_->setChecked(!on);
			return;
		}
		device_->setOn(on);
		setStyleProp(this, "off", !on);
		Console::instance()->touched();
	});
	auto *title = new QPushButton(deviceTitle(device_), this);
	title_ = title;
	title->setProperty("console", "route");
	title->setFocusPolicy(Qt::TabFocus);
	title->setToolTip(text("Console.OpenDeviceTip"));
	title->setAccessibleName(text("Console.OpenDevice").arg(deviceTitle(device_)));
	const QString stripName = strip->name;
	auto open = [this, stripName]() { toggleDeviceWindow(device_, stripName, window()); };
	connect(title, &QPushButton::clicked, this, open);

	if (compact) {
		auto *row = new QHBoxLayout();
		row->setContentsMargins(0, 0, 0, 0);
		row->setSpacing(4);
		row->addWidget(power_);
		row->addWidget(title, 1);
		if (type == "compressor" || type == "limiter") {
			/* Its gain reduction, as a short bar beside the name. */
			reduction_ = new ReductionMeter(this);
			reduction_->setFixedSize(6, 20);
			row->addWidget(reduction_);
		}
		/* Not the full panel's layouts. */
		delete head;
		delete layout;
		auto *chip = new QHBoxLayout(this);
		chip->setContentsMargins(6, 4, 6, 4);
		chip->addLayout(row);
		title->setProperty("console", "chipname");
		return;
	}

	auto tiny = [this](const char *iconName, const QString &tip) {
		auto *b = new QPushButton(this);
		b->setProperty("console", "tiny");
		b->setIcon(icon(iconName, kIcon, 14));
		b->setIconSize(QSize(14, 14));
		b->setToolTip(tip);
		b->setAccessibleName(tip);
		b->setFocusPolicy(Qt::TabFocus);
		return b;
	};
	auto *left = tiny("left", text("Console.MoveLeft"));
	auto *right = tiny("right", text("Console.MoveRight"));
	auto *remove = tiny("trash", text("Console.RemoveDevice"));
	left->setEnabled(position > 0);
	right->setEnabled(position + 1 < static_cast<int>(strip->rack.size()));
	Strip *s = strip;
	const int pos = position;
	connect(left, &QPushButton::clicked, this, [s, pos]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos]() { Console::instance()->moveDevice(s, pos, pos - 1); });
	});
	connect(right, &QPushButton::clicked, this, [s, pos]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos]() { Console::instance()->moveDevice(s, pos, pos + 1); });
	});
	connect(remove, &QPushButton::clicked, this, [s, pos]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos]() {
				Console::instance()->removeDevice(s, pos);
				closeStaleDeviceWindows();
			});
	});
	head->addWidget(power_);
	head->addWidget(title, 1);
	head->addWidget(left);
	head->addWidget(right);
	head->addWidget(remove);
	layout->addLayout(head);

	if (type == "eq8") {
		curve_ = new EqCurve(device_, false, this);
		connect(curve_, &EqCurve::clicked, this, open);
		layout->addWidget(curve_, 1);
		setFixedWidth(232);
		return;
	}
	if (auto *hosted = dynamic_cast<HostedDevice *>(device_.get())) {
		/* A hosted filter: what it runs, a button for its own window, Dry/Wet. */
		hosted_ = new QLabel(hosted->typeName(), this);
		hosted_->setProperty("console", "caption");
		hosted_->setWordWrap(true);
		layout->addWidget(hosted_);
		auto *row = new QHBoxLayout();
		auto *button = new QPushButton(text(hosted->isPlugin() ? "Console.OpenPluginShort" : "Console.FilterSettingsShort"), this);
		button->setFocusPolicy(Qt::TabFocus);
		button->setToolTip(text(hosted->isPlugin() ? "Console.OpenPluginTip" : "Console.ChoosePluginTip"));
		connect(button, &QPushButton::clicked, this, [this, hosted]() {
			if (hosted->isPlugin() && !hosted->detail().isEmpty())
				hosted->openInterface(window());
			else if (!refuseIfLocked())
				hosted->openSettings(window());
		});
		row->addWidget(button);
		QWidget *control = paramControl(device_, 0, this);
		controls_.push_back(control);
		row->addWidget(control);
		layout->addLayout(row, 1);
		setFixedWidth(176);
		return;
	}
	auto *body = new QHBoxLayout();
	auto *grid = new QGridLayout();
	grid->setSpacing(2);
	const auto &params = device_->params();
	int mains = 0;
	for (const auto &p : params)
		mains += p.main ? 1 : 0;
	/* Two rows fit the panel: three columns once there are more than four. */
	const int columns = mains > 4 ? 3 : 2;
	int n = 0;
	for (size_t i = 0; i < params.size() && n < 2 * columns; ++i) {
		if (!params[i].main)
			continue;
		QWidget *control = paramControl(device_, i, this);
		controls_.push_back(control);
		grid->addWidget(control, n / columns, n % columns);
		++n;
	}
	body->addLayout(grid);
	if (type == "compressor" || type == "limiter") {
		reduction_ = new ReductionMeter(this);
		reduction_->setFixedWidth(8);
		body->addWidget(reduction_);
	}
	layout->addLayout(body, 1);
	/* Never narrower than the head: power, the name and three buttons. */
	setFixedWidth(std::max(176, columns * 58 + 18 + (reduction_ ? 12 : 0)));
}

void DevicePanel::contextMenuEvent(QContextMenuEvent *event)
{
	/* On the heap: a rebuild while it is open deletes this panel. */
	auto *menu = new QMenu(window());
	menu->setAttribute(Qt::WA_DeleteOnClose);
	Strip *s = strip_;
	const int pos = position_;
	const int n = static_cast<int>(strip_->rack.size());
	const QString stripName = strip_->name;
	const std::shared_ptr<dsp::Device> device = device_;
	QWidget *top = window();
	menu->addAction(text("Console.OpenDevice").arg(deviceTitle(device_)),
			[device, stripName, top]() { openDeviceWindow(device, stripName, top); });
	presets::fillEffectMenu(menu->addMenu(text("Preset.Menu")), device, top);
	menu->addSeparator();
	/* The desk may change while the menu is open (a desk preset, another
	   collection): act only if this effect is still where it was. */
	auto still = [s, pos, device]() {
		auto *c = Console::instance();
		return c->contains(s) && pos < static_cast<int>(s->rack.size()) &&
		       s->rack[static_cast<size_t>(pos)] == device;
	};
	menu->addAction(text("Console.MoveLeft"), [s, pos, still]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos, still]() {
				if (still())
					Console::instance()->moveDevice(s, pos, pos - 1);
			});
	})->setEnabled(pos > 0);
	menu->addAction(text("Console.MoveRight"), [s, pos, still]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos, still]() {
				if (still())
					Console::instance()->moveDevice(s, pos, pos + 1);
			});
	})->setEnabled(pos + 1 < n);
	menu->addSeparator();
	menu->addAction(text("Console.RemoveDevice"), [s, pos, still]() {
		if (!refuseIfLocked())
			QTimer::singleShot(0, [s, pos, still]() {
				if (still())
					Console::instance()->removeDevice(s, pos);
				closeStaleDeviceWindows();
			});
	});
	menu->popup(event->globalPos());
}

void DevicePanel::tick()
{
	/* Meters every frame; values another view may have changed, three times a second. */
	if (reduction_)
		reduction_->setReduction(device_->meter[0].load());
	if (++ticks_ % 10 != 0)
		return;
	if (curve_)
		curve_->update();
	for (QWidget *c : controls_)
		refreshParamControl(c);
	if (title_) {
		/* A hosted plug-in chosen in OBS's dialog renames the panel. */
		const QString t = deviceTitle(device_);
		if (title_->text() != t) {
			title_->setText(t);
			title_->setAccessibleName(text("Console.OpenDevice").arg(t));
		}
	}
	if (power_->isChecked() != device_->on()) {
		const QSignalBlocker block(power_);
		power_->setChecked(device_->on());
		setStyleProp(this, "off", !device_->on());
	}
}

/* ---------------------------------------------------------------- RackView */

RackView::RackView(QWidget *parent) : QWidget(parent)
{
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(12, 8, 12, 10);
	layout->setSpacing(6);
	title_ = new QLabel(this);
	title_->setProperty("console", "title");
	/* Rack presets, beside the heading: this strip's effects, saved and loaded. */
	auto *head = new QHBoxLayout();
	head->setContentsMargins(0, 0, 0, 0);
	head->addWidget(title_);
	head->addStretch(1);
	presets_ = new MenuButton(text("Preset.Menu"), this);
	presets_->setObjectName("studioMixerRackPresets");
	presets_->setProperty("console", "toolbar");
	presets_->setIcon(icon("preset", kText, 14));
	presets_->setIconSize(QSize(14, 14));
	presets_->setToolTip(text("Preset.RackTip"));
	presets_->setAccessibleName(text("Preset.RackButton"));
	presets_->setFocusPolicy(Qt::TabFocus);
	presets_->setVisible(false);
	connect(presets_, &QPushButton::clicked, this, [this]() {
		if (!strip_ || !Console::instance()->contains(strip_))
			return;
		auto *menu = new QMenu(presets_);
		menu->setAttribute(Qt::WA_DeleteOnClose, true);
		presets::fillRackMenu(menu, strip_, window());
		menu->popup(menuPos(presets_));
	});
	head->addWidget(presets_);
	layout->addLayout(head);
	scroll_ = new QScrollArea(this);
	scroll_->setWidgetResizable(true);
	row_ = new QWidget(scroll_);
	rowLayout_ = new QBoxLayout(QBoxLayout::LeftToRight, row_);
	rowLayout_->setContentsMargins(0, 0, 0, 0);
	rowLayout_->setSpacing(8);
	scroll_->setWidget(row_);
	layout->addWidget(scroll_);
}

void RackView::setMode(Mode mode)
{
	if (mode == mode_)
		return;
	mode_ = mode;
	rebuild();
}

void RackView::setStrip(Strip *strip)
{
	strip_ = strip;
	rebuild();
}

void RackView::rebuild()
{
	/* A column of chips scrolls down; a row (chips or panels) sideways. */
	const bool compact = mode_ != Mode::Full;
	const bool column = mode_ == Mode::ChipColumn;
	rowLayout_->setDirection(column ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
	if (column) {
		scroll_->setMinimumHeight(0);
		scroll_->setMaximumHeight(QWIDGETSIZE_MAX);
	} else {
		scroll_->setFixedHeight(compact ? 52 : 196);
	}
	scroll_->setVerticalScrollBarPolicy(column ? Qt::ScrollBarAsNeeded : Qt::ScrollBarAlwaysOff);
	scroll_->setHorizontalScrollBarPolicy(column ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded);
	panels_.clear();
	while (QLayoutItem *item = rowLayout_->takeAt(0)) {
		if (QWidget *w = item->widget())
			w->deleteLater();
		delete item;
	}
	presets_->setVisible(strip_ != nullptr);
	if (!strip_) {
		title_->setText(text("Console.NoStrip"));
		return;
	}
	title_->setText(text("Console.DevicesOf").arg(strip_->name));
	for (int i = 0; i < static_cast<int>(strip_->rack.size()); ++i) {
		auto *panel = new DevicePanel(strip_, i, compact, row_);
		panels_.push_back(panel);
		rowLayout_->addWidget(panel);
		if (!compact && i + 1 < static_cast<int>(strip_->rack.size())) {
			/* The signal flows left to right (top to bottom when compact). */
			auto *arrow = new QLabel(row_);
			arrow->setPixmap(icon("right", kMuted, kIconXS).pixmap(kIconXS, kIconXS));
			arrow->setAccessibleName(QString());
			rowLayout_->addWidget(arrow, 0, Qt::AlignVCenter);
		}
	}
	/* A round "+" with its name under it (beside it when compact), after
	   the last device. */
	auto *addBox = new QWidget(row_);
	QBoxLayout *addLayout = compact ? static_cast<QBoxLayout *>(new QHBoxLayout(addBox))
					 : static_cast<QBoxLayout *>(new QVBoxLayout(addBox));
	addLayout->setContentsMargins(4, 0, 4, 0);
	addLayout->setSpacing(compact ? 6 : 4);
	auto *add = new QPushButton(addBox);
	add->setProperty("console", compact ? "addsmall" : "add");
	add->setIcon(icon("plus", kText, compact ? 14 : 18));
	add->setIconSize(compact ? QSize(14, 14) : QSize(18, 18));
	add->setToolTip(text("Console.AddDevice"));
	add->setAccessibleName(text("Console.AddDevice"));
	add->setFocusPolicy(Qt::TabFocus);
	add->setEnabled(static_cast<int>(strip_->rack.size()) < kMaxRack);
	auto *addLabel = new QLabel(text("Console.AddDevice"), addBox);
	addLabel->setProperty("console", "caption");
	addLabel->setAlignment(Qt::AlignHCenter);
	addLayout->addStretch(1);
	addLayout->addWidget(add, 0, compact ? Qt::AlignVCenter : Qt::AlignHCenter);
	addLayout->addWidget(addLabel, 0, compact ? Qt::AlignVCenter : Qt::Alignment());
	addLayout->addStretch(1);
	Strip *s = strip_;
	connect(add, &QPushButton::clicked, this, [this, add, s]() {
		if (refuseIfLocked())
			return;
		/* On the heap and without exec(): the rack may rebuild (and delete
		   this button) while the menu is open, e.g. when OBS closes, and a
		   button deleting a menu that lives on the stack corrupts the heap. */
		auto *menu = new QMenu(add);
		menu->setAttribute(Qt::WA_DeleteOnClose, true);
		/* Each effect with a few plain words on what it does, in the menu's
		   second column, so someone new picks the right one. */
		for (const auto &[type, name] : dsp::deviceTypes())
			menu->addAction(text(("Console.Device." + type).c_str()) + QLatin1Char('\t') +
					text(("Console.DeviceHint." + type).c_str()))
				->setData(QString::fromStdString(type));
		/* Plug-ins: VST 2 through OBS's own host, VST 3 through ours; then
		   OBS's other audio filters, hosted. */
		const auto filters = ObsFilterDevice::available();
		menu->addSeparator();
		QMenu *plugins = menu->addMenu(text("Console.Plugins"));
		for (const auto &[id, name] : filters)
			if (id == kVstFilterId)
				plugins->addAction(text("Console.AddVst"))->setData(QString::fromStdString(std::string(kObsDevicePrefix) + id));
		plugins->addAction(text("Console.AddVst3"))->setData(QString::fromUtf8(kVst3DeviceType));
		QMenu *more = nullptr;
		for (const auto &[id, name] : filters) {
			const QString data = QString::fromStdString(std::string(kObsDevicePrefix) + id);
			if (id == kVstFilterId)
				continue;
			if (!more) {
				plugins->addSeparator();
				more = plugins->addMenu(text("Console.ObsFilters"));
			}
			more->addAction(name)->setData(data);
		}
		QWidget *top = window();
		connect(menu, &QMenu::triggered, this, [s, top](QAction *chosen) {
			const std::string type = chosen->data().toString().toStdString();
			const QString stripName = s->name;
			QTimer::singleShot(0, top, [type, s, stripName, top]() {
				/* A VST 3 device starts from a plug-in: pick it first. */
				Vst3Choice pick;
				if (type == kVst3DeviceType && !Vst3Device::pick(top, pick))
					return;
				/* The chooser runs its own event loop: the strip may be gone. */
				if (!Console::instance()->contains(s))
					return;
				/* Tap a tool, its window opens. */
				auto device = Console::instance()->addDevice(s, type);
				if (!device)
					return;
				if (auto *vst3 = dynamic_cast<Vst3Device *>(device.get())) {
					if (!vst3->load(pick, top)) {
						/* Its failure message ran an event loop: take out this
						   device only if it is still where it was put. */
						Strip *at = nullptr;
						int pos = -1;
						if (presets::locate(device.get(), &at, &pos))
							Console::instance()->removeDevice(at, pos);
						return;
					}
					/* Its own window is the one to tap into. */
					vst3->openInterface(top);
					return;
				}
				openDeviceWindow(device, stripName, top);
				/* A new VST device has no plug-in yet: OBS's dialog to pick one. */
				if (auto *hosted = dynamic_cast<HostedDevice *>(device.get()))
					if (hosted->isPlugin() && hosted->detail().isEmpty())
						hosted->openSettings(top);
			});
		});
		menu->popup(menuPos(add));
	});
	rowLayout_->addWidget(addBox);
	rowLayout_->addStretch(1);
}

void RackView::tick()
{
	for (DevicePanel *p : panels_)
		p->tick();
}

} // namespace studiomixer::console
