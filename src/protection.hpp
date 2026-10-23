/*
Church Control: the volunteer lock. With a PIN set by the tech lead, the
setup can be locked so a volunteer can run the service but not change it.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

class QWidget;

namespace church {

/* Locked: Settings, adding, removing and renaming scenes and sources,
   properties, filters and transforms, switching profile or scene
   collection, and moving docks are blocked. Going live, recording, scene
   switching, transitions, mixer faders and mute, Mark and the Sunday guard
   keep working. It stops a volunteer, not a determined person: the PIN's
   salted hash is in user.ini. */
class Protection : public QObject {
	Q_OBJECT

public:
	static Protection *instance();

	bool hasPin() const;
	bool locked() const { return locked_; }
	bool lockOnStart() const;
	void setLockOnStart(bool on);

	/* Asks for a new PIN twice (and the old one first, if there is one). */
	bool choosePin(QWidget *parent);
	/* Asks for the PIN. True when it is right, or when no PIN is set. */
	bool askPin(QWidget *parent, const QString &why);

	/* Locking needs a PIN; unlocking asks for it. */
	void lock();
	bool unlock(QWidget *parent);

signals:
	void lockChanged(bool locked);

private:
	Protection();
	void onFrontendEvent(int event);
	void apply(bool on);
	bool checkPin(const QString &pin) const;

	bool locked_ = false;
	bool ready_ = false;
	/* What the lock turned on itself, so unlocking gives back only that. */
	bool lockedDocks_ = false;
	bool lockedPreview_ = false;
	QPointer<QObject> filter_;
};

/* For the Church panels and dialogs: true, with a short note by the
   pointer, while the setup is locked. */
bool refuseIfLocked();

void initProtection();

} // namespace church
