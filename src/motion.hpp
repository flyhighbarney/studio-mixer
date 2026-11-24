/*
Studio Mixer: the look's motion values (decision-ui-consistency). Every
animation takes its time and curve from here, and none runs longer than
0.8 s. Style sheets can't animate, so motion is a QVariantAnimation driving
something a widget paints.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QEasingCurve>

namespace studiomixer::motion {

/* Times in ms. */
constexpr int kTap = 80;       /* the pressed colour */
constexpr int kHoverIn = 120;  /* hover colour, in */
constexpr int kHoverOut = 180; /* hover colour, out (a little slower) */
constexpr int kState = 180;    /* on/off, selection, an outline's colour */
constexpr int kReveal = 220;   /* a row opening, a pop-up or window fading in */
constexpr int kSwap = 260;     /* a picture cross-fading to the next */
constexpr int kPulse = 500;    /* each half of the paused-recording pulse (1 s cycle) */

/* Curves. */
inline QEasingCurve tap()
{
	return QEasingCurve::OutQuad;
}
inline QEasingCurve enter()
{
	return QEasingCurve::OutCubic;
}
inline QEasingCurve change()
{
	return QEasingCurve::InOutCubic;
}
inline QEasingCurve swap()
{
	return QEasingCurve::Linear;
}
inline QEasingCurve pulse()
{
	return QEasingCurve::InOutSine;
}

/* False when Windows' "Animation effects" setting is off: then every
   animation jumps straight to its end. Read once a second at most. */
bool enabled();

/* A time from above, or 0 while motion is off. */
int ms(int duration);

} // namespace studiomixer::motion
