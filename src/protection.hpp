/*
Studio Mixer: the lock hook. Another plugin may lock the setup; this one
has no lock of its own, so it always answers "unlocked" (protection.cpp).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

class QWidget;

namespace studiomixer {

/* The panels ask it whether changes are allowed. In this plugin there is
   never a PIN and never a lock. */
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

/* For the panels and dialogs: true, with a short note by the
   pointer, while the setup is locked. */
bool refuseIfLocked();

void initProtection();

} // namespace studiomixer
