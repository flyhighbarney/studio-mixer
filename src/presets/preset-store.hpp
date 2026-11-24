/*
Studio Mixer: presets on disk. One JSON file per preset in OBS's settings
(plugin_config/studio-mixer/presets), so they outlive reinstalls and can be
copied to another PC:
  effects/<effect type>/<name>.json   one effect's values (and plug-in state)
  racks/<name>.json                   a strip's effects, in order
  desks/<name>.json                   the whole Sound Desk
What a file holds inside is what the scene collection holds (Console's
saveDevice / saveRack / saveDesk), so the two never differ.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QString>

#include <obs.h>

#include <vector>

namespace studiomixer::presets {

enum class Kind { Effect, Rack, Desk };

/* "effect", "rack", "desk" (the file's "kind"); null for anything else. */
const char *kindKey(Kind kind);
bool kindFrom(const QString &key, Kind *kind);

struct Entry {
	QString name; /* as typed */
	QString path;
};

/* The folder for this kind (and effect type), made if it isn't there. */
QString folder(Kind kind, const QString &type = {});
/* A file name for a preset name: the characters Windows refuses made "_",
   no spaces or dots at the ends, reserved names (CON, NUL…) with "_" in
   front, at most 80 characters. Empty when nothing is left. */
QString fileName(const QString &name);
/* Saved presets of this kind, by name. */
std::vector<Entry> list(Kind kind, const QString &type = {});
bool exists(Kind kind, const QString &type, const QString &name);

/* Writes a preset (safely: a temporary file first). The body: for an effect
   the device (saveDevice), for a desk the desk (saveDesk); for a rack the
   devices array. */
bool save(Kind kind, const QString &type, const QString &name, obs_data_t *body, obs_data_array_t *devices,
	  QString *why);
/* The checked file (caller releases), or null and why: a broken file, another
   kind or effect, or a newer version than this plugin reads. */
obs_data_t *load(Kind kind, const QString &type, const QString &name, QString *why);
obs_data_t *loadFile(const QString &path, Kind kind, const QString &type, QString *why);
bool remove(Kind kind, const QString &type, const QString &name);

} // namespace studiomixer::presets
