/*
Studio Mixer: stems as tracks. A WAV file plays on a track like an input,
every stem from one shared playhead (the transport), so a multitrack
recording plays back sample-locked and can be mixed on the desk the way a
DAW mixes it: Play, Stop, back to the start, loop.

The files are read whole into memory on the UI thread (resampled to OBS's
rate when theirs differs); the audio thread only reads them. A file used by
several tracks is read once.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QString>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace studiomixer::stems {

/* One stem, ready to play: immutable once loaded. */
struct Clip {
	QString path;
	std::vector<float> left;
	std::vector<float> right; /* empty: mono (both sides the same) */
	uint64_t frames = 0;
	uint32_t rate = 0;     /* OBS's rate, which the samples are at */
	uint32_t fileRate = 0; /* the file's own */
	int fileChannels = 0;
};

/* Reads a WAV (PCM 16/24/32-bit, float 32/64-bit, extensible; the first two
   channels) at OBS's rate. UI thread. Returns null and says why on failure. */
std::shared_ptr<const Clip> load(const QString &path, QString *why = nullptr);

/* A file's short name for a track: what follows a recorder's "hh-mm-ss_"
   time stamp, else the file name, without ".wav". */
QString trackName(const QString &path);

/* The playhead every stem plays from. Written by the UI (and remote
   requests), read and advanced by the audio thread once per block. */
class Transport {
public:
	static Transport &instance();

	void play() { playing_.store(true); }
	void stop() { playing_.store(false); }
	void toStart() { position_.store(0); }
	void seekSeconds(double s);
	void setLoop(bool on) { loop_.store(on); }

	bool playing() const { return playing_.load(); }
	bool loop() const { return loop_.load(); }
	uint64_t position() const { return position_.load(); }
	uint64_t length() const { return length_.load(); }
	uint32_t rate() const { return rate_.load(); }
	double positionSeconds() const;
	double lengthSeconds() const;

	/* UI thread, when the desk changes: the longest stem sets the length. */
	void setLength(uint64_t frames, uint32_t rate);

	/* Audio thread, at the start of a block: where the block starts. */
	uint64_t blockStart() const { return position_.load(std::memory_order_acquire); }
	/* Audio thread, at the end of a block that started at `from`: moves the
	   playhead on (wrapping when looping, stopping at the end otherwise),
	   unless the UI moved it meanwhile. */
	void advance(uint64_t from, uint64_t frames);

private:
	std::atomic<bool> playing_{false};
	std::atomic<bool> loop_{true};
	std::atomic<uint64_t> position_{0};
	std::atomic<uint64_t> length_{0};
	std::atomic<uint32_t> rate_{48000};
};

/* Audio thread: fills l/r with the clip from frame `from` (n frames), looping
   at `length` when loop is on, silence past the clip's end. */
void readClip(const Clip &clip, uint64_t from, size_t n, uint64_t length, bool loop, float *l, float *r);

} // namespace studiomixer::stems
