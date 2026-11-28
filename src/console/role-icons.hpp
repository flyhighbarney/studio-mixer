/*
Studio Mixer: the role icons. One icon for each of the 21 track roles
(analysis/roles.hpp) and one for "no label", all drawn with QPainter: nothing
is downloaded and no icon file ships, so they work offline. Each has its own
silhouette, so the shape says what the track is at 16, 24 and 32 px; the
family colour only helps (voices, drums, bass, guitars, keys, other).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QColor>
#include <QIcon>
#include <QPixmap>
#include <QString>

namespace studiomixer::console {

/* The icon for a role id, drawn in `ink` (opaque). "" is the "no label" icon (a question mark); an id the desk
   does not know gets that one too. The image is drawn at devicePixelRatio times px, so it stays sharp on a
   scaled screen. */
QPixmap roleIconPixmap(const QString &role, int px, const QColor &ink, qreal devicePixelRatio = 2.0);
QIcon roleIcon(const QString &role, int px, const QColor &ink);

/* The colour of the role's family. Readable on the dark desk and on a light background alike. "" gives the
   warning colour the "no label" icon wears. */
QColor roleFamilyColor(const QString &role);

} // namespace studiomixer::console
