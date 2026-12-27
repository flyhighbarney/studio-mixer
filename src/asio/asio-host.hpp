/*
Studio Mixer: an ASIO audio interface for the mixing console. Every input
channel of the interface can be a track of its own (In 3, In 4, or the pair
3/4), the way a DAW sees it, instead of OBS's first two channels of a
Windows device. Listen can also play straight out of the interface's
outputs, so monitoring doesn't depend on OBS's monitoring device.

One driver at a time (ASIO allows one per program). Most ASIO drivers also
allow only one program at a time: while FL Studio (or another DAW) holds
the interface, OBS can't open it, and the other way round.

Threads: open/close and the lists run on the UI thread; the driver calls
bufferSwitch on its own thread, which converts the inputs to float, hands
each subscribed input its channels (obs_source_output_audio) and fills the
outputs from the Listen ring. It never waits on the UI: subscribers are
taken with try_lock, and the ring is single-writer single-reader.
Uses Steinberg's ASIO SDK (GPLv3), fetched at build time.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <obs.h>

#include <atomic>
#include <mutex>
#include <vector>

namespace studiomixer::asio {

/* An input that takes one channel (mono, heard on both sides) or two
   neighbouring channels (a stereo pair) from the interface. */
struct Subscriber {
	obs_source_t *source = nullptr; /* not owned */
	int first = 0;                  /* 0-based input channel */
	int count = 1;                  /* 1 or 2 */
};

class Host : public QObject {
	Q_OBJECT

public:
	static Host *instance();

	/* Installed ASIO drivers, by name. */
	static QStringList drivers();

	/* UI thread. Opens `driver` (closing any other), at OBS's sample rate
	   when the driver can run at it. False with a reason when it can't. */
	bool open(const QString &driver, QString *error = nullptr);
	void close();
	/* `driver` couldn't be opened (the console is off, or another program has
	   it): try again every few seconds until it opens, another is picked or
	   the interface is closed. */
	void keepTrying(const QString &driver);
	bool retrying() const { return !retryDriver_.isEmpty(); }
	bool isOpen() const { return running_.load(); }
	QString driver() const { return driver_; }
	QString lastError() const { return error_; }
	/* The driver's own settings window (buffer size, routing). */
	void showControlPanel();

	int inputCount() const { return static_cast<int>(inNames_.size()); }
	int outputCount() const { return static_cast<int>(outNames_.size()); }
	QString inputName(int channel) const;
	QString outputName(int channel) const;
	double sampleRate() const { return rate_.load(); }
	int bufferFrames() const { return frames_.load(); }

	/* Inputs (any thread but the driver's). */
	void subscribe(const Subscriber &sub);
	void unsubscribe(obs_source_t *source);

	/* Listen out of the interface: the first of two output channels, or -1
	   for OBS's monitoring device. Only at OBS's sample rate. */
	void setListenOutput(int first);
	int listenOutput() const { return listen_.load(); }
	bool listenReady() const
	{
		/* A pair saved for another interface may not exist on this one. */
		const int first = listen_.load();
		return running_.load() && first >= 0 && first + 1 < outCount_.load() && rateMatches_.load();
	}
	/* OBS's audio thread: one block of the Listen mix. */
	void pushListen(const float *left, const float *right, size_t frames);

	/* Driver thread. */
	void onBufferSwitch(long index);
	void onReset();

signals:
	/* Opened, closed, reset by the driver, or failed. */
	void stateChanged();

private:
	Host();
	/* Stops the driver and waits for a buffer it may still be filling. */
	void stop();
	void clearState();
	/* `notify`: emit stateChanged (not while reopening, so Listen doesn't
	   flip to OBS's monitoring and back for every driver reset). */
	void closeQuietly(bool notify);

	QString driver_;
	QString error_;
	std::atomic<bool> running_{false};
	/* Driver callbacks in progress; stop() waits for none. */
	std::atomic<int> inCallback_{0};
	std::atomic<double> rate_{0};
	std::atomic<bool> rateMatches_{false};
	std::atomic<int> frames_{0};
	std::atomic<int> outCount_{0};
	std::vector<QString> inNames_, outNames_;
	std::vector<int> inTypes_, outTypes_;
	/* ASIOBufferInfo for every input, then every output. */
	std::vector<unsigned char> buffers_;
	bool postOutput_ = false;
	/* A driver asked for a reset while its settings window was open: the
	   reset waits until that window's call has returned. */
	bool inControlPanel_ = false;
	bool resetPending_ = false;
	/* A driver still in its callback a second after it was stopped: its
	   buffers stay as they are (never freed under it) and no driver opens
	   again until OBS restarts. */
	bool abandoned_ = false;
	/* The driver a reset couldn't reopen (the interface unplugged): tried
	   again every few seconds until it opens, or another is picked or the
	   interface closed. */
	QString retryDriver_;
	QTimer *retry_ = nullptr;
	/* A driver that stops calling back without asking for a reset (a console
	   unplugged or switched off with some drivers): opened again. */
	void checkStalled();
	QTimer *watch_ = nullptr;
	uint64_t watchSeen_ = 0;
	int watchStill_ = 0; /* seconds with no buffer */
	int watchLimit_ = 3; /* longer after each try that brought no sound */
	/* The driver the last failure was logged for (a retry logs a new reason only). */
	QString driverTried_;

	/* Driver thread scratch, made in open(). */
	std::vector<std::vector<float>> in_;
	/* For the log when the interface closes: buffers run and each input's
	   loudest sample (driver thread; read after stop()). */
	std::atomic<uint64_t> buffersRun_{0};
	std::vector<float> inPeak_;
	std::vector<float> listenScratch_[2];

	std::mutex subMutex_;
	std::vector<Subscriber> subs_;

	/* Listen ring: OBS's audio thread writes, the driver thread reads. It
	   keeps about `listenTarget_` frames queued: enough for OBS's bursts of
	   1024 and two interface buffers. */
	std::atomic<int> listen_{-1};
	static constexpr size_t kRing = 65536;
	size_t listenTarget_ = 2048;
	std::vector<float> ring_[2];
	std::atomic<size_t> writePos_{0}, readPos_{0};
	std::atomic<bool> primed_{false};
};

/* The OBS source type that a console track uses for interface channels. */
constexpr const char *kInputId = "studio_asio_input";
void registerInputSource();

} // namespace studiomixer::asio
