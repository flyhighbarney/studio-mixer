/*
Studio Mixer: Mixing Console controls.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "widgets.hpp"

#include "automation.hpp"
#include "console.hpp"
#include "../mixer-style.hpp"
#include "../analysis/roles.hpp"
#include "../presets/preset-menu.hpp"
#include "label-logic.hpp"
#include "role-icons.hpp"

#include <obs-frontend-api.h>
#include <util/config-file.h>

#include <QComboBox>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QPointer>
#include <QScreen>
#include <QToolButton>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QToolTip>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace studiomixer::console {

namespace {

/* The cap's grip line. */
const QColor kCapLine{0x50, 0x50, 0x50};
constexpr float kMaxDb = 6.0f;

float levelDb(float linear)
{
	return linear <= 0.0000316f ? -90.0f : static_cast<float>(dsp::gainToDb(linear));
}

/* The meters' traffic light (decision-colours) at OBS's own levels, so a
   sound reads the same here and in OBS's Audio Mixer: yellow from -20 dB,
   red from -9 dB (EBU sample peak; OBS's VolumeMeter has them fixed in code). */
constexpr float kWarnDb = -20.0f;
constexpr float kErrorDb = -9.0f;

QColor meterColor(float db)
{
	if (db >= kErrorDb)
		return kLive;
	if (db >= kWarnDb)
		return kYellow;
	return kGood;
}

} // namespace

double toPos(const dsp::ParamInfo &info, double v)
{
	if (info.max <= info.min)
		return 0;
	if (info.scale == dsp::Scale::Log && info.min > 0)
		return std::log(v / info.min) / std::log(info.max / info.min);
	return (v - info.min) / (info.max - info.min);
}

double fromPos(const dsp::ParamInfo &info, double pos)
{
	pos = std::clamp(pos, 0.0, 1.0);
	if (info.scale == dsp::Scale::Log && info.min > 0)
		return info.min * std::pow(info.max / info.min, pos);
	return info.min + pos * (info.max - info.min);
}

namespace {

QString formatNumber(const dsp::ParamInfo &info, double v);

} // namespace

QString dbText(float db)
{
	const QString shown = db <= kSilentDb ? QStringLiteral("-∞ dB") : QStringLiteral("%1 dB").arg(db, 0, 'f', 1);
	return QString(shown).replace(QLatin1Char('-'), QChar(0x2212));
}

QString formatValue(const dsp::ParamInfo &info, double v)
{
	if (info.scale == dsp::Scale::Enum) {
		const size_t i = static_cast<size_t>(std::clamp(static_cast<int>(std::lround(v)), 0,
								 static_cast<int>(info.choices.size()) - 1));
		return info.choices.empty() ? QString::number(v) : QString::fromStdString(info.choices[i]);
	}
	if (info.scale == dsp::Scale::Toggle)
		return v > 0.5 ? text("Console.On") : text("Console.Off");
	const QString shown = formatNumber(info, v);
	/* Negative numbers with a true minus, as everywhere in the look. */
	return QString(shown).replace(QLatin1Char('-'), QChar(0x2212));
}

namespace {

QString formatNumber(const dsp::ParamInfo &info, double v)
{
	const QString unit = QString::fromStdString(info.unit);
	if (info.id == "send" && v <= kSilentDb)
		return text("Console.SendOff");
	if (info.id == "ratio" && v >= info.max)
		return QStringLiteral("∞:1");
	if (unit == ":1")
		return QStringLiteral("%1:1").arg(v, 0, 'f', v < 10 ? 2 : 1);
	if (unit == "Hz")
		return v >= 1000 ? QStringLiteral("%1 kHz").arg(v / 1000, 0, 'f', v >= 10000 ? 1 : 2)
				 : QStringLiteral("%1 Hz").arg(v, 0, 'f', v < 100 ? 1 : 0);
	if (unit == "ms")
		return v >= 1000 ? QStringLiteral("%1 s").arg(v / 1000, 0, 'f', 2)
				 : QStringLiteral("%1 ms").arg(v, 0, 'f', v < 10 ? 2 : v < 100 ? 1 : 0);
	if (unit == "s")
		return QStringLiteral("%1 s").arg(v, 0, 'f', v < 10 ? 2 : 1);
	if (unit == "dB")
		return QStringLiteral("%1 dB").arg(v, 0, 'f', 1);
	if (unit == "%")
		return QStringLiteral("%1%").arg(v, 0, 'f', 0);
	if (info.id == "pan")
		return std::abs(v) < 0.5 ? QStringLiteral("C")
					 : QStringLiteral("%1%2").arg(std::abs(v), 0, 'f', 0).arg(v < 0 ? "L" : "R");
	return QStringLiteral("%1 %2").arg(v, 0, 'f', 2).arg(unit).trimmed();
}

} // namespace

/* ---------------------------------------------------------------- Knob */

Knob::Knob(const dsp::ParamInfo &info, QWidget *parent) : QWidget(parent), info_(info), value_(info.def), color_(kBlue)
{
	setFocusPolicy(Qt::StrongFocus);
	setAccessibleName(QString::fromStdString(info.name));
	setMinimumSize(sizeHint());
	setCursor(Qt::SizeVerCursor);
}

void Knob::setColor(const QColor &color)
{
	color_ = color;
	update();
}

void Knob::setValue(double v, bool announce)
{
	value_ = std::clamp(v, info_.min, info_.max);
	/* A glide's steps move the dial only; its words follow when it ends. */
	if (announce || !announced_) {
		setAccessibleDescription(formatValue(info_, value_));
		announced_ = announce;
	}
	setToolTip(QString::fromStdString(info_.name) + ": " + formatValue(info_, value_));
	update();
}

void Knob::setCompact(bool compact)
{
	if (compact == compact_)
		return;
	compact_ = compact;
	setMinimumSize(sizeHint());
	updateGeometry();
	update();
}

void Knob::commit(double v)
{
	v = std::clamp(v, info_.min, info_.max);
	if (v == value_)
		return;
	setValue(v);
	emit valueChanged(value_);
}

void Knob::moveBy(double delta)
{
	commit(fromPos(info_, toPos(info_, value_) + delta));
}

void Knob::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	const int d = compact_ ? 26 : 32;
	const QRectF dial((width() - d) / 2.0, 2, d, d);
	const double pos = std::clamp(toPos(info_, value_), 0.0, 1.0);
	/* 270° sweep from bottom left to bottom right; bipolar knobs fill from the middle. */
	const bool bipolar = info_.min < 0 && info_.max > 0 && info_.scale == dsp::Scale::Linear;
	const double from = bipolar ? toPos(info_, 0) : 0.0;
	QPen track(kHover, 3.5, Qt::SolidLine, Qt::RoundCap);
	p.setPen(track);
	p.drawArc(dial.adjusted(2, 2, -2, -2), 225 * 16, -270 * 16);
	QPen fill(isEnabled() ? color_ : kMuted, 3.5, Qt::SolidLine, Qt::RoundCap);
	p.setPen(fill);
	p.drawArc(dial.adjusted(2, 2, -2, -2), static_cast<int>((225 - 270 * from) * 16),
		  static_cast<int>(-270 * (pos - from) * 16));
	const double angle = (225 - 270 * pos) * dsp::kPi / 180.0;
	const QPointF c = dial.center();
	p.setPen(QPen(kText, 2, Qt::SolidLine, Qt::RoundCap));
	const double inner = compact_ ? 4 : 5, outer = compact_ ? 9.5 : 12;
	p.drawLine(c + QPointF(std::cos(angle) * inner, -std::sin(angle) * inner),
		   c + QPointF(std::cos(angle) * outer, -std::sin(angle) * outer));
	if (compact_) {
		/* Name and value live in the tooltip. */
		if (hasFocus())
			paintFocusRing(p, dial.adjusted(-1, -1, 1, 1), d / 2.0 + 1);
		return;
	}

	QFont f = font();
	f.setPixelSize(kTextCaption);
	p.setFont(f);
	p.setPen(kMuted);
	p.drawText(QRect(0, d + 3, width(), 12), Qt::AlignHCenter | Qt::AlignTop,
		   fontMetrics().elidedText(QString::fromStdString(info_.name), Qt::ElideRight, width()));
	p.setPen(kText);
	p.drawText(QRect(0, d + 15, width(), 12), Qt::AlignHCenter | Qt::AlignTop, formatValue(info_, value_));
	/* Round the dial, the part the keys turn. */
	if (hasFocus())
		paintFocusRing(p, dial.adjusted(-1, -1, 1, 1), d / 2.0 + 1);
}

void Knob::mousePressEvent(QMouseEvent *e)
{
	dragFrom_ = e->pos();
	dragPos_ = toPos(info_, value_);
	setFocus(Qt::MouseFocusReason);
}

void Knob::mouseMoveEvent(QMouseEvent *e)
{
	if (!(e->buttons() & Qt::LeftButton))
		return;
	const double speed = (e->modifiers() & Qt::ShiftModifier) ? 1.0 / 1500 : 1.0 / 180;
	const QPoint d = e->pos() - dragFrom_;
	commit(fromPos(info_, dragPos_ + (d.x() - d.y()) * speed));
	QToolTip::showText(e->globalPosition().toPoint(), formatValue(info_, value_), this);
}

void Knob::mouseDoubleClickEvent(QMouseEvent *)
{
	commit(info_.def);
}

void Knob::wheelEvent(QWheelEvent *e)
{
	/* Only once clicked or tabbed to: a wheel passing over the console
	   scrolls it instead of changing levels by accident. */
	if (!hasFocus()) {
		e->ignore();
		return;
	}
	const double steps = e->angleDelta().y() / 120.0;
	moveBy(steps * ((e->modifiers() & Qt::ShiftModifier) ? 0.002 : 0.02));
	e->accept();
}

void Knob::keyPressEvent(QKeyEvent *e)
{
	const double fine = (e->modifiers() & Qt::ShiftModifier) ? 0.1 : 1.0;
	switch (e->key()) {
	case Qt::Key_Up:
	case Qt::Key_Right:
		moveBy(0.01 * fine);
		break;
	case Qt::Key_Down:
	case Qt::Key_Left:
		moveBy(-0.01 * fine);
		break;
	case Qt::Key_PageUp:
		moveBy(0.1);
		break;
	case Qt::Key_PageDown:
		moveBy(-0.1);
		break;
	case Qt::Key_Home:
		commit(info_.min);
		break;
	case Qt::Key_End:
		commit(info_.max);
		break;
	case Qt::Key_Delete:
	case Qt::Key_Backspace:
		commit(info_.def);
		break;
	default:
		QWidget::keyPressEvent(e);
	}
}

/* ---------------------------------------------------------------- Fader */

Fader::Fader(QWidget *parent) : QWidget(parent)
{
	setFocusPolicy(Qt::StrongFocus);
	setAccessibleName(text("Console.Volume"));
	setCursor(Qt::SizeVerCursor);
}

/* Cube root of amplitude: 0 dB sits about four-fifths up, -inf at the bottom. */
double Fader::dbToPos(float db)
{
	if (db <= kSilentDb)
		return 0.0;
	return std::cbrt(dsp::dbToGain(db) / dsp::dbToGain(kMaxDb));
}

float Fader::posToDb(double pos)
{
	if (pos <= 0.0005)
		return kSilentDb - 1.0f;
	const float db = static_cast<float>(dsp::gainToDb(pos * pos * pos * dsp::dbToGain(kMaxDb)));
	return db <= kSilentDb ? kSilentDb - 1.0f : std::min(db, kMaxDb);
}

void Fader::setDb(float db, bool announce)
{
	db = std::min(db, kMaxDb);
	/* The strips set it again every few ticks; only a change is news (each
	   description set is an event for screen readers). A glide's steps pass
	   announce false: the words are set once, when it ends. */
	if (db == db_ && !toolTip().isEmpty() && (announced_ || !announce))
		return;
	db_ = db;
	const QString value = dbText(db_);
	if (announce || !announced_) {
		setAccessibleDescription(value);
		announced_ = announce;
	}
	setToolTip(value);
	update();
}

void Fader::commit(float db)
{
	if (db == db_)
		return;
	setDb(db);
	emit dbChanged(db_);
}

void Fader::setLevels(float l, float r)
{
	const float in[2] = {levelDb(l), levelDb(r)};
	const float was[4] = {level_[0], level_[1], hold_[0], hold_[1]};
	for (int ch = 0; ch < 2; ++ch) {
		/* Falls 1.2 dB a frame (≈36 dB/s at 30 fps); the hold line waits a second. */
		level_[ch] = std::max(in[ch], level_[ch] - 1.2f);
		if (in[ch] >= hold_[ch]) {
			hold_[ch] = in[ch];
			holdTicks_[ch] = 30;
		} else if (--holdTicks_[ch] <= 0) {
			hold_[ch] = std::max(in[ch], hold_[ch] - 0.8f);
		}
	}
	/* Silence sits still at the floor: no repaint 30 times a second for it. */
	if (level_[0] != was[0] || level_[1] != was[1] || hold_[0] != was[2] || hold_[1] != was[3])
		update();
}

void Fader::setHorizontal(bool horizontal)
{
	horizontal_ = horizontal;
	updateGeometry();
	update();
}

QRect Fader::track() const
{
	if (horizontal_)
		return QRect(8, 0, width() - 16, height() - 14);
	return QRect(0, 8, width() - 16, height() - 16);
}

void Fader::paintFlat(QPainter &p)
{
	const QRect t = track();
	const int cy = t.center().y();
	auto x = [&t](float db) { return t.left() + static_cast<int>(Fader::dbToPos(db) * t.width()); };
	/* Scale marks: +6, 0, -12, -24, -48 dB. */
	p.setPen(kRaised);
	for (float mark : {6.0f, 0.0f, -12.0f, -24.0f, -48.0f})
		p.drawLine(x(mark), t.top() + 2, x(mark), t.top() + 6);
	p.setPen(Qt::NoPen);
	p.setBrush(kHover);
	p.drawRoundedRect(QRectF(t.left(), cy - 2, t.width(), 4), 2, 2);

	/* Cap: light, upright across the groove. */
	const QRectF cap(x(db_) - 6, cy - 11, 12, 22);
	p.setBrush(isEnabled() ? kCap : kMuted);
	p.drawRoundedRect(cap, 3, 3);
	p.setPen(QPen(kCapLine, 1));
	p.drawLine(QPointF(cap.center().x(), cap.top() + 5), QPointF(cap.center().x(), cap.bottom() - 5));
	if (hasFocus())
		paintFocusRing(p, cap.adjusted(-3, -3, 3, 3), 6);

	/* Meter: two bars along the bottom, louder to the right. */
	for (int ch = 0; ch < 2; ++ch) {
		const QRect bar(t.left(), height() - 12 + ch * 6, t.width(), 4);
		p.setPen(Qt::NoPen);
		p.setBrush(kMeterOff);
		p.drawRect(bar);
		if (level_[ch] > -90) {
			const float edges[3] = {-90.0f, kWarnDb, kErrorDb};
			const float tops[3] = {kWarnDb, kErrorDb, kMaxDb};
			for (int z = 0; z < 3; ++z) {
				if (level_[ch] <= edges[z])
					break;
				const int x0 = x(std::max(edges[z], kSilentDb + 0.1f));
				const int x1 = x(std::min(level_[ch], tops[z]));
				p.setBrush(meterColor(edges[z] + 0.01f));
				p.drawRect(QRect(x0, bar.top(), x1 - x0, bar.height()));
			}
		}
		if (hold_[ch] > -90) {
			p.setBrush(meterColor(hold_[ch]));
			p.drawRect(QRect(x(hold_[ch]) - 1, bar.top(), 2, bar.height()));
		}
	}
}

void Fader::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	if (horizontal_) {
		paintFlat(p);
		return;
	}
	const QRect t = track();
	const int cx = t.center().x();
	/* Scale marks: 0, -12, -24, -48 dB. */
	p.setPen(kRaised);
	for (float mark : {6.0f, 0.0f, -12.0f, -24.0f, -48.0f}) {
		const int y = t.bottom() - static_cast<int>(dbToPos(mark) * t.height());
		p.drawLine(t.left() + 2, y, t.left() + 6, y);
	}
	p.setPen(Qt::NoPen);
	p.setBrush(kHover);
	p.drawRoundedRect(QRectF(cx - 2, t.top(), 4, t.height()), 2, 2);

	/* Cap: light, like the theme's fader caps. */
	const int y = t.bottom() - static_cast<int>(dbToPos(db_) * t.height());
	const QRectF cap(cx - 12, y - 6, 24, 12);
	p.setBrush(isEnabled() ? kCap : kMuted);
	p.drawRoundedRect(cap, 3, 3);
	p.setPen(QPen(kCapLine, 1));
	p.drawLine(QPointF(cap.left() + 5, cap.center().y()), QPointF(cap.right() - 5, cap.center().y()));
	/* Round the cap, the part the keys move. */
	if (hasFocus())
		paintFocusRing(p, cap.adjusted(-3, -3, 3, 3), 6);

	/* Meter: two bars at the right edge. */
	for (int ch = 0; ch < 2; ++ch) {
		const QRect bar(width() - 13 + ch * 6, t.top(), 4, t.height());
		p.setPen(Qt::NoPen);
		p.setBrush(kMeterOff);
		p.drawRect(bar);
		const double lp = level_[ch] <= -90 ? 0.0 : dbToPos(level_[ch]);
		const int h = static_cast<int>(lp * bar.height());
		if (h > 0) {
			/* Paint the zones the level reaches, each in its colour. */
			const float edges[3] = {-90.0f, kWarnDb, kErrorDb};
			const float tops[3] = {kWarnDb, kErrorDb, kMaxDb};
			for (int z = 0; z < 3; ++z) {
				if (level_[ch] <= edges[z])
					break;
				const int y0 = bar.bottom() - static_cast<int>(dbToPos(std::max(edges[z], kSilentDb + 0.1f)) * bar.height());
				const int y1 = bar.bottom() - static_cast<int>(dbToPos(std::min(level_[ch], tops[z])) * bar.height());
				p.setBrush(meterColor(edges[z] + 0.01f));
				p.drawRect(QRect(bar.left(), y1, bar.width(), y0 - y1));
			}
		}
		if (hold_[ch] > -90) {
			const int hy = bar.bottom() - static_cast<int>(dbToPos(hold_[ch]) * bar.height());
			p.setBrush(meterColor(hold_[ch]));
			p.drawRect(QRect(bar.left(), hy, bar.width(), 2));
		}
	}
}

void Fader::mousePressEvent(QMouseEvent *e)
{
	/* A click never jumps the level (that could blast the stream): the
	   fader moves only as far as it is dragged, from where it is. */
	setFocus(Qt::MouseFocusReason);
	dragStartPos_ = dbToPos(db_);
	dragStartY_ = e->pos().y();
	dragStartX_ = e->pos().x();
}

void Fader::mouseMoveEvent(QMouseEvent *e)
{
	if (!(e->buttons() & Qt::LeftButton))
		return;
	const double speed = (e->modifiers() & Qt::ShiftModifier) ? 0.1 : 1.0;
	const double moved = horizontal_ ? double(e->pos().x() - dragStartX_) / std::max(1, track().width())
					 : double(dragStartY_ - e->pos().y()) / std::max(1, track().height());
	const double pos = dragStartPos_ + moved * speed;
	commit(posToDb(std::clamp(pos, 0.0, 1.0)));
	QToolTip::showText(e->globalPosition().toPoint(), toolTip(), this);
}

void Fader::mouseDoubleClickEvent(QMouseEvent *)
{
	commit(0.0f);
}

void Fader::wheelEvent(QWheelEvent *e)
{
	if (!hasFocus()) { /* as Knob: never by a passing wheel */
		e->ignore();
		return;
	}
	const float step = (e->modifiers() & Qt::ShiftModifier) ? 0.1f : 1.0f;
	const float base = db_ <= kSilentDb ? -60.0f : db_;
	commit(std::clamp(base + step * static_cast<float>(e->angleDelta().y() / 120.0), kSilentDb - 1.0f, kMaxDb));
	e->accept();
}

void Fader::keyPressEvent(QKeyEvent *e)
{
	const float step = (e->modifiers() & Qt::ShiftModifier) ? 0.1f : 1.0f;
	const float base = db_ <= kSilentDb ? -60.0f : db_;
	switch (e->key()) {
	case Qt::Key_Up:
	case Qt::Key_Right:
		commit(std::min(kMaxDb, base + step));
		break;
	case Qt::Key_Down:
	case Qt::Key_Left:
		commit(std::max(kSilentDb - 1.0f, base - step));
		break;
	case Qt::Key_PageUp:
		commit(std::min(kMaxDb, base + 6));
		break;
	case Qt::Key_PageDown:
		commit(std::max(kSilentDb - 1.0f, base - 6));
		break;
	case Qt::Key_Home:
		commit(kMaxDb);
		break;
	case Qt::Key_End:
		commit(kSilentDb - 1.0f);
		break;
	case Qt::Key_Delete:
	case Qt::Key_Backspace:
		commit(0.0f);
		break;
	default:
		QWidget::keyPressEvent(e);
	}
}

/* ---------------------------------------------------------------- strips' helpers */

int stripWidth(Density density)
{
	switch (density) {
	case Density::Small:
		return 60;
	case Density::Compact:
		return 80;
	case Density::Expanded:
		break;
	}
	return kStripWidth;
}

const char *densityId(Density density)
{
	return density == Density::Small ? "small" : density == Density::Compact ? "compact" : "expanded";
}

Density densityFromId(const QString &id)
{
	return id == QLatin1String("small")     ? Density::Small
	       : id == QLatin1String("compact") ? Density::Compact
						: Density::Expanded;
}

void deviceTouchedByOperator(const dsp::Device *device)
{
	Strip *strip = nullptr;
	int position = -1;
	if (device && presets::locate(device, &strip, &position))
		Console::instance()->operatorTouchedDevice(strip, position);
}

QString stripSinger(const Strip *strip)
{
	return strip ? Automation::instance()->singer(strip->id) : QString();
}

void setStripSinger(const Strip *strip, const QString &singer)
{
	if (strip)
		Automation::instance()->setSinger(strip->id, singer.trimmed());
}

ElidedLabel::ElidedLabel(const QString &full, QWidget *parent) : QLabel(parent)
{
	setFullText(full);
}

void ElidedLabel::setFullText(const QString &full)
{
	full_ = full;
	setToolTip(full);
	setAccessibleName(full);
	fit();
}

void ElidedLabel::resizeEvent(QResizeEvent *e)
{
	QLabel::resizeEvent(e);
	fit();
}

void ElidedLabel::fit()
{
	setText(fontMetrics().elidedText(full_, Qt::ElideRight, std::max(0, width())));
}

/* ---------------------------------------------------------------- ReductionMeter */

void ReductionMeter::setReduction(float db)
{
	/* Falls back at ~20 dB/s on screen so short dips stay readable. */
	db_ = std::max(db, db_ - 0.7f);
	setToolTip(QStringLiteral("%1 dB").arg(-db_, 0, 'f', 1));
	update();
}

void ReductionMeter::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setPen(Qt::NoPen);
	p.setBrush(kMeterOff);
	p.drawRoundedRect(rect(), 2, 2);
	const int h = static_cast<int>(std::clamp(db_ / 24.0f, 0.0f, 1.0f) * height());
	if (h > 0) {
		p.setBrush(kYellow);
		p.drawRoundedRect(QRect(0, 0, width(), h), 2, 2);
	}
}

/* ---------------------------------------------------------------- buttons */

QPushButton *stateButton(const QString &label, const QString &tip, const char *role, QWidget *parent)
{
	auto *b = new QPushButton(label, parent);
	b->setCheckable(true);
	b->setProperty("console", role);
	b->setToolTip(tip);
	b->setAccessibleName(tip);
	b->setFocusPolicy(Qt::TabFocus);
	return b;
}

QPushButton *powerButton(QWidget *parent)
{
	auto *b = new QPushButton(parent);
	b->setCheckable(true);
	b->setProperty("console", "power");
	b->setIcon(toggleIcon("power", kIcon, kInk, 12));
	b->setIconSize(QSize(12, 12));
	b->setToolTip(text("Console.DeviceOnTip"));
	b->setAccessibleName(text("Console.DeviceOnTip"));
	b->setFocusPolicy(Qt::TabFocus);
	return b;
}

/* ---------------------------------------------------------------- role label */

namespace {

/* The picker: a grid of every role's icon with its name, the current one outlined, and "No label". */
class RolePicker : public QFrame {
public:
	RolePicker(QWidget *anchor, const QString &current, std::function<void(const QString &)> chosen)
		: QFrame(anchor, Qt::Popup)
	{
		setAttribute(Qt::WA_DeleteOnClose, true);
		setProperty("console", "popover");
		setAccessibleName(text("Role.Picker"));
		auto *outer = new QVBoxLayout(this);
		outer->setContentsMargins(8, 8, 8, 8);
		auto *grid = new QGridLayout();
		grid->setSpacing(4);
		outer->addLayout(grid);
		int n = 0;
		QToolButton *focus = nullptr;
		auto add = [&](const QString &id, const QString &fullName, const QString &tip) {
			auto *b = new QToolButton(this);
			b->setProperty("console", "rolepick");
			b->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
			b->setIcon(roleIcon(id, 32, roleFamilyColor(id)));
			b->setIconSize(QSize(32, 32));
			b->setFixedSize(100, 66);
			b->setCheckable(true);
			b->setChecked(id == current);
			b->setFocusPolicy(Qt::StrongFocus);
			b->installEventFilter(this); /* the arrow keys move between the icons */
			buttons_.append(b);
			const QString shortName = fullName.section(QStringLiteral(" ("), 0, 0);
			b->setText(b->fontMetrics().elidedText(shortName, Qt::ElideRight, 92));
			b->setToolTip(tip);
			b->setAccessibleName(fullName);
			if (id == current || (!focus && n == 0))
				focus = b;
			/* The callback is copied first: this popup is deleted once it has closed. */
			connect(b, &QToolButton::clicked, this, [this, id, chosen]() {
				auto pick = chosen;
				close();
				if (pick)
					pick(id);
			});
			grid->addWidget(b, n / kColumns, n % kColumns);
			++n;
		};
		for (const analysis::Role &r : analysis::roles()) {
			const QString id = QString::fromLatin1(r.id);
			const QString name = analysis::roleName(id);
			add(id, name, QStringLiteral("%1 (%2)").arg(name, QString::fromLatin1(r.tag)));
		}
		add(QString(), text("Role.NoLabel"), text("Role.TipNone"));
		first_ = focus;
	}

protected:
	void showEvent(QShowEvent *e) override
	{
		QFrame::showEvent(e);
		if (first_)
			first_->setFocus(Qt::PopupFocusReason);
	}

	/* Arrow keys, Home and End only move the focus between the icons (pickerMove, tested offline); Space and Enter
	   choose the icon that has it. Tab still walks the icons in order. */
	bool eventFilter(QObject *o, QEvent *e) override
	{
		if (e->type() != QEvent::KeyPress)
			return QFrame::eventFilter(o, e);
		auto *k = static_cast<QKeyEvent *>(e);
		auto *b = qobject_cast<QToolButton *>(o);
		const int at = b ? static_cast<int>(buttons_.indexOf(b)) : -1;
		if (at < 0 || (k->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)))
			return QFrame::eventFilter(o, e);
		PickerKey move;
		switch (k->key()) {
		case Qt::Key_Left:
			move = PickerKey::Left;
			break;
		case Qt::Key_Right:
			move = PickerKey::Right;
			break;
		case Qt::Key_Up:
			move = PickerKey::Up;
			break;
		case Qt::Key_Down:
			move = PickerKey::Down;
			break;
		case Qt::Key_Home:
			move = PickerKey::Home;
			break;
		case Qt::Key_End:
			move = PickerKey::End;
			break;
		case Qt::Key_Return:
		case Qt::Key_Enter:
			b->click(); /* a tool button only answers Space by itself */
			return true;
		default:
			return QFrame::eventFilter(o, e);
		}
		const int to = pickerMove(at, static_cast<int>(buttons_.size()), kColumns, move);
		if (to >= 0 && to != at)
			buttons_[to]->setFocus(Qt::TabFocusReason);
		return true;
	}

private:
	static constexpr int kColumns = 5;
	QList<QToolButton *> buttons_;
	QPointer<QToolButton> first_;
};

QPixmap dimmed(const QPixmap &pm, qreal opacity)
{
	QPixmap out(pm.size());
	out.setDevicePixelRatio(pm.devicePixelRatio());
	out.fill(Qt::transparent);
	QPainter p(&out);
	p.setOpacity(opacity);
	p.drawPixmap(0, 0, pm);
	return out;
}

} // namespace

RoleLabel::RoleLabel(int iconPx, QWidget *parent) : QWidget(parent), iconPx_(iconPx)
{
	auto *layout = new QHBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(2);
	layout->addStretch(1);
	button_ = new QPushButton(this);
	button_->setProperty("console", "roleicon");
	button_->setFocusPolicy(Qt::TabFocus);
	button_->setCursor(Qt::PointingHandCursor);
	button_->setIconSize(QSize(iconPx, iconPx));
	button_->setFixedSize(iconPx + 8, iconPx + 8);
	connect(button_, &QPushButton::clicked, this, [this]() { openPicker(); });
	layout->addWidget(button_);
	accept_ = new QPushButton(QStringLiteral("✓"), this);
	accept_->setProperty("console", "roleaccept");
	accept_->setFocusPolicy(Qt::TabFocus);
	accept_->setCursor(Qt::PointingHandCursor);
	accept_->hide();
	connect(accept_, &QPushButton::clicked, this, [this]() {
		/* The suggestion is what the icon shows: its id is kept in the property. */
		const QString suggested = accept_->property("suggestion").toString();
		if (!suggested.isEmpty() && onPick)
			onPick(suggested);
	});
	layout->addWidget(accept_);
	pin_ = new QLabel(text("Role.Pin"), this);
	pin_->setProperty("console", "caption");
	pin_->setToolTip(text("Role.PinTip"));
	pin_->hide();
	layout->addWidget(pin_);
	layout->addStretch(1);
}

void RoleLabel::setLabel(const QString &role, const QString &suggestion)
{
	role_ = role;
	const LabelShow show = planStripLabel(role, suggestion);
	const QString shown = show == LabelShow::Suggested ? suggestion : role;
	QPixmap pm = roleIconPixmap(shown, iconPx_, roleFamilyColor(shown));
	if (show == LabelShow::Suggested)
		pm = dimmed(pm, 0.5);
	button_->setIcon(QIcon(pm));
	QString name, tip;
	if (show == LabelShow::Set) {
		const QString roleName = analysis::roleName(role);
		name = text("Role.ChangeLabel").arg(roleName);
		tip = analysis::isHandsOffRole(role) ? text("Role.TipHandsOff").arg(roleName)
						     : text("Role.TipSet").arg(roleName, analysis::roleTag(role));
	} else if (show == LabelShow::Suggested) {
		const QString suggestedName = analysis::roleName(suggestion);
		name = text("Role.ChangeLabel").arg(text("Role.NoLabel"));
		tip = text("Role.TipSuggest").arg(suggestedName);
		accept_->setToolTip(text("Role.Accept").arg(suggestedName));
		accept_->setAccessibleName(text("Role.AcceptName").arg(suggestedName));
	} else {
		name = text("Role.ChangeLabel").arg(text("Role.NoLabel"));
		tip = text("Role.TipNone");
	}
	accept_->setProperty("suggestion", show == LabelShow::Suggested ? suggestion : QString());
	accept_->setVisible(show == LabelShow::Suggested);
	pin_->setVisible(show == LabelShow::Set && analysis::isHandsOffRole(role));
	button_->setToolTip(tip);
	button_->setAccessibleName(name);
	button_->setAccessibleDescription(tip);
}

void RoleLabel::openPicker()
{
	auto *picker = new RolePicker(button_, role_, [this](const QString &id) {
		if (onPick)
			onPick(id);
	});
	picker->adjustSize();
	QPoint at = button_->mapToGlobal(QPoint(0, button_->height() + 4));
	const QScreen *scr = QGuiApplication::screenAt(at);
	const QRect screen = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);
	at.setX(std::clamp(at.x(), screen.left(), std::max(screen.left(), screen.right() - picker->width())));
	if (at.y() + picker->height() > screen.bottom())
		at.setY(std::max(screen.top(), button_->mapToGlobal(QPoint(0, 0)).y() - picker->height() - 4));
	picker->move(at);
	picker->show();
}

/* ---------------------------------------------------------------- params */

namespace {

class ParamControl : public QWidget {
public:
	ParamControl(std::shared_ptr<dsp::Device> device, size_t index, QWidget *parent, std::function<void()> onChange)
		: QWidget(parent),
		  device_(std::move(device)),
		  index_(index),
		  onChange_(std::move(onChange))
	{
		const dsp::ParamInfo &info = device_->params()[index];
		auto *layout = new QVBoxLayout(this);
		layout->setContentsMargins(0, 0, 0, 0);
		layout->setSpacing(2);
		if (info.scale == dsp::Scale::Toggle) {
			/* A round switch with its name under it, like a knob's. */
			toggle_ = stateButton(QString(), QString::fromStdString(info.name), "switch", this);
			connect(toggle_, &QPushButton::toggled, this, [this](bool on) { set(on ? 1.0 : 0.0); });
			auto *label = new QLabel(QString::fromStdString(info.name), this);
			label->setProperty("console", "caption");
			label->setAlignment(Qt::AlignHCenter);
			layout->addStretch(1);
			layout->addWidget(toggle_, 0, Qt::AlignHCenter);
			layout->addWidget(label);
			layout->addStretch(1);
		} else if (info.scale == dsp::Scale::Enum) {
			auto *label = new QLabel(QString::fromStdString(info.name), this);
			label->setProperty("console", "caption");
			combo_ = new QComboBox(this);
			combo_->setAccessibleName(QString::fromStdString(info.name));
			for (const std::string &c : info.choices)
				combo_->addItem(QString::fromStdString(c));
			connect(combo_, &QComboBox::activated, this, [this](int i) { set(i + device_->params()[index_].min); });
			layout->addStretch(1);
			layout->addWidget(label);
			layout->addWidget(combo_);
			layout->addStretch(1);
		} else {
			knob_ = new Knob(info, this);
			connect(knob_, &Knob::valueChanged, this, [this](double v) { set(v); });
			layout->addWidget(knob_, 0, Qt::AlignHCenter);
		}
		refresh();
	}

	void refresh(bool announce = true)
	{
		const double v = device_->get(index_);
		if (knob_)
			knob_->setValue(v, announce);
		if (combo_) {
			const QSignalBlocker block(combo_);
			combo_->setCurrentIndex(static_cast<int>(std::lround(v - device_->params()[index_].min)));
		}
		if (toggle_) {
			const QSignalBlocker block(toggle_);
			toggle_->setChecked(v > 0.5);
		}
	}

private:
	void set(double v)
	{
		device_->set(index_, v);
		deviceTouchedByOperator(device_.get());
		Console::instance()->touched();
		if (onChange_)
			onChange_();
	}

	std::shared_ptr<dsp::Device> device_;
	size_t index_;
	std::function<void()> onChange_;
	Knob *knob_ = nullptr;
	QComboBox *combo_ = nullptr;
	QPushButton *toggle_ = nullptr;
};

} // namespace

QWidget *paramControl(const std::shared_ptr<dsp::Device> &device, size_t index, QWidget *parent,
		      std::function<void()> onChange)
{
	return new ParamControl(device, index, parent, std::move(onChange));
}

void refreshParamControl(QWidget *control, bool announce)
{
	if (auto *p = dynamic_cast<ParamControl *>(control))
		p->refresh(announce);
}

QString consoleStyle()
{
	return themed(QStringLiteral(R"(
QWidget#studioMixerConsole, QWidget#studioMixerDeviceWindow { background: @window; }
QWidget#studioMixerConsole QWidget, QWidget#studioMixerDeviceWindow QWidget { font-family: @font; color: @text; }
QLabel { background: transparent; font-size: @tBody; }
QLabel[console="caption"] { color: @muted; font-size: @tCaption; }
QLabel[console="title"] { font-size: @tTitle; font-weight: 600; }
QLabel[console="value"] { font-size: @tMeta; color: @text; }
QFrame[console="panel"] { background: @panel; border: none; border-radius: @rPanel; }
QFrame[console="strip"] { background: @card; border: 2px solid @card; border-radius: @rCard; }
QFrame[console="strip"][selected="true"] { border-color: @blue; }
QFrame[console="device"] { background: @card; border: 2px solid @control; border-radius: @rCard; }
QFrame[console="device"][off="true"] { background: @off; }
QFrame[console="device"][selected="true"] { border-color: @blue; }
/* Text buttons are 24px tall, like every in-panel control. */
QPushButton { background: @control; border: 2px solid transparent; border-radius: @rControl; padding: 0px 8px; font-size: @tBody; min-height: @innerM; }
QPushButton:hover { background: @hover; }
QPushButton:disabled { color: @disabled; }
QPushButton[console="toolbar"] { padding: 0px 10px 0px 8px; }
QComboBox:hover { background: @hover; }
QPushButton:focus { border-color: @blue; }
QPushButton[console="route"] { text-align: left; padding: 0px 6px; font-size: @tMeta; background: @panel; }
/* A button that opens a menu: room for its chevron (studiomixer::MenuButton). */
QPushButton[console="route"][menu="true"] { padding-right: 22px; }
QPushButton[console="toolbar"][menu="true"] { padding-right: 24px; }
/* Round buttons. Qt adds the 2px border to min/max sizes, so each radius is
   half of size + 4: 24px M/S/Cue, switches and band picks; 20px power and
   the small rack buttons; 40px Add device. */
QPushButton[console="mute"], QPushButton[console="solo"], QPushButton[console="monitor"], QPushButton[console="switch"], QPushButton[console="band"] { min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px; padding: 0px; border-radius: 12px; font-size: @tMeta; font-weight: 700; }
QPushButton[console="switch"] { background: @hover; }
QPushButton[console="switch"]:hover { background: @raised; }
QPushButton[console="mute"]:checked { background: @liveFill; color: @white; }
QPushButton[console="solo"]:checked, QPushButton[console="monitor"]:checked, QPushButton[console="switch"]:checked { background: @blue; color: @ink; }
QPushButton[console="power"] { min-width: 16px; max-width: 16px; min-height: 16px; max-height: 16px; padding: 0px; border-radius: 10px; background: @hover; }
QPushButton[console="power"]:hover { background: @raised; }
QPushButton[console="power"]:checked { background: @blue; }
QPushButton[console="tiny"] { min-width: 16px; max-width: 16px; min-height: 16px; max-height: 16px; padding: 0px; border-radius: 10px; background: transparent; }
QPushButton[console="tiny"]:hover { background: @hover; }
QPushButton[console="add"] { min-width: 36px; max-width: 36px; min-height: 36px; max-height: 36px; padding: 0px; border-radius: 20px; background: @control; }
QPushButton[console="add"]:hover { background: @hover; }
QPushButton[console="addsmall"] { min-width: 24px; max-width: 24px; min-height: 24px; max-height: 24px; padding: 0px; border-radius: 14px; background: @control; }
QPushButton[console="addsmall"]:hover { background: @hover; }
/* A compact device: a slim chip with its power button and name. */
QFrame[console="chip"] { background: @control; border: 2px solid transparent; border-radius: @rControl; }
QFrame[console="chip"][off="true"] { background: @card; }
QFrame[console="chip"]:hover { border-color: @hover; }
QPushButton[console="chipname"] { background: transparent; text-align: left; padding: 2px 6px; font-size: @tBody; font-weight: 600; }
QPushButton[console="chipname"]:hover { background: transparent; color: @white; }
/* Pressed: one step darker than at rest. After the hover rules, which have
   the same weight. */
QPushButton:pressed, QPushButton[console="switch"]:pressed, QPushButton[console="power"]:pressed, QPushButton[console="tiny"]:pressed, QPushButton[console="add"]:pressed, QPushButton[console="addsmall"]:pressed { background: @panel; }
QPushButton[console="route"]:pressed { background: @window; }
QPushButton[console="chipname"]:pressed { background: transparent; color: @muted; }
QPushButton[console="mute"]:checked:pressed { background: @livePressed; }
QPushButton[console="solo"]:checked:pressed, QPushButton[console="monitor"]:checked:pressed, QPushButton[console="switch"]:checked:pressed, QPushButton[console="power"]:checked:pressed { background: @bluePressed; }
/* Focus on a filled button (custom-a11y-pass): white on red, black on blue
   and on the bands' light colours. */
QPushButton[console="mute"]:checked:focus { border-color: @white; }
QPushButton[console="solo"]:checked:focus, QPushButton[console="monitor"]:checked:focus, QPushButton[console="switch"]:checked:focus, QPushButton[console="power"]:checked:focus, QPushButton[console="band"]:checked:focus { border-color: @ink; }
QComboBox { background: @control; border: 2px solid transparent; border-radius: @rControl; padding: 2px 6px; font-size: @tMeta; min-height: 18px; }
QComboBox:focus { border-color: @blue; }
QComboBox QAbstractItemView { background: @card; color: @text; selection-background-color: @blue; selection-color: @ink; }
QLineEdit { background: @window; border: 2px solid @blue; border-radius: @rControl; padding: 1px 4px; font-size: @tBody; }
QScrollArea { background: transparent; border: none; }
QScrollArea > QWidget > QWidget { background: transparent; }
QScrollBar:horizontal { height: 10px; background: transparent; }
QScrollBar::handle:horizontal { background: @hover; border-radius: 5px; min-width: @controlL; }
QScrollBar:vertical { width: 10px; background: transparent; }
QScrollBar::handle:vertical { background: @hover; border-radius: 5px; min-height: @controlL; }
QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
QScrollBar::add-line, QScrollBar::sub-line { width: 0px; height: 0px; }
QPushButton[console="toolbar"]:checked { background: @blue; color: @ink; }
QPushButton[console="toolbar"]:checked:hover { background: @blueHover; }
QPushButton[console="toolbar"]:checked:pressed { background: @bluePressed; }
QPushButton[console="toolbar"]:checked:focus { border-color: @ink; }
/* The Auto Mix switch: radio buttons (one Tab stop, arrows, "n of 3" for a screen reader) that look like
   the toolbar's toggle buttons, without the radio dot. */
QRadioButton[console="mode"] { background: @control; border: 2px solid transparent; border-radius: @rControl; padding: 0px 10px 0px 8px; font-size: @tBody; min-height: @innerM; spacing: 0px; }
QRadioButton[console="mode"]::indicator { width: 0px; height: 0px; }
QRadioButton[console="mode"]:hover { background: @hover; }
QRadioButton[console="mode"]:pressed { background: @panel; }
QRadioButton[console="mode"]:checked { background: @blue; color: @ink; }
QRadioButton[console="mode"]:checked:hover { background: @blueHover; }
QRadioButton[console="mode"]:checked:pressed { background: @bluePressed; }
QRadioButton[console="mode"]:focus { border-color: @blue; }
QRadioButton[console="mode"]:checked:focus { border-color: @ink; }
QFrame[console="popover"] { background: @card; border: 1px solid @hover; border-radius: @rCard; }
QLabel[console="dot"] { border-radius: 4px; }
QLabel[console="dot"][dot="mute"] { background: @live; }
QLabel[console="dot"][dot="solo"] { background: @blue; }
QPushButton[console="dot"] { border: none; border-radius: 5px; padding: 0px; min-height: 0px; min-width: 0px; }
QPushButton[console="dot"][dot="mute"] { background: @live; }
QPushButton[console="dot"][dot="solo"] { background: @blue; }
QPushButton[console="dot"]:hover { background: @text; }
QPushButton[console="dot"]:focus { border: 2px solid @ink; }
QPushButton[console="roleicon"] { background: transparent; border: 2px solid transparent; border-radius: 6px; padding: 0px; min-height: 0px; min-width: 0px; }
QPushButton[console="roleicon"]:hover { background: @hover; }
QPushButton[console="roleicon"]:pressed { background: @panel; }
QPushButton[console="roleicon"]:focus { border-color: @blue; }
QPushButton[console="roleaccept"] { background: @blue; color: @ink; border: 2px solid transparent; border-radius: 10px; padding: 0px; min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px; font-size: @tMeta; font-weight: 700; }
QPushButton[console="roleaccept"]:hover { background: @blueHover; }
QPushButton[console="roleaccept"]:pressed { background: @bluePressed; }
QPushButton[console="roleaccept"]:focus { border-color: @text; }
QToolButton[console="rolepick"] { background: transparent; border: 2px solid transparent; border-radius: @rControl; font-size: @tMeta; padding: 2px; }
QToolButton[console="rolepick"]:hover { background: @hover; }
QToolButton[console="rolepick"]:checked { background: @control; border-color: @blue; }
QToolButton[console="rolepick"]:focus { border-color: @text; }
QProgressBar { background: @control; border: none; border-radius: 2px; }
QProgressBar::chunk { background: @blue; border-radius: 2px; }
QMenu { background: @card; color: @text; border: 1px solid @hover; }
QMenu::item:selected { background: @blue; color: @ink; }
)"));
}

} // namespace studiomixer::console
