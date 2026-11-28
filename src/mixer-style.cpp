/*
Studio Mixer: look shared by every panel ("Studio — OBS, reimagined").
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "mixer-style.hpp"

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QFontDatabase>
#include <QFrame>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QRegularExpression>
#include <QSvgRenderer>
#include <QVBoxLayout>

#include <util/bmem.h>

#include <algorithm>
#include <cstring>

namespace studiomixer {

QString styleSheet()
{
	return themed(QStringLiteral(R"(
#studioMixerRoot { background: @panel; border: none; border-radius: @rPanel; }
#studioMixerRoot QWidget { font-family: @font; }
#studioMixerRoot QLabel { color: @text; font-size: @tBody; background: transparent; }
#studioMixerRoot QLabel[role="head"] { font-size: @tTitle; font-weight: 600; }
#studioMixerRoot QLabel[role="muted"] { color: @muted; font-size: @tMeta; }

#studioMixerRoot QPushButton { outline: none; min-width: 0px; }

/* Top bar buttons: the Console's controls, kept at 32px so Go live and
   Record stay easy to hit. The border is always there but clear, so the
   focus ring below doesn't move the label. */
#studioMixerRoot QPushButton[role="bar"] { background: @control; color: @text; border: 2px solid transparent; border-radius: @rControl; font-size: @tTitle; font-weight: 600; padding: 0 9px 0 7px; min-height: @controlL; max-height: @controlL; }
#studioMixerRoot QPushButton[role="bar"]:hover { background: @hover; }
#studioMixerRoot QPushButton[role="bar"]:disabled { color: @disabled; }
#studioMixerRoot QPushButton[role="bar"][on="live"] { background: @liveFill; color: @white; }
#studioMixerRoot QPushButton[role="bar"][on="yellow"] { background: @yellow; color: @ink; }
#studioMixerRoot QPushButton[role="bar"][on="blue"] { background: @blue; color: @ink; }
/* Recording paused: Record blinks between its red fill and this. */
#studioMixerRoot QPushButton[role="bar"][on="live"][dark="true"] { background: @control; color: @text; }
/* A button that opens a menu: room for its chevron (studiomixer::MenuButton). */
#studioMixerRoot QPushButton[role="bar"][menu="true"] { padding-right: 26px; }
#studioMixerRoot QPushButton[role="iconbtn"] { background: transparent; border: 2px solid transparent; padding: 0px; margin: 0px; border-radius: @rControl; min-width: @controlL; max-width: @controlL; min-height: @controlL; max-height: @controlL; }
#studioMixerRoot QPushButton[role="iconbtn"]:hover { background: @hover; }
/* Pressed: one step darker than at rest, for every button. After the hover
   and "on" rules, which have the same weight. */
#studioMixerRoot QPushButton[role="bar"]:pressed, #studioMixerRoot QPushButton[role="iconbtn"]:pressed { background: @panel; }
#studioMixerRoot QPushButton[role="bar"][on="live"]:pressed { background: @livePressed; }
#studioMixerRoot QPushButton[role="bar"][on="yellow"]:pressed { background: @yellowPressed; }
#studioMixerRoot QPushButton[role="bar"][on="blue"]:pressed { background: @bluePressed; }
/* In-panel icon buttons: 24px like the Console's (Qt adds the border). */
#studioMixerRoot QPushButton[role="iconbtn"][small="true"] { min-width: @innerM; max-width: @innerM; min-height: @innerM; max-height: @innerM; }

/* Keyboard focus (buttons take focus from Tab only): blue on dark, and a
   ring that shows on the coloured "on" states too. Kept after the role
   rules, which would otherwise win. */
#studioMixerRoot QPushButton:focus { border: 2px solid @blue; }
#studioMixerRoot QPushButton[role="bar"]:focus, #studioMixerRoot QPushButton[role="iconbtn"]:focus { border-color: @blue; }
#studioMixerRoot QPushButton[role="bar"][on="live"]:focus { border-color: @white; }
#studioMixerRoot QPushButton[role="bar"][on="yellow"]:focus, #studioMixerRoot QPushButton[role="bar"][on="blue"]:focus { border-color: @ink; }
#studioMixerRoot QFrame[role="divider"] { background: @line; min-width: 1px; max-width: 1px; }

/* Stream health: a pill with a dot. Green dot when fine, yellow when the
   stream or sound needs a look, outlined red when it is going wrong. */
#studioMixerRoot QPushButton[role="health"] { background: @control; color: @text; border: 2px solid transparent; border-radius: 16px; font-size: @tTitle; font-weight: 600; padding: 0 12px 0 10px; min-height: @controlL; max-height: @controlL; }
#studioMixerRoot QPushButton[role="health"]:hover { background: @hover; }
#studioMixerRoot QPushButton[role="health"][level="warn"] { background: @yellow; color: @ink; }
#studioMixerRoot QPushButton[role="health"][level="bad"] { background: @window; color: @live; border-color: @live; }
#studioMixerRoot QPushButton[role="health"]:pressed { background: @panel; }
#studioMixerRoot QPushButton[role="health"][level="warn"]:pressed { background: @yellowPressed; }
#studioMixerRoot QPushButton[role="health"]:focus { border-color: @blue; }
#studioMixerRoot QPushButton[role="health"][level="warn"]:focus { border-color: @ink; }

/* Scene cards, like the Console's strips: the outline says the state */
#studioMixerRoot QFrame[role="tile"] { background: @card; border: 2px solid @card; border-radius: @rCard; }
#studioMixerRoot QFrame[role="tile"]:hover { background: @control; border-color: @control; }
#studioMixerRoot QFrame[role="tile"][state="preview"] { border-color: @blue; }
#studioMixerRoot QFrame[role="tile"][state="program"] { border-color: @live; }
#studioMixerRoot QFrame[role="tile"][state="live"] { border-color: @live; }
#studioMixerRoot QLabel[role="thumb"] { background: @window; border-radius: @rControl; }
#studioMixerRoot QLabel[role="tilename"] { font-size: @tBody; font-weight: 600; }
#studioMixerRoot QLabel[role="mini"] { font-size: @tMeta; font-weight: 600; padding: 0 8px; min-height: @controlS; max-height: @controlS; border-radius: @rTag; background: @control; color: @muted; }
#studioMixerRoot QLabel[role="mini"][kind="preview"] { background: @blue; color: @ink; }
#studioMixerRoot QLabel[role="mini"][kind="program"] { background: @window; color: @live; border: 1px solid @live; padding: 0 7px; min-height: 18px; max-height: 18px; }
#studioMixerRoot QLabel[role="mini"][kind="live"] { background: @liveFill; color: @white; }
#studioMixerRoot QLabel[role="mini"][kind="good"] { background: @goodDim; color: @good; }
#studioMixerRoot QLabel[role="mini"][kind="warn"] { background: @yellow; color: @ink; }
#studioMixerRoot QLabel[role="mini"][kind="bad"] { background: @window; color: @live; border: 1px solid @live; padding: 0 7px; min-height: 18px; max-height: 18px; }
#studioMixerRoot QPushButton[role="swatch"] { background: transparent; border: 2px solid transparent; border-radius: @rControl; padding: 0px; margin: 0px; min-width: @innerM; max-width: @innerM; min-height: @innerM; max-height: @innerM; }
#studioMixerRoot QPushButton[role="swatch"]:hover { background: @hover; }
#studioMixerRoot QPushButton[role="swatch"]:pressed { background: @panel; }
#studioMixerRoot QPushButton[role="swatch"]:focus { border-color: @blue; }
#studioMixerRoot QLabel[role="kbd"] { font-size: @tMeta; font-weight: 600; min-width: @controlS; min-height: @controlS; max-height: @controlS; padding: 0 6px; border-radius: @rTag; background: @control; color: @muted; qproperty-alignment: AlignCenter; }

/* Transition switcher: one slim blue button and a line of info */
#studioMixerSwitcherBody QPushButton[role="take"] { background: @blue; color: @ink; border: 2px solid transparent; border-radius: @rControl; font-size: @tTitle; font-weight: 700; margin: 0px; padding: 0 28px 0 0; }
#studioMixerSwitcherBody QPushButton[role="take"]:hover { background: @blueHover; }
#studioMixerSwitcherBody QPushButton[role="take"]:pressed { background: @bluePressed; }
#studioMixerSwitcherBody QPushButton[role="take"]:disabled { background: @control; color: @disabled; }
#studioMixerSwitcherBody QPushButton[role="info"] { background: transparent; border: 2px solid transparent; border-radius: @rControl; color: @muted; font-size: @tBody; padding: 0px 4px; margin: 0px; }
#studioMixerSwitcherBody QPushButton[role="info"][menu="true"] { padding-right: 22px; }
#studioMixerSwitcherBody QPushButton[role="info"]:hover { color: @text; }
#studioMixerSwitcherBody QPushButton[role="info"]:pressed { color: @muted; }
#studioMixerSwitcherBody QPushButton[role="take"]:focus { border-color: @ink; }
#studioMixerSwitcherBody QPushButton[role="info"]:focus { border-color: @blue; color: @text; }

/* Sources: rows light up on hover; the picked one gets a blue edge and opens
   up to show its main setting */
#studioMixerRoot QFrame[role="srcrow"] { background: transparent; border: none; border-left: 3px solid transparent; border-radius: @rControl; }
#studioMixerRoot QFrame[role="srcrow"]:hover { background: @card; }
#studioMixerRoot QFrame[role="srcrow"][sel="true"] { background: @control; border-left: 3px solid @blue; }
#studioMixerRoot QLabel[role="srcicon"] { background: @control; border-radius: @rControl; min-width: 24px; max-width: 24px; min-height: 24px; max-height: 24px; qproperty-alignment: AlignCenter; }
#studioMixerRoot QFrame[role="srcrow"][sel="true"] QLabel[role="srcicon"] { background: @hover; }
#studioMixerRoot QLabel[role="srcname"] { font-size: @tBody; }
/* Hidden: muted, not faint, so the name stays readable (4.5:1 or more);
   the crossed-out eye says it is hidden. */
#studioMixerRoot QLabel[role="srcname"][off="true"] { color: @muted; }
#studioMixerRoot QLabel[role="detail"] { color: @muted; font-size: @tMeta; }
#studioMixerRoot QComboBox, #studioMixerRoot QLineEdit { background: @control; color: @text; border: 2px solid transparent; border-radius: @rControl; min-height: 22px; padding: 0 8px; font-size: @tBody; }
#studioMixerRoot QComboBox:hover { background: @hover; }
#studioMixerRoot QComboBox:pressed, #studioMixerRoot QComboBox:on { background: @panel; }
#studioMixerRoot QComboBox:focus, #studioMixerRoot QLineEdit:focus { border-color: @blue; }
#studioMixerRoot QComboBox::drop-down { border: none; width: 24px; }
#studioMixerRoot QFrame[role="toolbar"] { border: none; border-top: 1px solid @line; }
#studioMixerRoot QFrame[role="tooldiv"] { background: @line; min-width: 1px; max-width: 1px; min-height: 18px; max-height: 18px; }
#studioMixerRoot QPushButton[role="iconbtn"]:disabled { background: transparent; }

#studioMixerRoot QScrollArea, #studioMixerRoot QScrollArea > QWidget > QWidget { background: transparent; border: none; }
#studioMixerRoot QScrollBar:vertical { width: 10px; background: transparent; }
#studioMixerRoot QScrollBar:horizontal { height: 10px; background: transparent; }
#studioMixerRoot QScrollBar::handle { background: @hover; border-radius: 5px; min-height: @controlL; min-width: @controlL; }
#studioMixerRoot QScrollBar::add-line, #studioMixerRoot QScrollBar::sub-line { width: 0px; height: 0px; }
#studioMixerRoot QScrollBar::add-page, #studioMixerRoot QScrollBar::sub-page { background: transparent; }
)"));
}

QString themed(QString sheet)
{
	const auto px = [](int v) { return QStringLiteral("%1px").arg(v); };
	const auto hex = [](const QColor &c) { return c.name(QColor::HexRgb).toUpper(); };
	static const QHash<QString, QString> tokens = {
		{"window", hex(kWindow)},
		{"panel", hex(kPanel)},
		{"card", hex(kCard)},
		{"control", hex(kControl)},
		{"hover", hex(kHover)},
		{"raised", hex(kRaised)},
		{"off", hex(kOff)},
		{"meterOff", hex(kMeterOff)},
		{"line", hex(kLine)},
		{"text", hex(kText)},
		{"muted", hex(kMuted)},
		{"disabled", hex(kDisabled)},
		{"icon", hex(kIcon)},
		{"cap", hex(kCap)},
		{"ink", hex(kInk)},
		{"white", hex(kWhite)},
		{"blue", hex(kBlue)},
		{"blueHover", hex(kBlueHover)},
		{"bluePressed", hex(kBluePressed)},
		{"yellow", hex(kYellow)},
		{"yellowPressed", hex(kYellowPressed)},
		{"livePressed", hex(kLivePressed)},
		{"live", hex(kLive)},
		{"liveFill", hex(kLiveFill)},
		{"liveHover", hex(kLiveHover)},
		{"good", hex(kGood)},
		{"goodDim", hex(kGoodDim)},
		{"rPanel", px(kPanelRadius)},
		{"rCard", px(kCardRadius)},
		{"rControl", px(kControlRadius)},
		{"rTag", px(kTagRadius)},
		{"gapS", px(kGapS)},
		{"gapM", px(kGapM)},
		{"gapL", px(kGapL)},
		{"controlL", px(kControlL)},
		{"controlM", px(kControlM)},
		{"controlS", px(kControlS)},
		/* The same, less a 2px border on each side: Qt adds it to min/max sizes. */
		{"innerM", px(kControlM - 4)},
		{"innerS", px(kControlS - 4)},
		{"tTitle", px(kTextTitle)},
		{"tBody", px(kTextBody)},
		{"tMeta", px(kTextMeta)},
		{"tCaption", px(kTextCaption)},
		{"font", QString::fromLatin1(kFontFamily)},
	};
	/* Whole names only, so @liveFill is never read as @live + "Fill". */
	static const QRegularExpression name(QStringLiteral("@([A-Za-z]+)"));
	QString result;
	result.reserve(sheet.size() + sheet.size() / 4);
	qsizetype from = 0;
	for (auto it = name.globalMatch(sheet); it.hasNext();) {
		const QRegularExpressionMatch m = it.next();
		result += QStringView(sheet).mid(from, m.capturedStart() - from);
		const auto found = tokens.constFind(m.captured(1));
		if (found != tokens.constEnd()) {
			result += *found;
		} else {
			blog(LOG_WARNING, "[studio-mixer] style sheet: unknown token %s", m.captured(0).toUtf8().constData());
			result += m.captured(0);
		}
		from = m.capturedEnd();
	}
	result += QStringView(sheet).mid(from);
	return result;
}

namespace {

/* Paths from the design's icon set (24-unit grid). */
const char *iconPath(const char *name)
{
	struct Entry {
		const char *name;
		const char *path;
	};
	static const Entry entries[] = {
		{"broadcast",
		 "M4.9 19.1a10 10 0 0 1 0-14.2M19.1 4.9a10 10 0 0 1 0 14.2M7.8 16.2a6 6 0 0 1 0-8.4M16.2 7.8a6 6 0 0 1 0 8.4M14 12a2 2 0 1 1-4 0 2 2 0 0 1 4 0Z"},
		{"pause", "M9 6v12M15 6v12"},
		{"vcam", "M15 10l5-3v10l-5-3M3 7h12v10H3z"},
		{"replay", "M3 12a9 9 0 1 0 3-6.7L3 8M3 3v5h5"},
		{"studio", "M3 6h8v12H3zM13 6h8v12h-8z"},
		{"gear",
		 "M12 15a3 3 0 1 0 0-6 3 3 0 0 0 0 6ZM19.4 15a1.7 1.7 0 0 0 .3 1.8l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.7 1.7 0 0 0-1.8-.3 1.7 1.7 0 0 0-1 1.5V21a2 2 0 1 1-4 0v-.1a1.7 1.7 0 0 0-1.1-1.5 1.7 1.7 0 0 0-1.8.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.7 1.7 0 0 0 .3-1.8 1.7 1.7 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.7 1.7 0 0 0 1.5-1.1 1.7 1.7 0 0 0-.3-1.8l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.7 1.7 0 0 0 1.8.3H9a1.7 1.7 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.7 1.7 0 0 0 1 1.5 1.7 1.7 0 0 0 1.8-.3l.1-.1a2 2 0 1 1 2.8 2.8l-.1.1a1.7 1.7 0 0 0-.3 1.8V9a1.7 1.7 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.7 1.7 0 0 0-1.5 1Z"},
		{"plus", "M12 5v14M5 12h14"},
		{"preset", "M7 3h10v18l-5-4-5 4z"},
		{"minus", "M5 12h14"},
		{"trash", "M4 7h16M9 7V4h6v3M6 7l1 13h10l1-13"},
		{"up", "M6 15l6-6 6 6"},
		{"down", "M6 9l6 6 6-6"},
		{"filter", "M4 5h16l-6 8v6l-4-2v-4Z"},
		{"eye", "M2 12s3.5-7 10-7 10 7 10 7-3.5 7-10 7S2 12 2 12ZM15 12a3 3 0 1 1-6 0 3 3 0 0 1 6 0Z"},
		{"eyeOff",
		 "M3 3l18 18M10.6 5.1A10 10 0 0 1 12 5c6.5 0 10 7 10 7a17 17 0 0 1-3 3.9M6.6 6.6C3.9 8.4 2 12 2 12s3.5 7 10 7c1.7 0 3.2-.4 4.5-1.1M9.9 9.9a3 3 0 0 0 4.2 4.2"},
		{"lock", "M6 11h12v9H6zM8 11V8a4 4 0 0 1 8 0v3"},
		{"unlock", "M6 11h12v9H6zM8 11V8a4 4 0 0 1 7.5-2"},
		{"cam", "M15 10l5-3v10l-5-3M3 7h12v10H3z"},
		{"mic", "M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3ZM19 10v2a7 7 0 0 1-14 0v-2M12 19v3"},
		{"speaker", "M11 5 6 9H2v6h4l5 4V5ZM15.5 8.5a5 5 0 0 1 0 7M19 5a10 10 0 0 1 0 14"},
		{"text", "M4 7V5h16v2M9 19h6M12 5v14"},
		{"image", "M3 5h18v14H3zM8.5 10a1.5 1.5 0 1 0 0-3 1.5 1.5 0 0 0 0 3ZM21 15l-5-5L5 19"},
		{"globe", "M12 22a10 10 0 1 0 0-20 10 10 0 0 0 0 20ZM2 12h20M12 2a15 15 0 0 1 0 20M12 2a15 15 0 0 0 0 20"},
		{"game",
		 "M6 11h4M8 9v4M15 12h.01M18 10h.01M17.3 5H6.7a4 4 0 0 0-4 3.6l-.6 6A3 3 0 0 0 5 18c1 0 1.8-.5 2.3-1.3L8.5 15h7l1.2 1.7c.5.8 1.3 1.3 2.3 1.3a3 3 0 0 0 2.9-3.4l-.6-6A4 4 0 0 0 17.3 5Z"},
		{"chat", "M21 12a8 8 0 0 1-11.8 7L3 21l2-6A8 8 0 1 1 21 12Z"},
		{"monitor", "M3 4h18v12H3zM8 20h8M12 16v4"},
		{"play", "M7 5l12 7-12 7Z"},
		{"loop", "M17 2l3 3-3 3M4 11V9a4 4 0 0 1 4-4h12M7 22l-3-3 3-3M20 13v2a4 4 0 0 1-4 4H4"},
		{"layers", "M12 3l9 5-9 5-9-5ZM3 13l9 5 9-5"},
		{"square", "M5 5h14v14H5z"},
		{"mixer", "M5 21v-7M5 10V3M12 21v-9M12 8V3M19 21v-5M19 12V3M2 14h6M9 8h6M16 16h6"},
		{"console", "M3 4h18v16H3zM7 8v8M12 8v8M17 8v8M5.5 12h3M10.5 10h3M15.5 14h3"},
		{"flag", "M5 21V4M5 4h11l-2 4 2 4H5"},
		{"chevron", "M6 9l6 6 6-6"},
		{"layout", "M3 4h18v16H3zM12 4v16M3 12h18"},
		{"left", "M15 18l-6-6 6-6"},
		{"right", "M9 6l6 6-6 6"},
		{"close", "M6 6l12 12M18 6 6 18"},
		{"power", "M12 3v8M6.3 6.8a8 8 0 1 0 11.4 0"},
		{"headphones", "M4 18v-5a8 8 0 0 1 16 0v5M4 15h3v6H5a1 1 0 0 1-1-1ZM20 15h-3v6h2a1 1 0 0 0 1-1Z"},
	};
	for (const Entry &entry : entries) {
		if (strcmp(entry.name, name) == 0)
			return entry.path;
	}
	return nullptr;
}

} // namespace

namespace {

QString iconSvg(const char *name, const QColor &color)
{
	const QString hex = color.name(QColor::HexRgb);
	if (strcmp(name, "rec") == 0)
		return QStringLiteral("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'>"
				      "<circle cx='12' cy='12' r='6.5' fill='%1'/></svg>")
			.arg(hex);
	if (const char *path = iconPath(name))
		return QStringLiteral("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
				      "stroke='%1' stroke-width='1.7' stroke-linecap='round' stroke-linejoin='round'>"
				      "<path d='%2'/></svg>")
			.arg(hex, QString::fromLatin1(path));
	return {};
}

void addPixmaps(QIcon &result, const QString &svg, int size, QIcon::State state)
{
	QSvgRenderer renderer(svg.toUtf8());
	/* Crisp at 100%, 150% and 200% screen scaling. */
	for (qreal scale : {1.0, 1.5, 2.0}) {
		const int px = int(size * scale);
		QPixmap pixmap(px, px);
		pixmap.fill(Qt::transparent);
		QPainter painter(&pixmap);
		painter.setRenderHint(QPainter::Antialiasing);
		renderer.render(&painter);
		painter.end();
		pixmap.setDevicePixelRatio(scale);
		result.addPixmap(pixmap, QIcon::Normal, state);
	}
}

} // namespace

QIcon icon(const char *name, const QColor &color, int size)
{
	const QString svg = iconSvg(name, color);
	if (svg.isEmpty())
		return {};
	QIcon result;
	addPixmaps(result, svg, size, QIcon::Off);
	return result;
}

QIcon toggleIcon(const char *name, const QColor &off, const QColor &on, int size)
{
	const QString offSvg = iconSvg(name, off);
	if (offSvg.isEmpty())
		return {};
	QIcon result;
	addPixmaps(result, offSvg, size, QIcon::Off);
	addPixmaps(result, iconSvg(name, on), size, QIcon::On);
	return result;
}

void paintFocusRing(QWidget *widget, qreal inset, qreal radius, const QColor &color)
{
	if (!widget->hasFocus())
		return;
	QPainter painter(widget);
	const qreal r = std::max<qreal>(0, radius - inset);
	paintFocusRing(painter, QRectF(widget->rect()).adjusted(inset, inset, -inset, -inset), r, color);
}

void paintFocusRing(QPainter &painter, const QRectF &box, qreal radius, const QColor &color)
{
	painter.save();
	painter.setRenderHint(QPainter::Antialiasing);
	painter.setPen(QPen(color, 2));
	painter.setBrush(Qt::NoBrush);
	painter.drawRoundedRect(box, radius, radius);
	painter.restore();
}

QColor ringOn(const QColor &fill)
{
	if (fill == kBlue || fill == kBlueHover || fill == kBluePressed || fill == kYellow || fill == kYellowPressed)
		return kInk;
	if (fill == kLive || fill == kLiveFill || fill == kLivePressed)
		return kWhite;
	return kBlue;
}

QPoint menuPos(const QWidget *anchor)
{
	return anchor->mapToGlobal(QPoint(0, anchor->height() + kGapS));
}

bool confirm(QWidget *parent, const QString &title, const QString &question, const QString &doLabel)
{
	QMessageBox box(QMessageBox::Question, title, question, QMessageBox::NoButton, parent);
	QPushButton *yes = box.addButton(doLabel, QMessageBox::AcceptRole);
	QPushButton *cancel = box.addButton(QMessageBox::Cancel);
	box.setDefaultButton(cancel);
	box.setEscapeButton(cancel);
	box.exec();
	return box.clickedButton() == yes;
}

MenuButton::MenuButton(const QString &label, QWidget *parent) : QPushButton(label, parent)
{
	setProperty("menu", true);
}

void MenuButton::paintEvent(QPaintEvent *event)
{
	QPushButton::paintEvent(event);
	/* The label's colour, so it follows every state the style sheet sets. */
	const QColor color = palette().color(isEnabled() ? QPalette::Active : QPalette::Disabled, QPalette::ButtonText);
	const int size = kIconXS;
	const QRect box(width() - size - 8, (height() - size) / 2, size, size);
	/* Drawn once per colour and screen scale, not on every repaint (hover,
	   press, focus). */
	static QHash<QString, QPixmap> chevrons;
	const qreal ratio = devicePixelRatioF();
	const QString key = color.name(QColor::HexArgb) + QString::number(ratio);
	auto found = chevrons.constFind(key);
	if (found == chevrons.constEnd())
		found = chevrons.insert(key, studiomixer::icon("chevron", color, size).pixmap(QSize(size, size), ratio));
	QPainter painter(this);
	painter.drawPixmap(box, *found);
}

namespace {

/* Sets the hand once, when Qt first polishes a widget of ours. */
class Pointer : public QObject {
public:
	using QObject::QObject;

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event->type() != QEvent::Polish || !watched->isWidgetType())
			return false;
		auto *widget = static_cast<QWidget *>(watched);
		if (widget->testAttribute(Qt::WA_SetCursor))
			return false; /* a cursor of its own (knobs, faders, the grip) */
		if (!qobject_cast<QAbstractButton *>(widget) && !qobject_cast<QComboBox *>(widget))
			return false;
		for (const QWidget *w = widget->parentWidget(); w; w = w->parentWidget()) {
			if (w->objectName().startsWith(QLatin1String("studioMixer"))) {
				widget->setCursor(Qt::PointingHandCursor);
				break;
			}
		}
		return false;
	}
};

} // namespace

void installPointer()
{
	static Pointer *pointer = nullptr;
	if (!pointer) {
		pointer = new Pointer(qApp);
		qApp->installEventFilter(pointer);
	}
}

QWidget *makePanel(QWidget *dockBody)
{
	/* OBS's theme draws a box around every dock body ("OBSDock > QWidget");
	   the panel inside draws the design's own rounded box instead. */
	dockBody->setObjectName("studioMixerDockBody");
	dockBody->setStyleSheet("#studioMixerDockBody { background: transparent; border: none; }");

	auto *root = new QWidget(dockBody);
	root->setObjectName("studioMixerRoot");
	root->setAttribute(Qt::WA_StyledBackground, true);
	root->setStyleSheet(styleSheet());

	auto *outer = new QVBoxLayout(dockBody);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->addWidget(root);
	return root;
}

QWidget *makeHeading(QWidget *parent, const QString &title, const QList<QWidget *> &actions)
{
	auto *row = new QWidget(parent);
	row->setFixedHeight(kControlM);
	auto *label = new QLabel(title, row);
	label->setProperty("role", "head");
	auto *layout = new QHBoxLayout(row);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(kGapS / 2);
	layout->addWidget(label, 1);
	for (QWidget *action : actions) {
		if (action) {
			action->setParent(row);
			layout->addWidget(action);
			continue;
		}
		auto *divider = new QFrame(row);
		divider->setProperty("role", "tooldiv");
		layout->addSpacing(kGapS);
		layout->addWidget(divider);
		layout->addSpacing(kGapS);
	}
	return row;
}

void setPanelMargins(QBoxLayout *layout)
{
	layout->setContentsMargins(kGapL, kGapL, kGapL, kGapL);
	layout->setSpacing(kGapM);
}

void loadFonts()
{
	char *path = obs_module_file("fonts/Onest.ttf");
	if (path) {
		QFontDatabase::addApplicationFont(QString::fromUtf8(path));
		bfree(path);
	}
	/* The theme was applied before the font existed; set it again (clearing
	   it first, since Qt skips setting an identical sheet) so "Onest" now
	   resolves. OBS has not shown its window yet, so nothing flickers. */
	if (qApp && !qApp->styleSheet().isEmpty()) {
		const QString sheet = qApp->styleSheet();
		qApp->setStyleSheet(QString());
		qApp->setStyleSheet(sheet);
	}
}

} // namespace studiomixer
