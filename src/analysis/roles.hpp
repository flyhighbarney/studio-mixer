/*
Studio Mixer: track roles. A role says what a track is (lead vocal, kick,
acoustic guitar…). The desk shows it as an icon on the strip (the short tag is
its tooltip and accessible name), saves it with the desk, and Auto Mix
(tools/automix) picks its rules by it. AUX and presentation audio are
"hands off" roles: the Copilot and the Autopilot never move them.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QString>
#include <vector>

namespace studiomixer::analysis {

struct Role {
	const char *id;  /* saved in the desk and used by tools/automix/rules.json */
	const char *tag; /* the short tag: the strip's tooltip and accessible name */
};

/* In menu and picker order (22 roles). A desk may hold any other id (set
   through obs-websocket): it shows as its own text. */
const std::vector<Role> &roles();

/* The tag for a role id ("" for none, the id itself for an unknown one). */
QString roleTag(const QString &id);
/* The menu name, from the locale (Role.<id>), or the id. */
QString roleName(const QString &id);

/* The groups the strip tints its icon by. */
enum class Family { None, Voice, Drums, Bass, Guitar, Keys, Other };
Family roleFamily(const QString &id);

/* AUX and presentation audio (ProPresenter and the like): the fader stays at
   0 dB and no bot moves it (rule O10). */
bool isHandsOffRole(const QString &id);

/* The role a track's name suggests, or "" for none. Whole words and common
   abbreviations only, case does not matter. A suggestion is only shown; it is
   never applied without a click. Never a lead vocal, a background vocal or a
   singer: names with vox, vocal, singer, voice, bgv and the like, and plain
   first names, give "". */
QString suggestRole(const QString &trackName);

} // namespace studiomixer::analysis
