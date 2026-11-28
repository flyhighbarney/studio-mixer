/*
Studio Mixer: glides for the console's faders, pans and sends. The UI (or an
Autopilot run) sets a target and a rate; only the audio thread owns the
current value, steps it toward the target every block, and publishes it for
the UI to read. Plain C++ (no OBS, no Qt) so the offline tests can run it.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <atomic>
#include <cmath>

namespace studiomixer::dsp {

/* One step of a glide: `rate` units per second over `dt` seconds. A rate of
   0 or less is instant. A target that isn't a number leaves the value alone;
   a current value that isn't a number snaps to the target; a rate that isn't a
   number is a default glide (kDefaultRate, 100 units per second), never an instant jump;
   an infinite rate with a zero time step (inf * 0) is an instant arrival, not NaN. */
constexpr float kDefaultRate = 100.0f;

inline float glideStep(float cur, float target, float rate, double dt)
{
	if (!std::isfinite(target))
		return cur;
	if (!std::isfinite(cur))
		return target;
	if (std::isnan(rate))
		rate = kDefaultRate;
	if (!(rate > 0.0f))
		return target;
	if (std::isinf(rate))
		return target;
	if (!(dt >= 0.0) || !std::isfinite(dt))
		return cur;
	const float step = static_cast<float>(rate * dt);
	const float d = target - cur;
	if (std::fabs(d) <= step)
		return target;
	return cur + (d > 0.0f ? step : -step);
}

/* The rate (units per second) that covers from..to in `seconds`; 0 = instant. */
inline float glideRate(float from, float to, float seconds)
{
	return seconds > 0.0f && std::isfinite(seconds) ? std::fabs(to - from) / seconds : 0.0f;
}

/* Denormals are slow and mean nothing for a fader: flushed by hand so builds
   without SSE's flush mode are safe too. */
inline float flushDenormal(float x)
{
	return std::fabs(x) < 1e-20f ? 0.0f : x;
}

/* The audio thread's side of one glided control. `published` is the value
   everyone reads. Anything that writes it directly (an older caller, a
   widget) is an instant jump: the glide there is dropped and the target
   follows, so the operator's hand always wins. */
struct GlideSlot {
	float cur = 0.0f;
	float last = 0.0f; /* what this slot last published */
	bool init = false;

	/* Audio thread. Returns this block's value. */
	float advance(std::atomic<float> &published, std::atomic<float> &target, const std::atomic<float> &rate,
		      double dt)
	{
		float shown = published.load(std::memory_order_relaxed);
		if (!std::isfinite(shown)) {
			/* Something wrote a value that isn't a number: back to the target (or 0). */
			const float t = target.load(std::memory_order_relaxed);
			shown = std::isfinite(t) ? t : 0.0f;
			published.store(shown, std::memory_order_relaxed);
			init = false;
		}
		if (!init || shown != last) {
			init = true;
			cur = shown;
			target.store(shown, std::memory_order_relaxed);
		}
		cur = flushDenormal(glideStep(cur, target.load(std::memory_order_relaxed),
					      rate.load(std::memory_order_relaxed), dt));
		if (cur != shown)
			published.store(cur, std::memory_order_relaxed);
		last = cur;
		return cur;
	}
};

} // namespace studiomixer::dsp
