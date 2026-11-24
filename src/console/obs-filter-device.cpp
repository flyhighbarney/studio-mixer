/*
Studio Mixer: an OBS audio filter (VST 2 and others) as a console device.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "obs-filter-device.hpp"

#include "console.hpp"
#include "../mixer-style.hpp"

#include <obs-frontend-api.h>

#include <QFileInfo>

#include <algorithm>
#include <cstring>

namespace studiomixer::console {

namespace {

constexpr const char *kCarrierId = "studio_mixer_carrier";
/* The dry signal's delay line: room for a filter's latency up to ~170 ms. */
constexpr size_t kDryRing = 8192;

const char *carrierName(void *)
{
	return "Mixing Console plug-in carrier";
}

void *carrierCreate(obs_data_t *, obs_source_t *source)
{
	return source;
}

void carrierDestroy(void *) {}

} // namespace

void registerFilterCarrier()
{
	static obs_source_info info = {};
	info.id = kCarrierId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = carrierName;
	info.create = carrierCreate;
	info.destroy = carrierDestroy;
	obs_register_source(&info);
}

ObsFilterDevice::ObsFilterDevice(const std::string &filterId, const QString &name)
	: id_(filterId),
	  type_(std::string(kObsDevicePrefix) + filterId)
{
	const QByteArray label = name.toUtf8();
	carrier_ = obs_source_create_private(kCarrierId, label.constData(), nullptr);
	/* An unknown type (its plugin uninstalled) still gets a placeholder that
	   keeps its settings, and passes audio through. */
	filter_ = obs_source_create_private(filterId.c_str(), obs_source_get_display_name(filterId.c_str())
								       ? obs_source_get_display_name(filterId.c_str())
								       : filterId.c_str(),
					    nullptr);
	if (carrier_) {
		/* Never part of any OBS mix: only the console reads it. */
		obs_source_set_audio_mixers(carrier_, 0);
		obs_source_set_monitoring_type(carrier_, OBS_MONITORING_TYPE_NONE);
		if (filter_)
			obs_source_filter_add(carrier_, filter_);
		obs_source_add_audio_capture_callback(carrier_, captured, this);
	}
}

ObsFilterDevice::~ObsFilterDevice()
{
	if (carrier_) {
		obs_source_remove_audio_capture_callback(carrier_, captured, this);
		if (filter_)
			obs_source_filter_remove(carrier_, filter_);
	}
	obs_source_release(filter_);
	obs_source_release(carrier_);
}

const std::vector<dsp::ParamInfo> &ObsFilterDevice::params() const
{
	static const std::vector<dsp::ParamInfo> list = {
		{"dry_wet", "Dry/Wet", 0, 100, 100, "%", dsp::Scale::Linear, {}, true},
	};
	return list;
}

void ObsFilterDevice::onPrepare()
{
	for (int ch = 0; ch < 2; ++ch) {
		dry_[ch].assign(AUDIO_OUTPUT_FRAMES, 0.0f);
		wet_[ch].assign(AUDIO_OUTPUT_FRAMES, 0.0f);
		dryRing_[ch].assign(kDryRing, 0.0f);
	}
}

void ObsFilterDevice::update(const std::vector<double> &v)
{
	mixTarget_ = v[0] / 100.0;
}

void ObsFilterDevice::captured(void *param, obs_source_t *, const struct audio_data *data, bool)
{
	/* Inside obs_source_output_audio, on the audio thread: the filtered block. */
	auto *self = static_cast<ObsFilterDevice *>(param);
	if (!data || !data->data[0] || static_cast<int>(data->frames) < self->expect_)
		return;
	const size_t n = static_cast<size_t>(self->expect_);
	const auto *l = reinterpret_cast<const float *>(data->data[0]);
	const auto *r = data->data[1] ? reinterpret_cast<const float *>(data->data[1]) : l;
	std::memcpy(self->wet_[0].data(), l, n * sizeof(float));
	std::memcpy(self->wet_[1].data(), r, n * sizeof(float));
	self->got_ = true;
	/* How far behind the block it was given this one is: the filter's
	   latency, which the console lines the other tracks up with. */
	int latency = 0;
	if (data->timestamp && self->sentTs_ > data->timestamp)
		latency = static_cast<int>(static_cast<double>(self->sentTs_ - data->timestamp) * self->sampleRate_ / 1e9 + 0.5);
	latency = std::clamp(latency, 0, static_cast<int>(kDryRing - AUDIO_OUTPUT_FRAMES));
	if (latency != self->measured_) {
		self->measured_ = latency;
		self->setLatency(latency);
	}
}

void ObsFilterDevice::render(float *left, float *right, int frames)
{
	if (!carrier_ || frames <= 0 || frames > static_cast<int>(AUDIO_OUTPUT_FRAMES))
		return;
	const size_t n = static_cast<size_t>(frames);
	/* The dry signal, as late as the filter's output. */
	const size_t lag = static_cast<size_t>(measured_);
	for (int ch = 0; ch < 2; ++ch) {
		const float *in = ch == 0 ? left : right;
		std::vector<float> &ring = dryRing_[ch];
		for (size_t i = 0; i < n; ++i) {
			const size_t w = (dryPos_ + i) % kDryRing;
			ring[w] = in[i];
			dry_[ch][i] = ring[(w + kDryRing - lag) % kDryRing];
		}
	}
	dryPos_ = (dryPos_ + n) % kDryRing;

	/* The console's block time, so the carrier's buffer is used up by OBS
	   each tick like any source's. */
	uint64_t ts = Console::instance()->blockTs.load();
	if (!ts || ts <= lastTs_)
		ts = lastTs_ + static_cast<uint64_t>(frames) * 1000000000ull / static_cast<uint64_t>(sampleRate_);
	lastTs_ = ts;

	struct obs_source_audio audio = {};
	audio.data[0] = reinterpret_cast<const uint8_t *>(left);
	audio.data[1] = reinterpret_cast<const uint8_t *>(right);
	audio.frames = static_cast<uint32_t>(frames);
	audio.speakers = SPEAKERS_STEREO;
	audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
	audio.samples_per_sec = static_cast<uint32_t>(sampleRate_);
	audio.timestamp = ts;
	sentTs_ = ts;
	got_ = false;
	expect_ = frames;
	obs_source_output_audio(carrier_, &audio);
	if (!got_) {
		/* Nothing came back (a filter filling its buffer): the dry signal,
		   as late as the filter's output would be. */
		std::memcpy(left, dry_[0].data(), n * sizeof(float));
		std::memcpy(right, dry_[1].data(), n * sizeof(float));
		return;
	}

	const double glide = 1.0 - dsp::onePole(0.02, sampleRate_);
	for (size_t i = 0; i < n; ++i) {
		mix_ += (mixTarget_ - mix_) * glide;
		left[i] = static_cast<float>(dry_[0][i] + (wet_[0][i] - dry_[0][i]) * mix_);
		right[i] = static_cast<float>(dry_[1][i] + (wet_[1][i] - dry_[1][i]) * mix_);
	}
}

std::string ObsFilterDevice::saveExtra()
{
	if (!filter_)
		return {};
	/* The filter's own save first: the VST filter writes the plug-in's state
	   (its chunk) into its settings there. */
	obs_source_save(filter_);
	obs_data_t *settings = obs_source_get_settings(filter_);
	const char *json = obs_data_get_json(settings);
	std::string out = json ? json : "";
	obs_data_release(settings);
	return out;
}

void ObsFilterDevice::loadExtra(const std::string &json)
{
	if (!filter_ || json.empty())
		return;
	obs_data_t *settings = obs_data_create_from_json(json.c_str());
	if (!settings)
		return;
	obs_source_update(filter_, settings);
	obs_data_release(settings);
}

QString ObsFilterDevice::typeName() const
{
	const char *name = obs_source_get_display_name(id_.c_str());
	return QString::fromUtf8(name ? name : id_.c_str());
}

QString ObsFilterDevice::detail() const
{
	if (!filter_ || !isVst())
		return {};
	obs_data_t *settings = obs_source_get_settings(filter_);
	const QString path = QString::fromUtf8(obs_data_get_string(settings, "plugin_path"));
	obs_data_release(settings);
	return path.isEmpty() ? QString() : QFileInfo(path).completeBaseName();
}

QString ObsFilterDevice::presetIdentity() const
{
	/* A VST 2: its file name, lower case (Windows ignores case). */
	return detail().toLower();
}

void ObsFilterDevice::openSettings(QWidget *)
{
	if (filter_)
		obs_frontend_open_source_properties(filter_);
}

void ObsFilterDevice::openInterface(QWidget *)
{
	if (!filter_ || !isVst())
		return;
	/* The filter's own "Open Plug-in Interface" button, pressed for it. */
	obs_properties_t *props = obs_source_properties(filter_);
	if (obs_property_t *open = obs_properties_get(props, "open_vst_settings"))
		obs_property_button_clicked(open, filter_);
	obs_properties_destroy(props);
}

QString ObsFilterDevice::note() const
{
	return text(isVst() ? "Console.VstNote" : "Console.FilterNote");
}

std::vector<std::pair<std::string, QString>> ObsFilterDevice::available()
{
	std::vector<std::pair<std::string, QString>> list;
	const char *id = nullptr;
	for (size_t i = 0; obs_enum_filter_types(i, &id); ++i) {
		const uint32_t flags = obs_get_source_output_flags(id);
		if (!(flags & OBS_SOURCE_AUDIO) || (flags & (OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DEPRECATED)))
			continue;
		const char *name = obs_source_get_display_name(id);
		list.emplace_back(id, QString::fromUtf8(name ? name : id));
	}
	std::stable_sort(list.begin(), list.end(), [](const auto &a, const auto &b) {
		if ((a.first == kVstFilterId) != (b.first == kVstFilterId))
			return a.first == kVstFilterId;
		return a.second.localeAwareCompare(b.second) < 0;
	});
	return list;
}

} // namespace studiomixer::console
