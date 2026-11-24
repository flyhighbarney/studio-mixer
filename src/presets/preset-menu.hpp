/*
Studio Mixer: the Presets menus (an effect's window, the rack's heading, the
Sound Desk's toolbar) and what they do. The do-functions ask nothing, so
the test hook uses them as they are; the menus ask for a name and before
replacing anything.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include "preset-store.hpp"
#include "../console/console.hpp"

#include <QStringList>

#include <memory>

class QMenu;
class QWidget;

namespace studiomixer::presets {

/* The strip and place of an effect in the desk now; false when it's gone. */
bool locate(const dsp::Device *device, console::Strip **strip, int *position);
/* What an effect's presets are filed under: its type ("eq8"), and for a
   plug-in host (VST 2, VST 3) also the plug-in, so one plug-in's presets
   never load into another ("vst3 · <class id>", "obs:vst_filter · <dll>"). */
QString presetKey(const dsp::Device &device);
/* A strip by its id (ids are never reused): the same strip after a dialog. */
console::Strip *stripById(const QString &id);

bool saveEffect(const console::Strip *strip, int position, const QString &name, QString *why);
bool loadEffect(console::Strip *strip, int position, const QString &name, QString *why);
bool saveRack(const console::Strip *strip, const QString &name, QString *why);
bool loadRack(console::Strip *strip, const QString &name, QStringList *skipped, QString *why);
bool saveDesk(const QString &name, QString *why);
bool loadDesk(const QString &name, QString *why);

/* Fill a menu: the saved presets (pick one to load), Save as preset…,
   Remove, Open presets folder. `parent` for the questions. */
void fillEffectMenu(QMenu *menu, std::shared_ptr<dsp::Device> device, QWidget *parent);
void fillRackMenu(QMenu *menu, console::Strip *strip, QWidget *parent);
void fillDeskMenu(QMenu *menu, QWidget *parent);

} // namespace studiomixer::presets
