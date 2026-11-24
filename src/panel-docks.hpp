/*
Studio Mixer: the mixing console as an OBS panel. It opens as a window of
its own the first time; dragged by its title onto an edge of OBS it docks
there, dragged out it floats again, and OBS saves where it is. Studio UI's
layouts place it by its id, and its Quad layout may borrow its content into
a window of its own.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QSize>

class QDockWidget;
class QWidget;

namespace studiomixer {

constexpr const char *kConsoleDockId = "studio-mixer-console";

/* Adds `content` to OBS as a panel (in Docks, saved with OBS's layout). */
QDockWidget *addPanelDock(const char *id, const char *titleKey, QWidget *content);
QDockWidget *panelDock(const char *id);

/* Shows (or hides) the panel holding `content`. The first time ever it
   opens as a window of `firstSize` near OBS's top left; after that where it
   was left. */
void showPanel(const char *id, QWidget *content, bool open, QSize firstSize);

} // namespace studiomixer
