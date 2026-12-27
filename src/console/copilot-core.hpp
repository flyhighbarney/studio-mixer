/*
Studio Mixer: the Copilot's real-time core. Runs in the desk's audio thread
once per audio block (1024 frames: 21 ms at 48 kHz), so it reacts to a
change within one or two blocks (under 50 ms) instead of the seconds a
polling tool needs.

Each managed track has an automatic gain of its own, added to its fader;
the fader stays the operator's and always applies on top (your hand wins).
The rules (each track's place against the lead, in LU, from the mix style)
come from outside (tools/automix, through SetCopilot); this core only holds
the desk on them:

- Levels: every block it measures each track after its rack, before the
  fader (BS.1770 K-weighting): a fast level (50 ms, for events) and a slow
  one (a power average while the track plays, for the balance).
- Playing: the fast level is over -50 LUFS and 10 dB over the track's own
  floor (its quiet moments: mic bleed, hiss). The floor falls at once and
  rises only slowly, from the track's quiet moments, and never above 20 dB
  under its slow level, so a steady or compressed track keeps playing. A
  track that isn't playing is held, never pushed up.
- Two profiles. Engineer (the Autopilot's track bots): a track's gain goes
  toward (lead's slow level + its place - its slow level), within +-10 dB
  (vocals) or +-4 dB (others) of the gain it had when the profile was entered,
  and never beyond -24..+12 dB. It starts moving when more than 1.5 dB off in
  a song (1.0 dB between songs). The slow level is a 30 s power average in a
  song (10 s between songs), so a verse and a chorus are not "fixed" against
  each other. Assist (the Copilot's track bots): no place riding at all; only
  the surge guard and a voice alone act, and every gain returns to 0 dB (the
  operator's fader) once the event is over.
- The floor under the place: the engineer never aims a track more than 6 dB
  under its place, whatever place it is sent (the place it had when the
  profile was entered, or the highest since, letting go at 0.05 dB/s for a
  real style change). The operator's own fader offset is not part of it.
- The human fade (humanFadeSeconds): EVERY automatic level move (a place, a
  voice alone, a surge release, assist returning to 0 dB, a profile switch)
  is an eased fade, never under 1 s, at most 2 s up to 4 dB and 3 s up to
  8 dB. A new target in the middle of a fade bends it: the new fade starts
  from the current value and the current speed, so there is never a corner
  (and a bend at speed is shortened just enough not to overshoot its target).
  The mix bot may ask once (fade_s, used by the order that carries it) for a
  fade between 1 s and fadeCapSeconds(size), also inside the dead band. The
  ONE fast move is the surge catch (about 0.2 s).
- Surge guard (both profiles, D2c): a SUSTAINED jump of a track's momentary
  level (400 ms, K-weighted) over the track's OWN loud level (the highest
  momentary of its last 60 s of playing, held while it is silent, so a phrase
  after a pause is compared with the last phrase) by more than 6 dB, and also
  more than 6 dB over its place against the lead (the lead before its fader,
  same window; with no lead heard only the first test applies). The test must
  hold for 150 ms with the instant (per block) level 3 dB over the loud level
  too: a drum hit never does, a shout or feedback does. A track is caught at
  most once per 20 s unless it jumped 12 dB or more over its loud level. The
  catch is the fast one (about 0.2 s); the shout stays out of the slow average
  and the reference (8 s at most); it holds while the shout lasts and lets go
  (the human fade) 2 s after it is over. The catch may go a little under the
  range (8 dB) for a real squeal. A lowered place or a lead fader move is never
  a surge (those are human fades).
- A voice alone (one vocal mic playing, not the lead) for alone_s: brought
  up to the lead's level with the human fade. While one is a candidate (before
  alone_s) nothing rides it down, and it stays alone through phrase gaps (until
  4 s with no voice, or another voice plays).
- The lead never gets a gain. Its fader counts (raise the lead and everyone
  follows with human fades, inside their ranges), but a lead fader 10 dB or
  more under its base, or at the bottom (under -60 dB), is "lead off": nothing
  follows and every gain holds. With no lead heard yet, nothing moves.
- Faders: each track's fader is remembered when the Copilot starts (its
  base); the place is aimed for with that base, so a fader move after it is
  the operator's own offset and stays (the engine doesn't fight it), and a
  restart never counts a gain twice (2026-11-27: switching off folds the
  gains into the faders; without the base the next start added them again,
  and repeated style changes took BGVs to -60 dB). A "rebase" order takes the
  track's fader now as its new base: the operator's offset becomes the
  starting point, and the riding eases the track back to its place.
- Frozen (a tone step's listen): holds the place riding only. The surge guard,
  a voice alone, the way back from a surge and fades in flight keep running.
- Start-up hold (both profiles): a track is `warm` after it has played kWarmS (30 s: the balance average has a 30 s time constant) since the profile began (or the
  Copilot started). Until then there is no place riding and no set-level hold; only safety acts (the surge guard after
  its own warm-up, hands_off, the too-loud rule, and a voice alone: a lone speaker is safety, not riding). It removes the
  swing of the first seconds.
- Set-level hold (assist, O11): every managed track that is not the lead and not hands_off is kept within kHoldBandDb
  (2 dB) of its reference level, R = its slow level + its fader + its DCA offset (NOT the automatic gain), taken when it
  turns warm, again whenever the operator moves its fader (the `touchGen` counter changes), on a rebase order and when
  the phase becomes "between" (a new song starts a new set level). Inside the band nothing moves; outside it the
  gain brings the track back to within kHoldBackDb (1 dB) with the human fade, inside the range of the engineer (vocal
  +-10 dB, others +-4 dB). Once the natural level is back within 1 dB of R the gain is given back to 0.
- Too loud by mistake (L10, both profiles): for a managed track that is not a vocal, not the lead and not hands_off, the
  mean of its per-block sample peaks over the last 3 s of playing, in dB, after gain and fader and DCA. Over
  kTooLoudDb (-6.0 dBFS) the gain is eased down to bring the average to -6.5 (the human fade, inside the range; below
  it: range_hit, the operator is needed). It lets go when the average the normal rules would give is under -7 dB.
  Not a mistake when the operator raised the fader since the profile began (`touchGen` changed and the fader is
  higher than it was at the profile start): then `loudIntended` is set and the rule does not act.
- An idle vocal mic (1.3.1): a voice mic heard kFaintUnderLeadDb (12 dB) or more under the lead's own level only picks
  up the room (the pastor or the band in an open BGV mic). A speaker's own mic gets 20 dB while the lead doesn't sing and no instrument is louder than it:
  someone who speaks softly after the worship is still lifted. It is never raised, never "a voice alone", and does not
  count as another voice. A vocal mic that has been idle or silent for kIdleGiveBackS gives a gain over 0 back.
- hands_off tracks (AUX, presentation): never any move; the gain is held at 0 and every rule skips them.
- Not finite: a NaN or infinite place is ignored (the old one is kept), the
  gain is never non-finite, and a block with a non-finite sample is skipped
  by the measurement.
- Threads: the audio thread owns every CopilotState; the UI thread's values
  (rules, profile, phase) cross by atomics (console.cpp copies them once per
  block, a group of changes all in the same block). No lock, no allocation.

Plain C++ (no OBS, no Qt) so tests/dsp can run it offline.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace studiomixer::console {

/* How long a hand takes to move a fader by deltaDb (rule O8): 1 s up to 2 dB,
   then 0.5 s per dB up to 4 dB (2 s), then 0.25 s per dB (8 dB is 3 s, 10 dB
   is 3.5 s). Every automatic level move except the surge catch uses it. */
inline float humanFadeSeconds(float deltaDb)
{
	const float d = std::abs(deltaDb);
	if (d <= 2.0f)
		return 1.0f;
	if (d <= 4.0f)
		return 1.0f + 0.5f * (d - 2.0f);
	return 2.0f + 0.25f * (d - 4.0f);
}

/* The longest fade the mix bot may ask for a move of deltaDb (rule O8's ceiling): 2 s up to 4 dB, 3 s up to
   8 dB, then 0.25 s per dB. */
inline float fadeCapSeconds(float deltaDb)
{
	const float d = std::abs(deltaDb);
	if (!(d > 4.0f))
		return 2.0f;
	if (d <= 8.0f)
		return 3.0f;
	return 3.0f + 0.25f * (d - 8.0f);
}

/* The two jobs of the track bots, and where the service is. */
enum class CopilotProfile { Engineer, Assist };
enum class CopilotPhase { Song, Between };

/* The settings a track gets from the rules (the UI thread copies them in). */
struct CopilotRule {
	bool managed = false; /* has a place (else its gain stays where it is) */
	bool lead = false;
	bool vocal = false;
	float placeLu = 0.0f; /* against the lead */
	float faderDb = 0.0f; /* the track's fader now (its base is taken from it at the start) */
	float fadeS = 0.0f;   /* a fade time for a new place, used once (when fadeGen changes): 1 s .. fadeCapSeconds */
	uint32_t fadeGen = 0;   /* bumped by each order that carries a fade_s */
	uint32_t rebaseGen = 0; /* bumped by each "rebase" order */
	bool handsOff = false;  /* AUX, presentation: never given a gain (the track is not managed either) */
	uint32_t touchGen = 0;  /* the operator's fader-move counter (Volume's controlGen) */
	float dcaDb = 0.0f;     /* the track's DCA offset (it is part of what the peak meter shows) */
	bool speech = false;  /* a speaker's mic (vocal is set too) */
};

/* What the core keeps per track between blocks (audio thread only). */
struct CopilotState {
	/* K-weighting (shelf, then high-pass), two channels. */
	double z[2][2][2] = {};
	double fastMs = 0.0, slowMs = 0.0, ownMs = 0.0; /* ownMs: the track's own last 10 s (for the UI) */
	double blockPeak = 0.0;                        /* the last block's largest sample (both channels), after the rack */
	double blockMs = 0.0;                          /* the last block's own K-weighted mean square (the surge guard's window) */
	/* The surge guard (D2c): the momentary level (400 ms), the track's own loud level of the last 60 s of playing
	   (one maximum per second of playing, held while it is silent), and how long the surge test has held. */
	static constexpr int kMomMax = 32, kRefBuckets = 60;
	double momRing[kMomMax] = {};
	int momPos = 0, momCount = 0;
	double momMs = 0.0, momDb = -120.0;
	static constexpr int kDelayMax = 64;
	double delayDb[kDelayMax] = {}; /* the momentary levels of the last second of playing, waiting to enter the reference */
	bool delayHeld[kDelayMax] = {}; /* ...and whether a surge was being judged then (those never enter it) */
	int delayPos = 0, delayCount = 0;
	double refBucket[kRefBuckets];
	int refIdx = 0;
	double refBucketS = 0.0; /* playing time spent in the current bucket */
	double refDb = -120.0;   /* the loud level (max of the buckets) */
	double refPlayedS = 0.0; /* playing time the reference has seen */
	double judgedS = 0.0, sinceOverS = 1.0e9; /* how long the momentary has been over the limit, and since */
	double overS = 0.0;      /* how long the surge test has held (a drum hit never gets to the hold time) */
	double sinceCatchS = 1.0e9;
	double excessDb = -100.0; /* the surge test's excess now (for the tests and the UI) */
	CopilotState() { for (double &b : refBucket) b = -120.0; }
	double playedS = 0.0;                          /* how long it has played (the averages warm up over it) */
	bool slowValid = false;
	double floorDb = -120.0;
	bool playing = false;
	double gapS = 0.0;   /* how long it has not been playing */
	bool faint = false;  /* a vocal mic that only picks up the room (far under the lead) */
	double faintS = 0.0; /* how long the level has said otherwise than `faint` */
	double idleS = 0.0;  /* how long it has been faint or silent */
	double aloneS = 0.0; /* how long a lone voice has been (or, through a gap, was) alone */
	double gainDb = 0.0;
	bool moving = false;
	double faderBase = 0.0; /* the fader when the Copilot started (or when a rebase order came) */
	bool baseSet = false;   /* cleared each time the Copilot starts */
	double fastDb = -120.0, slowDb = -120.0, ownDb = -120.0; /* last values, for the UI and tests */

	/* The fade in flight: a cubic Hermite from (fadeP0, speed fadeV0) to fadeP1 with no speed at the end. */
	bool fading = false;
	bool catching = false; /* the fast surge catch, not a human fade */
	double fadeP0 = 0.0, fadeV0 = 0.0, fadeP1 = 0.0, fadeT = 1.0, fadeAt = 0.0;
	double velDb = 0.0;       /* the gain's speed now, dB per second */
	double rangeCenter = 0.0; /* the gain when the profile was entered */
	unsigned rangeGen = 0;    /* which profile entry rangeCenter belongs to */
	double surgeQuietS = 0.0; /* how long the surge has been over */
	double surgeAgeS = 0.0;   /* how long the surge has been held */
	double surgeBase = 0.0;   /* the gain before the surge (what the way back goes to when frozen) */
	bool baseValid = false;   /* surgeBase is in use (a surge or its release is under way) */
	/* One-shot orders and the last good place. */
	uint32_t fadeGenSeen = 0, rebaseSeen = 0;
	double askS = 0.0; /* a fade_s that arrived this block, used once */
	double lastPlace = 0.0;
	bool placeKnown = false;
	double placeRef = 0.0; /* what the floor under the place is measured from */
	bool placeRefSet = false;
	double placeEntry = 0.0; /* its level against the lead when the profile was entered (a place for the surge check if none is sent) */
	bool placeEntrySet = false;
	/* Start-up hold, set-level hold, too-loud rule (see the header). */
	double warmPlayedS = 0.0; /* playing time since the profile began */
	bool warm = false;
	static constexpr int kPeakMax = 400;
	double peakRing[kPeakMax] = {}; /* the per-block peaks (dB, after the rack, before gain and fader) of the last 3 s of playing */
	double peakSum = 0.0;
	int peakPos = 0, peakCount = 0;
	double profFader = 0.0;     /* the fader when the profile began */
	uint32_t profTouch = 0;     /* the touch counter then */
	uint32_t touchSeen = 0;
	double holdRef = 0.0;       /* the set-level reference R (dB): slow level + fader + DCA, without the automatic gain */
	bool holdRefSet = false;
	double normalDb = 0.0;      /* the gain the normal rules last aimed at (before the too-loud cap) */
	/* For the UI and the tests. */
	double peakAvgDb = -120.0;  /* the 3 s peak-meter average after gain and fader, -120 when it does not play */
	bool tooLoud = false;       /* the too-loud rule holds this track down now */
	bool loudIntended = false;  /* the operator raised this track's fader: it is loud on purpose */
	bool surge = false;    /* the surge guard holds this track now */
	bool alone = false;    /* a voice alone holds this track now */
	bool rangeHit = false; /* the place can't be reached inside the range (or the floor holds it) */
	double targetDb = 0.0; /* where the gain is going */
	double fadeLeftS = 0.0;
};

class CopilotCore {
public:
	static constexpr double kFastS = 0.05, kSlowSongS = 30.0, kSlowBetweenS = 10.0, kOwnS = 10.0;
	static constexpr double kMaxUpDb = 12.0, kMaxDownDb = 24.0;
	static constexpr double kStartSongDb = 1.5, kStartBetweenDb = 1.0;
	static constexpr double kRangeVocalDb = 10.0, kRangeOtherDb = 4.0;
	static constexpr double kSurgeDb = 6.0, kSurgeCatchS = 0.2, kSurgeHoldS = 2.0, kSurgeFreezeS = 8.0;
	/* D2c: a surge is a SUSTAINED jump of the 400 ms momentary level over the track's own loud level of the last
	   60 s of playing (held while it is silent), by more than kSurgeDb, with the instant (per block) level over
	   that loud level by kSurgeInstDb too, holding for kSurgeTestS (a drum hit never does). One catch per
	   kSurgeOnceS unless the track jumped kSurgeBigDb or more. The reference learns each level kRefDelayS late (a shout is not learned as its own
	   ramp) and needs kRefWarmS of it before it catches anything. */
	static constexpr double kMomS = 0.4, kRefS = 60.0, kSurgeInstDb = 3.0, kSurgeTestS = 0.15;
	static constexpr double kSurgeOnceS = 20.0, kSurgeBigDb = 12.0, kRefWarmS = 20.0, kRefDelayS = 1.0;
	static constexpr double kSurgeExtraDb = 8.0; /* how far under its range a real squeal's catch may go */
	static constexpr double kPlayingLufs = -50.0, kOverFloorDb = 10.0, kFloorRiseDbPerS = 1.0;
	static constexpr double kQuietUnderSlowDb = 6.0, kFloorUnderSlowDb = 20.0;
	static constexpr double kAloneHangS = 4.0;
	static constexpr double kFaintUnderLeadDb = 12.0, kFaintSpeechDb = 20.0, kFaintOnS = 0.3, kFaintOffS = 0.8, kIdleGiveBackS = 15.0, kIdleSpeechS = 2.0, kIdleNoLeadS = 60.0;
	static constexpr double kLeadOffUnderBaseDb = 10.0, kLeadOffBottomDb = -60.0;
	static constexpr double kBendAccelDbS2 = 45.0; /* the sharpest turn a bend may make */
	static constexpr double kFloorUnderPlaceDb = 6.0, kFloorLetGoDbPerS = 0.05;
	static constexpr double kWarmS = 30.0;                         /* playing time before riding and the set hold start (the balance average has a 30 s time constant) */
	static constexpr double kHoldBandDb = 2.0, kHoldBackDb = 1.0;  /* the set-level hold: dead band, and where it brings a track back to */
	static constexpr double kPeakWindowS = 3.0;                    /* the peak-meter average */
	static constexpr double kTooLoudDb = -6.0, kTooLoudAimDb = -6.5, kTooLoudReleaseDb = -7.0;

	double aloneS = 2.0; /* how long a voice must be alone (the owner's rule) */
	CopilotProfile profile = CopilotProfile::Engineer;
	CopilotPhase phase = CopilotPhase::Song;
	bool frozen = false; /* a tone step is listening: the place riding holds, the rest runs */

	void prepare(double rate, size_t block)
	{
		rate_ = rate;
		blockS_ = static_cast<double>(block) / rate;
		/* BS.1770 K-weighting, as in the Analyzer: a +4 dB shelf near 1.68 kHz, a high-pass near 38 Hz. */
		shelf_ = design(rate, true);
		hp_ = design(rate, false);
	}

	/* The K-weighted mean square of one block (both channels summed), into a
	   track's state. Audio thread, after the rack, before the fader. A block with a
	   non-finite sample is skipped (and the filters cleared), never latched. */
	void measure(CopilotState &s, const float *l, const float *r, size_t n) const
	{
		double sum = 0.0;
		const float *ch[2] = {l, r};
		float pk = 0.0f;
		for (int c = 0; c < 2; ++c)
			for (size_t i = 0; i < n; ++i)
				pk = std::max(pk, std::abs(ch[c][i]));
		for (int c = 0; c < 2; ++c) {
			double *zs = s.z[c][0], *zh = s.z[c][1];
			for (size_t i = 0; i < n; ++i) {
				const double x = ch[c][i];
				const double y1 = shelf_.b0 * x + zs[0];
				zs[0] = shelf_.b1 * x - shelf_.a1 * y1 + zs[1];
				zs[1] = shelf_.b2 * x - shelf_.a2 * y1;
				const double y2 = hp_.b0 * y1 + zh[0];
				zh[0] = hp_.b1 * y1 - hp_.a1 * y2 + zh[1];
				zh[1] = hp_.b2 * y1 - hp_.a2 * y2;
				sum += y2 * y2;
			}
			for (int k = 0; k < 2; ++k) {
				if (std::abs(zs[k]) < 1e-25)
					zs[k] = 0;
				if (std::abs(zh[k]) < 1e-25)
					zh[k] = 0;
			}
		}
		if (!std::isfinite(sum)) {
			for (int c = 0; c < 2; ++c)
				for (int f = 0; f < 2; ++f)
					for (int k = 0; k < 2; ++k)
						s.z[c][f][k] = 0.0;
			s.blockPeak = 0.0;
			return;
		}
		const double ms = n ? sum / static_cast<double>(n) : 0.0;
		s.blockMs = ms;
		s.blockPeak = static_cast<double>(pk);
		const double a = std::exp(-blockS_ / kFastS);
		s.fastMs = a * s.fastMs + (1.0 - a) * ms;
		s.fastDb = toLufs(s.fastMs);
	}

	/* One block: every track's gain from the rules. rules and states line up. */
	void step(const std::vector<CopilotRule> &rules, std::vector<CopilotState *> &states)
	{
		const size_t n = std::min(rules.size(), states.size());
		const double dt = blockS_;
		const bool engineer = profile == CopilotProfile::Engineer;
		/* A new profile starts a new range: each track's centre is its gain at that moment. */
		if (profile != profileSeen_) {
			profileSeen_ = profile;
			++entryGen_;
		}
		/* A new song starts a new set level (D8): when the phase becomes "between" every reference is taken again. */
		if (phase != phaseSeen_) {
			phaseSeen_ = phase;
			if (phase == CopilotPhase::Between)
				for (size_t i = 0; i < n; ++i)
					states[i]->holdRefSet = false;
		}
		const double slowS = phase == CopilotPhase::Between ? kSlowBetweenS : kSlowSongS;
		const double startDb = phase == CopilotPhase::Between ? kStartBetweenDb : kStartSongDb;
		/* Playing, floors and slow levels. */
		int vocalsOn = 0;
		for (size_t i = 0; i < n; ++i) {
			CopilotState &s = *states[i];
			const double fast = finiteDb(s.fastDb);
			/* The floor falls at once; it rises only slowly, in the track's quiet moments (not playing, or
			   well under its own level), and never above 20 dB under its slow level. */
			if (fast < s.floorDb)
				s.floorDb = fast;
			else if (!s.playing || (s.slowValid && fast < s.slowDb - kQuietUnderSlowDb))
				s.floorDb = std::min(fast, s.floorDb + kFloorRiseDbPerS * dt);
			if (s.slowValid)
				s.floorDb = std::min(s.floorDb, s.slowDb - kFloorUnderSlowDb);
			s.playing = fast > kPlayingLufs && fast > std::min(s.floorDb, -35.0) + kOverFloorDb;
			s.gapS = s.playing ? 0.0 : s.gapS + dt;
			updateMomentary(s);
			if (s.playing) {
				s.warmPlayedS += dt;
				/* The peak average counts the blocks that play themselves: the fast level lags a stopped track by a
				   few hundred ms, and those near-silent blocks must not drag the average down. */
				const double blockDb = toLufs(s.blockMs);
				if (blockDb > kPlayingLufs && blockDb > std::min(s.floorDb, -35.0) + kOverFloorDb)
					pushPeak(s, s.blockPeak);
			}
			if (!s.playing && s.gapS >= kPeakWindowS && (s.peakCount > 0 || s.tooLoud)) {
				/* A silent track is never too loud, and its old peaks do not wait for the next song. */
				s.peakCount = s.peakPos = 0;
				s.peakSum = 0.0;
				s.tooLoud = false;
			}
			s.warm = s.warmPlayedS >= kWarmS;
			if (s.playing && std::isfinite(s.fastMs)) {
				/* The shout is not part of what is normal for the track: its averages wait (for 8 s at most). */
				if (!s.slowValid || !((s.surge || s.overS > 0.0) && s.judgedS <= kSurgeFreezeS)) {
					/* A running mean while the track is new to the average (so its first, still-rising
					   blocks fade out of it), then the 30 s (10 s) power average. */
					const double a = dt / std::min(slowS, s.playedS + dt), ao = dt / std::min(kOwnS, s.playedS + dt);
					s.slowMs = s.slowValid ? (1.0 - a) * s.slowMs + a * s.fastMs : s.fastMs;
					s.ownMs = s.slowValid ? (1.0 - ao) * s.ownMs + ao * s.fastMs : s.fastMs;
					s.slowValid = true;
					s.playedS += dt;
					s.slowDb = toLufs(s.slowMs);
					s.ownDb = toLufs(s.ownMs);
				}
			}
			/* An open mic that only hears the room, against the lead's level before its fader (known from the last
			   block): never the lead itself. The level must say so for a moment, both ways. */
			const bool under = rules[i].vocal && !rules[i].lead && leadPreDb_ > kPlayingLufs &&
					   s.momDb + s.faderBase < leadPreDb_ - (rules[i].speech && !leadSings_ && s.momDb + s.faderBase >= bandTopDb_ ? kFaintSpeechDb : kFaintUnderLeadDb);
			s.faintS = s.playing && under != s.faint ? s.faintS + dt : 0.0; /* silence says nothing (a pause) */
			if (s.faintS >= (under ? kFaintOnS : kFaintOffS)) {
				s.faint = under;
				s.faintS = 0.0;
			}
			s.idleS = s.faint || !s.playing ? s.idleS + dt : 0.0;
			/* A voice that has just stopped (its fast level already 10 dB under its own) is not another voice. */
			if (!s.faint && rules[i].vocal && !rules[i].handsOff && s.playing && (!s.slowValid || fast >= s.slowDb - 10.0))
				++vocalsOn;
		}
		/* Each track's fader base (taken once per start, again on a rebase order) and the one-shot orders. */
		for (size_t i = 0; i < n; ++i) {
			CopilotState &s = *states[i];
			const CopilotRule &r = rules[i];
			const double fader = std::isfinite(r.faderDb) ? static_cast<double>(r.faderDb) : s.faderBase;
			if (!s.baseSet) {
				s.faderBase = std::isfinite(r.faderDb) ? static_cast<double>(r.faderDb) : 0.0;
				s.baseSet = true;
				s.fading = false;
				s.catching = false;
				s.velDb = 0.0;
				s.surge = false;
				s.baseValid = false;
				s.placeRefSet = false;
				s.placeEntrySet = false;
				s.rangeGen = 0; /* take the range centre again */
				/* Orders that were already there before the start are not this start's. */
				s.fadeGenSeen = r.fadeGen;
				s.rebaseSeen = r.rebaseGen;
			}
			if (s.rangeGen != entryGen_) {
				s.rangeCenter = s.gainDb;
				s.rangeGen = entryGen_;
				s.placeRefSet = false;
				s.placeEntrySet = false;
				/* A new profile (or a start) begins the start-up hold, the set levels and the peak average afresh. */
				s.warmPlayedS = 0.0;
				s.warm = false;
				s.holdRefSet = false;
				s.tooLoud = false;
				s.loudIntended = false;
				s.peakCount = s.peakPos = 0;
				s.peakSum = 0.0;
				s.profFader = fader;
				s.profTouch = s.touchSeen = r.touchGen;
				s.normalDb = s.gainDb;
			}
			if (r.rebaseGen != s.rebaseSeen) {
				s.rebaseSeen = r.rebaseGen;
				s.faderBase = fader;
				s.holdRefSet = false;
			}
			if (r.touchGen != s.touchSeen) {
				s.touchSeen = r.touchGen;
				s.holdRefSet = false; /* the operator's hand: what they leave is the new set level */
			}
			s.askS = 0.0;
			if (r.fadeGen != s.fadeGenSeen) {
				s.fadeGenSeen = r.fadeGen;
				if (std::isfinite(r.fadeS) && r.fadeS > 0.0f)
					s.askS = static_cast<double>(r.fadeS);
			}
		}
		/* The lead as heard: its level through its fader now (power sum of the leads heard so far). A lead
		   fader far under its base, or at the bottom, is a lead that is off: it is not a reference. */
		double leadSlow = 0.0;
		bool leadKnown = false;
		for (size_t i = 0; i < n; ++i) {
			const CopilotState &ls = *states[i];
			if (!rules[i].lead || rules[i].handsOff || !ls.slowValid)
				continue;
			const double fader = std::isfinite(rules[i].faderDb) ? static_cast<double>(rules[i].faderDb) : ls.faderBase;
			if (fader < kLeadOffBottomDb || fader <= ls.faderBase - kLeadOffUnderBaseDb)
				continue;
			leadSlow += ls.slowMs * std::pow(10.0, fader / 10.0);
			leadKnown = true;
		}
		const double leadSlowDb = toLufs(leadSlow);
		/* The lead BEFORE its fader (its input after its rack, at its base fader), for the surge check: its fast
		   level held (falling 2 dB/s, never under its slow level), so a lead and a band lifting together are
		   music, and the lead's fader never causes a catch. */
		double leadPreFast = 0.0, leadPreSlow = 0.0;
		bool leadPreKnown = false;
		for (size_t i = 0; i < n; ++i) {
			const CopilotState &ls = *states[i];
			if (!rules[i].lead || rules[i].handsOff || !ls.slowValid)
				continue;
			const double g = std::pow(10.0, ls.faderBase / 10.0);
			leadPreFast += (std::isfinite(ls.momMs) ? ls.momMs : 0.0) * g;
			leadPreSlow += ls.slowMs * g;
			leadPreKnown = true;
		}
		leadSings_ = false;
		for (size_t i = 0; i < n; ++i)
			leadSings_ = leadSings_ || (rules[i].lead && states[i]->slowValid && states[i]->gapS < kAloneHangS);
		/* The loudest instrument now: a speaker's mic under it may only be hearing the band. */
		bandTopDb_ = -120.0;
		for (size_t i = 0; i < n; ++i)
			if (!rules[i].vocal && !rules[i].handsOff && states[i]->playing)
				bandTopDb_ = std::max(bandTopDb_, states[i]->momDb + states[i]->faderBase);
		leadPreDb_ = leadPreKnown ? toLufs(leadPreSlow) : -120.0;
		leadHoldMs_ = std::max(leadPreFast, leadHoldMs_ * std::pow(10.0, -0.2 * dt));
		if (!leadPreKnown)
			leadHoldMs_ = 0.0;
		const double leadRefDb = toLufs(std::max(leadHoldMs_, leadPreSlow));
		for (size_t i = 0; i < n; ++i) {
			const CopilotRule &r = rules[i];
			CopilotState &s = *states[i];
			s.alone = false;
			s.rangeHit = false;
			s.loudIntended = false;
			const double ask = s.askS; /* used by this block or never */
			s.askS = 0.0;
			const double fast = finiteDb(s.fastDb);
			const double faderNow = std::isfinite(r.faderDb) ? static_cast<double>(r.faderDb) : s.faderBase;
			const double outOffDb = faderNow + (std::isfinite(r.dcaDb) ? static_cast<double>(r.dcaDb) : 0.0);
			s.peakAvgDb = (s.playing && s.peakCount > 0) ? s.peakSum / s.peakCount + outOffDb + s.gainDb : -120.0;
			if (r.handsOff) {
				/* AUX and presentation audio: no rule touches them; a gain they somehow have goes back to 0. */
				s.aloneS = 0.0;
				s.surge = false;
				s.baseValid = false;
				s.tooLoud = false;
				aim(s, 0.0, 0.01, 0.0);
				advance(s, r, dt, engineer);
				continue;
			}
			if (r.lead) {
				s.aloneS = 0.0;
				s.surge = false;
				s.baseValid = false;
				aim(s, 0.0, 0.01, 0.0);
				advance(s, r, dt, engineer);
				continue;
			}
			/* A lone voice: counted while it plays, kept through a gap (4 s at most), cleared by another voice. */
			const bool vocalPlaying = r.vocal && !s.faint && s.playing && (!s.slowValid || fast >= s.slowDb - 10.0);
			const bool othersPlaying = vocalsOn - (vocalPlaying ? 1 : 0) > 0;
			if (!r.vocal || othersPlaying || s.faint)
				s.aloneS = 0.0;
			else if (s.playing)
				s.aloneS += dt;
			else if (s.gapS >= kAloneHangS)
				s.aloneS = 0.0;
			/* A place that is not a number is ignored: the old one stays. */
			if (std::isfinite(r.placeLu)) {
				s.lastPlace = static_cast<double>(r.placeLu);
				s.placeKnown = true;
			}
			const bool know = r.managed && s.slowValid;
			if (!know) {
				/* Nothing is known to decide on: the engineer holds; the assistant gives back what it holds. */
				s.surge = false;
				if (!engineer)
					aim(s, 0.0, 0.01, ask);
				advance(s, r, dt, engineer);
				continue;
			}
			s.alone = leadKnown && s.aloneS >= aloneS;
			/* The engineer does not ride a place before the track is warm (the start-up hold); a voice alone is
			   brought to the lead's level at once (it is not a place against the others). */
			const bool riding = leadKnown && (s.placeKnown || !engineer) && (!engineer || s.warm || s.alone);
			const bool lonely = r.vocal && s.aloneS > 0.0 && !s.alone; /* a lone voice, not yet alone for long enough */
			const double place = s.alone ? 0.0 : s.lastPlace;
			const double span = r.vocal ? kRangeVocalDb : kRangeOtherDb;
			/* Too loud by mistake (L10): an instrument whose 3 s peak average is over kTooLoudDb is eased down,
			   unless the operator raised its fader (then it is loud on purpose). tl says the cap is on now and
			   tlTarget is the gain that puts the average at kTooLoudAimDb, inside the range. */
			bool tl = false;
			double tlTarget = 0.0;
			if (!r.vocal) {
				const bool intended = r.touchGen != s.profTouch && faderNow > s.profFader + 0.05;
				s.loudIntended = intended;
				if (intended) {
					s.tooLoud = false;
				} else if (s.peakCount > 0) {
					const double u = s.peakSum / s.peakCount + outOffDb; /* the average with the gain at 0 */
					const double avg = u + s.gainDb;
					if (!s.tooLoud) {
						if (s.playing && s.peakCount >= peakWindow() && avg > kTooLoudDb) {
							s.tooLoud = true;
							s.normalDb = s.fading ? s.fadeP1 : s.gainDb;
						}
					} else if (u + s.normalDb < kTooLoudReleaseDb) {
						s.tooLoud = false;
					}
					if (s.tooLoud) {
						const double raw = kTooLoudAimDb - u;
						const double lo = std::max(s.rangeCenter - span, -kMaxDownDb);
						const double hi = std::min(s.rangeCenter + span, kMaxUpDb);
						tlTarget = std::clamp(raw, lo, std::max(lo, hi));
						if (raw < lo - 0.05)
							s.rangeHit = true;
						tl = true;
					}
				} else {
					s.tooLoud = false;
				}
			} else {
				s.tooLoud = false;
			}
			/* Brings the gain down to the too-loud target (never up), where nothing else decides. */
			auto capHold = [&]() {
				if (tl && tlTarget < (s.fading ? s.fadeP1 : s.gainDb) - 0.01)
					aim(s, tlTarget, 0.01, 0.0);
			};
			/* Surge guard (D2c), in both profiles: the 400 ms momentary level over the track's OWN loud level
			   (the highest momentary of its last 60 s of playing) by more than kSurgeDb. excess is how far over
			   the limit it is, and `to` the gain that puts it on the limit (constant while the shout lasts, since
			   the levels are measured before the gain). */
			s.sinceCatchS += dt;
			const bool refReady = s.refPlayedS >= kRefWarmS;
			double excess = refReady ? (s.momDb - s.refDb) - kSurgeDb : -100.0;
			const double overRef = s.momDb - s.refDb; /* the jump itself, for the "big" exception */
			if (leadPreKnown) {
				/* ...and only when it is also more than kSurgeDb over its place against the lead (D2b). */
				if (!s.placeEntrySet && s.slowValid) {
					s.placeEntry = s.slowDb + s.faderBase + s.gainDb - leadRefDb;
					s.placeEntrySet = true;
				}
				const double checkPlace = s.alone ? 0.0 : (s.placeKnown ? s.lastPlace : s.placeEntry);
				const double basis = s.surge && s.baseValid ? s.surgeBase : s.gainDb; /* the gain before the catch: constant while it lasts */
				excess = std::min(excess, (s.momDb + s.faderBase + basis) - (leadRefDb + checkPlace) - kSurgeDb);
			}
			s.excessDb = excess;
			/* The test holds only while the instant level (one block) is up there too: a drum hit is over in a
			   few blocks, a shout or feedback is not. A dip below only counts the time back down. */
			const bool instUp = toLufs(s.blockMs) > s.refDb + kSurgeInstDb;
			if (s.playing && excess > 0.05) {
				s.overS = instUp ? s.overS + dt : std::max(0.0, s.overS - dt);
			} else {
				s.overS = 0.0;
			}
			/* The reference learns the track's loud level, kRefDelayS late, and not from a jump that is being
			   judged (kept out for kSurgeFreezeS at most: a track that really is louder now becomes the new
			   normal). */
			if (excess > 0.05 || s.surge) {
				s.judgedS += dt;
				s.sinceOverS = 0.0;
			} else {
				s.sinceOverS += dt;
				if (s.sinceOverS > kRefDelayS)
					s.judgedS = 0.0;
			}
			if (s.playing && std::isfinite(s.blockMs)) {
				const bool judged = s.judgedS > 0.0 && s.judgedS <= kSurgeFreezeS && (s.sinceOverS < 0.5 || excess > 0.05 || s.surge);
				if (judged) /* what is waiting to enter the reference is the shout's own ramp */
					for (int k = 0; k < CopilotState::kDelayMax; ++k)
						s.delayHeld[k] = true;
				learnReference(s, dt, judged);
			}
			const bool testHeld = s.overS >= kSurgeTestS - 0.5 * dt;
			const bool allowed = s.sinceCatchS >= kSurgeOnceS || overRef >= kSurgeBigDb;
			if (s.playing && excess > 0.05 && (s.surge || (testHeld && allowed))) {
				if (!s.surge) {
					s.surgeAgeS = 0.0;
					s.sinceCatchS = 0.0;
					if (!s.baseValid) {
						s.surgeBase = s.fading ? s.fadeP1 : s.gainDb;
						s.baseValid = true;
					}
				}
				s.surge = true;
				s.surgeQuietS = 0.0;
				const double lowest = engineer ? std::max(s.rangeCenter - span - kSurgeExtraDb, -kMaxDownDb) : -kMaxDownDb;
				const double to = std::max(s.surgeBase - excess, lowest);
				/* Pulled to `to` (a rising shout goes deeper in the time the catch has left). */
				if (to < (s.fading ? s.fadeP1 : s.gainDb) - 0.3) /* only ever deeper: letting go is the human fade's */
					startFade(s, to, s.catching ? std::max(0.08, s.fadeT - s.fadeAt) : kSurgeCatchS, true);
			} else if (s.surge) {
				if (!s.playing || excess < -1.5)
					s.surgeQuietS += dt;
				else
					s.surgeQuietS = 0.0;
				if (s.surgeQuietS >= kSurgeHoldS)
					s.surge = false;
			}
			if (!s.surge && !s.fading && (!frozen || std::abs(s.gainDb - s.surgeBase) < 0.3))
				s.baseValid = false; /* (frozen: kept until the way back has arrived) */
			/* The engineer's wanted gain, held inside its range (also read while a surge holds, below). */
			double want = 0.0;
			if (engineer && riding && s.playing) {
				double p = place;
				bool floored = false;
				if (!s.alone) {
					/* The floor: never aimed more than 6 dB under the place it was entered with (or the highest
					   since; that lets go slowly, for a real style change). */
					s.placeRef = s.placeRefSet ? std::max(p, s.placeRef - kFloorLetGoDbPerS * dt) : p;
					s.placeRefSet = true;
					if (p < s.placeRef - kFloorUnderPlaceDb) {
						p = s.placeRef - kFloorUnderPlaceDb;
						floored = true;
					}
				}
				const double raw = leadSlowDb + p - (s.slowDb + s.faderBase);
				if (std::isfinite(raw)) {
					const double lo = std::max(s.rangeCenter - span, -kMaxDownDb);
					const double hi = std::min(s.rangeCenter + span, kMaxUpDb);
					want = std::clamp(raw, lo, std::max(lo, hi));
					s.rangeHit = s.rangeHit || floored || std::abs(raw - want) > startDb;
				} else {
					want = s.fading ? s.fadeP1 : s.gainDb;
				}
			}
			const bool holdRiding = frozen && !s.alone; /* a listen: no place riding (the way back from a surge, yes) */
			if (s.surge) {
				s.surgeAgeS += dt;
				/* Held while the shout lasts; only a lower place (a track steadily too loud) is still followed. */
				const double ref = s.fading ? s.fadeP1 : s.gainDb;
				if (engineer && riding && s.playing && !s.catching && !holdRiding && want < ref - startDb)
					aim(s, want, startDb, ask);
				advance(s, r, dt, engineer);
				continue;
			}
			if (engineer) {
				/* Idle for a while: a raised open mic is only noise, and a risk of feedback. A speaker's mic that hears
				   the room goes back at once; a silent one waits longer without a lead, since it can't be lifted again. */
				const double idleMax = s.faint ? (r.speech ? kIdleSpeechS : kIdleGiveBackS) : (leadKnown ? kIdleGiveBackS : kIdleNoLeadS);
				if (r.vocal && !holdRiding && s.idleS >= idleMax && (s.fading ? s.fadeP1 : s.gainDb) > 0.01) {
					aim(s, 0.0, 0.01, 0.0);
					advance(s, r, dt, engineer);
					continue;
				}
				if (!riding) {
					/* No lead to go by (not heard, or off, or not warm yet): every gain holds. */
					capHold();
					advance(s, r, dt, engineer);
					continue;
				}
				if (!s.playing || s.faint || fast < s.slowDb - 10.0) {
					/* Held, never pushed up (a track that has just gone quiet counts: it is not waited for
					   to fall under the playing threshold): a fade still rising is stopped short. */
					if (s.fading && s.fadeP1 > s.gainDb + 0.05)
						startFade(s, s.gainDb, 0.3, false);
					capHold();
					advance(s, r, dt, engineer);
					continue;
				}
				if (holdRiding) {
					if (s.baseValid)
						aim(s, s.surgeBase, startDb, 0.0);
					capHold();
					advance(s, r, dt, engineer);
					continue;
				}
				/* A lone voice that is not alone yet, or a track new to its average (under 1 s of playing), is
				   never ridden down. */
				if ((lonely || s.playedS < 1.0) && want < (s.fading ? s.fadeP1 : s.gainDb)) {
					capHold();
					advance(s, r, dt, engineer);
					continue;
				}
				s.normalDb = want;
				if (tl && tlTarget < want)
					aim(s, tlTarget, 0.01, ask);
				else
					aim(s, want, startDb, ask);
			} else {
				/* The assistant: only a voice alone is brought up; the set levels are held; everything else goes
				   back to the fader. */
				double aw = 0.0, thr = 0.01;
				if (s.faint) {
					/* Only the room in an open mic: back to the fader. */
				} else if (s.alone && s.playing) {
					aw = std::clamp(leadSlowDb - (s.slowDb + s.faderBase), 0.0, kMaxUpDb);
					thr = kStartSongDb;
					if (!(aw >= thr))
						aw = 0.0, thr = 0.01;
				} else if (s.warm) {
					/* The set-level hold (O11, D8). Its reference R is the slow level plus the fader (and the DCA
					   offset): it does NOT include the automatic gain, so a too-loud cut that is on when R is taken
					   never becomes the set level. R is taken once warm and again after the operator's hand, a
					   rebase and the start of a "between". The gain keeps the output inside +-kHoldBandDb of R.
					   While the too-loud rule holds the track down, the hold goes by the gain the normal rules
					   last aimed at (the cut is not its gain), so the release sees what the track would be. */
					const double gEnd = s.tooLoud ? s.normalDb : (s.fading ? s.fadeP1 : s.gainDb);
					const double u0 = s.slowDb + outOffDb; /* the level with the gain at 0 */
					const bool listening = s.playing && fast >= s.slowDb - 10.0;
					if (!s.holdRefSet && listening) {
						s.holdRef = u0;
						s.holdRefSet = true;
					}
					if (s.holdRefSet) {
						aw = gEnd; /* held: not playing, or inside the band */
						if (listening) {
							const double dEnd = u0 + gEnd - s.holdRef;
							const double e0 = u0 - s.holdRef;
							if (std::abs(dEnd) > kHoldBandDb) {
								const double back = s.holdRef + (dEnd > 0.0 ? kHoldBackDb : -kHoldBackDb) - u0;
								const double lo = std::min(std::max(s.rangeCenter - span, -kMaxDownDb), 0.0);
								const double hi = std::max(std::min(s.rangeCenter + span, kMaxUpDb), 0.0);
								aw = std::clamp(back, lo, hi);
								if (std::abs(aw - back) > 0.05)
									s.rangeHit = true;
							} else if (gEnd != 0.0 && std::abs(e0) <= kHoldBackDb) {
								aw = 0.0; /* the track is itself back near its level: the gain is given back */
							}
						}
					}
				}
				s.normalDb = aw;
				if (tl && tlTarget < aw) {
					aw = tlTarget;
					thr = 0.01;
				}
				aim(s, aw, thr, ask);
			}
			advance(s, r, dt, engineer);
		}
	}

	double blockSeconds() const { return blockS_; }

private:
	struct Bq {
		double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
	};

	/* The momentary level: the mean square of the last 400 ms of blocks (a ring, no allocation). */
	void updateMomentary(CopilotState &s) const
	{
		const int win = std::clamp(static_cast<int>(kMomS / blockS_ + 0.5), 1, CopilotState::kMomMax);
		const double v = std::isfinite(s.blockMs) ? s.blockMs : 0.0;
		s.momRing[s.momPos] = v;
		s.momPos = (s.momPos + 1) % win;
		s.momCount = std::min(s.momCount + 1, win);
		double sum = 0.0;
		for (int k = 0; k < s.momCount; ++k)
			sum += s.momRing[k];
		s.momMs = sum / static_cast<double>(std::max(1, s.momCount));
		s.momDb = toLufs(s.momMs);
	}

	/* The track's own loud level: one maximum per second of PLAYING, the last 60 of them (so it is held while
	   the track is silent), fed kRefDelayS late. Called only while the track plays. */
	void learnReference(CopilotState &s, double dt, bool judged) const
	{
		const int delay = std::clamp(static_cast<int>(kRefDelayS / blockS_ + 0.5), 1, CopilotState::kDelayMax - 1);
		s.delayDb[s.delayPos] = s.momDb;
		s.delayHeld[s.delayPos] = judged;
		s.delayPos = (s.delayPos + 1) % CopilotState::kDelayMax;
		if (s.delayCount < delay) {
			++s.delayCount;
			return;
		}
		const int old = ((s.delayPos - 1 - delay) % CopilotState::kDelayMax + CopilotState::kDelayMax) % CopilotState::kDelayMax;
		if (s.delayHeld[old])
			return; /* a surge being judged: its levels never become the normal */
		double &cur = s.refBucket[s.refIdx];
		cur = std::max(cur, s.delayDb[old]);
		s.refBucketS += dt;
		s.refPlayedS += dt;
		if (s.refBucketS >= 1.0) {
			s.refBucketS -= 1.0;
			s.refIdx = (s.refIdx + 1) % CopilotState::kRefBuckets;
			s.refBucket[s.refIdx] = -120.0;
		}
		double m = -120.0;
		for (double b : s.refBucket)
			m = std::max(m, b);
		s.refDb = m;
	}

	static double finiteDb(double v) { return std::isfinite(v) ? v : -120.0; }

	/* How many blocks the peak average covers (3 s of playing). */
	int peakWindow() const { return std::clamp(static_cast<int>(kPeakWindowS / blockS_ + 0.5), 1, CopilotState::kPeakMax); }

	/* One block's sample peak (linear, after the rack, before gain and fader) joins the ring, in dB. A running sum, no loop. */
	void pushPeak(CopilotState &s, double peak) const
	{
		const int win = peakWindow();
		const double db = peak > 1e-6 ? 20.0 * std::log10(peak) : -120.0;
		if (s.peakCount >= win) {
			/* Full: the oldest leaves. The ring is read in order from peakPos. */
			s.peakSum -= s.peakRing[s.peakPos];
		} else {
			++s.peakCount;
		}
		s.peakRing[s.peakPos] = db;
		s.peakSum += db;
		s.peakPos = (s.peakPos + 1) % win;
	}

	/* The Hermite path of a fade, sampled: how far past its target it goes, its top speed (dB/s) and its
	   sharpest acceleration (dB/s^2, linear in time, so at one of the two ends). p0 = 0, speed v0, target dP,
	   time T. */
	static void probeFade(double v0, double dP, double T, double &overshoot, double &peak, double &accel)
	{
		overshoot = 0.0;
		peak = 0.0;
		const double sg = dP >= 0.0 ? 1.0 : -1.0;
		const bool still = std::abs(dP) < 1e-9;
		for (int k = 1; k <= 32; ++k) {
			const double u = k / 32.0;
			const double x = v0 * T * (u * u * u - 2 * u * u + u) + dP * (-2 * u * u * u + 3 * u * u);
			const double v = (v0 * T * (3 * u * u - 4 * u + 1) + dP * (-6 * u * u + 6 * u)) / T;
			overshoot = std::max(overshoot, still ? std::abs(x) : (x - dP) * sg);
			peak = std::max(peak, std::abs(v));
		}
		peak = std::max(peak, std::abs(v0));
		accel = std::max(std::abs(-4.0 * v0 * T + 6.0 * dP), std::abs(2.0 * v0 * T - 6.0 * dP)) / (T * T);
	}

	/* A bend at speed overshoots its target when the time is long (the old speed carries it on). If it would
	   overshoot by more than 0.08 dB, take the shortest time that keeps the sharpest acceleration under
	   kBendAccelDbS2 (no corner) and the top speed near the faster of the clean fade's and the speed it
	   already had. A bend that is not carried past its target keeps its time; so does a fade from rest. */
	static double bendTime(double v0, double dP, double T)
	{
		if (!(std::abs(v0) > 0.05))
			return T;
		const double vcap = std::max(1.5 * std::abs(dP) / T, std::abs(v0)) * 1.1 + 0.02;
		double over, peak, accel;
		probeFade(v0, dP, T, over, peak, accel);
		if (over <= 0.08 && peak <= vcap)
			return T;
		for (double t = 0.12; t < T; t *= 1.1) {
			probeFade(v0, dP, t, over, peak, accel);
			if (accel <= kBendAccelDbS2 && peak <= vcap)
				return t;
		}
		return T;
	}

	/* A fade from now (the current value and speed) to target, no speed at the end. */
	static void startFade(CopilotState &s, double target, double seconds, bool catching)
	{
		s.fadeP0 = s.gainDb;
		s.fadeV0 = s.velDb;
		s.fadeP1 = target;
		double t = std::max(seconds, 0.05);
		if (!catching)
			t = std::max(bendTime(s.velDb, target - s.gainDb, t), 0.05);
		s.fadeT = t;
		s.fadeAt = 0.0;
		s.fading = true;
		s.catching = catching;
		s.moving = true;
	}

	/* Retarget toward `want` when it is more than `thr` from where the gain is going. A fade time asked for
	   (askedS, once) is taken inside 1 s .. the cap, and is carried out even inside the dead band. */
	static void aim(CopilotState &s, double want, double thr, double askedS)
	{
		if (!std::isfinite(want))
			return;
		const double ref = s.fading ? s.fadeP1 : s.gainDb;
		const bool asked = askedS > 0.0;
		if (std::abs(want - ref) <= (asked ? 0.01 : thr))
			return;
		const float d = static_cast<float>(want - s.gainDb);
		const double t = asked ? std::clamp(askedS, 1.0, static_cast<double>(fadeCapSeconds(d)))
				       : static_cast<double>(humanFadeSeconds(d));
		startFade(s, want, t, false);
	}

	/* Runs the fade one block on and publishes the figures the UI and tests read. */
	static void advance(CopilotState &s, const CopilotRule &r, double dt, bool engineer)
	{
		if (!std::isfinite(s.gainDb) || !std::isfinite(s.velDb) || (s.fading && !(std::isfinite(s.fadeP1) && std::isfinite(s.fadeP0)))) {
			s.gainDb = 0.0;
			s.velDb = 0.0;
			s.fading = s.catching = s.moving = false;
		}
		if (s.fading) {
			s.fadeAt += dt;
			if (s.fadeAt >= s.fadeT) {
				s.gainDb = s.fadeP1;
				s.velDb = 0.0;
				s.fading = false;
				s.catching = false;
				s.moving = false;
			} else {
				const double u = s.fadeAt / s.fadeT, T = s.fadeT;
				const double h00 = 2 * u * u * u - 3 * u * u + 1, h10 = u * u * u - 2 * u * u + u;
				const double h01 = -2 * u * u * u + 3 * u * u;
				double x = h00 * s.fadeP0 + h10 * T * s.fadeV0 + h01 * s.fadeP1;
				/* No overshoot past the range, unless an end of the fade is out there already. */
				if (engineer && !s.catching) {
					const double span = r.vocal ? kRangeVocalDb : kRangeOtherDb;
					const double lo = std::min({s.rangeCenter - span, s.fadeP0, s.fadeP1});
					const double hi = std::max({s.rangeCenter + span, s.fadeP0, s.fadeP1});
					x = std::clamp(x, lo, hi);
				}
				x = std::clamp(x, -kMaxDownDb, kMaxUpDb);
				const double d00 = 6 * u * u - 6 * u, d10 = 3 * u * u - 4 * u + 1, d01 = -6 * u * u + 6 * u;
				s.velDb = (d00 * s.fadeP0 + d10 * T * s.fadeV0 + d01 * s.fadeP1) / T;
				s.gainDb = x;
			}
		}
		s.targetDb = s.fading ? s.fadeP1 : s.gainDb;
		s.fadeLeftS = s.fading ? std::max(0.0, s.fadeT - s.fadeAt) : 0.0;
	}

	static double toLufs(double ms) { return ms > 1e-12 ? -0.691 + 10.0 * std::log10(ms) : -120.0; }

	/* The BS.1770 pre-filter (shelf) and RLB high-pass, re-derived for any rate. */
	static Bq design(double rate, bool shelf)
	{
		constexpr double pi = 3.14159265358979323846;
		Bq q;
		if (shelf) {
			const double f0 = 1681.974450955533, g = 3.999843853973347, Q = 0.7071752369554196;
			const double K = std::tan(pi * f0 / rate), Vh = std::pow(10.0, g / 20.0), Vb = std::pow(Vh, 0.4996667741545416);
			const double a0 = 1.0 + K / Q + K * K;
			q.b0 = (Vh + Vb * K / Q + K * K) / a0;
			q.b1 = 2.0 * (K * K - Vh) / a0;
			q.b2 = (Vh - Vb * K / Q + K * K) / a0;
			q.a1 = 2.0 * (K * K - 1.0) / a0;
			q.a2 = (1.0 - K / Q + K * K) / a0;
		} else {
			const double f0 = 38.13547087602444, Q = 0.5003270373238773;
			const double K = std::tan(pi * f0 / rate);
			const double a0 = 1.0 + K / Q + K * K;
			q.b0 = 1.0 / a0 * 1.0;
			q.b1 = -2.0 / a0;
			q.b2 = 1.0 / a0;
			q.a1 = 2.0 * (K * K - 1.0) / a0;
			q.a2 = (1.0 - K / Q + K * K) / a0;
		}
		return q;
	}

	double rate_ = 48000.0, blockS_ = 1024.0 / 48000.0;
	Bq shelf_, hp_;
	double leadHoldMs_ = 0.0;
	bool leadSings_ = false;    /* a lead has played in the last kAloneHangS */
	double bandTopDb_ = -120.0; /* the loudest playing instrument at its base fader */
	double leadPreDb_ = -120.0; /* the lead's slow level at its base fader */
	CopilotProfile profileSeen_ = CopilotProfile::Engineer;
	CopilotPhase phaseSeen_ = CopilotPhase::Song;
	unsigned entryGen_ = 1;
};

} // namespace studiomixer::console
