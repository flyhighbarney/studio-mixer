/*
Church Control: look shared by every panel ("Studio — OBS, reimagined").
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QBoxLayout>
#include <QColor>
#include <QIcon>
#include <QList>
#include <QPushButton>
#include <QString>
#include <QStyle>
#include <QVariant>
#include <QWidget>

#include <obs-module.h>

namespace church {

/* The look's one set of values (the Mixing Console's, decision-console-look).
   Every style sheet is built from these through themed(); the same values
   are in church-theme/Studio.ovt (context/tools/look-check.mjs compares). */

/* Surfaces, darkest first */
inline const QColor kWindow{0x0A, 0x0A, 0x0A};  /* window background */
inline const QColor kPanel{0x0D, 0x0D, 0x0D};   /* a panel's rounded box */
inline const QColor kCard{0x14, 0x14, 0x14};    /* cards, strips, devices */
inline const QColor kControl{0x1F, 0x1F, 0x1F}; /* buttons, inputs */
inline const QColor kHover{0x2A, 0x2A, 0x2A};   /* a control under the mouse */
inline const QColor kLine{0x22, 0x22, 0x22};    /* dividers */
inline const QColor kRaised{0x3A, 0x3A, 0x3A};   /* hover on a hover-grey control; scale marks */
inline const QColor kOff{0x10, 0x10, 0x10};      /* a device that is switched off */
inline const QColor kMeterOff{0x1A, 0x1A, 0x1A}; /* a meter's unlit part */
/* Corners */
constexpr int kPanelRadius = 12;
constexpr int kCardRadius = 10;
constexpr int kControlRadius = 7;
constexpr int kTagRadius = 5; /* tags and key caps */

/* One colour per meaning, as in the design. */
inline const QColor kBlue{0x4D, 0x9D, 0xFF};   /* Preview, what you can pick */
inline const QColor kBlueHover{0x63, 0xAA, 0xFF};
inline const QColor kBluePressed{0x3F, 0x8A, 0xE6};
inline const QColor kYellow{0xFF, 0xC9, 0x3C}; /* Replay, a transition under way */
inline const QColor kYellowPressed{0xE6, 0xB0, 0x2E};
inline const QColor kLive{0xFF, 0x3B, 0x4E};   /* Live and recording (Live outlined until streaming) */
inline const QColor kLiveFill{0xE0, 0x24, 0x3A}; /* Solid Live / recording under white text (4.7:1) */
inline const QColor kLiveHover{0xFF, 0x5A, 0x6A};
inline const QColor kLivePressed{0xC2, 0x1D, 0x31}; /* a solid red button while pressed */
inline const QColor kGood{0x30, 0xD1, 0x58};   /* Meters' green: the stream and sound are fine */
inline const QColor kGoodDim{0x0F, 0x3A, 0x1C}; /* behind kGood: the meters' green zone, good tags */
inline const QColor kText{0xF5, 0xF5, 0xF5};
inline const QColor kMuted{0x8F, 0x8F, 0x8F};
inline const QColor kDisabled{0x66, 0x66, 0x66}; /* text of a control that can't be used now */
inline const QColor kIcon{0xB8, 0xB8, 0xB8};
inline const QColor kCap{0xED, 0xED, 0xED};      /* fader caps */
inline const QColor kInk{0x00, 0x00, 0x00};      /* text and icons on blue and yellow */
inline const QColor kWhite{0xFF, 0xFF, 0xFF};    /* text and icons on red */

/* Gaps, on a 4px grid: inside a control, between parts, round a panel's edge. */
constexpr int kGapS = 4;
constexpr int kGapM = 8;
constexpr int kGapL = 12;

/* Control heights (Qt adds a style sheet's 2px border to these). */
constexpr int kControlL = 32; /* top bar, dialog buttons */
constexpr int kControlM = 24; /* icon buttons, M/S/Listen, drop-downs in panels */
constexpr int kControlS = 20; /* small rack tools, power */

/* Icon sizes. */
constexpr int kIconM = 16; /* in 24 and 32px buttons */
constexpr int kIconS = 14; /* in round 20-24px buttons */
constexpr int kIconXS = 12;

/* Text roles, in px: headings, body, details and tags, captions. */
constexpr int kTextTitle = 13;
constexpr int kTextBody = 12;
constexpr int kTextMeta = 11;
constexpr int kTextCaption = 10;
inline constexpr const char *kFontFamily = R"("Onest", "Segoe UI Variable Text", "Segoe UI", sans-serif)";

QString styleSheet();

/* Fills a style sheet's @names with the values above (in px for sizes):
   colours @window @panel @card @control @hover @raised @off @meterOff @line
   @text @muted @disabled @icon @cap @ink @white @blue @blueHover
   @bluePressed @yellow @live @liveFill @liveHover @good @goodDim; corners
   @rPanel @rCard @rControl @rTag; gaps @gapS @gapM @gapL; heights
   @controlL @controlM @controlS; text @tTitle @tBody @tMeta @tCaption and
   @font. An unknown @name is left as it is and logged. */
QString themed(QString sheet);

/* Dynamic properties drive the stylesheet, which only re-reads them on repolish. */
inline void setStyleProp(QWidget *widget, const char *name, const QVariant &value)
{
	if (widget->property(name) == value)
		return;
	widget->setProperty(name, value);
	widget->style()->unpolish(widget);
	widget->style()->polish(widget);
	widget->update();
}

inline QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* A keyboard-focus ring inset from a widget's edge, its corners following
   the widget's own (`radius` less the inset): blue, or white on a card whose
   blue or red outline already shows its state. Call at the end of
   paintEvent. */
void paintFocusRing(QWidget *widget, qreal inset, qreal radius, const QColor &color = kBlue);
/* The same ring round any shape's box, e.g. a knob's dial or a fader's cap. */
void paintFocusRing(QPainter &painter, const QRectF &box, qreal radius, const QColor &color = kBlue);
/* The focus ring's colour on a fill (custom-a11y-pass): black on blue and
   yellow, white on red, blue on everything dark. */
QColor ringOn(const QColor &fill);

/* Where a button's menu or pop-up opens: under it, one small gap down. */
QPoint menuPos(const QWidget *anchor);

/* A question whose buttons say what they do: `doLabel` (e.g. "End stream")
   and Cancel, which is the default and what Esc picks. True for doLabel. */
bool confirm(QWidget *parent, const QString &title, const QString &question, const QString &doLabel);

/* A button that opens a menu: a chevron after its label (decision-ui-
   consistency). Style sheets give [menu="true"] buttons the room for it. */
class MenuButton : public QPushButton {
public:
	explicit MenuButton(const QString &label, QWidget *parent = nullptr);
	explicit MenuButton(QWidget *parent = nullptr) : MenuButton(QString(), parent) {}

protected:
	void paintEvent(QPaintEvent *event) override;
};

/* The hand pointer on every button, drop-down and check box in our own
   panels and windows (those under a "church…" object name), set once as
   each is first shown. Never on OBS's own widgets. */
void installPointer();

/* The design's line icons (24-unit grid, 1.7 stroke), drawn in one colour. */
QIcon icon(const char *name, const QColor &color, int size = 18);
/* The same icon in two colours, for a checkable button: `on` while checked. */
QIcon toggleIcon(const char *name, const QColor &off, const QColor &on, int size = 18);

/* A dock's body: transparent itself, holding one rounded panel (the
   returned root) that carries the stylesheet. */
QWidget *makePanel(QWidget *dockBody);

/* Every panel's heading row, so panels side by side line up: the title on
   the left, the panel's own actions (24px icon buttons) on the right, one
   control tall. A nullptr in `actions` is a thin divider. */
QWidget *makeHeading(QWidget *parent, const QString &title, const QList<QWidget *> &actions);
/* Margins round a panel's body and the gap between its heading and body. */
void setPanelMargins(QBoxLayout *layout);

/* Loads Onest from the plugin's data folder so the theme and panels can use
   it, then asks Qt to re-apply the app stylesheet. */
void loadFonts();

} // namespace church
