/*
Studio Mixer: presets on disk.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "preset-store.hpp"

#include "../mixer-style.hpp"

#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>

#include <QCollator>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <cstring>

namespace studiomixer::presets {

namespace {

constexpr const char *kFormat = "studio-mixer-preset";
/* The newest file layout this plugin reads. */
constexpr long long kVersion = 1;
constexpr int kMaxName = 80;

QString fail(QString *why, const char *key)
{
	if (why)
		*why = text(key);
	return {};
}

/* At most n characters, never half of one written as two (an emoji). */
QString cut(QString s, int n)
{
	if (s.size() > n) {
		s.truncate(n);
		if (!s.isEmpty() && s.back().isHighSurrogate())
			s.chop(1);
	}
	return s;
}

QString filePath(Kind kind, const QString &type, const QString &name)
{
	const QString file = fileName(name);
	return file.isEmpty() ? QString() : folder(kind, type) + QLatin1Char('/') + file + QStringLiteral(".json");
}

} // namespace

const char *kindKey(Kind kind)
{
	switch (kind) {
	case Kind::Effect:
		return "effect";
	case Kind::Rack:
		return "rack";
	case Kind::Desk:
		return "desk";
	}
	return nullptr;
}

bool kindFrom(const QString &key, Kind *kind)
{
	for (Kind k : {Kind::Effect, Kind::Rack, Kind::Desk})
		if (key == QLatin1String(kindKey(k))) {
			*kind = k;
			return true;
		}
	return false;
}

QString fileName(const QString &name)
{
	QString f;
	for (const QChar c : name.trimmed())
		f += c.unicode() < 32 || QStringLiteral("\\/:*?\"<>|").contains(c) ? QLatin1Char('_') : c;
	f = cut(f, kMaxName);
	/* Windows drops spaces and dots at the end of a name, and a dot first hides it. */
	while (!f.isEmpty() && (f.endsWith(QLatin1Char('.')) || f.endsWith(QLatin1Char(' '))))
		f.chop(1);
	while (!f.isEmpty() && (f.startsWith(QLatin1Char('.')) || f.startsWith(QLatin1Char(' '))))
		f.remove(0, 1);
	static const QRegularExpression reserved(QStringLiteral("^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(\\..*)?$"),
						 QRegularExpression::CaseInsensitiveOption);
	if (reserved.match(f).hasMatch())
		f.prepend(QLatin1Char('_'));
	return f;
}

QString folder(Kind kind, const QString &type)
{
	QString sub = QStringLiteral("presets/");
	switch (kind) {
	case Kind::Effect:
		sub += QStringLiteral("effects/") + fileName(type);
		break;
	case Kind::Rack:
		sub += QStringLiteral("racks");
		break;
	case Kind::Desk:
		sub += QStringLiteral("desks");
		break;
	}
	char *path = obs_module_config_path(sub.toUtf8().constData());
	const QString dir = QString::fromUtf8(path ? path : "");
	bfree(path);
	if (!dir.isEmpty())
		os_mkdirs(dir.toUtf8().constData());
	return dir;
}

std::vector<Entry> list(Kind kind, const QString &type)
{
	std::vector<Entry> entries;
	const QDir dir(folder(kind, type));
	for (const QFileInfo &info : dir.entryInfoList({QStringLiteral("*.json")}, QDir::Files)) {
		Entry e;
		e.path = info.absoluteFilePath();
		obs_data_t *data = obs_data_create_from_json_file(e.path.toUtf8().constData());
		e.name = data ? QString::fromUtf8(obs_data_get_string(data, "name")).trimmed() : QString();
		obs_data_release(data);
		/* A file copied in by hand, or without a name: its file name. */
		if (e.name.isEmpty())
			e.name = info.completeBaseName();
		entries.push_back(e);
	}
	QCollator collator;
	collator.setNumericMode(true);
	collator.setCaseSensitivity(Qt::CaseInsensitive);
	std::sort(entries.begin(), entries.end(),
		  [&](const Entry &a, const Entry &b) { return collator.compare(a.name, b.name) < 0; });
	return entries;
}

bool exists(Kind kind, const QString &type, const QString &name)
{
	const QString path = filePath(kind, type, name);
	return !path.isEmpty() && QFileInfo::exists(path);
}

bool save(Kind kind, const QString &type, const QString &name, obs_data_t *body, obs_data_array_t *devices,
	  QString *why)
{
	const QString path = filePath(kind, type, name);
	if (path.isEmpty()) {
		fail(why, "Preset.NeedName");
		return false;
	}
	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "format", kFormat);
	obs_data_set_string(data, "kind", kindKey(kind));
	obs_data_set_int(data, "version", kVersion);
	obs_data_set_string(data, "name", cut(name.trimmed(), kMaxName).toUtf8().constData());
	obs_data_set_string(data, "plugin", PLUGIN_VERSION);
	if (kind == Kind::Effect) {
		obs_data_set_string(data, "type", type.toUtf8().constData());
		obs_data_set_obj(data, "device", body);
	} else if (kind == Kind::Rack) {
		obs_data_set_array(data, "devices", devices);
	} else {
		obs_data_set_obj(data, "desk", body);
	}
	const bool ok = obs_data_save_json_safe(data, path.toUtf8().constData(), "tmp", "bak");
	obs_data_release(data);
	if (!ok) {
		obs_log(LOG_WARNING, "preset: could not write %s", path.toUtf8().constData());
		fail(why, "Preset.CantWrite");
	} else {
		obs_log(LOG_INFO, "preset: saved %s '%s'", kindKey(kind), name.toUtf8().constData());
	}
	return ok;
}

obs_data_t *loadFile(const QString &path, Kind kind, const QString &type, QString *why)
{
	obs_data_t *data = QFileInfo::exists(path) ? obs_data_create_from_json_file(path.toUtf8().constData()) : nullptr;
	if (!data) {
		fail(why, QFileInfo::exists(path) ? "Preset.Broken" : "Preset.Missing");
		return nullptr;
	}
	auto refuse = [&](const char *key) -> obs_data_t * {
		obs_log(LOG_WARNING, "preset: %s refused (%s)", path.toUtf8().constData(), key);
		obs_data_release(data);
		fail(why, key);
		return nullptr;
	};
	if (strcmp(obs_data_get_string(data, "format"), kFormat) != 0)
		return refuse("Preset.Broken");
	if (obs_data_get_int(data, "version") > kVersion)
		return refuse("Preset.Newer");
	if (QString::fromUtf8(obs_data_get_string(data, "kind")) != QLatin1String(kindKey(kind)))
		return refuse("Preset.OtherKind");
	if (kind == Kind::Effect) {
		/* `type` is the preset key: the effect type, and for a plug-in host
		   also the plug-in (presetKey). The device's own type is checked
		   again where it loads (Console::applyEffect). */
		obs_data_t *device = obs_data_get_obj(data, "device");
		const bool same = device && *obs_data_get_string(device, "type") &&
				  QString::fromUtf8(obs_data_get_string(data, "type")) == type;
		obs_data_release(device);
		if (!same)
			return refuse("Preset.OtherEffect");
	} else if (kind == Kind::Rack) {
		obs_data_array_t *devices = obs_data_get_array(data, "devices");
		const bool has = devices != nullptr;
		obs_data_array_release(devices);
		if (!has)
			return refuse("Preset.Broken");
	} else {
		obs_data_t *desk = obs_data_get_obj(data, "desk");
		obs_data_array_t *outs = desk ? obs_data_get_array(desk, "outs") : nullptr;
		const bool has = outs && obs_data_array_count(outs) > 0;
		obs_data_array_release(outs);
		obs_data_release(desk);
		if (!has)
			return refuse("Preset.NoMaster");
	}
	return data;
}

namespace {

/* The file of the preset listed under this name (a file copied in by hand may
   be named otherwise), else the file the name would have. */
QString resolve(Kind kind, const QString &type, const QString &name)
{
	for (const Entry &e : list(kind, type))
		if (e.name.compare(name.trimmed(), Qt::CaseInsensitive) == 0)
			return e.path;
	return filePath(kind, type, name);
}

} // namespace

obs_data_t *load(Kind kind, const QString &type, const QString &name, QString *why)
{
	const QString path = resolve(kind, type, name);
	if (path.isEmpty()) {
		fail(why, "Preset.Missing");
		return nullptr;
	}
	return loadFile(path, kind, type, why);
}

bool remove(Kind kind, const QString &type, const QString &name)
{
	const QString path = resolve(kind, type, name);
	const bool ok = !path.isEmpty() && QFile::remove(path);
	if (ok)
		obs_log(LOG_INFO, "preset: removed %s '%s'", kindKey(kind), name.toUtf8().constData());
	return ok;
}

} // namespace studiomixer::presets
