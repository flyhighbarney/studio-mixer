/*
Studio Mixer: offline tests of the track labels (no OBS, no window): the role list, the icons (every one drawn,
non-empty and different from every other at 24 px), the name suggestions, the label / preset / start decisions and
the log's repeat limit. It also draws the icon contact sheet: every icon at 16, 24 and 32 px (as the pixels really
are, enlarged 2x) on a light and a dark background.

  ui-test.exe [sheet.png]        (a second sheet, sheet-large.png, is written beside it)

Build: tests/ui/build.ps1. Exit code 1 on any failure.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "../../src/analysis/roles.hpp"
#include "../../src/console/label-logic.hpp"
#include "../../src/console/role-icons.hpp"

#include <obs-module.h>

#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>

#include <cstdio>
#include <set>

/* The locale is not loaded here: names come back as their ids. */
const char *obs_module_text(const char *lookup_string)
{
	return lookup_string;
}

using namespace studiomixer;
using namespace studiomixer::console;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const QString &what)
{
	++checks;
	if (!ok) {
		++failures;
		std::printf("FAIL: %s\n", what.toLocal8Bit().constData());
	}
}

QStringList allRoles()
{
	QStringList ids;
	for (const analysis::Role &r : analysis::roles())
		ids << QString::fromLatin1(r.id);
	return ids;
}

/* The alpha of an icon at px, as a flat list: what its silhouette is. */
QImage maskOf(const QString &role, int px)
{
	return roleIconPixmap(role, px, Qt::black, 1.0).toImage().convertToFormat(QImage::Format_ARGB32).copy();
}

int opaquePixels(const QImage &img)
{
	int n = 0;
	for (int y = 0; y < img.height(); ++y)
		for (int x = 0; x < img.width(); ++x)
			if (qAlpha(img.pixel(x, y)) > 64)
				++n;
	return n;
}

int differingPixels(const QImage &a, const QImage &b)
{
	int n = 0;
	for (int y = 0; y < a.height(); ++y)
		for (int x = 0; x < a.width(); ++x)
			if (std::abs(qAlpha(a.pixel(x, y)) - qAlpha(b.pixel(x, y))) > 96)
				++n;
	return n;
}

void testRoles()
{
	const QStringList ids = allRoles();
	check(ids.size() == 22, "22 roles");
	check(std::set<QString>(ids.begin(), ids.end()).size() == 22, "role ids are unique");
	check(analysis::roleTag("second-lead") == "VOX2" && analysis::roleFamily("second-lead") == analysis::Family::Voice,
	      "the second lead is a voice (owner, 2026-11-27)");
	for (const char *id : {"cajon", "aux", "presentation", "second-lead"})
		check(ids.contains(QString::fromLatin1(id)), QStringLiteral("role %1 exists").arg(id));
	check(analysis::roleTag("cajon") == "CAJ", "cajon tag");
	check(analysis::roleTag("aux") == "AUX", "aux tag");
	check(analysis::roleTag("presentation") == "PRES", "presentation tag");
	check(analysis::isHandsOffRole("aux") && analysis::isHandsOffRole("presentation"), "aux and presentation are hands off");
	for (const QString &id : ids)
		if (id != "aux" && id != "presentation")
			check(!analysis::isHandsOffRole(id), id + " is not hands off");
	check(analysis::roleFamily("lead-vocal") == analysis::Family::Voice, "family: lead vocal");
	check(analysis::roleFamily("kick") == analysis::Family::Drums, "family: kick");
	check(analysis::roleFamily("cajon") == analysis::Family::Drums, "family: cajon");
	check(analysis::roleFamily("bass-guitar") == analysis::Family::Bass, "family: bass");
	check(analysis::roleFamily("electric-guitar") == analysis::Family::Guitar, "family: electric");
	check(analysis::roleFamily("organ") == analysis::Family::Keys, "family: organ");
	check(analysis::roleFamily("sax") == analysis::Family::Other, "family: sax");
	check(analysis::roleFamily("") == analysis::Family::None, "family: none");
}

void testIcons()
{
	QStringList ids = allRoles();
	ids << QString(); /* no label */
	for (int px : {16, 24, 32}) {
		for (const QString &id : ids) {
			const QImage m = maskOf(id, px);
			check(m.width() == px && m.height() == px, QStringLiteral("icon size %1 at %2").arg(id).arg(px));
			/* A real drawing: some of the canvas is ink, and not nearly all of it. */
			const int ink = opaquePixels(m);
			check(ink >= px * px / 12 && ink <= px * px * 7 / 10,
			      QStringLiteral("icon %1 at %2 px has a sensible amount of ink (%3 of %4)").arg(id.isEmpty() ? "none" : id).arg(px).arg(ink).arg(px * px));
		}
	}
	/* Pairwise different at 24 px, by a clear margin. */
	int closest = 1 << 30;
	QString closestPair;
	for (int i = 0; i < ids.size(); ++i)
		for (int j = i + 1; j < ids.size(); ++j) {
			const int d = differingPixels(maskOf(ids[i], 24), maskOf(ids[j], 24));
			if (d < closest) {
				closest = d;
				closestPair = ids[i] + " / " + ids[j];
			}
			check(d >= 40, QStringLiteral("icons %1 and %2 differ at 24 px (%3 pixels)").arg(ids[i], ids[j]).arg(d));
		}
	std::printf("closest pair at 24 px: %s, %d pixels differ\n", closestPair.toLocal8Bit().constData(), closest);
	/* The ink colour is the one asked for; the family colours differ between families. */
	const QImage red = roleIconPixmap("kick", 24, QColor(200, 10, 20), 1.0).toImage();
	bool onlyRed = true;
	for (int y = 0; y < red.height(); ++y)
		for (int x = 0; x < red.width(); ++x) {
			const QColor c = red.pixelColor(x, y);
			if (c.alpha() > 200 && (c.red() < 190 || c.green() > 30))
				onlyRed = false;
		}
	check(onlyRed, "icon ink is the colour asked for");
	std::set<QRgb> families;
	for (const char *id : {"lead-vocal", "kick", "bass-guitar", "acoustic-guitar", "piano", "sax"})
		families.insert(roleFamilyColor(id).rgb());
	check(families.size() == 6, "six family colours");
	check(roleFamilyColor("").rgb() != roleFamilyColor("sax").rgb(), "no label has its own colour");
	check(!roleIcon("kick", 24, Qt::white).isNull(), "roleIcon is not null");
	/* A high-resolution screen gets a sharper image of the same icon. */
	const QPixmap hi = roleIconPixmap("snare", 24, Qt::white, 2.0);
	check(hi.width() == 48 && hi.devicePixelRatio() == 2.0, "device pixel ratio 2");
}

void testSuggestions()
{
	struct Case {
		const char *name;
		const char *role;
	};
	const Case table[] = {
		/* Channels named after people: singers get nothing, the instruments are found. */
		{"DAVID", ""},
		{"GRACE", ""},
		{"SAMUEL", ""},
		{"MIRIAM", ""},
		{"PR", ""},
		{"KEYS MAIN", "piano"},
		{"GUITAR SECONDARY", "acoustic-guitar"},
		{"CAJON LOW", "cajon"},
		/* The words of the plan. */
		{"Kick", "kick"},
		{"Kick In", "kick"},
		{"Bass Drum", "kick"},
		{"Snare Top", "snare"},
		{"Hi-Hat", "hihat"},
		{"HiHat", "hihat"},
		{"Hat", "hihat"},
		{"Tom 1", "tom"},
		{"Floor Tom", "tom"},
		{"OH L", "overheads"},
		{"Overhead R", "overheads"},
		{"Cymbals", "overheads"},
		{"Bass", "bass-guitar"},
		{"Bass DI", "bass-guitar"},
		{"Gtr", "acoustic-guitar"},
		{"Guitar", "acoustic-guitar"},
		{"Ac Gtr", "acoustic-guitar"},
		{"Acoustic", "acoustic-guitar"},
		{"Electric", "electric-guitar"},
		{"Elec Gtr", "electric-guitar"},
		{"EG 2", "electric-guitar"},
		{"E Gtr", "electric-guitar"},
		{"Piano", "piano"},
		{"Pno", "piano"},
		{"Keys", "keys"},
		{"Synth", "keys"},
		{"Pads", "keys"},
		{"Organ", "organ"},
		{"B3", "organ"},
		{"Sax", "sax"},
		{"Horns", "sax"},
		{"Trumpet", "sax"},
		{"Cajon", "cajon"},
		{"Choir", "choir"},
		{"Pastor", "speech"},
		{"Pastor Mic", "speech"},
		{"Speech", "speech"},
		{"Preacher", "speech"},
		{"Lav 2", "speech"},
		{"Headset", "speech"},
		{"Playback", "playback"},
		{"Click", "playback"},
		{"Loop", "playback"},
		{"Backing Track", "playback"},
		{"Aux", "aux"},
		{"Line In", "aux"},
		{"Ext", "aux"},
		{"ProPresenter", "presentation"},
		{"Pro Presenter", "presentation"},
		{"Presenter", "presentation"},
		{"Slides", "presentation"},
		{"Video", "presentation"},
		{"Media", "presentation"},
		/* Never a lead, a background vocal or a singer. */
		{"Lead Vocal", ""},
		{"Vox 1", ""},
		{"Vocal", ""},
		{"Vocals", ""},
		{"Singer", ""},
		{"BGV 1", ""},
		{"BGVs", ""},
		{"Lead Vox", ""},
		{"Mic 3", ""},
		{"Mic", ""},
		{"Voice", ""},
		{"Male Vocal", ""},
		{"Female Vocal", ""},
		{"Gtr Vox", ""},
		/* The desk's own default name says nothing. */
		{"Track 1", ""},
		{"Track 12", ""},
		{"", ""},
		{"   ", ""},
		/* Whole words only. */
		{"Guitarist Bob", ""},
		{"Hatem", ""},
		{"Tomas", ""},
		{"Ohio", ""},
		{"Bassem", ""},
		{"Talkback", ""},
		/* Case does not matter. */
		{"kick", "kick"},
		{"KICK", "kick"},
		{"kIcK", "kick"},
	};
	for (const Case &c : table) {
		const QString got = analysis::suggestRole(QString::fromUtf8(c.name));
		check(got == QString::fromLatin1(c.role),
		      QStringLiteral("suggestRole(\"%1\") = \"%2\", expected \"%3\"").arg(c.name, got, c.role));
	}
	/* Every suggestion is a role the desk knows. */
	for (const Case &c : table) {
		const QString got = analysis::suggestRole(QString::fromUtf8(c.name));
		check(got.isEmpty() || allRoles().contains(got), QStringLiteral("suggestion for \"%1\" is a known role").arg(c.name));
		check(got != "lead-vocal" && got != "bgv", QStringLiteral("\"%1\" is never suggested as a lead or background vocal").arg(c.name));
	}
}

void testLogic()
{
	/* The Autopilot start table. */
	check(planAutopilotStart(true, false) == StartPlan::TakeOver, "racks, not live: take over");
	check(planAutopilotStart(true, true) == StartPlan::TakeOver, "racks, live: take over");
	check(planAutopilotStart(false, false) == StartPlan::SetUpDesk, "no racks, not live: set up the desk");
	check(planAutopilotStart(false, true) == StartPlan::TakeOverNeedsSetup, "no racks, live: take over with the advice");

	using P = LabelPreset;
	/* hasRole, handsOff, rackEmpty, live, savedExists */
	check(planLabelPreset(false, false, true, false, false) == P::Nothing, "no role: nothing");
	check(planLabelPreset(true, false, true, false, false) == P::UseShipped, "empty rack: the shipped sound");
	check(planLabelPreset(true, false, true, false, true) == P::AskSaved, "empty rack, saved sound: ask");
	check(planLabelPreset(true, false, false, false, false) == P::AskReplace, "effects present: ask before replacing");
	check(planLabelPreset(true, false, false, false, true) == P::AskReplace, "effects present, saved: still ask first");
	check(planLabelPreset(true, false, true, true, false) == P::LabelOnlyLive, "live, empty rack: label only");
	check(planLabelPreset(true, false, true, true, true) == P::LabelOnlyLive, "live, empty rack, saved: label only");
	check(planLabelPreset(true, false, false, true, false) == P::Nothing, "live, effects present: nothing");
	check(planLabelPreset(true, true, true, false, false) == P::UseShipped, "aux not live: fader to 0 dB");
	check(planLabelPreset(true, true, false, false, true) == P::UseShipped, "aux with effects not live: no question");
	check(planLabelPreset(true, true, true, true, false) == P::Nothing, "aux live: nothing");
	/* Live never changes a rack or a fader, whatever the other facts. */
	for (int mask = 0; mask < 16; ++mask) {
		const P p = planLabelPreset(true, mask & 1, mask & 2, true, mask & 4);
		check(p == P::Nothing || p == P::LabelOnlyLive, "live: never a preset");
	}
	check(savedSoundName("kick") == "role-kick", "saved sound name");

	check(planStripLabel("kick", "") == LabelShow::Set, "role set");
	check(planStripLabel("kick", "snare") == LabelShow::Set, "role set wins over a suggestion");
	check(planStripLabel("", "snare") == LabelShow::Suggested, "suggestion shown");
	check(planStripLabel("", "") == LabelShow::None, "no label");
	check(countUnlabelled({"kick", "", "bgv", ""}) == 2, "two unlabelled");
	check(countUnlabelled({}) == 0, "none unlabelled");

	/* The log's repeat limit: the same line once in 10 s. */
	RepeatLimiter lim;
	check(lim.allow("a", 0), "first line is logged");
	check(!lim.allow("a", 9999), "the same line within 10 s is not");
	check(lim.allow("b", 9999), "another line is");
	check(lim.allow("a", 10000), "the same line after 10 s is");
	check(!lim.allow("a", 12000), "and then it waits again");
	for (int i = 0; i < 600; ++i)
		lim.allow(QString::number(i), 20000 + i);
	check(lim.allow("a", 40000), "the table forgets old lines and still works");
}

void testRunnerAndPicker()
{
	/* A desk with no tracks has nothing to build; otherwise half of the tracks need a rack. */
	check(deskHasRacks(0, 0), "no tracks: nothing to build, take over");
	check(!deskHasRacks(8, 0), "no racks at all: set up");
	check(!deskHasRacks(8, 3), "a minority has racks: set up");
	check(deskHasRacks(8, 4), "half has racks: take over");
	check(deskHasRacks(8, 8), "all have racks: take over");

	/* The runner comes back only after a clean end (D13): code 0 and a done line. */
	using R = RunnerAfterRun;
	check(runnerAfterRun(false, false, 0, true) == R::Resume, "clean end: the runner resumes");
	check(runnerAfterRun(false, false, 0, false) == R::StayStopped, "exit 0 without a done line: stays stopped");
	check(runnerAfterRun(false, false, 1, true) == R::StayStopped, "a done line but exit 1: stays stopped");
	check(runnerAfterRun(false, false, 1, false) == R::StayStopped, "a failed run: stays stopped");
	check(runnerAfterRun(false, true, 0, true) == R::StayStopped, "a crash: stays stopped");
	check(runnerAfterRun(true, true, 1, false) == R::Resume, "stopped by the operator (the desk put it back): resumes");
	check(runEndedWell("done") && runEndedWell("needs-you"), "a run that ends with done, or with a note, ended well");
	check(!runEndedWell("failed") && !runEndedWell("") && !runEndedWell("working"), "a failed or unfinished run did not");
	check(isDeskRunKind("autopilot") && isDeskRunKind("build") && isDeskRunKind("preset"), "start, Full and preset runs hold the runner off");
	check(!isDeskRunKind("sounds") && !isDeskRunKind("copilot") && !isDeskRunKind(""), "Sounds runs and the runner do not");

	/* The picker's grid: 22 icons in 5 columns (21 roles and "No label"), the last row has two. */
	using K = PickerKey;
	const int n = 22, c = 5;
	check(pickerMove(0, n, c, K::Left) == 0, "picker: left at the start stays");
	check(pickerMove(0, n, c, K::Right) == 1, "picker: right");
	check(pickerMove(4, n, c, K::Right) == 5, "picker: right wraps to the next row's start by order");
	check(pickerMove(7, n, c, K::Left) == 6, "picker: left");
	check(pickerMove(2, n, c, K::Up) == 2, "picker: up on the top row stays");
	check(pickerMove(7, n, c, K::Up) == 2, "picker: up one row");
	check(pickerMove(7, n, c, K::Down) == 12, "picker: down one row");
	check(pickerMove(17, n, c, K::Down) == 21, "picker: down into the short last row lands on its last icon");
	check(pickerMove(20, n, c, K::Down) == 20, "picker: down on the last row stays");
	check(pickerMove(21, n, c, K::Right) == 21, "picker: right at the end stays");
	check(pickerMove(21, n, c, K::Up) == 16, "picker: up from the last icon");
	check(pickerMove(13, n, c, K::Home) == 0 && pickerMove(3, n, c, K::End) == 21, "picker: Home and End");
	check(pickerMove(-1, n, c, K::Down) == 0 && pickerMove(99, n, c, K::Up) == 0, "picker: a bad index starts at the first icon");
	check(pickerMove(0, 0, c, K::Down) == -1, "picker: no icons, no move");
	/* Every icon is reachable from the first by Right and Down alone, and no move leaves the grid. */
	int at = 0;
	for (int i = 0; i < n; ++i) {
		const int next = pickerMove(at, n, c, K::Right);
		check(next >= 0 && next < n, "picker: a move stays inside the grid");
		at = next;
	}
	check(at == n - 1, "picker: Right walks the whole grid in order");
	for (int cur = 0; cur < n; ++cur)
		for (K k : {K::Left, K::Right, K::Up, K::Down, K::Home, K::End}) {
			const int to = pickerMove(cur, n, c, k);
			check(to >= 0 && to < n, "picker: every move lands on an icon");
		}
}

/* A cell's background and the family-coloured icon at its real size, enlarged 2x without smoothing. */
void drawCell(QPainter &p, int x, int y, const QString &role, int px, const QColor &bg)
{
	QImage cell(px, px, QImage::Format_ARGB32_Premultiplied);
	cell.fill(bg);
	{
		QPainter q(&cell);
		q.drawPixmap(0, 0, roleIconPixmap(role, px, roleFamilyColor(role), 1.0));
	}
	p.drawImage(x, y, cell.scaled(px * 2, px * 2, Qt::IgnoreAspectRatio, Qt::FastTransformation));
}

bool writeSheet(const QString &path)
{
	QStringList ids = allRoles();
	ids << QString();
	const QColor light(0xF2, 0xF2, 0xF2), dark(0x1E, 0x1E, 0x1E);
	const int rowH = 76, labelW = 230, panelW = 3 * 80 + 20, top = 56;
	const int width = labelW + 2 * panelW + 10, height = top + int(ids.size()) * rowH + 10;
	QImage sheet(width, height, QImage::Format_ARGB32_Premultiplied);
	sheet.fill(Qt::white);
	QPainter p(&sheet);
	p.setRenderHint(QPainter::TextAntialiasing);
	QFont f = p.font();
	f.setPixelSize(15);
	p.setFont(f);
	p.setPen(Qt::black);
	p.drawText(QRect(10, 6, width - 20, 22), Qt::AlignLeft, "Role icons: 16, 24 and 32 px as drawn (shown 2x, pixels not smoothed). Left: light background. Right: dark.");
	p.drawText(QRect(10, 28, width - 20, 22), Qt::AlignLeft, "Family colours: voices orange, drums blue, bass violet, guitars green, keys magenta, other slate; no label amber.");
	p.fillRect(QRect(labelW, top - 2, panelW, int(ids.size()) * rowH + 4), light);
	p.fillRect(QRect(labelW + panelW, top - 2, panelW, int(ids.size()) * rowH + 4), dark);
	for (int i = 0; i < ids.size(); ++i) {
		const int y = top + i * rowH;
		p.setPen(Qt::black);
		const QString name = ids[i].isEmpty() ? QStringLiteral("(no label)  ?") : QStringLiteral("%1  %2").arg(ids[i], analysis::roleTag(ids[i]));
		p.drawText(QRect(10, y, labelW - 14, rowH), Qt::AlignVCenter | Qt::AlignLeft, name);
		int x = 0;
		for (int panel = 0; panel < 2; ++panel) {
			x = labelW + panel * panelW + 10;
			const QColor bg = panel == 0 ? light : dark;
			for (int px : {16, 24, 32}) {
				drawCell(p, x, y + (rowH - px * 2) / 2, ids[i], px, bg);
				x += px * 2 + 8;
			}
		}
	}
	p.end();
	return sheet.save(path);
}

bool writeLargeSheet(const QString &path)
{
	QStringList ids = allRoles();
	ids << QString();
	const int cols = 6, cell = 150, labelH = 22, rows = (int(ids.size()) + cols - 1) / cols;
	const int width = cols * cell * 2, height = rows * (cell + labelH);
	QImage sheet(width, height, QImage::Format_ARGB32_Premultiplied);
	sheet.fill(Qt::white);
	QPainter p(&sheet);
	p.setRenderHint(QPainter::TextAntialiasing);
	QFont f = p.font();
	f.setPixelSize(13);
	p.setFont(f);
	for (int panel = 0; panel < 2; ++panel) {
		const QColor bg = panel == 0 ? QColor(0xF2, 0xF2, 0xF2) : QColor(0x1E, 0x1E, 0x1E);
		for (int i = 0; i < ids.size(); ++i) {
			const int x = panel * cols * cell + (i % cols) * cell, y = (i / cols) * (cell + labelH);
			p.fillRect(QRect(x, y, cell, cell + labelH), bg);
			p.drawPixmap(x + (cell - 96) / 2, y + 10, roleIconPixmap(ids[i], 96, roleFamilyColor(ids[i]), 1.0));
			p.setPen(panel == 0 ? Qt::black : Qt::white);
			p.drawText(QRect(x, y + cell - 14, cell, labelH + 14), Qt::AlignHCenter | Qt::AlignTop, ids[i].isEmpty() ? QStringLiteral("(no label)") : ids[i]);
		}
	}
	p.end();
	return sheet.save(path);
}

} // namespace

int main(int argc, char **argv)
{
	QGuiApplication app(argc, argv);
	testRoles();
	testIcons();
	testSuggestions();
	testLogic();
	testRunnerAndPicker();
	if (argc > 1) {
		const QString sheet = QString::fromLocal8Bit(argv[1]);
		QDir().mkpath(QFileInfo(sheet).absolutePath());
		const QString large = QFileInfo(sheet).absolutePath() + "/" + QFileInfo(sheet).completeBaseName() + "-large.png";
		check(writeSheet(sheet), "contact sheet written");
		check(writeLargeSheet(large), "large contact sheet written");
		std::printf("sheet: %s\nlarge: %s\n", sheet.toLocal8Bit().constData(), large.toLocal8Bit().constData());
	}
	std::printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
