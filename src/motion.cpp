/*
Studio Mixer: the look's motion values.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "motion.hpp"

#include <QElapsedTimer>

#ifdef _WIN32
#include <windows.h>
#endif

namespace studiomixer::motion {

bool enabled()
{
	static QElapsedTimer since;
	static bool on = true;
	/* Someone may switch the setting while OBS runs; asking Windows on
	   every frame would be waste, once a second is plenty. */
	if (!since.isValid() || since.elapsed() > 1000) {
#ifdef _WIN32
		BOOL animate = TRUE;
		if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0))
			on = animate != FALSE;
#endif
		since.start();
	}
	return on;
}

int ms(int duration)
{
	return enabled() ? duration : 0;
}

} // namespace studiomixer::motion
