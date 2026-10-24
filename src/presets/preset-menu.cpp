/*
Studio Mixer: the Presets menus and what they do.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "preset-menu.hpp"

#include "../church-style.hpp"
#include "../console/device-view.hpp"
#include "../console/hosted-device.hpp"
#include "../protection.hpp"

#include <plugin-support.h>

#include <QDate>
#include <QDesktopServices>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>
#include <QUrl>

#include <functional>

namespace church::presets {

using console::Console;
using console::Strip;

namespace {

QString typeOf(const dsp::Device &device)
{
	return presetKey(device);
}

void warn(QWidget *parent, const QString &why)
{
	QMessageBox::warning(parent, text("Preset.Title"), why);
}

/* Asks for a name (suggested first), and before replacing a preset of that
   name. Empty when cancelled. */
QString askName(QWidget *parent, Kind kind, const QString &type, const QString &suggested)
{
	QString name = suggested;
	for (;;) {
		bool ok = false;
		name = QInputDialog::getText(parent, text("Preset.SaveTitle"), text("Preset.NameLabel"), QLineEdit::Normal,
					     name, &ok)
			       .trimmed();
		if (!ok || name.isEmpty())
			return {};
		if (fileName(name).isEmpty()) {
			warn(parent, text("Preset.NeedName"));
			continue;
		}
		if (!exists(kind, type, name) ||
		    confirm(parent, text("Preset.SaveTitle"), text("Preset.ReplaceQ").arg(name), text("Preset.Replace")))
			return name;
	}
}

/* The saved presets, Save as preset…, Remove ▸ and Open presets folder.
   `load` and `save` run later, off the menu (a dialog mustn't run inside
   the menu's own signal). */
void fill(QMenu *menu, Kind kind, const QString &type, QWidget *parent, std::function<void(const QString &)> load,
	  std::function<void()> save)
{
	QPointer<QWidget> guard(parent);
	const std::vector<Entry> entries = list(kind, type);
	if (entries.empty())
		menu->addAction(text("Preset.None"))->setEnabled(false);
	for (const Entry &e : entries) {
		const QString name = e.name;
		QObject::connect(menu->addAction(name), &QAction::triggered, menu, [guard, load, name]() {
			if (guard)
				QTimer::singleShot(0, guard, [load, name]() { load(name); });
		});
	}
	menu->addSeparator();
	QObject::connect(menu->addAction(text("Preset.Save")), &QAction::triggered, menu, [guard, save]() {
		if (guard)
			QTimer::singleShot(0, guard, save);
	});
	QMenu *removeMenu = menu->addMenu(text("Preset.Remove"));
	removeMenu->setEnabled(!entries.empty());
	for (const Entry &e : entries) {
		const QString name = e.name;
		QObject::connect(removeMenu->addAction(name), &QAction::triggered, menu, [guard, kind, type, name]() {
			if (!guard)
				return;
			QTimer::singleShot(0, guard, [guard, kind, type, name]() {
				if (refuseIfLocked())
					return;
				if (confirm(guard, text("Preset.Title"), text("Preset.RemoveQ").arg(name), text("Preset.RemoveDo")))
					remove(kind, type, name);
			});
		});
	}
	QObject::connect(menu->addAction(text("Preset.Folder")), &QAction::triggered, menu, [kind, type]() {
		QDesktopServices::openUrl(QUrl::fromLocalFile(folder(kind, type)));
	});
}

} // namespace

QString presetKey(const dsp::Device &device)
{
	const QString type = QString::fromUtf8(device.type());
	auto *hosted = dynamic_cast<const console::HostedDevice *>(&device);
	/* By the plug-in's identity (class id, file name), not its shown name:
	   two plug-ins may share a name, and a missing one is named in the UI's
	   language. */
	const QString id = hosted && hosted->isPlugin() ? hosted->presetIdentity() : QString();
	return id.isEmpty() ? type : QStringLiteral("%1 · %2").arg(type, id);
}

Strip *stripById(const QString &id)
{
	auto *c = Console::instance();
	for (auto *group : {&c->tracks(), &c->returns(), &c->outs()})
		for (auto &s : *group)
			if (s->id == id)
				return s.get();
	return nullptr;
}

bool locate(const dsp::Device *device, Strip **strip, int *position)
{
	auto *c = Console::instance();
	for (auto *group : {&c->tracks(), &c->returns(), &c->outs()})
		for (auto &s : *group)
			for (size_t i = 0; i < s->rack.size(); ++i)
				if (s->rack[i].get() == device) {
					*strip = s.get();
					*position = static_cast<int>(i);
					return true;
				}
	return false;
}

bool saveEffect(const Strip *s, int position, const QString &name, QString *why)
{
	if (!s || !Console::instance()->contains(s) || position < 0 || position >= static_cast<int>(s->rack.size())) {
		if (why)
			*why = text("Preset.NoEffect");
		return false;
	}
	dsp::Device &d = *s->rack[static_cast<size_t>(position)];
	/* On or off is the rack's business, not the preset's. */
	obs_data_t *body = Console::saveDevice(d, false);
	const bool ok = save(Kind::Effect, typeOf(d), name, body, nullptr, why);
	obs_data_release(body);
	return ok;
}

bool loadEffect(Strip *s, int position, const QString &name, QString *why)
{
	if (!s || !Console::instance()->contains(s) || position < 0 || position >= static_cast<int>(s->rack.size())) {
		if (why)
			*why = text("Preset.NoEffect");
		return false;
	}
	obs_data_t *data = load(Kind::Effect, typeOf(*s->rack[static_cast<size_t>(position)]), name, why);
	if (!data)
		return false;
	obs_data_t *device = obs_data_get_obj(data, "device");
	const bool ok = Console::instance()->applyEffect(s, position, device, why);
	obs_data_release(device);
	obs_data_release(data);
	if (ok) {
		obs_log(LOG_INFO, "preset: effect '%s' loaded into %s", name.toUtf8().constData(),
			s->name.toUtf8().constData());
		/* A plug-in is a new device now: the old one's window goes. */
		console::closeStaleDeviceWindows();
	}
	return ok;
}

bool saveRack(const Strip *s, const QString &name, QString *why)
{
	if (!s || !Console::instance()->contains(s)) {
		if (why)
			*why = text("Preset.NoStrip");
		return false;
	}
	obs_data_array_t *devices = Console::saveRack(*s);
	const bool ok = save(Kind::Rack, {}, name, nullptr, devices, why);
	obs_data_array_release(devices);
	return ok;
}

bool loadRack(Strip *s, const QString &name, QStringList *skipped, QString *why)
{
	obs_data_t *data = load(Kind::Rack, {}, name, why);
	if (!data)
		return false;
	obs_data_array_t *devices = obs_data_get_array(data, "devices");
	const bool ok = Console::instance()->applyRack(s, devices, skipped, why);
	obs_data_array_release(devices);
	obs_data_release(data);
	if (ok) {
		obs_log(LOG_INFO, "preset: rack '%s' loaded into %s", name.toUtf8().constData(), s->name.toUtf8().constData());
		console::closeStaleDeviceWindows();
	}
	return ok;
}

bool saveDesk(const QString &name, QString *why)
{
	obs_data_t *desk = Console::instance()->saveDesk();
	if (!desk) {
		if (why)
			*why = text("Preset.NotRunning");
		return false;
	}
	const bool ok = save(Kind::Desk, {}, name, desk, nullptr, why);
	obs_data_release(desk);
	return ok;
}

bool loadDesk(const QString &name, QString *why)
{
	obs_data_t *data = load(Kind::Desk, {}, name, why);
	if (!data)
		return false;
	obs_data_t *desk = obs_data_get_obj(data, "desk");
	const bool ok = Console::instance()->applyDesk(desk, why);
	obs_data_release(desk);
	obs_data_release(data);
	if (ok)
		obs_log(LOG_INFO, "preset: desk '%s' loaded", name.toUtf8().constData());
	console::closeStaleDeviceWindows();
	return ok;
}

void fillEffectMenu(QMenu *menu, std::shared_ptr<dsp::Device> device, QWidget *parent)
{
	const std::weak_ptr<dsp::Device> weak = device;
	const QString type = typeOf(*device);
	QPointer<QWidget> guard(parent);
	fill(
		menu, Kind::Effect, type, parent,
		[weak, guard](const QString &name) {
			Strip *s = nullptr;
			int at = -1;
			auto d = weak.lock();
			if (!d || !locate(d.get(), &s, &at)) {
				warn(guard, text("Preset.NoEffect"));
				return;
			}
			if (refuseIfLocked())
				return;
			/* Asked from the effect's own window: a plug-in rebuilt from the
			   preset gets its window back in the same place. */
			const bool fromWindow = guard && dynamic_cast<console::DeviceWindow *>(guard.data());
			QWidget *windowParent = fromWindow ? guard->parentWidget() : nullptr;
			const QString stripId = s->id;
			QString why;
			if (!loadEffect(s, at, name, &why)) {
				warn(guard, why);
				return;
			}
			Strip *now = stripById(stripId);
			if (fromWindow && now && at < static_cast<int>(now->rack.size()) && now->rack[static_cast<size_t>(at)] != d)
				console::openDeviceWindow(now->rack[static_cast<size_t>(at)], now->name, windowParent);
		},
		[weak, guard, type]() {
			auto d = weak.lock();
			if (!d)
				return;
			const QString name = askName(guard, Kind::Effect, type, console::deviceTitle(d));
			Strip *s = nullptr;
			int at = -1;
			/* The name dialog ran its own event loop: the effect may be gone. */
			if (name.isEmpty() || !locate(d.get(), &s, &at))
				return;
			QString why;
			if (!saveEffect(s, at, name, &why))
				warn(guard, why);
		});
}

void fillRackMenu(QMenu *menu, Strip *target, QWidget *parent)
{
	QPointer<QWidget> guard(parent);
	/* By id: a question runs its own event loop, and a strip found again by
	   its address could be another one made in the same place. */
	const QString id = target->id;
	fill(
		menu, Kind::Rack, {}, parent,
		[id, guard](const QString &name) {
			Strip *strip = stripById(id);
			if (!strip || refuseIfLocked())
				return;
			if (!strip->rack.empty() &&
			    !confirm(guard, text("Preset.Title"), text("Preset.ReplaceRackQ").arg(strip->name, name),
				     text("Preset.ReplaceRack")))
				return;
			strip = stripById(id);
			if (!strip)
				return;
			QStringList skipped;
			QString why;
			if (!loadRack(strip, name, &skipped, &why))
				warn(guard, why);
			else if (!skipped.isEmpty())
				warn(guard, text("Preset.Skipped").arg(skipped.join(QStringLiteral(", "))));
		},
		[id, guard]() {
			Strip *strip = stripById(id);
			if (!strip)
				return;
			const QString name = askName(guard, Kind::Rack, {}, strip->name);
			strip = stripById(id);
			if (name.isEmpty() || !strip)
				return;
			QString why;
			if (!saveRack(strip, name, &why))
				warn(guard, why);
		});
}

void fillDeskMenu(QMenu *menu, QWidget *parent)
{
	QPointer<QWidget> guard(parent);
	fill(
		menu, Kind::Desk, {}, parent,
		[guard](const QString &name) {
			if (refuseIfLocked())
				return;
			if (!confirm(guard, text("Preset.Title"), text("Preset.ReplaceDeskQ").arg(name), text("Preset.LoadDesk")))
				return;
			QString why;
			if (!loadDesk(name, &why))
				warn(guard, why);
		},
		[guard]() {
			const QString name = askName(guard, Kind::Desk, {},
						     text("Preset.DeskDefault").arg(QDate::currentDate().toString(Qt::ISODate)));
			if (name.isEmpty())
				return;
			QString why;
			if (!saveDesk(name, &why))
				warn(guard, why);
		});
}

} // namespace church::presets
