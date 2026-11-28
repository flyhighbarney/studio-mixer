/*
Studio Mixer: the role icons (role-icons.hpp). Every icon is drawn on a 32 x 32
canvas with QPainter: solid ink for the parts that carry the shape, a softer
fill for bodies and heads, and holes cut out where an instrument has one.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "role-icons.hpp"

#include "../analysis/roles.hpp"

#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>

#include <algorithm>
#include <cmath>

namespace studiomixer::console {

namespace {

/* The painter, the ink, and the stroke width of this size (thicker at 16 px, where thin lines vanish). */
struct Art {
	QPainter &p;
	QColor ink;
	double w;

	QColor tint(int alpha) const
	{
		QColor c = ink;
		c.setAlpha(alpha);
		return c;
	}
	/* Outline in ink; width -1 is the standard one. */
	void stroke(double width = -1.0)
	{
		p.setPen(QPen(ink, width < 0.0 ? w : width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
	}
	void fill(int alpha) { p.setBrush(tint(alpha)); }
	void noFill() { p.setBrush(Qt::NoBrush); }
	/* Solid ink, no outline. */
	void solid()
	{
		p.setPen(Qt::NoPen);
		p.setBrush(ink);
	}
	double thin() const { return w * 0.6; }
	/* The 16 px size: fewer, wider keys. */
	bool small() const { return w > 2.8; }
	void line(double x1, double y1, double x2, double y2, double width = -1.0)
	{
		stroke(width);
		noFill();
		p.drawLine(QPointF(x1, y1), QPointF(x2, y2));
	}
	/* Cuts shapes out of what is drawn so far (holes, and a gap round a front shape). */
	void cut(bool on) { p.setCompositionMode(on ? QPainter::CompositionMode_Clear : QPainter::CompositionMode_SourceOver); }
};

/* ---------------------------------------------------------------- voices */

/* A handheld microphone, tilted, with its ball head up. */
void mic(Art &a, double cx, double cy, double angle, double s)
{
	QPainter &p = a.p;
	p.save();
	p.translate(cx, cy);
	p.rotate(angle);
	p.scale(s, s);
	const double w = a.w / s;
	a.solid();
	QPainterPath handle;
	handle.moveTo(-3.3, -2.5);
	handle.lineTo(3.3, -2.5);
	handle.lineTo(2.3, 13.5);
	handle.quadTo(0.0, 16.2, -2.3, 13.5);
	handle.closeSubpath();
	p.drawPath(handle);
	a.stroke(w);
	a.fill(95);
	p.drawEllipse(QPointF(0, -8.6), 6.6, 6.6);
	a.line(-6.0, -8.6, 6.0, -8.6, w * 0.55);
	a.solid();
	p.drawRoundedRect(QRectF(-4.6, -3.8, 9.2, 3.0), 1.2, 1.2);
	p.restore();
}

void drawLeadVocal(Art &a)
{
	mic(a, 17.5, 16.0, -34.0, 1.02);
}

/* The second lead (owner, 2026-11-27): the lead's microphone, a little smaller, with a "2" beside it. */
void drawSecondLead(Art &a)
{
	mic(a, 21.5, 17.5, -30.0, 0.82);
	QPainter &p = a.p;
	a.stroke(a.w * 0.95);
	a.noFill();
	QPainterPath two;
	two.moveTo(2.4, 19.0);
	two.cubicTo(2.4, 14.8, 8.8, 14.8, 8.8, 18.8);
	two.cubicTo(8.8, 21.4, 2.8, 24.2, 2.4, 27.4);
	two.lineTo(9.2, 27.4);
	p.drawPath(two);
}

void drawBgv(Art &a)
{
	mic(a, 11.5, 17.0, -20.0, 0.8);
	/* The second one stands in front: a gap is cut round it. */
	a.p.save();
	a.cut(true);
	a.p.setPen(QPen(Qt::black, 2.6));
	a.p.setBrush(Qt::black);
	a.p.translate(20.5, 17.0);
	a.p.rotate(20.0);
	a.p.scale(0.8, 0.8);
	a.p.drawEllipse(QPointF(0, -8.6), 8.4, 8.4);
	QPainterPath h;
	h.addRoundedRect(QRectF(-5.2, -4.0, 10.4, 21.0), 2, 2);
	a.p.drawPath(h);
	a.cut(false);
	a.p.restore();
	mic(a, 20.5, 17.0, 20.0, 0.8);
}

/* A lectern with a gooseneck microphone. */
void drawSpeech(Art &a)
{
	QPainter &p = a.p;
	/* The lectern: a sloped top over a post and a foot. */
	a.stroke();
	a.fill(95);
	QPolygonF top;
	top << QPointF(3.5, 20.5) << QPointF(28.5, 20.5) << QPointF(25.5, 14.5) << QPointF(6.5, 14.5);
	p.drawPolygon(top);
	a.solid();
	p.drawRect(QRectF(13.8, 21.0, 4.4, 6.0));
	p.drawRoundedRect(QRectF(8.0, 26.6, 16.0, 3.4), 1.2, 1.2);
	/* The gooseneck, bending towards the speaker, and its capsule. */
	QPainterPath neck;
	neck.moveTo(16.0, 14.5);
	neck.lineTo(16.0, 9.5);
	neck.quadTo(16.0, 5.5, 20.0, 5.0);
	a.stroke(a.w * 0.95);
	a.noFill();
	p.drawPath(neck);
	p.save();
	p.translate(22.2, 4.9);
	p.rotate(-80.0);
	a.solid();
	p.drawRoundedRect(QRectF(-2.4, -4.6, 4.8, 8.4), 2.4, 2.4);
	p.restore();
}

/* A person's head and shoulders. */
void bust(Art &a, double cx, double cy, double r, int alpha, double margin)
{
	QPainter &p = a.p;
	const double sx = r * 2.1, sTop = cy + r * 1.35, sBottom = 28.6;
	const double ry = sBottom - sTop;
	if (margin > 0.0) {
		a.cut(true);
		p.setPen(Qt::NoPen);
		p.setBrush(Qt::black);
		p.drawEllipse(QPointF(cx, cy), r + margin, r + margin);
		p.drawChord(QRectF(cx - sx - margin, sTop - margin, 2 * (sx + margin), 2 * (ry + margin)), 0, 180 * 16);
		a.cut(false);
	}
	p.setPen(Qt::NoPen);
	p.setBrush(a.tint(alpha));
	p.drawEllipse(QPointF(cx, cy), r, r);
	p.drawChord(QRectF(cx - sx, sTop, 2 * sx, 2 * ry), 0, 180 * 16);
}

void drawChoir(Art &a)
{
	bust(a, 7.2, 13.4, 3.7, 150, 0.0);
	bust(a, 24.8, 13.4, 3.7, 150, 0.0);
	bust(a, 16.0, 10.6, 5.0, 255, 1.7);
}

/* ---------------------------------------------------------------- strings */

void drawAcoustic(Art &a)
{
	QPainter &p = a.p;
	p.save();
	p.translate(15.6, 15.2);
	p.rotate(40.0);
	p.scale(0.92, 0.92);
	const double w = a.w / 0.92;
	QPainterPath body;
	body.addEllipse(QPointF(0, 0.5), 5.2, 4.2);
	QPainterPath lower;
	lower.addEllipse(QPointF(0, 10.5), 8.2, 7.4);
	body = body.united(lower);
	/* The neck goes under the body's outline. */
	a.solid();
	p.drawRect(QRectF(-1.5, -11.5, 3.0, 11.0));
	p.drawRoundedRect(QRectF(-2.6, -16.4, 5.2, 5.6), 1.4, 1.4);
	a.stroke(w);
	a.fill(95);
	p.drawPath(body);
	/* The round sound hole, and the bridge. */
	a.cut(true);
	a.p.setPen(Qt::NoPen);
	a.p.setBrush(Qt::black);
	a.p.drawEllipse(QPointF(0, 8.4), 3.3, 3.3);
	a.cut(false);
	a.solid();
	p.drawEllipse(QPointF(0, 8.4), 2.4, 2.4);
	p.drawRoundedRect(QRectF(-3.6, 14.3, 7.2, 1.7), 0.8, 0.8);
	p.restore();
}

void drawElectric(Art &a)
{
	QPainter &p = a.p;
	p.save();
	p.translate(16.4, 15.4);
	p.rotate(-38.0);
	p.scale(0.86, 0.86);
	const double w = a.w / 0.86;
	a.solid();
	p.drawRect(QRectF(-1.5, -14.0, 3.0, 16.0));
	p.drawRoundedRect(QRectF(-2.6, -19.0, 5.2, 5.6), 1.4, 1.4);
	/* A double cutaway: two pointed horns. */
	QPainterPath body;
	body.moveTo(-2.4, 1.5);
	body.lineTo(-9.0, -4.0);
	body.quadTo(-11.5, 3.0, -8.4, 9.5);
	body.quadTo(-7.2, 16.6, 0.0, 16.6);
	body.quadTo(7.4, 16.6, 8.6, 10.5);
	body.quadTo(10.6, 4.0, 6.6, -2.0);
	body.lineTo(2.4, 1.5);
	body.closeSubpath();
	a.stroke(w);
	a.fill(95);
	p.drawPath(body);
	a.solid();
	p.drawRoundedRect(QRectF(-4.6, 5.4, 9.2, 2.2), 0.8, 0.8);
	p.drawRoundedRect(QRectF(-4.6, 9.6, 9.2, 2.2), 0.8, 0.8);
	p.drawRoundedRect(QRectF(-3.6, 13.4, 7.2, 1.6), 0.8, 0.8);
	p.restore();
}

/* A bass guitar: upright, with a neck about three times as long as its small offset body, a long headstock with
   its four tuning pegs in a row on one side, two pickups and a bridge. The acoustic guitar is round with a short
   neck and a sound hole; this one is mostly neck. */
void drawBass(Art &a)
{
	QPainter &p = a.p;
	p.save();
	p.translate(16.0, 16.4);
	p.rotate(9.0);
	p.scale(0.93, 0.93);
	const double w = a.w / 0.93;
	a.solid();
	/* The headstock and the long neck. */
	p.drawRoundedRect(QRectF(-2.7, -16.4, 5.4, 7.4), 1.3, 1.3);
	p.drawRect(QRectF(-1.9, -9.5, 3.8, 17.0));
	/* Four tuning pegs in a row down one side of the headstock. */
	for (int i = 0; i < 4; ++i)
		p.drawEllipse(QPointF(-4.7, -15.0 + i * 1.95), 0.95, 0.95);
	/* A small offset body with two horns: the upper one longer. */
	QPainterPath body;
	body.moveTo(-1.8, 6.4);
	body.lineTo(-6.4, 1.8);
	body.quadTo(-10.8, 6.6, -9.0, 11.8);
	body.quadTo(-7.4, 17.0, 0.0, 17.0);
	body.quadTo(7.0, 17.0, 8.2, 12.0);
	body.quadTo(9.2, 8.4, 5.8, 5.8);
	body.lineTo(4.3, 4.4);
	body.lineTo(1.8, 6.4);
	body.closeSubpath();
	a.stroke(w);
	a.fill(95);
	p.drawPath(body);
	a.solid();
	p.drawRoundedRect(QRectF(-3.6, 8.2, 7.2, 1.7), 0.7, 0.7);
	p.drawRoundedRect(QRectF(-3.6, 11.0, 7.2, 1.7), 0.7, 0.7);
	p.drawRoundedRect(QRectF(-3.2, 14.0, 6.4, 1.3), 0.6, 0.6);
	/* Four strings run from the nut over the body to the bridge, cut as hairlines through the neck. */
	a.cut(true);
	a.p.setPen(QPen(Qt::black, 0.28));
	for (int i = 0; i < 4; ++i) {
		const double x = -1.2 + i * 0.8;
		p.drawLine(QPointF(x, -9.0), QPointF(x, 7.0));
	}
	a.cut(false);
	p.restore();
}

/* ---------------------------------------------------------------- drums */

/* A drum seen from the side: the body, and its top head as an ellipse. */
void drumBody(Art &a, double cx, double topY, double rx, double ry, double height, int bodyAlpha, int headAlpha)
{
	QPainter &p = a.p;
	QPainterPath body;
	body.moveTo(cx - rx, topY);
	body.lineTo(cx - rx, topY + height);
	body.arcTo(QRectF(cx - rx, topY + height - ry, 2 * rx, 2 * ry), 180, 180);
	body.lineTo(cx + rx, topY);
	body.closeSubpath();
	a.stroke();
	a.fill(bodyAlpha);
	p.drawPath(body);
	a.fill(headAlpha);
	p.drawEllipse(QPointF(cx, topY), rx, ry);
}

/* A bass drum on its side: the head towards us, the shell behind it, and the beater coming at the head. */
void drawKick(Art &a)
{
	QPainter &p = a.p;
	QPainterPath shell;
	shell.moveTo(12.0, 3.0);
	shell.lineTo(22.0, 3.0);
	shell.arcTo(QRectF(17.5, 3.0, 9.0, 26.0), 90, -180);
	shell.lineTo(12.0, 29.0);
	shell.closeSubpath();
	a.stroke(a.w * 0.95);
	a.fill(70);
	p.drawPath(shell);
	a.stroke(a.w * 1.1);
	a.fill(110);
	p.drawEllipse(QPointF(12.0, 16.0), 8.8, 12.2);
	/* The beater: a stick from below and its big felt ball in the middle of the head. */
	a.line(2.4, 30.0, 9.6, 20.0, a.w * 1.2);
	a.solid();
	p.drawEllipse(QPointF(12.0, 16.4), 3.6, 3.6);
}

void drawSnare(Art &a)
{
	QPainter &p = a.p;
	drumBody(a, 16.0, 16.5, 11.5, 3.8, 9.0, 70, 150);
	/* Lugs, and the snare wires along the bottom. */
	a.stroke(a.thin());
	for (double x : {9.5, 16.0, 22.5})
		p.drawLine(QPointF(x, 20.8), QPointF(x, 25.6));
	/* Two sticks crossing above the head. */
	a.line(4.5, 2.5, 14.0, 13.6, a.w * 1.05);
	a.line(27.5, 2.5, 18.0, 13.6, a.w * 1.05);
	a.solid();
	p.drawEllipse(QPointF(4.3, 2.8), 1.8, 1.8);
	p.drawEllipse(QPointF(27.7, 2.8), 1.8, 1.8);
}

/* A flat cymbal seen at a slant, with its bell. */
void cymbal(Art &a, double cx, double cy, double rx, double ry, double angle, bool bell)
{
	QPainter &p = a.p;
	p.save();
	p.translate(cx, cy);
	p.rotate(angle);
	a.stroke(a.w * 0.9);
	a.fill(150);
	p.drawEllipse(QPointF(0, 0), rx, ry);
	if (bell) {
		a.solid();
		p.drawEllipse(QPointF(0, -0.3), rx * 0.26, ry * 0.62);
	}
	p.restore();
}

/* Two cymbals one above the other on a stand, a gap between them. */
void drawHihat(Art &a)
{
	QPainter &p = a.p;
	a.line(16.0, 6.0, 16.0, 26.0, a.w * 0.9);
	a.line(16.0, 25.0, 7.5, 30.0, a.w * 0.8);
	a.line(16.0, 25.0, 24.5, 30.0, a.w * 0.8);
	cymbal(a, 16.0, 8.4, 12.0, 2.5, -5.0, false);
	cymbal(a, 16.0, 14.8, 12.0, 2.5, 3.0, false);
	a.solid();
	p.drawEllipse(QPointF(16.0, 3.6), 1.9, 1.9);
}

/* A drum on a stand: no sticks, a post and two legs. */
void drawTom(Art &a)
{
	QPainter &p = a.p;
	a.line(16.0, 21.5, 16.0, 25.0, a.w * 0.9);
	a.line(16.0, 25.0, 8.0, 30.0, a.w * 0.9);
	a.line(16.0, 25.0, 24.0, 30.0, a.w * 0.9);
	drumBody(a, 16.0, 7.2, 10.5, 3.4, 10.0, 70, 150);
	a.stroke(a.thin());
	for (double x : {11.5, 20.5})
		p.drawLine(QPointF(x, 11.4), QPointF(x, 16.6));
	a.solid();
	p.drawEllipse(QPointF(6.0, 11.0), 1.3, 1.3);
	p.drawEllipse(QPointF(26.0, 11.0), 1.3, 1.3);
}

/* One big cymbal on a boom arm. */
void drawOverheads(Art &a)
{
	QPainter &p = a.p;
	a.line(7.0, 30.0, 7.0, 21.0, a.w * 0.9);
	a.line(7.0, 21.0, 16.0, 14.5, a.w * 0.9);
	a.line(3.0, 30.0, 12.0, 30.0, a.w * 0.9);
	cymbal(a, 17.0, 10.5, 13.5, 4.4, -13.0, true);
	/* The grooves of the cymbal. */
	p.save();
	p.translate(17.0, 10.5);
	p.rotate(-13.0);
	a.stroke(a.thin());
	a.noFill();
	p.drawEllipse(QPointF(0, 0), 8.6, 2.5);
	p.restore();
}

/* A box seen from a corner, with its round sound hole. */
void drawCajon(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.9);
	a.fill(60);
	QPolygonF top;
	top << QPointF(3.0, 11.0) << QPointF(9.5, 4.5) << QPointF(29.0, 4.5) << QPointF(22.5, 11.0);
	p.drawPolygon(top);
	a.fill(150);
	QPolygonF side;
	side << QPointF(22.5, 11.0) << QPointF(29.0, 4.5) << QPointF(29.0, 22.5) << QPointF(22.5, 29.0);
	p.drawPolygon(side);
	a.fill(105);
	p.drawRect(QRectF(3.0, 11.0, 19.5, 18.0));
	/* The sound hole is a real hole. */
	a.cut(true);
	p.setPen(Qt::NoPen);
	p.setBrush(Qt::black);
	p.drawEllipse(QPointF(12.8, 20.2), 5.8, 5.8);
	a.cut(false);
	a.solid();
	p.drawEllipse(QPointF(12.8, 20.2), 4.4, 4.4);
}

/* ---------------------------------------------------------------- keys */

/* White keys with black keys on top, in the box (x, y, w, h). */
void keybed(Art &a, double x, double y, double w, double h, int whites, bool blackKeys)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.8);
	a.fill(40);
	p.drawRoundedRect(QRectF(x, y, w, h), 1.4, 1.4);
	const double step = w / whites;
	a.stroke(a.thin() * 0.8);
	for (int i = 1; i < whites; ++i)
		p.drawLine(QPointF(x + step * i, y + h * 0.55), QPointF(x + step * i, y + h));
	if (blackKeys) {
		a.solid();
		for (int i = 1; i < whites; ++i) {
			/* A key group of 2 then 3: no black key after the 3rd and the 7th white. */
			if (i % 7 == 3 || i % 7 == 0)
				continue;
			p.drawRect(QRectF(x + step * i - step * 0.28, y, step * 0.56, h * 0.62));
		}
	}
}

/* A keyboard under a raised lid. */
void drawPiano(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.9);
	a.fill(60);
	QPolygonF lid;
	lid << QPointF(3.0, 17.0) << QPointF(8.0, 4.0) << QPointF(29.0, 4.0) << QPointF(29.0, 17.0);
	p.drawPolygon(lid);
	a.line(22.0, 17.0, 24.0, 7.5, a.thin());
	keybed(a, 3.0, 17.0, 26.0, 12.0, a.small() ? 6 : 8, true);
}

/* A synth: knobs on its panel, a keyboard under it. */
void drawKeys(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.9);
	a.fill(60);
	p.drawRoundedRect(QRectF(2.0, 5.0, 28.0, 10.5), 1.8, 1.8);
	a.solid();
	for (double x : {7.5, 13.0, 18.5})
		p.drawEllipse(QPointF(x, 10.2), 2.1, 2.1);
	p.drawRoundedRect(QRectF(23.0, 8.6, 4.6, 3.2), 1.0, 1.0);
	keybed(a, 2.0, 15.5, 28.0, 12.5, a.small() ? 6 : 8, true);
}

/* Two manuals and a pedalboard. */
void drawOrgan(Art &a)
{
	QPainter &p = a.p;
	keybed(a, 7.0, 3.5, 22.0, 7.8, a.small() ? 6 : 8, false);
	keybed(a, 3.0, 12.2, 26.0, 7.8, a.small() ? 6 : 9, false);
	a.stroke(a.w * 0.8);
	a.fill(105);
	const double xs[] = {6.0, 10.4, 14.8, 19.2, 23.6};
	for (int i = 0; i < 5; ++i) {
		const double h = (i % 2 == 0) ? 8.0 : 5.6;
		p.drawRoundedRect(QRectF(xs[i], 29.2 - h, 3.0, h), 1.0, 1.0);
	}
}

/* ---------------------------------------------------------------- others */

/* A saxophone: the neck, a long tube with keys, a bow, and a flared bell. */
void drawSax(Art &a)
{
	QPainter &p = a.p;
	QPainterPath tube;
	tube.moveTo(13.0, 7.0);
	tube.cubicTo(14.4, 12.0, 13.6, 17.0, 13.6, 21.0);
	tube.cubicTo(13.6, 29.0, 25.0, 29.4, 25.4, 21.0);
	tube.lineTo(25.4, 16.0);
	a.stroke(a.w * 2.1);
	a.noFill();
	p.drawPath(tube);
	/* The neck and the mouthpiece. */
	a.line(13.0, 7.0, 7.5, 4.0, a.w * 1.1);
	a.line(7.5, 4.0, 5.6, 3.0, a.w * 1.4);
	/* The bell flares at the top. */
	QPolygonF bell;
	bell << QPointF(21.6, 16.5) << QPointF(29.2, 16.5) << QPointF(31.0, 10.4) << QPointF(19.8, 10.4);
	a.solid();
	p.drawPolygon(bell);
	a.stroke(a.thin());
	a.fill(60);
	p.drawEllipse(QPointF(25.4, 10.4), 5.6, 1.7);
	/* The keys are holes along the tube. */
	a.cut(true);
	p.setPen(Qt::NoPen);
	p.setBrush(Qt::black);
	for (double y : {12.4, 16.2, 20.0})
		p.drawEllipse(QPointF(13.9, y), 1.15, 1.15);
	a.cut(false);
}

/* A speaker with a play triangle in its cone. */
void drawPlayback(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.95);
	a.fill(60);
	p.drawRoundedRect(QRectF(5.5, 2.5, 21.0, 27.0), 3.4, 3.4);
	a.solid();
	p.drawEllipse(QPointF(16.0, 8.4), 2.3, 2.3);
	a.stroke(a.w * 0.9);
	a.fill(95);
	p.drawEllipse(QPointF(16.0, 19.6), 7.2, 7.2);
	a.solid();
	QPolygonF play;
	play << QPointF(13.6, 15.8) << QPointF(13.6, 23.4) << QPointF(20.0, 19.6);
	p.drawPolygon(play);
}

/* An effect return: a hit that repeats and fades (four bars, each shorter and fainter) and an arrow that comes
   back round to the first. Nothing round, so it cannot be mistaken for a record button. */
void drawFx(Art &a)
{
	QPainter &p = a.p;
	const double heights[] = {16.0, 12.0, 8.5, 5.5};
	const int alphas[] = {255, 190, 135, 90};
	p.setPen(Qt::NoPen);
	for (int i = 0; i < 4; ++i) {
		QColor c = a.ink;
		c.setAlpha(alphas[i]);
		p.setBrush(c);
		p.drawRoundedRect(QRectF(5.4 + i * 6.0, 30.0 - heights[i], 3.6, heights[i]), 1.5, 1.5);
	}
	/* The return arrow: from the right, over the top, and down onto the first bar. */
	const QPointF from(26.0, 13.0), ctrl(16.5, -2.5), to(7.2, 11.6);
	QPainterPath arc;
	arc.moveTo(from);
	arc.quadTo(ctrl, to);
	a.stroke(a.w * 1.3);
	a.noFill();
	p.drawPath(arc);
	const double dx = to.x() - ctrl.x(), dy = to.y() - ctrl.y();
	const double len = std::hypot(dx, dy);
	const QPointF d(dx / len, dy / len), n(-d.y(), d.x());
	QPolygonF head;
	head << to + d * 3.4 << to - d * 1.2 + n * 4.0 << to - d * 1.2 - n * 4.0;
	a.solid();
	p.drawPolygon(head);
}

/* A 3.5 mm jack with its cable. */
void drawAux(Art &a)
{
	QPainter &p = a.p;
	/* Turned 45 degrees so the long plug fills the square: it stays readable at 16 px. */
	p.save();
	p.translate(16.0, 16.0);
	p.rotate(-45.0);
	p.scale(1.3, 1.3);
	p.translate(-16.0, -16.0);
	a.line(1.5, 16.0, 6.0, 16.0, a.w * 1.1);
	a.solid();
	p.drawRoundedRect(QRectF(5.5, 13.0, 4.0, 6.0), 1.2, 1.2);
	p.drawRoundedRect(QRectF(8.5, 10.0, 10.0, 12.0), 2.4, 2.4);
	a.stroke(a.thin());
	a.fill(140);
	p.drawRect(QRectF(18.5, 12.6, 3.0, 6.8));
	a.solid();
	p.drawRoundedRect(QRectF(21.0, 13.9, 9.8, 4.2), 2.1, 2.1);
	/* The two insulating rings of the plug. */
	a.cut(true);
	p.setPen(Qt::NoPen);
	p.setBrush(Qt::black);
	p.drawRect(QRectF(24.3, 13.0, 1.1, 6.0));
	p.drawRect(QRectF(27.1, 13.0, 1.1, 6.0));
	a.cut(false);
	p.restore();
}

/* A screen with a slide on it, and a speaker in front of it (ProPresenter and the like). */
void drawPresentation(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.95);
	a.fill(60);
	p.drawRoundedRect(QRectF(1.8, 3.4, 22.0, 16.4), 2.2, 2.2);
	a.line(12.8, 19.8, 12.8, 25.4, a.w * 0.9);
	a.line(7.2, 26.0, 18.4, 26.0, a.w * 0.9);
	a.line(5.6, 8.4, 17.6, 8.4, a.thin());
	a.line(5.6, 12.8, 13.6, 12.8, a.thin());
	/* A gap is cut round the speaker, so it stands in front of the screen. */
	QPolygonF cone;
	cone << QPointF(23.4, 17.4) << QPointF(27.0, 13.4) << QPointF(27.0, 27.0) << QPointF(23.4, 23.0);
	a.cut(true);
	p.setPen(QPen(Qt::black, 2.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
	p.setBrush(Qt::black);
	p.drawRect(QRectF(19.4, 17.4, 4.0, 5.6));
	p.drawPolygon(cone);
	a.cut(false);
	a.solid();
	p.drawRect(QRectF(19.4, 17.4, 4.0, 5.6));
	p.drawPolygon(cone);
	/* Two sound waves. */
	a.stroke(a.thin() * 1.1);
	a.noFill();
	for (double r : {4.0, 7.2}) {
		QPainterPath wave;
		wave.arcMoveTo(QRectF(27.0 - r, 20.2 - r * 1.35, 2 * r, 2 * r * 1.35), 38);
		wave.arcTo(QRectF(27.0 - r, 20.2 - r * 1.35, 2 * r, 2 * r * 1.35), 38, -76);
		p.drawPath(wave);
	}
}

/* No label: a question mark in a ring. */
void drawNone(Art &a)
{
	QPainter &p = a.p;
	a.stroke(a.w * 0.95);
	a.noFill();
	p.drawEllipse(QPointF(16.0, 16.0), 13.2, 13.2);
	QPainterPath q;
	q.moveTo(11.9, 12.0);
	q.cubicTo(11.9, 6.0, 20.1, 6.0, 20.1, 11.6);
	q.cubicTo(20.1, 15.2, 16.0, 15.2, 16.0, 19.4);
	a.stroke(a.w * 1.15);
	p.drawPath(q);
	a.solid();
	p.drawEllipse(QPointF(16.0, 23.6), 1.7, 1.7);
}

using DrawFn = void (*)(Art &);

DrawFn drawerFor(const QString &role)
{
	static const QHash<QString, DrawFn> table = {
		{"speech", drawSpeech},         {"lead-vocal", drawLeadVocal},     {"second-lead", drawSecondLead},
		{"bgv", drawBgv},
		{"choir", drawChoir},           {"acoustic-guitar", drawAcoustic}, {"electric-guitar", drawElectric},
		{"bass-guitar", drawBass},      {"kick", drawKick},                {"snare", drawSnare},
		{"hihat", drawHihat},           {"tom", drawTom},                  {"overheads", drawOverheads},
		{"cajon", drawCajon},           {"piano", drawPiano},              {"keys", drawKeys},
		{"organ", drawOrgan},           {"sax", drawSax},                  {"playback", drawPlayback},
		{"fx-return", drawFx},          {"aux", drawAux},                  {"presentation", drawPresentation},
	};
	return table.value(role, drawNone);
}

} // namespace

QPixmap roleIconPixmap(const QString &role, int px, const QColor &ink, qreal devicePixelRatio)
{
	px = std::max(8, px);
	const int side = static_cast<int>(std::lround(px * devicePixelRatio));
	QImage image(side, side, QImage::Format_ARGB32_Premultiplied);
	image.fill(Qt::transparent);
	{
		QPainter painter(&image);
		painter.setRenderHint(QPainter::Antialiasing, true);
		painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
		painter.scale(side / 32.0, side / 32.0);
		QColor opaque = ink;
		opaque.setAlpha(255);
		const double w = px <= 16 ? 2.9 : px <= 24 ? 2.5 : px <= 32 ? 2.2 : 2.0;
		Art art{painter, opaque, w};
		drawerFor(role)(art);
	}
	QPixmap pixmap = QPixmap::fromImage(image);
	pixmap.setDevicePixelRatio(devicePixelRatio);
	return pixmap;
}

QIcon roleIcon(const QString &role, int px, const QColor &ink)
{
	QIcon icon;
	icon.addPixmap(roleIconPixmap(role, px, ink));
	return icon;
}

QColor roleFamilyColor(const QString &role)
{
	using analysis::Family;
	switch (analysis::roleFamily(role)) {
	case Family::Voice:
		return QColor(0xE8, 0x59, 0x0C); /* burnt orange */
	case Family::Drums:
		return QColor(0x1C, 0x8C, 0xD8); /* blue */
	case Family::Bass:
		return QColor(0x7B, 0x4F, 0xD6); /* violet */
	case Family::Guitar:
		return QColor(0x1E, 0x9E, 0x5A); /* green */
	case Family::Keys:
		return QColor(0xD6, 0x33, 0x6C); /* magenta */
	case Family::Other:
		return QColor(0x6B, 0x77, 0x85); /* slate */
	case Family::None:
		break;
	}
	return QColor(0xE0, 0x9B, 0x00); /* the warning colour: no label */
}

} // namespace studiomixer::console
