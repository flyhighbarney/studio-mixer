/*
Studio Mixer: the mixer's audio interface.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#include "audio-interface.hpp"

#include "../asio/asio-host.hpp"
#include "../mixer-style.hpp"
#include "../console/console.hpp"
#include "../wasapi/channel-capture.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>
#include <util/config-file.h>

#include <algorithm>

namespace studiomixer::audio {
namespace {

constexpr const char *kSection = "StudioMixer";

config_t *config()
{
	return obs_frontend_get_user_config();
}

const char *driverKey(Driver d)
{
	return d == Driver::Shared ? "shared" : d == Driver::Asio ? "asio" : "none";
}

Driver driverFrom(const char *s)
{
	if (s && strcmp(s, "shared") == 0)
		return Driver::Shared;
	if (s && strcmp(s, "asio") == 0)
		return Driver::Asio;
	return Driver::None;
}

} // namespace

Interface *Interface::instance()
{
	static auto *iface = new Interface();
	return iface;
}

Interface::Interface()
{
	connect(asio::Host::instance(), &asio::Host::stateChanged, this, [this]() {
		if (driver_ != Driver::Asio)
			return;
		asio::Host *host = asio::Host::instance();
		if (host->isOpen()) {
			error_.clear();
			if (waiting_) {
				waiting_ = false;
				const size_t pairs = static_cast<size_t>((inputCount() + 1) / 2);
				if (stereo_.size() < pairs)
					stereo_.resize(pairs, false);
				save();
				obs_log(LOG_INFO, "audio interface: %s connected (%d inputs)", name_.toUtf8().constData(), inputCount());
			}
		} else if (host->retrying()) {
			waiting_ = true;
			error_ = text("Asio.Waiting").arg(name_, host->lastError());
		}
		emit changed();
	});
	/* While the picked device isn't connected: look again every 2 s (the
	   device list is cached and only read again after Windows says a device
	   came or went, so this is cheap). The tracks are already routed and the
	   capture opens by itself once the device is there. */
	waitTimer_ = new QTimer(this);
	waitTimer_->setInterval(2000);
	connect(waitTimer_, &QTimer::timeout, this, [this]() {
		if (!waiting_ || driver_ != Driver::Shared) {
			waitTimer_->stop();
			return;
		}
		for (const channels::DeviceInfo &d : channels::devices())
			if (d.id == device_) {
				obs_log(LOG_INFO, "audio interface: %s connected", d.name.toUtf8().constData());
				select(Driver::Shared, device_);
				return;
			}
	});
}

QStringList Interface::alsoInObs() const
{
	return driver_ == Driver::Shared ? console::Console::obsCapturesOf(device_) : QStringList();
}

void Interface::muteAlsoInObs()
{
	for (const QString &name : alsoInObs())
		if (obs_source_t *s = obs_get_source_by_name(name.toUtf8().constData())) {
			obs_source_set_muted(s, true);
			obs_source_release(s);
		}
	emit changed();
}

std::vector<DeviceChoice> Interface::choices(Driver driver)
{
	std::vector<DeviceChoice> list;
	if (driver == Driver::Shared) {
		for (const channels::DeviceInfo &d : channels::devices())
			list.push_back({d.id, d.name, d.channels});
	} else if (driver == Driver::Asio) {
		for (const QString &name : asio::Host::drivers())
			list.push_back({name, name, -1});
	}
	return list;
}

bool Interface::isOpen() const
{
	if (driver_ == Driver::Asio)
		return asio::Host::instance()->isOpen();
	return driver_ == Driver::Shared;
}

int Interface::inputCount() const
{
	if (driver_ == Driver::Asio)
		return asio::Host::instance()->inputCount();
	return driver_ == Driver::Shared ? sharedInputs_ : 0;
}

QString Interface::inputName(int channel) const
{
	if (driver_ == Driver::Asio)
		return asio::Host::instance()->inputName(channel);
	return QString();
}

bool Interface::select(Driver driver, const QString &device, QString *error)
{
	asio::Host *host = asio::Host::instance();
	/* The one it is already set to, or the saved one at start: kept while it's away. */
	const bool keep = restoring_ || (driver_ == Driver::Asio && device == device_);
	error_.clear();
	waiting_ = false;
	if (driver == Driver::Shared) {
		host->close();
		bool found = false;
		for (const channels::DeviceInfo &d : channels::devices())
			if (d.id == device) {
				name_ = d.name;
				sharedInputs_ = d.channels;
				found = true;
			}
		driver_ = Driver::Shared;
		if (!found && device != device_) {
			/* Never seen in this session: the name and inputs saved with it. */
			const char *savedId = config_get_string(config(), kSection, "Device");
			const char *savedName = config_get_string(config(), kSection, "DeviceName");
			const bool saved = savedId && device == QString::fromUtf8(savedId);
			name_ = saved && savedName && *savedName ? QString::fromUtf8(savedName) : device;
			sharedInputs_ = saved ? static_cast<int>(config_get_int(config(), kSection, "Inputs")) : 0;
		}
		device_ = device;
		/* Not plugged in (yet): kept, and its tracks start once it is. */
		waiting_ = !found;
		if (waiting_)
			waitTimer_->start();
	} else if (driver == Driver::Asio) {
		QString why;
		driver_ = Driver::Asio;
		device_ = device;
		name_ = device;
		if (!host->open(device, &why)) {
			error_ = why;
			if (keep) {
				/* The console is off (or a DAW has it): the choice and the tracks' inputs stay, and
				   the sound starts by itself once the driver opens. */
				host->keepTrying(device);
				waiting_ = true;
				error_ = text("Asio.Waiting").arg(name_, why);
			} else {
				host->close();
				driver_ = Driver::None;
			}
		}
	} else {
		host->close();
		driver_ = Driver::None;
		device_.clear();
		name_.clear();
	}
	if (error)
		*error = error_;
	const size_t pairs = static_cast<size_t>((inputCount() + 1) / 2);
	if (stereo_.size() < pairs)
		stereo_.resize(pairs, false);
	if (error_.isEmpty())
		save();
	route();
	obs_log(LOG_INFO, "audio interface: %s %s (%d inputs)%s%s%s", driverKey(driver_), name_.toUtf8().constData(),
		inputCount(), waiting_ ? ", waiting for it to be connected" : "", error_.isEmpty() ? "" : ": ",
		error_.toUtf8().constData());
	const QStringList twice = alsoInObs();
	if (!twice.isEmpty())
		obs_log(LOG_WARNING, "audio interface: also recorded in OBS by %s (would go out twice)",
			twice.join(QStringLiteral(", ")).toUtf8().constData());
	emit changed();
	return error_.isEmpty();
}

void Interface::close()
{
	select(Driver::None, QString());
}

void Interface::openSaved()
{
	const char *stereo = config_get_string(config(), kSection, "Stereo");
	stereo_.clear();
	for (const QString &p : QString::fromUtf8(stereo ? stereo : "").split(QLatin1Char(','), Qt::SkipEmptyParts)) {
		const int i = p.toInt();
		if (i >= 0 && i < 64) {
			if (stereo_.size() <= static_cast<size_t>(i))
				stereo_.resize(static_cast<size_t>(i) + 1, false);
			stereo_[static_cast<size_t>(i)] = true;
		}
	}
	const char *driver = config_get_string(config(), kSection, "Driver");
	const char *device = config_get_string(config(), kSection, "Device");
	if (driver) {
		const Driver d = driverFrom(driver);
		if (d != Driver::None && device && *device) {
			restoring_ = true;
			select(d, QString::fromUtf8(device));
			restoring_ = false;
		}
		return;
	}
	/* First start: the interface plugged in, shared, a track for each input.
	   (An ASIO driver picked by the earlier toolbar menu isn't carried over:
	   ASIO4ALL there was often the laptop's own mic.) When OBS already
	   records that interface (Mic/Aux on a new PC often is it), no tracks:
	   they would put it into the stream twice. The Sound Desk's status line
	   says so, and Audio settings → Make tracks now does it after. */
	for (const channels::DeviceInfo &d : channels::devices())
		if (d.isInterface) {
			if (select(Driver::Shared, d.id) && autoTracks()) {
				if (alsoInObs().isEmpty())
					makeTracks();
				else
					obs_log(LOG_INFO, "audio interface: no tracks made on first start (OBS records it already)");
			}
			return;
		}
}

void Interface::save()
{
	config_set_string(config(), kSection, "Driver", driverKey(driver_));
	config_set_string(config(), kSection, "Device", device_.toUtf8().constData());
	/* So a device that isn't plugged in at the next start still shows its name. */
	if (!waiting_) {
		config_set_string(config(), kSection, "DeviceName", name_.toUtf8().constData());
		config_set_int(config(), kSection, "Inputs", inputCount());
	}
	QStringList on;
	for (size_t i = 0; i < stereo_.size(); ++i)
		if (stereo_[i])
			on << QString::number(i);
	config_set_string(config(), kSection, "Stereo", on.join(QLatin1Char(',')).toUtf8().constData());
	config_save_safe(config(), "tmp", nullptr);
}

bool Interface::pairStereo(int pair) const
{
	return pair >= 0 && static_cast<size_t>(pair) < stereo_.size() && stereo_[static_cast<size_t>(pair)];
}

void Interface::setPairStereo(int pair, bool stereo)
{
	if (pair < 0 || pair >= 64)
		return;
	if (stereo_.size() <= static_cast<size_t>(pair))
		stereo_.resize(static_cast<size_t>(pair) + 1, false);
	stereo_[static_cast<size_t>(pair)] = stereo;
	save();
	emit changed();
}

std::vector<Group> Interface::groups() const
{
	std::vector<Group> list;
	const int n = inputCount();
	for (int c = 0; c < n; c += 2) {
		if (c + 1 < n && pairStereo(c / 2)) {
			list.push_back({c, 2});
		} else {
			list.push_back({c, 1});
			if (c + 1 < n)
				list.push_back({c + 1, 1});
		}
	}
	return list;
}

QString Interface::groupText(const Group &g)
{
	return g.count == 2 ? QStringLiteral("%1/%2").arg(g.first + 1).arg(g.first + 2) : QString::number(g.first + 1);
}

bool Interface::autoTracks() const
{
	config_set_default_bool(config(), kSection, "AutoTracks", true);
	return config_get_bool(config(), kSection, "AutoTracks");
}

void Interface::setAutoTracks(bool on)
{
	config_set_bool(config(), kSection, "AutoTracks", on);
	config_save_safe(config(), "tmp", nullptr);
}

void Interface::makeTracks()
{
	using namespace console;
	Console *c = Console::instance();
	c->ensureRunning();
	if (!c->running() || !isOpen())
		return;
	/* Tracks already on this device through the older per-device inputs
	   become its Ext. In, so nothing is doubled. */
	for (auto &t : c->tracks()) {
		const Input &old = t->input;
		QString device;
		if (old.type == Input::Channels && driver_ == Driver::Shared &&
		    old.device.mid(old.device.indexOf(QLatin1Char('|')) + 1) == device_)
			device = old.device.left(old.device.indexOf(QLatin1Char('|')));
		else if (old.type == Input::Asio && driver_ == Driver::Asio)
			device = old.device;
		if (device.isEmpty())
			continue;
		Input in;
		in.type = Input::Ext;
		in.device = device;
		const QStringList fc = device.split(QLatin1Char(':'));
		in.label = text("Audio.ExtIn").arg(groupText({fc.value(0).toInt(), fc.value(1).toInt() == 2 ? 2 : 1}));
		c->setInput(t.get(), in);
	}
	std::vector<Strip *> free;
	for (auto &t : c->tracks())
		if (t->input.type == Input::None)
			free.push_back(t.get());
	/* Channels already on a track (In 1 and In 2, or the pair In 1/2): a
	   group touching any of them would play those inputs twice. */
	std::vector<bool> taken(static_cast<size_t>(std::max(0, inputCount())), false);
	for (auto &t : c->tracks()) {
		if (t->input.type != Input::Ext)
			continue;
		const QStringList fc = t->input.device.split(QLatin1Char(':'));
		const int first = fc.value(0).toInt(), count = fc.value(1).toInt() == 2 ? 2 : 1;
		for (int ch = first; ch < first + count; ++ch)
			if (ch >= 0 && static_cast<size_t>(ch) < taken.size())
				taken[static_cast<size_t>(ch)] = true;
	}
	for (const Group &g : groups()) {
		const QString device = QStringLiteral("%1:%2").arg(g.first).arg(g.count);
		bool have = false;
		for (int ch = g.first; ch < g.first + g.count; ++ch)
			have = have || (static_cast<size_t>(ch) < taken.size() && taken[static_cast<size_t>(ch)]);
		if (have)
			continue;
		Strip *s = nullptr;
		if (!free.empty()) {
			s = free.front();
			free.erase(free.begin());
		} else {
			s = c->addTrack();
		}
		if (!s)
			break;
		Input in;
		in.type = Input::Ext;
		in.device = device;
		in.label = text("Audio.ExtIn").arg(groupText(g));
		c->setInput(s, in);
		c->rename(s, in.label);
	}
	c->touched(true);
}

/* ---------------------------------------------------------------- routing */

void Interface::attach(obs_source_t *source, int first, int count)
{
	std::lock_guard<std::mutex> lock(attachedMutex_);
	bool found = false;
	for (auto &a : attached_)
		if (a.source == source) {
			a.first = first;
			a.count = count;
			found = true;
		}
	if (!found)
		attached_.push_back({source, first, count});
	/* Onto whichever backend is open now. */
	if (driver_ == Driver::Shared) {
		asio::Host::instance()->unsubscribe(source);
		channels::subscribe(device_, source, first, count);
	} else if (driver_ == Driver::Asio) {
		channels::unsubscribe(source);
		asio::Host::instance()->subscribe({source, first, count});
	}
}

void Interface::detach(obs_source_t *source)
{
	{
		std::lock_guard<std::mutex> lock(attachedMutex_);
		attached_.erase(std::remove_if(attached_.begin(), attached_.end(),
					       [source](const Attached &a) { return a.source == source; }),
				attached_.end());
	}
	asio::Host::instance()->unsubscribe(source);
	channels::unsubscribe(source);
}

void Interface::route()
{
	std::lock_guard<std::mutex> lock(attachedMutex_);
	for (const Attached &a : attached_) {
		asio::Host::instance()->unsubscribe(a.source);
		channels::unsubscribe(a.source);
		if (driver_ == Driver::Shared)
			channels::subscribe(device_, a.source, a.first, a.count);
		else if (driver_ == Driver::Asio)
			asio::Host::instance()->subscribe({a.source, a.first, a.count});
	}
}

/* ---------------------------------------------------------------- the source */

namespace {

struct InputData {
	obs_source_t *source;
};

const char *inputName(void *)
{
	return obs_module_text("Audio.InputType");
}

void inputUpdate(void *data, obs_data_t *settings)
{
	auto *d = static_cast<InputData *>(data);
	Interface::instance()->attach(d->source, static_cast<int>(obs_data_get_int(settings, "first")),
				      obs_data_get_int(settings, "count") == 2 ? 2 : 1);
}

void *inputCreate(obs_data_t *settings, obs_source_t *source)
{
	auto *d = new InputData{source};
	inputUpdate(d, settings);
	return d;
}

void inputDestroy(void *data)
{
	auto *d = static_cast<InputData *>(data);
	Interface::instance()->detach(d->source);
	delete d;
}

} // namespace

void registerInputSource()
{
	static obs_source_info info = {};
	info.id = kInputId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	/* Only the console makes these (private), so it isn't in OBS's Add menu. */
	info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_CAP_DISABLED;
	info.get_name = inputName;
	info.create = inputCreate;
	info.destroy = inputDestroy;
	info.update = inputUpdate;
	info.icon_type = OBS_ICON_TYPE_AUDIO_INPUT;
	obs_register_source(&info);
}

} // namespace studiomixer::audio
