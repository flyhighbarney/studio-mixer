/*
Studio Mixer: the mixing console as an OBS panel.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "panel-docks.hpp"

#include <QDockWidget>
#include <QMainWindow>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>

namespace studiomixer {
namespace {

constexpr const char *kSection = "StudioMixer";

QMainWindow *mainWindow()
{
	return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

} // namespace

QDockWidget *panelDock(const char *id)
{
	return mainWindow()->findChild<QDockWidget *>(QString::fromLatin1(id));
}

QDockWidget *addPanelDock(const char *id, const char *titleKey, QWidget *content)
{
	obs_frontend_add_dock_by_id(id, obs_module_text(titleKey), content);
	QDockWidget *dock = panelDock(id);
	if (dock) {
		/* Shown once by anything (a layout docking it, OBS restoring it), it
		   has a place: never float it as a first open after that. */
		const QByteArray placedKey = QByteArray(id) + "-placed";
		QObject::connect(dock, &QDockWidget::visibilityChanged, dock, [placedKey](bool visible) {
			if (visible && !config_get_bool(obs_frontend_get_user_config(), kSection, placedKey.constData()))
				config_set_bool(obs_frontend_get_user_config(), kSection, placedKey.constData(), true);
		});
	}
	return dock;
}

void showPanel(const char *id, QWidget *content, bool open, QSize firstSize)
{
	QDockWidget *dock = panelDock(id);
	if (!dock)
		return;
	/* Studio UI's Quad layout keeps the content in a window of its own while
	   it shows: that window opens and closes instead. */
	if (content && content->window() != dock && content->window() != mainWindow()) {
		content->window()->setVisible(open);
		if (open)
			content->window()->raise();
		return;
	}
	if (!open) {
		dock->setVisible(false);
		return;
	}
	const QByteArray placedKey = QByteArray(id) + "-placed";
	if (!config_get_bool(obs_frontend_get_user_config(), kSection, placedKey.constData())) {
		/* First time: a window of its own beside OBS's top left. */
		config_set_bool(obs_frontend_get_user_config(), kSection, placedKey.constData(), true);
		dock->setFloating(true);
		dock->resize(firstSize);
		const QRect main = mainWindow()->frameGeometry();
		dock->move(main.left() + 60, main.top() + 60);
	}
	dock->setVisible(true);
	dock->raise();
	if (dock->isFloating())
		dock->activateWindow();
}

} // namespace studiomixer
