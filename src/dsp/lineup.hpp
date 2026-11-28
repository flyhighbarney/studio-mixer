/*
Studio Mixer: the latency line-up of one strip. Every rack adds some delay
(a look-ahead limiter, a hosted plug-in); each strip is delayed by a fixed
budget minus its own rack's latency, so every strip has the same total delay
and one rack never moves the others.

When the rack's latency changes (an effect added, removed, a look-ahead
changed) the new delay has to meet the old audio at exactly the right
sample, or the signal jumps. The audio that went through the changed rack
reaches this line-up's read pointer `delay` samples after the block in which
the rack changed, so the new delay is applied at that exact sample; the
samples in between (the new effect's empty history) are skipped, which is
what keeps the total delay constant. Plain C++, audio thread only.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace studiomixer::dsp {

class LineUp {
public:
	static constexpr size_t kSize = 8192; /* a power of two; the longest delay is one less */

	LineUp()
	{
		for (auto &r : ring_)
			r.assign(kSize, 0.0f);
	}

	/* Audio thread, once per block after the rack has run: the rack's latency
	   in samples and the budget. Returns true when the rack is over budget
	   (lined up as far as the budget reaches). The first call sets the delay
	   at once; later changes are scheduled at the sample the changed audio
	   reaches the read pointer. */
	bool setRackLatency(int rackLatency, int budget)
	{
		const int want = std::clamp(budget - std::max(rackLatency, 0), 0, static_cast<int>(kSize) - 1);
		if (!init_) {
			init_ = true;
			delay_ = want;
			wanted_ = want;
		} else if (want != wanted_) {
			if (queued_ == kQueue) {
				/* More changes than can be told apart: take the first now. */
				delay_ = queue_[0].delay;
				for (int i = 1; i < queued_; ++i)
					queue_[i - 1] = queue_[i];
				--queued_;
			}
			/* The delay that is in effect when the changed audio arrives. */
			const int inEffect = wanted_;
			queue_[queued_++] = {count_ + static_cast<uint64_t>(inEffect), want};
			wanted_ = want;
		}
		return rackLatency > budget;
	}

	/* Sets the delay at once with nothing scheduled (a new sample rate: the
	   budget in samples changed, and the audio is discontinuous anyway). */
	void reset()
	{
		init_ = false;
		queued_ = 0;
	}

	/* Delays a block in place. */
	void process(float *left, float *right, size_t n)
	{
		float *io[2] = {left, right};
		size_t i = 0;
		while (i < n) {
			size_t seg = n - i;
			if (queued_ > 0) {
				const uint64_t now = count_ + i;
				if (queue_[0].at <= now) {
					delay_ = queue_[0].delay;
					for (int k = 1; k < queued_; ++k)
						queue_[k - 1] = queue_[k];
					--queued_;
					continue;
				}
				seg = std::min<uint64_t>(seg, queue_[0].at - now);
			}
			for (int ch = 0; ch < 2; ++ch) {
				float *ring = ring_[ch].data();
				float *x = io[ch] + i;
				size_t p = (pos_ + i) & (kSize - 1);
				for (size_t k = 0; k < seg; ++k) {
					ring[p] = x[k];
					x[k] = ring[(p + kSize - static_cast<size_t>(delay_)) & (kSize - 1)];
					p = (p + 1) & (kSize - 1);
				}
			}
			i += seg;
		}
		pos_ = (pos_ + n) & (kSize - 1);
		count_ += n;
	}

	/* The delay in effect now. */
	int delay() const { return delay_; }

private:
	static constexpr int kQueue = 4;
	struct Change {
		uint64_t at;
		int delay;
	};
	std::vector<float> ring_[2];
	size_t pos_ = 0;
	uint64_t count_ = 0; /* samples written so far */
	int delay_ = 0, wanted_ = 0;
	bool init_ = false;
	Change queue_[kQueue] = {};
	int queued_ = 0;
};

/* A return is not lined up to the budget (its sends come after the track's
   own line-up). A return whose rack has latency puts its wet path behind the
   dry one, so it is flagged over budget, but only while live (off air nobody
   hears the offset). */
inline bool returnOverBudget(int rackLatency, bool live)
{
	return live && rackLatency > 0;
}

} // namespace studiomixer::dsp
