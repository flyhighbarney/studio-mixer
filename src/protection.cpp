/*
Studio UI: no volunteer lock in this OBS. The interface stays so the panels
that ask "is it locked?" build unchanged; the answer is always no.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "protection.hpp"

namespace church {

Protection *Protection::instance()
{
	static auto *protection = new Protection();
	return protection;
}

Protection::Protection() {}

bool Protection::hasPin() const
{
	return false;
}

bool Protection::lockOnStart() const
{
	return false;
}

void Protection::setLockOnStart(bool) {}

bool Protection::checkPin(const QString &) const
{
	return true;
}

bool Protection::askPin(QWidget *, const QString &)
{
	return true;
}

bool Protection::choosePin(QWidget *)
{
	return false;
}

void Protection::lock() {}

bool Protection::unlock(QWidget *)
{
	return true;
}

void Protection::apply(bool) {}

void Protection::onFrontendEvent(int) {}

bool refuseIfLocked()
{
	return false;
}

void initProtection() {}

} // namespace church
