/*
Studio Mixer: track roles.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "roles.hpp"

#include <obs-module.h>

#include <QRegularExpression>
#include <QSet>
#include <QStringList>

namespace studiomixer::analysis {

const std::vector<Role> &roles()
{
	static const std::vector<Role> list = {
		{"speech", "TALK"},        {"lead-vocal", "VOX"},    {"second-lead", "VOX2"}, {"bgv", "BGV"},
		{"choir", "CHOIR"},
		{"acoustic-guitar", "AG"}, {"electric-guitar", "EG"}, {"bass-guitar", "BASS"}, {"kick", "KICK"},
		{"snare", "SNR"},          {"hihat", "HAT"},         {"tom", "TOM"},         {"overheads", "OH"},
		{"cajon", "CAJ"},          {"piano", "PNO"},         {"keys", "KEYS"},       {"organ", "ORG"},
		{"sax", "SAX"},            {"playback", "TRK"},      {"fx-return", "FX"},    {"aux", "AUX"},
		{"presentation", "PRES"},
	};
	return list;
}

QString roleTag(const QString &id)
{
	if (id.isEmpty())
		return {};
	for (const Role &r : roles())
		if (id == QLatin1String(r.id))
			return QString::fromLatin1(r.tag);
	return id.left(8).toUpper();
}

QString roleName(const QString &id)
{
	const QByteArray key = QByteArray("Role.") + id.toUtf8();
	const char *t = obs_module_text(key.constData());
	return t && key != t ? QString::fromUtf8(t) : id;
}

Family roleFamily(const QString &id)
{
	if (id.isEmpty())
		return Family::None;
	if (id == QLatin1String("speech") || id == QLatin1String("lead-vocal") || id == QLatin1String("second-lead") ||
	    id == QLatin1String("bgv") || id == QLatin1String("choir"))
		return Family::Voice;
	if (id == QLatin1String("kick") || id == QLatin1String("snare") || id == QLatin1String("hihat") ||
	    id == QLatin1String("tom") || id == QLatin1String("overheads") || id == QLatin1String("cajon"))
		return Family::Drums;
	if (id == QLatin1String("bass-guitar"))
		return Family::Bass;
	if (id == QLatin1String("acoustic-guitar") || id == QLatin1String("electric-guitar"))
		return Family::Guitar;
	if (id == QLatin1String("piano") || id == QLatin1String("keys") || id == QLatin1String("organ"))
		return Family::Keys;
	return Family::Other;
}

bool isHandsOffRole(const QString &id)
{
	return id == QLatin1String("aux") || id == QLatin1String("presentation");
}

namespace {

QSet<QString> words(std::initializer_list<const char *> list)
{
	QSet<QString> set;
	for (const char *w : list)
		set.insert(QString::fromUtf8(w));
	return set;
}

} // namespace

QString suggestRole(const QString &trackName)
{
	/* Words: letters and digits, lower case. "Hi-Hat" gives "hi" and "hat". */
	const QStringList tokens = trackName.toLower().split(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N}]+")),
							     Qt::SkipEmptyParts);
	if (tokens.isEmpty())
		return {};
	const QSet<QString> have(tokens.begin(), tokens.end());
	auto any = [&](const QSet<QString> &set) {
		for (const QString &t : have)
			if (set.contains(t))
				return true;
		return false;
	};
	auto phrase = [&](const char *a, const char *b) {
		for (int i = 0; i + 1 < tokens.size(); ++i)
			if (tokens[i] == QLatin1String(a) && tokens[i + 1] == QLatin1String(b))
				return true;
		return false;
	};

	/* The Sound Desk's own default names ("Track 1") say nothing about the track. */
	if (tokens.size() == 2 && tokens[0] == QLatin1String("track") && tokens[1].at(0).isDigit())
		return {};

	static const QSet<QString> choir = words({"choir", "choirs"});
	static const QSet<QString> speech =
		words({"pastor", "speech", "talk", "preach", "preacher", "lav", "lapel", "headset", "podium", "lectern", "pulpit"});
	/* A singer's channel is the owner's to label: never the lead, a background vocal or a gender. */
	static const QSet<QString> vocal =
		words({"vox", "vocal", "vocals", "vocalist", "singer", "voice", "bgv", "bgvs", "bv", "bvs"});
	static const QSet<QString> kick = words({"kick", "kik", "bd", "bassdrum"});
	static const QSet<QString> snare = words({"snare", "snr"});
	static const QSet<QString> hat = words({"hihat", "hat", "hats", "hh"});
	static const QSet<QString> tom = words({"tom", "toms"});
	static const QSet<QString> overheads = words({"oh", "ohs", "ovh", "overhead", "overheads", "cymbal", "cymbals"});
	static const QSet<QString> cajon = words({"cajon", "caj\xc3\xb3n"});
	static const QSet<QString> bass = words({"bass"});
	static const QSet<QString> electric = words({"electric", "elec", "elect", "eg", "egtr", "eguitar"});
	static const QSet<QString> acoustic = words({"acoustic", "acous", "ag", "acgtr", "nylon"});
	static const QSet<QString> guitar = words({"gtr", "guitar", "git", "guitars", "gtrs"});
	static const QSet<QString> piano = words({"piano", "pno", "pianos"});
	static const QSet<QString> keys = words({"keys", "key", "keyboard", "keyboards", "kb", "kbd", "synth", "synths",
						 "pad", "pads", "rhodes", "wurli"});
	static const QSet<QString> organ = words({"organ", "b3", "hammond"});
	static const QSet<QString> sax = words({"sax", "saxophone", "horn", "horns", "trumpet", "trombone", "brass"});
	static const QSet<QString> presentation =
		words({"propresenter", "presenter", "slides", "slide", "video", "media", "powerpoint", "ppt"});
	static const QSet<QString> playback = words({"playback", "track", "tracks", "click", "loop", "loops"});
	static const QSet<QString> aux = words({"aux", "line", "ext", "auxiliary"});

	if (any(choir))
		return QStringLiteral("choir");
	if (any(speech))
		return QStringLiteral("speech");
	if (any(vocal))
		return {};
	/* The bass drum is a kick, not a bass guitar: it is asked first. */
	if (any(kick) || phrase("bass", "drum") || phrase("kick", "drum"))
		return QStringLiteral("kick");
	if (any(snare))
		return QStringLiteral("snare");
	if (any(hat) || phrase("hi", "hat"))
		return QStringLiteral("hihat");
	if (any(tom))
		return QStringLiteral("tom");
	if (any(overheads))
		return QStringLiteral("overheads");
	if (any(cajon))
		return QStringLiteral("cajon");
	if (any(bass))
		return QStringLiteral("bass-guitar");
	if (any(electric) || phrase("e", "gtr") || phrase("e", "guitar") || phrase("e", "git"))
		return QStringLiteral("electric-guitar");
	/* "Gtr" alone is taken as acoustic: the strip offers Change. */
	if (any(acoustic) || phrase("ac", "gtr") || phrase("ac", "guitar") || any(guitar))
		return QStringLiteral("acoustic-guitar");
	if (any(piano))
		return QStringLiteral("piano");
	if (have.contains(QStringLiteral("keys")) &&
	    (have.contains(QStringLiteral("main")) || have.contains(QStringLiteral("primary"))))
		return QStringLiteral("piano");
	if (any(keys))
		return QStringLiteral("keys");
	if (any(organ))
		return QStringLiteral("organ");
	if (any(sax))
		return QStringLiteral("sax");
	if (any(presentation) || phrase("pro", "presenter"))
		return QStringLiteral("presentation");
	if (any(playback))
		return QStringLiteral("playback");
	if (any(aux))
		return QStringLiteral("aux");
	return {};
}

} // namespace studiomixer::analysis
