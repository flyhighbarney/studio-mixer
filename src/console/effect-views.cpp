/*
Studio Mixer: the displays in an effect's own window (see effect-views.hpp).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "effect-views.hpp"

#include "../dsp/air.hpp"
#include "../dsp/biquad.hpp"
#include "../dsp/gate.hpp"
#include "../dsp/imager.hpp"
#include "../dsp/resonance.hpp"
#include "../mixer-style.hpp"
#include "console.hpp"
#include "widgets.hpp"

#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>
#include <deque>

namespace studiomixer::console {

namespace {

constexpr double kMinHz = 20, kMaxHz = 20000;
const QColor kGridLine{0x24, 0x24, 0x24};
const QColor kGridLabel{0x7A, 0x7A, 0x7A}; /* axis numbers: 4.3:1 on the card */

double hzToX(const QRectF &r, double hz)
{
	return r.left() + std::log(hz / kMinHz) / std::log(kMaxHz / kMinHz) * r.width();
}

double xToHz(const QRectF &r, double x)
{
	return kMinHz * std::pow(kMaxHz / kMinHz, std::clamp((x - r.left()) / r.width(), 0.0, 1.0));
}

QFont captionFont(const QWidget *w)
{
	QFont f = w->font();
	f.setPixelSize(kTextCaption);
	return f;
}

/* The display's rounded card. */
void paintCard(QPainter &p, const QRectF &box)
{
	p.setPen(Qt::NoPen);
	p.setBrush(kCard);
	p.drawRoundedRect(box, kCardRadius, kCardRadius);
}

/* Vertical lines at the usual frequencies, labelled under the plot. */
void paintFreqGrid(QPainter &p, const QRectF &plot)
{
	p.setBrush(Qt::NoBrush);
	for (double hz : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0}) {
		const double x = std::round(hzToX(plot, hz)) + 0.5;
		p.setPen(kGridLine);
		p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
		p.setPen(kGridLabel);
		p.drawText(QRectF(x - 20, plot.bottom() + 2, 40, 14), Qt::AlignHCenter | Qt::AlignTop,
			   hz >= 1000 ? QStringLiteral("%1k").arg(hz / 1000) : QString::number(hz));
	}
}

void paintFocus(QPainter &p, const QWidget *w)
{
	if (w->hasFocus())
		paintFocusRing(p, QRectF(w->rect()).adjusted(1, 1, -1, -1), kCardRadius - 1);
}

/* Up fast, down slow, like the EQ's analyser. */
void smoothUp(float &s, float v, float fall)
{
	s = v > s ? s + 0.6f * (v - s) : std::max(v, s - fall);
}

} // namespace

/* ---------------------------------------------------------------- EffectDisplay */

EffectDisplay::EffectDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent)
	: QWidget(parent),
	  device_(std::move(device))
{
	setFocusPolicy(Qt::TabFocus);
	setMouseTracking(true);
	timer_.setInterval(33); /* 30 frames a second at most */
	connect(&timer_, &QTimer::timeout, this, [this]() { poll(); });
}

void EffectDisplay::stopWatching()
{
	if (!watching_)
		return;
	watching_ = false;
	timer_.stop();
	watch(false);
}

void EffectDisplay::showEvent(QShowEvent *ev)
{
	QWidget::showEvent(ev);
	if (watching_)
		return;
	watching_ = true;
	watch(true);
	timer_.start();
}

void EffectDisplay::hideEvent(QHideEvent *ev)
{
	stopWatching();
	QWidget::hideEvent(ev);
}

void EffectDisplay::focusInEvent(QFocusEvent *ev)
{
	QWidget::focusInEvent(ev);
	update();
}

void EffectDisplay::focusOutEvent(QFocusEvent *ev)
{
	QWidget::focusOutEvent(ev);
	update();
}

int EffectDisplay::paramIndex(const char *id) const
{
	return device_->find(id);
}

double EffectDisplay::param(int index) const
{
	return index >= 0 ? device_->get(static_cast<size_t>(index)) : 0.0;
}

void EffectDisplay::setParam(int index, double value)
{
	if (index < 0)
		return;
	const dsp::ParamInfo &info = device_->params()[static_cast<size_t>(index)];
	value = std::clamp(value, info.min, info.max);
	if (device_->get(static_cast<size_t>(index)) == value)
		return;
	device_->set(static_cast<size_t>(index), value);
	deviceTouchedByOperator(device_.get());
	Console::instance()->touched();
	emit edited();
	update();
}

namespace {

/* ---------------------------------------------------------------- Resonance */

/* The input's spectrum, the cut hanging from the top in blue, and the Low and
   High edges as handles. */
class ResonanceDisplay : public EffectDisplay {
public:
	ResonanceDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent)
		: EffectDisplay(std::move(device), parent),
		  dev_(dynamic_cast<dsp::Resonance *>(device_.get()))
	{
		low_ = paramIndex("low");
		high_ = paramIndex("high");
		level_.fill(kLevelBottom);
		cut_.fill(0.0f);
		setAccessibleName(text("Console.Display.Resonance"));
		setAccessibleDescription(text("Console.Display.ResonanceDesc"));
	}
	~ResonanceDisplay() override { stopWatching(); }

protected:
	void watch(bool on) override
	{
		if (dev_)
			dev_->watch(on);
		if (on)
			hasData_ = false;
	}

	void poll() override
	{
		if (!dev_ || !dev_->latest(tapLevel_.data(), tapCut_.data()))
			return;
		for (size_t i = 0; i < kPoints; ++i) {
			const float lv = std::clamp(tapLevel_[i], static_cast<float>(kLevelBottom), static_cast<float>(kLevelTop));
			if (!hasData_) {
				level_[i] = lv;
				cut_[i] = tapCut_[i];
			} else {
				smoothUp(level_[i], lv, 0.5f);
				cut_[i] += 0.5f * (tapCut_[i] - cut_[i]);
			}
		}
		hasData_ = true;
		update();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		paintCard(p, rect());
		const QRectF pl = plot();
		p.setFont(captionFont(this));
		paintFreqGrid(p, pl);

		auto levelY = [&](double db) {
			return pl.top() + (kLevelTop - std::clamp(db, kLevelBottom, kLevelTop)) / (kLevelTop - kLevelBottom) * pl.height();
		};
		auto cutY = [&](double db) { return pl.top() + std::clamp(db, 0.0, kCutRange) / kCutRange * pl.height() * 0.5; };
		auto pointX = [&](size_t i) { return pl.left() + static_cast<double>(i) / (kPoints - 1) * pl.width(); };

		/* Level scale on the right, cut scale (what the blue shows) on the left. */
		p.setBrush(Qt::NoBrush);
		for (double db : {-20.0, -40.0, -60.0, -80.0}) {
			const double y = std::round(levelY(db)) + 0.5;
			p.setPen(kGridLine);
			p.drawLine(QPointF(pl.left(), y), QPointF(pl.right(), y));
			p.setPen(kGridLabel);
			p.drawText(QRectF(pl.right() + 3, y - 7, 30, 14), Qt::AlignLeft | Qt::AlignVCenter, QString::number(db));
		}
		QColor cutLabel = kBlue;
		cutLabel.setAlpha(190);
		p.setPen(cutLabel);
		for (double db : {6.0, 12.0, 18.0})
			p.drawText(QRectF(2, cutY(db) - 7, pl.left() - 6, 14), Qt::AlignRight | Qt::AlignVCenter,
				   QStringLiteral("-%1").arg(db));

		/* The spectrum. */
		{
			QPainterPath line, area;
			area.moveTo(pl.left(), pl.bottom());
			for (size_t i = 0; i < kPoints; ++i) {
				const QPointF pt(pointX(i), levelY(level_[i]));
				area.lineTo(pt);
				if (i == 0)
					line.moveTo(pt);
				else
					line.lineTo(pt);
			}
			area.lineTo(pl.right(), pl.bottom());
			area.closeSubpath();
			QColor fill = kMuted;
			fill.setAlpha(55);
			p.fillPath(area, fill);
			QColor edge = kMuted;
			edge.setAlpha(170);
			p.setPen(QPen(edge, 1.2));
			p.drawPath(line);
		}

		/* The cut: filled, hanging from the top. */
		{
			QPainterPath line, area;
			area.moveTo(pl.left(), pl.top());
			for (size_t i = 0; i < kPoints; ++i) {
				const QPointF pt(pointX(i), cutY(cut_[i]));
				area.lineTo(pt);
				if (i == 0)
					line.moveTo(pt);
				else
					line.lineTo(pt);
			}
			area.lineTo(pl.right(), pl.top());
			area.closeSubpath();
			QColor fill = kBlue;
			fill.setAlpha(105);
			p.fillPath(area, fill);
			p.setPen(QPen(kBlue, 1.6));
			p.drawPath(line);
		}

		/* Outside Low..High it does nothing: dimmed. */
		const double xl = edgeX(0), xh = edgeX(1);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 120));
		if (xl > pl.left())
			p.drawRect(QRectF(pl.left(), pl.top(), xl - pl.left(), pl.height()));
		if (xh < pl.right())
			p.drawRect(QRectF(xh, pl.top(), pl.right() - xh, pl.height()));

		/* The handles. */
		for (int w = 0; w < 2; ++w) {
			const double x = w == 0 ? xl : xh;
			const int index = w == 0 ? low_ : high_;
			QColor lineColor = kBlue;
			lineColor.setAlpha(170);
			p.setPen(QPen(lineColor, 1.0));
			p.drawLine(QPointF(x, pl.top()), QPointF(x, pl.bottom()));
			const QPointF c(x, pl.bottom() - 14);
			const bool active = w == active_ && (hasFocus() || drag_ == w);
			p.setPen(QPen(active ? kText : kBlue, active ? 2.0 : 1.2));
			p.setBrush(kBlue);
			p.drawEllipse(c, 7, 7);
			if (index >= 0) {
				p.setPen(kText);
				const double lx = std::clamp(x, pl.left() + 32, pl.right() - 32);
				p.drawText(QRectF(lx - 32, c.y() - 26, 64, 14), Qt::AlignCenter,
					   formatValue(device_->params()[static_cast<size_t>(index)], param(index)));
			}
		}

		/* Which is which. */
		QRectF legend(pl.left(), 3, pl.width(), 14);
		p.setPen(kMuted);
		p.drawText(legend, Qt::AlignLeft | Qt::AlignVCenter, text("Console.Display.Input"));
		p.setPen(kBlue);
		p.drawText(legend, Qt::AlignRight | Qt::AlignVCenter, text("Console.Display.Cut"));
		paintFocus(p, this);
	}

	void mousePressEvent(QMouseEvent *ev) override
	{
		if (ev->button() != Qt::LeftButton)
			return;
		const int w = hit(ev->position());
		if (w >= 0) {
			drag_ = active_ = w;
			update();
		}
	}

	void mouseMoveEvent(QMouseEvent *ev) override
	{
		if (drag_ < 0 || !(ev->buttons() & Qt::LeftButton)) {
			setCursor(hit(ev->position()) >= 0 ? Qt::SizeHorCursor : Qt::ArrowCursor);
			return;
		}
		moveEdge(drag_, xToHz(plot(), ev->position().x()));
	}

	void mouseReleaseEvent(QMouseEvent *) override
	{
		drag_ = -1;
		update();
	}

	void mouseDoubleClickEvent(QMouseEvent *ev) override
	{
		const int w = hit(ev->position());
		if (w < 0)
			return;
		const int index = w == 0 ? low_ : high_;
		if (index >= 0)
			moveEdge(w, device_->params()[static_cast<size_t>(index)].def);
	}

	void keyPressEvent(QKeyEvent *ev) override
	{
		const int step = (ev->modifiers() & Qt::ShiftModifier) ? 4 : 1;
		switch (ev->key()) {
		case Qt::Key_Left:
		case Qt::Key_Right: {
			const int index = active_ == 0 ? low_ : high_;
			const double f = std::pow(2.0, step / 12.0);
			moveEdge(active_, param(index) * (ev->key() == Qt::Key_Right ? f : 1.0 / f));
			break;
		}
		case Qt::Key_Up:
		case Qt::Key_Down:
			active_ = 1 - active_;
			update();
			break;
		default:
			EffectDisplay::keyPressEvent(ev);
		}
	}

private:
	static constexpr size_t kPoints = dsp::Resonance::kTapPoints;
	static constexpr double kLevelTop = 0, kLevelBottom = -90, kCutRange = 24;

	QRectF plot() const { return QRectF(rect()).adjusted(32, 20, -34, -18); }

	double edgeX(int which) const
	{
		const double hz = std::clamp(param(which == 0 ? low_ : high_), kMinHz, kMaxHz);
		return hzToX(plot(), hz);
	}

	int hit(const QPointF &pt) const
	{
		int best = -1;
		double bestD = 12;
		for (int w = 0; w < 2; ++w) {
			const double d = std::abs(pt.x() - edgeX(w));
			if (d < bestD)
				bestD = d, best = w;
		}
		return best;
	}

	/* Low may not pass High. */
	void moveEdge(int which, double hz)
	{
		if (which == 0)
			setParam(low_, std::min(hz, param(high_)));
		else
			setParam(high_, std::max(hz, param(low_)));
	}

	dsp::Resonance *dev_;
	int low_ = -1, high_ = -1;
	int drag_ = -1, active_ = 0;
	bool hasData_ = false;
	std::array<float, kPoints> level_, cut_, tapLevel_, tapCut_;
};

/* ---------------------------------------------------------------- Air */

/* The response now (blue), flattening as the input gets loud, over the
   response on quiet material (dashed); the two bands as handles. */
class AirDisplay : public EffectDisplay {
public:
	AirDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent)
		: EffectDisplay(std::move(device), parent),
		  dev_(dynamic_cast<dsp::Air *>(device_.get()))
	{
		midFreq_ = paramIndex("mid_freq");
		highFreq_ = paramIndex("high_freq");
		midAir_ = paramIndex("mid_air");
		highAir_ = paramIndex("high_air");
		setAccessibleName(text("Console.Display.Air"));
		setAccessibleDescription(text("Console.Display.AirDesc"));
	}
	~AirDisplay() override { stopWatching(); }

protected:
	void watch(bool) override {} /* its gains are always published */

	void poll() override
	{
		if (!dev_)
			return;
		const double m = dev_->midGainDb(), h = dev_->highGainDb();
		const double f1 = param(midFreq_), f2 = param(highFreq_), a1 = param(midAir_), a2 = param(highAir_);
		if (std::abs(m - lastMid_) < 0.02 && std::abs(h - lastHigh_) < 0.02 && f1 == lastF1_ && f2 == lastF2_ &&
		    a1 == lastA1_ && a2 == lastA2_)
			return;
		lastMid_ = m, lastHigh_ = h, lastF1_ = f1, lastF2_ = f2, lastA1_ = a1, lastA2_ = a2;
		update();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		paintCard(p, rect());
		const QRectF pl = plot();
		p.setFont(captionFont(this));
		paintFreqGrid(p, pl);
		p.setBrush(Qt::NoBrush);
		for (double db : {-12.0, -6.0, 0.0, 6.0, 12.0}) {
			const double y = std::round(yOf(db)) + 0.5;
			p.setPen(db == 0.0 ? kRaised : kGridLine);
			p.drawLine(QPointF(pl.left(), y), QPointF(pl.right(), y));
			if (db != 0.0) {
				p.setPen(kGridLabel);
				p.drawText(QRectF(2, y - 7, pl.left() - 6, 14), Qt::AlignRight | Qt::AlignVCenter,
					   QString::number(db));
			}
		}
		if (!dev_)
			return;

		const Curve now = curveNow(), rest = curveRest();
		const int step = 2;
		QPainterPath live, area, quiet;
		const double y0 = yOf(0);
		area.moveTo(pl.left(), y0);
		for (int x = 0; x <= static_cast<int>(pl.width()); x += step) {
			const double hz = xToHz(pl, pl.left() + x);
			const QPointF pn(pl.left() + x, yOf(now.db(hz)));
			const QPointF pr(pl.left() + x, yOf(rest.db(hz)));
			area.lineTo(pn);
			if (x == 0)
				live.moveTo(pn), quiet.moveTo(pr);
			else
				live.lineTo(pn), quiet.lineTo(pr);
		}
		area.lineTo(pl.right(), y0);
		area.closeSubpath();
		QColor fill = kBlue;
		fill.setAlpha(45);
		p.fillPath(area, fill);
		p.setPen(QPen(kMuted, 1.2, Qt::DashLine));
		p.drawPath(quiet);
		p.setPen(QPen(kBlue, 2.0));
		p.drawPath(live);

		for (int w = 0; w < 2; ++w) {
			const QPointF c = handle(w, now);
			const bool active = w == active_ && (hasFocus() || drag_ == w);
			p.setPen(QPen(active ? kText : kBlue, active ? 2.0 : 1.2));
			p.setBrush(kBlue);
			p.drawEllipse(c, 7, 7);
			const int index = w == 0 ? midFreq_ : highFreq_;
			if (index >= 0) {
				const double hz = param(index);
				const QString label = QStringLiteral("%1  %2").arg(
					formatValue(device_->params()[static_cast<size_t>(index)], hz), dbText(static_cast<float>(now.db(hz))));
				const double lx = std::clamp(c.x(), pl.left() + 56, pl.right() - 56);
				const double ly = c.y() < pl.top() + 28 ? c.y() + 10 : c.y() - 24;
				p.setPen(kText);
				p.drawText(QRectF(lx - 56, ly, 112, 14), Qt::AlignCenter, label);
			}
		}

		QRectF legend(pl.left(), 3, pl.width(), 14);
		p.setPen(kMuted);
		p.drawText(legend, Qt::AlignLeft | Qt::AlignVCenter, text("Console.Display.Quiet"));
		p.setPen(kBlue);
		p.drawText(legend, Qt::AlignRight | Qt::AlignVCenter, text("Console.Display.Now"));
		paintFocus(p, this);
	}

	void mousePressEvent(QMouseEvent *ev) override
	{
		if (ev->button() != Qt::LeftButton || !dev_)
			return;
		const int w = hit(ev->position());
		if (w >= 0) {
			drag_ = active_ = w;
			update();
		}
	}

	void mouseMoveEvent(QMouseEvent *ev) override
	{
		if (drag_ < 0 || !(ev->buttons() & Qt::LeftButton)) {
			setCursor(hit(ev->position()) >= 0 ? Qt::SizeHorCursor : Qt::ArrowCursor);
			return;
		}
		setParam(drag_ == 0 ? midFreq_ : highFreq_, xToHz(plot(), ev->position().x()));
	}

	void mouseReleaseEvent(QMouseEvent *) override
	{
		drag_ = -1;
		update();
	}

	void mouseDoubleClickEvent(QMouseEvent *ev) override
	{
		const int w = hit(ev->position());
		const int index = w == 0 ? midFreq_ : highFreq_;
		if (w >= 0 && index >= 0)
			setParam(index, device_->params()[static_cast<size_t>(index)].def);
	}

	void keyPressEvent(QKeyEvent *ev) override
	{
		const int step = (ev->modifiers() & Qt::ShiftModifier) ? 4 : 1;
		switch (ev->key()) {
		case Qt::Key_Left:
		case Qt::Key_Right: {
			const int index = active_ == 0 ? midFreq_ : highFreq_;
			const double f = std::pow(2.0, step / 12.0);
			setParam(index, param(index) * (ev->key() == Qt::Key_Right ? f : 1.0 / f));
			break;
		}
		case Qt::Key_Up:
		case Qt::Key_Down:
			active_ = 1 - active_;
			update();
			break;
		default:
			EffectDisplay::keyPressEvent(ev);
		}
	}

private:
	static constexpr double kRangeDb = 12;

	/* The bell and the shelf with given gains, as the audio thread builds them. */
	struct Curve {
		dsp::Coeffs bell, shelf;
		double rate = 48000;
		double db(double hz) const
		{
			return std::clamp(dsp::gainToDb(std::abs(bell.at(hz, rate) * shelf.at(hz, rate))), -kRangeDb * 2, kRangeDb * 2);
		}
	};

	Curve curve(double midDb, double highDb) const
	{
		Curve c;
		c.rate = dev_->rate();
		c.bell = dsp::cookbook(dsp::Shape::Bell, param(midFreq_), 0.7, midDb, c.rate);
		c.shelf = dsp::cookbook(dsp::Shape::HighShelf, param(highFreq_), 0.7071, highDb, c.rate);
		return c;
	}
	Curve curveNow() const { return curve(dev_->midGainDb(), dev_->highGainDb()); }
	Curve curveRest() const
	{
		return curve(dsp::Air::kMidMaxDb * param(midAir_) / 100.0, dsp::Air::kHighMaxDb * param(highAir_) / 100.0);
	}

	QRectF plot() const { return QRectF(rect()).adjusted(32, 20, -12, -18); }
	double yOf(double db) const
	{
		const QRectF pl = plot();
		return pl.top() + (kRangeDb - std::clamp(db, -kRangeDb, kRangeDb)) / (2 * kRangeDb) * pl.height();
	}

	QPointF handle(int which, const Curve &c) const
	{
		const double hz = std::clamp(param(which == 0 ? midFreq_ : highFreq_), kMinHz, kMaxHz);
		return {hzToX(plot(), hz), yOf(c.db(hz))};
	}

	int hit(const QPointF &pt) const
	{
		if (!dev_)
			return -1;
		const Curve c = curveNow();
		int best = -1;
		double bestD = 14 * 14;
		for (int w = 0; w < 2; ++w) {
			const QPointF d = handle(w, c) - pt;
			const double dd = d.x() * d.x() + d.y() * d.y();
			if (dd < bestD)
				bestD = dd, best = w;
		}
		return best;
	}

	dsp::Air *dev_;
	int midFreq_ = -1, highFreq_ = -1, midAir_ = -1, highAir_ = -1;
	int drag_ = -1, active_ = 0;
	double lastMid_ = 1e9, lastHigh_ = 1e9, lastF1_ = 0, lastF2_ = 0, lastA1_ = 0, lastA2_ = 0;
};

/* ---------------------------------------------------------------- Gate */

/* About 4 seconds of the detector's level, scrolling left, with the open
   and close lines (the open line drags), and the gain hanging under it. */
class GateDisplay : public EffectDisplay {
public:
	GateDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent)
		: EffectDisplay(std::move(device), parent),
		  dev_(dynamic_cast<dsp::Gate *>(device_.get()))
	{
		threshold_ = paramIndex("threshold");
		return_ = paramIndex("return");
		setAccessibleName(text("Console.Display.Gate"));
		setAccessibleDescription(text("Console.Display.GateDesc"));
	}
	~GateDisplay() override { stopWatching(); }

protected:
	void watch(bool on) override
	{
		if (dev_)
			dev_->watch(on);
		if (on) {
			cursor_ = UINT64_MAX;
			hist_.clear();
			span_ = 0;
		}
	}

	void poll() override
	{
		if (!dev_)
			return;
		float level[256], gain[256], secs[256];
		size_t n;
		while ((n = dev_->readTap(cursor_, level, gain, secs, 256)) > 0) {
			for (size_t i = 0; i < n; ++i) {
				hist_.push_back({level[i], gain[i], secs[i]});
				span_ += secs[i];
			}
			if (n < 256)
				break;
		}
		while (hist_.size() > 1 && span_ - hist_.front().seconds > kSpan) {
			span_ -= hist_.front().seconds;
			hist_.pop_front();
		}
		open_ = dev_->meter[1].load() > 0.5f;
		update();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		paintCard(p, rect());
		p.setFont(captionFont(this));
		const QRectF lv = levelRect(), gr = gainRect();

		p.setBrush(Qt::NoBrush);
		for (double db : {-20.0, -40.0, -60.0}) {
			const double y = std::round(levelY(db)) + 0.5;
			p.setPen(kGridLine);
			p.drawLine(QPointF(lv.left(), y), QPointF(lv.right(), y));
			p.setPen(kGridLabel);
			p.drawText(QRectF(2, y - 7, lv.left() - 6, 14), Qt::AlignRight | Qt::AlignVCenter, QString::number(db));
		}
		p.setPen(kGridLine);
		p.drawRect(gr);

		/* History, newest at the right edge. */
		QPainterPath levelLine, levelArea, gainLine, gainArea;
		bool first = true;
		double age = 0, lastX = lv.right();
		for (auto it = hist_.rbegin(); it != hist_.rend(); ++it) {
			const double x = lv.right() - age / kSpan * lv.width();
			if (x < lv.left())
				break;
			const QPointF pl(x, levelY(it->level)), pg(x, gainY(it->gain));
			if (first) {
				levelArea.moveTo(x, lv.bottom());
				levelArea.lineTo(pl);
				levelLine.moveTo(pl);
				gainArea.moveTo(x, gr.top());
				gainArea.lineTo(pg);
				gainLine.moveTo(pg);
				first = false;
			} else {
				levelArea.lineTo(pl);
				levelLine.lineTo(pl);
				gainArea.lineTo(pg);
				gainLine.lineTo(pg);
			}
			lastX = x;
			age += it->seconds;
		}
		if (!first) {
			levelArea.lineTo(lastX, lv.bottom());
			levelArea.closeSubpath();
			gainArea.lineTo(lastX, gr.top());
			gainArea.closeSubpath();
			QColor lf = kMuted;
			lf.setAlpha(55);
			p.fillPath(levelArea, lf);
			p.setPen(QPen(kText, 1.4));
			p.drawPath(levelLine);
			QColor gf = kBlue;
			gf.setAlpha(105);
			p.fillPath(gainArea, gf);
			p.setPen(QPen(kBlue, 1.6));
			p.drawPath(gainLine);
		}

		/* The open and close lines. */
		if (dev_) {
			const double openDb = param(threshold_), closeDb = openDb - param(return_);
			const double yo = levelY(openDb), yc = levelY(closeDb);
			p.setPen(QPen(kMuted, 1.0, Qt::DashLine));
			p.drawLine(QPointF(lv.left(), yc), QPointF(lv.right(), yc));
			const bool active = hasFocus() || drag_;
			p.setPen(QPen(kYellow, 1.4));
			p.drawLine(QPointF(lv.left(), yo), QPointF(lv.right(), yo));
			p.setBrush(kYellow);
			p.setPen(QPen(active ? kText : kYellow, active ? 2.0 : 1.0));
			p.drawEllipse(QPointF(lv.right() - 12, yo), 6, 6);
			p.setPen(kYellow);
			p.drawText(QRectF(lv.left() + 6, yo - 16, 160, 14), Qt::AlignLeft | Qt::AlignVCenter,
				   QStringLiteral("%1 %2").arg(text("Console.Display.Open"), dbText(static_cast<float>(openDb))));
			p.setPen(kMuted);
			p.drawText(QRectF(lv.left() + 6, yc + 2, 160, 14), Qt::AlignLeft | Qt::AlignVCenter,
				   QStringLiteral("%1 %2").arg(text("Console.Display.Close"), dbText(static_cast<float>(closeDb))));
		}

		/* The gate's state, and the gain's name and value. */
		p.setPen(Qt::NoPen);
		p.setBrush(open_ ? kGood : kRaised);
		p.drawEllipse(QPointF(lv.right() - 40, lv.top() + 9), 3.5, 3.5);
		const float gainNow = hist_.empty() ? 0.0f : hist_.back().gain;
		p.setPen(kBlue);
		p.drawText(QRectF(gr.left() + 6, gr.top() + 2, 80, 14), Qt::AlignLeft | Qt::AlignVCenter,
			   text("Console.Display.Gain"));
		p.drawText(QRectF(gr.right() - 106, gr.bottom() - 16, 100, 14), Qt::AlignRight | Qt::AlignVCenter,
			   dbText(gainNow));
		paintFocus(p, this);
	}

	void mousePressEvent(QMouseEvent *ev) override
	{
		if (ev->button() == Qt::LeftButton && onLine(ev->position())) {
			drag_ = true;
			update();
		}
	}

	void mouseMoveEvent(QMouseEvent *ev) override
	{
		if (!drag_ || !(ev->buttons() & Qt::LeftButton)) {
			setCursor(onLine(ev->position()) ? Qt::SizeVerCursor : Qt::ArrowCursor);
			return;
		}
		setParam(threshold_, dbOfY(ev->position().y()));
	}

	void mouseReleaseEvent(QMouseEvent *) override
	{
		drag_ = false;
		update();
	}

	void mouseDoubleClickEvent(QMouseEvent *ev) override
	{
		if (onLine(ev->position()) && threshold_ >= 0)
			setParam(threshold_, device_->params()[static_cast<size_t>(threshold_)].def);
	}

	void keyPressEvent(QKeyEvent *ev) override
	{
		const double step = (ev->modifiers() & Qt::ShiftModifier) ? 5.0 : 1.0;
		if (ev->key() == Qt::Key_Up || ev->key() == Qt::Key_Right)
			setParam(threshold_, param(threshold_) + step);
		else if (ev->key() == Qt::Key_Down || ev->key() == Qt::Key_Left)
			setParam(threshold_, param(threshold_) - step);
		else
			EffectDisplay::keyPressEvent(ev);
	}

private:
	static constexpr double kSpan = 4.0;                    /* seconds shown */
	static constexpr double kTop = 0, kBottom = -80;        /* level, dBFS */
	static constexpr double kGainRange = 60;                /* gain strip, dB */

	struct Sample {
		float level, gain, seconds;
	};

	QRectF levelRect() const
	{
		const QRectF all = QRectF(rect()).adjusted(34, 10, -10, -10);
		return QRectF(all.left(), all.top(), all.width(), all.height() * 0.68);
	}
	QRectF gainRect() const
	{
		const QRectF all = QRectF(rect()).adjusted(34, 10, -10, -10), lv = levelRect();
		return QRectF(all.left(), lv.bottom() + 8, all.width(), all.bottom() - lv.bottom() - 8);
	}
	double levelY(double db) const
	{
		const QRectF lv = levelRect();
		return lv.top() + (kTop - std::clamp(db, kBottom, kTop)) / (kTop - kBottom) * lv.height();
	}
	double dbOfY(double y) const
	{
		const QRectF lv = levelRect();
		return kTop - std::clamp((y - lv.top()) / lv.height(), 0.0, 1.0) * (kTop - kBottom);
	}
	double gainY(double db) const
	{
		const QRectF gr = gainRect();
		return gr.top() + std::clamp(-db, 0.0, kGainRange) / kGainRange * gr.height();
	}
	bool onLine(const QPointF &pt) const
	{
		if (!dev_ || threshold_ < 0)
			return false;
		const QRectF lv = levelRect().adjusted(0, -8, 0, 8);
		return lv.contains(pt) && std::abs(pt.y() - levelY(param(threshold_))) < 9;
	}

	dsp::Gate *dev_;
	int threshold_ = -1, return_ = -1;
	bool drag_ = false, open_ = false;
	uint64_t cursor_ = UINT64_MAX;
	double span_ = 0;
	std::deque<Sample> hist_;
};

/* ---------------------------------------------------------------- Imager */

/* A vectorscope (mono straight up, left and right on the diagonals, newest
   points brightest), the correlation from -1 to +1, and where Bass mono
   takes over. */
class ImagerDisplay : public EffectDisplay {
public:
	ImagerDisplay(std::shared_ptr<dsp::Device> device, QWidget *parent)
		: EffectDisplay(std::move(device), parent),
		  dev_(dynamic_cast<dsp::Imager *>(device_.get()))
	{
		bassMono_ = paramIndex("bassmono");
		bassFreq_ = paramIndex("bassfreq");
		l_.assign(kPoints, 0.0f);
		r_.assign(kPoints, 0.0f);
		buf_.resize(kPoints);
		setAccessibleName(text("Console.Display.Imager"));
		setAccessibleDescription(text("Console.Display.ImagerDesc"));
	}
	~ImagerDisplay() override { stopWatching(); }

	QSize sizeHint() const override { return {560, 210}; }
	QSize minimumSizeHint() const override { return {440, 190}; }

protected:
	void watch(bool on) override
	{
		if (dev_)
			dev_->watch(on);
		if (on) {
			cursor_ = UINT64_MAX;
			count_ = head_ = 0;
		}
	}

	void poll() override
	{
		if (!dev_)
			return;
		float l[256], r[256];
		size_t n;
		double peak = 0;
		while ((n = dev_->readTap(cursor_, l, r, 256)) > 0) {
			for (size_t i = 0; i < n; ++i) {
				l_[head_] = l[i], r_[head_] = r[i];
				head_ = (head_ + 1) % kPoints;
				count_ = std::min(count_ + 1, kPoints);
				peak = std::max({peak, static_cast<double>(std::abs(l[i])), static_cast<double>(std::abs(r[i]))});
			}
			if (n < 256)
				break;
		}
		/* Zoom to the recent peak: quick to back off, slow to come back. */
		peakHold_ = std::max(peak, peakHold_ * 0.995);
		corr_ = dev_->meter[0].load();
		update();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		paintCard(p, rect());
		p.setFont(captionFont(this));

		/* The scope. */
		const QRectF sq = scopeRect();
		p.setPen(Qt::NoPen);
		p.setBrush(kWindow);
		p.drawRoundedRect(sq, kControlRadius, kControlRadius);
		const QPointF c = sq.center();
		const double R = sq.width() / 2 - 6;
		p.setPen(QPen(kGridLine, 1.0));
		p.drawLine(QPointF(c.x(), sq.top() + 4), QPointF(c.x(), sq.bottom() - 4));
		p.drawLine(QPointF(sq.left() + 4, c.y()), QPointF(sq.right() - 4, c.y()));
		p.drawLine(QPointF(c.x() - R * 0.7071, c.y() - R * 0.7071), QPointF(c.x() + R * 0.7071, c.y() + R * 0.7071));
		p.drawLine(QPointF(c.x() + R * 0.7071, c.y() - R * 0.7071), QPointF(c.x() - R * 0.7071, c.y() + R * 0.7071));
		p.setBrush(Qt::NoBrush);
		p.drawEllipse(c, R, R);
		p.setPen(kGridLabel);
		p.drawText(QRectF(sq.left() + 6, sq.top() + 4, 16, 14), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("L"));
		p.drawText(QRectF(sq.right() - 22, sq.top() + 4, 16, 14), Qt::AlignRight | Qt::AlignVCenter, QStringLiteral("R"));

		if (count_ > 0) {
			const double k = 0.45 / std::max(peakHold_, 0.03);
			const size_t first = (head_ + kPoints - count_) % kPoints; /* oldest */
			for (size_t i = 0; i < count_; ++i) {
				const size_t at = (first + i) % kPoints;
				const double l = l_[at], r = r_[at];
				buf_[i] = QPointF(c.x() + (r - l) * k * R, c.y() - (l + r) * k * R);
			}
			p.save();
			p.setClipRect(sq.adjusted(1, 1, -1, -1));
			constexpr int kBuckets = 6;
			for (int b = 0; b < kBuckets; ++b) {
				const size_t from = count_ * static_cast<size_t>(b) / kBuckets;
				const size_t to = count_ * static_cast<size_t>(b + 1) / kBuckets;
				if (to <= from)
					continue;
				QColor col = kBlue;
				col.setAlpha(30 + 45 * b);
				p.setPen(QPen(col, 1.8, Qt::SolidLine, Qt::RoundCap));
				p.drawPoints(buf_.data() + from, static_cast<int>(to - from));
			}
			p.restore();
		}

		/* Correlation. */
		const QRectF rr = QRectF(rect()).adjusted(sq.right() + 20, 12, -14, -12);
		if (rr.width() > 60) {
			p.setPen(kMuted);
			p.drawText(QRectF(rr.left(), rr.top(), rr.width(), 14), Qt::AlignLeft | Qt::AlignVCenter,
				   text("Console.Display.Correlation"));
			const double v = std::clamp(static_cast<double>(corr_), -1.0, 1.0);
			p.drawText(QRectF(rr.left(), rr.top(), rr.width(), 14), Qt::AlignRight | Qt::AlignVCenter,
				   QStringLiteral("%1").arg(v, 0, 'f', 2));
			const QRectF bar(rr.left(), rr.top() + 20, rr.width(), 12);
			p.setPen(Qt::NoPen);
			p.setBrush(kMeterOff);
			p.drawRoundedRect(bar, 6, 6);
			const double mid = bar.center().x();
			const double x = mid + v * bar.width() / 2;
			p.setBrush(v >= 0 ? kBlue : kLive);
			p.drawRoundedRect(QRectF(std::min(mid, x), bar.top(), std::max(std::abs(x - mid), 2.0), bar.height()), 4, 4);
			p.setPen(kText);
			p.drawLine(QPointF(mid, bar.top() - 2), QPointF(mid, bar.bottom() + 2));
			p.setPen(kGridLabel);
			p.drawText(QRectF(bar.left(), bar.bottom() + 2, 30, 14), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("-1"));
			p.drawText(QRectF(mid - 15, bar.bottom() + 2, 30, 14), Qt::AlignCenter, QStringLiteral("0"));
			p.drawText(QRectF(bar.right() - 30, bar.bottom() + 2, 30, 14), Qt::AlignRight | Qt::AlignVCenter,
				   QStringLiteral("+1"));

			/* Bass mono: where the Side is taken out. */
			const bool on = param(bassMono_) > 0.5;
			const double f = param(bassFreq_);
			const QRectF strip = bassRect(rr);
			p.setPen(kMuted);
			p.drawText(QRectF(rr.left(), strip.top() - 20, rr.width(), 14), Qt::AlignLeft | Qt::AlignVCenter,
				   on ? text("Console.Display.BassMono").arg(qRound(f)) : text("Console.Display.BassMonoOff"));
			p.setPen(Qt::NoPen);
			p.setBrush(kMeterOff);
			p.drawRoundedRect(strip, 5, 5);
			const double bx = bassX(strip, f);
			if (on) {
				QColor tint = kBlue;
				tint.setAlpha(80);
				p.setBrush(tint);
				p.drawRoundedRect(QRectF(strip.left(), strip.top(), bx - strip.left(), strip.height()), 5, 5);
			}
			const bool active = hasFocus() || drag_;
			p.setPen(QPen(on ? kBlue : kMuted, 2.0));
			p.drawLine(QPointF(bx, strip.top() - 2), QPointF(bx, strip.bottom() + 2));
			p.setBrush(on ? kBlue : kMuted);
			p.setPen(QPen(active ? kText : (on ? kBlue : kMuted), active ? 2.0 : 1.0));
			p.drawEllipse(QPointF(bx, strip.center().y()), 6, 6);
			p.setPen(kGridLabel);
			for (double hz : {50.0, 100.0, 200.0}) {
				const double tx = bassX(strip, hz);
				p.drawText(QRectF(tx - 18, strip.bottom() + 3, 36, 14), Qt::AlignCenter, QString::number(hz));
			}
		}
		paintFocus(p, this);
	}

	void mousePressEvent(QMouseEvent *ev) override
	{
		if (ev->button() == Qt::LeftButton && onMarker(ev->position())) {
			drag_ = true;
			update();
		}
	}

	void mouseMoveEvent(QMouseEvent *ev) override
	{
		if (!drag_ || !(ev->buttons() & Qt::LeftButton)) {
			setCursor(onMarker(ev->position()) ? Qt::SizeHorCursor : Qt::ArrowCursor);
			return;
		}
		const QRectF strip = bassRect(stripArea());
		setParam(bassFreq_, bassHz(strip, ev->position().x()));
	}

	void mouseReleaseEvent(QMouseEvent *) override
	{
		drag_ = false;
		update();
	}

	void mouseDoubleClickEvent(QMouseEvent *ev) override
	{
		if (onMarker(ev->position()) && bassFreq_ >= 0)
			setParam(bassFreq_, device_->params()[static_cast<size_t>(bassFreq_)].def);
	}

	void keyPressEvent(QKeyEvent *ev) override
	{
		const int step = (ev->modifiers() & Qt::ShiftModifier) ? 4 : 1;
		if (ev->key() == Qt::Key_Left || ev->key() == Qt::Key_Right) {
			const double f = std::pow(2.0, step / 12.0);
			setParam(bassFreq_, param(bassFreq_) * (ev->key() == Qt::Key_Right ? f : 1.0 / f));
		} else {
			EffectDisplay::keyPressEvent(ev);
		}
	}

private:
	static constexpr size_t kPoints = 1536;
	static constexpr double kBassLo = 40, kBassHi = 400;

	QRectF scopeRect() const
	{
		const double side = std::min(static_cast<double>(height()) - 24, width() * 0.45);
		return QRectF(12, (height() - side) / 2, side, side);
	}
	QRectF stripArea() const { return QRectF(rect()).adjusted(scopeRect().right() + 20, 12, -14, -12); }
	QRectF bassRect(const QRectF &rr) const { return QRectF(rr.left() + 6, rr.top() + 98, rr.width() - 12, 24); }
	static double bassX(const QRectF &strip, double hz)
	{
		return strip.left() + std::log(std::clamp(hz, kBassLo, kBassHi) / kBassLo) / std::log(kBassHi / kBassLo) * strip.width();
	}
	static double bassHz(const QRectF &strip, double x)
	{
		return kBassLo * std::pow(kBassHi / kBassLo, std::clamp((x - strip.left()) / strip.width(), 0.0, 1.0));
	}
	bool onMarker(const QPointF &pt) const
	{
		if (bassFreq_ < 0)
			return false;
		const QRectF strip = bassRect(stripArea());
		return strip.width() > 20 && std::abs(pt.x() - bassX(strip, param(bassFreq_))) < 10 &&
		       pt.y() > strip.top() - 8 && pt.y() < strip.bottom() + 8;
	}

	dsp::Imager *dev_;
	int bassMono_ = -1, bassFreq_ = -1;
	bool drag_ = false;
	uint64_t cursor_ = UINT64_MAX;
	std::vector<float> l_, r_;
	std::vector<QPointF> buf_;
	size_t head_ = 0, count_ = 0;
	double peakHold_ = 0.25;
	float corr_ = 1.0f;
};

} // namespace

EffectDisplay *makeEffectDisplay(const std::shared_ptr<dsp::Device> &device, QWidget *parent)
{
	const std::string type = device->type();
	if (type == "resonance")
		return new ResonanceDisplay(device, parent);
	if (type == "air")
		return new AirDisplay(device, parent);
	if (type == "gate")
		return new GateDisplay(device, parent);
	if (type == "imager")
		return new ImagerDisplay(device, parent);
	return nullptr;
}

} // namespace studiomixer::console
