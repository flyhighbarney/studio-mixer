/*
Studio Mixer: the mixer's audio interface, the way a DAW has one (Ableton's
Audio preferences). Pick a driver type and a device once; every track then
takes its input as Ext. In 1, 2, 1/2… of that device, and follows it when
the device or driver changes.

Driver types:
- Shared: a Windows recording device in shared mode (WASAPI, raw stream),
  so the DAW can use the interface at the same time.
- ASIO: the interface's ASIO driver (most allow one program at a time).

Input config, as in Ableton: each pair of inputs is one stereo input or two
mono ones. "Make a track for each input" (automatic when a device is picked)
gives each a track.

Ext. In tracks use one OBS source type, studio_interface_input (settings
first, count), which the interface routes to whichever backend is open.
State in OBS's user config, section StudioMixer: Driver, Device, Stereo,
AutoTracks.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <obs.h>

#include <mutex>
#include <vector>

namespace studiomixer::audio {

enum class Driver { None, Shared, Asio };

/* A device the Audio settings list for a driver type. */
struct DeviceChoice {
	QString id;   /* the endpoint id (Shared) or the driver name (ASIO) */
	QString name; /* shown */
	int inputs = 0; /* -1: only known once opened (ASIO) */
};

/* One input of the input config: a single input or a stereo pair. */
struct Group {
	int first = 0;
	int count = 1;
};

class Interface : public QObject {
	Q_OBJECT

public:
	static Interface *instance();

	static std::vector<DeviceChoice> choices(Driver driver);

	/* UI thread. Opens `device` with `driver` (closing what was open). The
	   tracks follow; with AutoTracks on, each input gets a track. */
	bool select(Driver driver, const QString &device, QString *error = nullptr);
	void close();
	/* The saved choice at start; with none saved, the first interface found
	   with more than two inputs, shared. */
	void openSaved();

	Driver driver() const { return driver_; }
	QString device() const { return device_; }
	QString deviceName() const { return name_; }
	bool isOpen() const;
	int inputCount() const;
	QString inputName(int channel) const;
	QString lastError() const { return error_; }
	/* The shared device was picked but isn't connected (yet): its tracks
	   start as soon as it is plugged in. */
	bool waiting() const { return waiting_; }
	/* OBS's own Mic/Aux-type sources recording this interface too: its
	   sound would go out twice. */
	QStringList alsoInObs() const;
	/* Mutes them (they stay in OBS, unmuted again in the Audio Mixer). */
	void muteAlsoInObs();

	/* Input config: pair p (inputs 2p+1 and 2p+2) as stereo or two monos. */
	bool pairStereo(int pair) const;
	void setPairStereo(int pair, bool stereo);
	std::vector<Group> groups() const;
	static QString groupText(const Group &g); /* "1", "1/2" */

	bool autoTracks() const;
	void setAutoTracks(bool on);
	/* A track for each input group that has none; tracks with no input yet
	   are used first. Never removes or moves a track. */
	void makeTracks();

	/* The Ext. In sources (any thread but the backends'). */
	void attach(obs_source_t *source, int first, int count);
	void detach(obs_source_t *source);

signals:
	/* Opened, closed, failed, or the input config changed. */
	void changed();

private:
	Interface();
	void route(); /* every attached source onto the open backend */
	void save();

	Driver driver_ = Driver::None;
	QString device_, name_, error_;
	bool restoring_ = false; /* openSaved is opening the saved choice */
	int sharedInputs_ = 0;
	bool waiting_ = false;
	QTimer *waitTimer_ = nullptr; /* looks for the device while waiting */
	std::vector<bool> stereo_;

	struct Attached {
		obs_source_t *source;
		int first;
		int count;
	};
	mutable std::mutex attachedMutex_;
	std::vector<Attached> attached_;
};

constexpr const char *kInputId = "studio_interface_input";
void registerInputSource();

} // namespace studiomixer::audio
