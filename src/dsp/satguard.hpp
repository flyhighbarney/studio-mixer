/*
Studio Mixer: the saturation guard's rules. Saturation must never go wrong:
its distortion meter (Saturation::distortionDb) is the main guard, the drive
caps by role the second. This is the pure part of the console's watchdog (the
UI thread feeds it the meter every 200 ms): an effect that stays 3 dB over its
limit for 2 s has its drive turned down 1 dB, never up. Plain C++.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <algorithm>
#include <cmath>
#include <string>

namespace studiomixer::dsp {

/* These tables are the same numbers as tools/automix/saturation.py (CAPS,
   LIMIT_DB); tools/automix/test_parity.py reads this file and fails if they
   drift apart. Change both together.

   The most distortion (added harmonics against the output, dB) a saturator
   may make, by the strip's role: vocals -24 dB (about 6%), instruments -18,
   bass -14. */
inline double distortionLimitDb(const std::string &role)
{
	if (role == "lead-vocal" || role == "second-lead" || role == "speech" || role == "bgv" || role == "choir" ||
	    role == "vocal")
		return -24.0;
	if (role == "bass-guitar")
		return -14.0;
	return -18.0;
}

/* The most drive (dB) a role takes; a large number for roles with no cap. */
inline double driveCapDb(const std::string &role)
{
	if (role == "lead-vocal")
		return 3.0;
	if (role == "piano" || role == "keys" || role == "organ")
		return 4.0;
	if (role == "bass-guitar")
		return 8.0;
	if (role == "kick" || role == "snare" || role == "cajon" || role == "tom")
		return 5.0;
	return 1000.0;
}

/* The most Mix (%) a role takes; 100 for roles with no cap. */
inline double mixCapPercent(const std::string &role)
{
	if (role == "lead-vocal")
		return 40.0;
	if (role == "piano" || role == "keys" || role == "organ")
		return 60.0;
	return 100.0;
}

struct SatGuard {
	static constexpr double kOverDb = 3.0;     /* over the limit by this much... */
	static constexpr double kOverSeconds = 2.0; /* ...for this long */
	static constexpr double kStepDb = 1.0;

	double overS = 0.0;      /* seconds over so far */
	double firstDrive = 0.0; /* the drive it was first seen at (the operator raising it makes the new start) */

	/* One look at the meter, `dt` seconds after the last. Returns the drive to
	   go to, which is always lower than `drive`, or a negative number for
	   "leave it". moreThanHalf says that the new drive is under half of
	   where it started. */
	double step(double distDb, double drive, bool on, const std::string &role, double dt, bool *moreThanHalf = nullptr)
	{
		if (!std::isfinite(drive) || !std::isfinite(dt) || dt < 0.0)
			return -1.0; /* nothing sensible to act on, and the count isn't poisoned */
		firstDrive = std::max(firstDrive, drive);
		/* A meter that isn't a number is not "clean": it counts as over. */
		if (on && (!std::isfinite(distDb) || distDb > distortionLimitDb(role) + kOverDb))
			overS += dt;
		else
			overS = 0.0;
		if (overS < kOverSeconds - 1e-9) /* (0.2 s ten times is a hair under 2) */
			return -1.0;
		overS = 0.0;
		/* One dB down, and never above the role's cap. */
		const double next = std::max(0.0, std::min(drive - kStepDb, driveCapDb(role)));
		if (next >= drive)
			return -1.0;
		if (moreThanHalf)
			*moreThanHalf = firstDrive > 0.0 && (firstDrive - next) > firstDrive * 0.5;
		return next;
	}
};

} // namespace studiomixer::dsp
