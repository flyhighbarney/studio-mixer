/*
Studio Mixer: every channel of a Windows recording device, in shared mode.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "channel-capture.hpp"

#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>

#include <windows.h>
#include <avrt.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace studiomixer::channels {
namespace {

/* PKEY_Device_FriendlyName ("Microphone (UMC404HD 192k)"), as
   functiondiscoverykeys_devpkey.h defines it. */
constexpr PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

struct Subscriber {
	obs_source_t *source = nullptr; /* not owned */
	int first = 0;
	int count = 1;
};

/* The device's sample format, read from its shared-mode mix format. */
struct Format {
	int channels = 0;
	uint32_t rate = 0;
	bool isFloat = false;
	int containerBits = 0;
	int validBits = 0;
};

Format readFormat(const WAVEFORMATEX *wf)
{
	Format f;
	f.channels = wf->nChannels;
	f.rate = wf->nSamplesPerSec;
	f.containerBits = wf->wBitsPerSample;
	f.validBits = wf->wBitsPerSample;
	WORD tag = wf->wFormatTag;
	if (tag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
		auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
		/* KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT carry the old tag in Data1. */
		tag = static_cast<WORD>(ext->SubFormat.Data1);
		if (ext->Samples.wValidBitsPerSample)
			f.validBits = ext->Samples.wValidBitsPerSample;
	}
	f.isFloat = tag == WAVE_FORMAT_IEEE_FLOAT;
	return f;
}

/* Asks Windows for the device's raw stream: no audio processing objects
   (enhancements), which on some interfaces mix 4 inputs down to stereo
   before any program sees them (the UMC404HD: device 4 ch, processed 2 ch).
   Without raw support the processed stream is used. Before GetMixFormat. */
bool askRaw(IAudioClient *client)
{
	ComPtr<IAudioClient2> client2;
	if (FAILED(client->QueryInterface(IID_PPV_ARGS(&client2))))
		return false;
	AudioClientProperties props = {};
	props.cbSize = sizeof(props);
	props.bIsOffload = FALSE;
	props.eCategory = AudioCategory_Other;
	props.Options = AUDCLNT_STREAMOPTIONS_RAW;
	return SUCCEEDED(client2->SetClientProperties(&props));
}

/* One frame-interleaved packet to one float buffer per channel. */
void split(const BYTE *data, const Format &f, UINT32 frames, std::vector<std::vector<float>> &out)
{
	const int n = f.channels;
	for (int c = 0; c < n; ++c)
		if (out[static_cast<size_t>(c)].size() < frames)
			out[static_cast<size_t>(c)].resize(frames);
	if (f.isFloat && f.containerBits == 32) {
		auto *s = reinterpret_cast<const float *>(data);
		for (UINT32 i = 0; i < frames; ++i)
			for (int c = 0; c < n; ++c)
				out[static_cast<size_t>(c)][i] = s[i * n + c];
	} else if (!f.isFloat && f.containerBits == 16) {
		auto *s = reinterpret_cast<const int16_t *>(data);
		for (UINT32 i = 0; i < frames; ++i)
			for (int c = 0; c < n; ++c)
				out[static_cast<size_t>(c)][i] = static_cast<float>(s[i * n + c]) / 32768.0f;
	} else if (!f.isFloat && f.containerBits == 24) {
		for (UINT32 i = 0; i < frames; ++i)
			for (int c = 0; c < n; ++c) {
				const BYTE *p = data + (static_cast<size_t>(i) * n + c) * 3;
				const int32_t v = static_cast<int32_t>((uint32_t(p[0]) << 8) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 24));
				out[static_cast<size_t>(c)][i] = static_cast<float>(v) / 2147483648.0f;
			}
	} else if (!f.isFloat && f.containerBits == 32) {
		/* Valid bits sit at the top of the 32-bit word. */
		auto *s = reinterpret_cast<const int32_t *>(data);
		for (UINT32 i = 0; i < frames; ++i)
			for (int c = 0; c < n; ++c)
				out[static_cast<size_t>(c)][i] = static_cast<float>(s[i * n + c] / 2147483648.0);
	} else {
		for (int c = 0; c < n; ++c)
			std::fill(out[static_cast<size_t>(c)].begin(), out[static_cast<size_t>(c)].begin() + frames, 0.0f);
	}
}

/* One device, opened while any track uses it. */
class Capture {
public:
	explicit Capture(std::wstring id) : id_(std::move(id))
	{
		stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		thread_ = std::thread([this]() { run(); });
	}

	~Capture()
	{
		SetEvent(stopEvent_);
		if (thread_.joinable())
			thread_.join();
		CloseHandle(stopEvent_);
	}

	void add(const Subscriber &sub)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto &s : subs_)
			if (s.source == sub.source) {
				s = sub;
				return;
			}
		subs_.push_back(sub);
	}

	/* True when nothing uses the device any more. */
	bool remove(obs_source_t *source)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		subs_.erase(std::remove_if(subs_.begin(), subs_.end(),
					   [source](const Subscriber &s) { return s.source == source; }),
			    subs_.end());
		return subs_.empty();
	}

private:
	void run()
	{
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		DWORD taskIndex = 0;
		HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
		bool logged = false;
		while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
			if (!session(logged))
				WaitForSingleObject(stopEvent_, 1000); /* unplugged or busy: try again */
		}
		if (task)
			AvRevertMmThreadCharacteristics(task);
		CoUninitialize();
	}

	/* Captures until stopped (true) or the device fails (false). */
	bool session(bool &logged)
	{
		ComPtr<IMMDeviceEnumerator> enumerator;
		ComPtr<IMMDevice> device;
		ComPtr<IAudioClient> client;
		ComPtr<IAudioCaptureClient> capture;
		if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
		    FAILED(enumerator->GetDevice(id_.c_str(), &device)) ||
		    FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
					    reinterpret_cast<void **>(client.GetAddressOf()))))
			return fail(logged, "device not found");
		const bool raw = askRaw(client.Get());
		WAVEFORMATEX *wf = nullptr;
		if (FAILED(client->GetMixFormat(&wf)) || !wf)
			return fail(logged, "no format");
		const Format f = readFormat(wf);
		const HRESULT init = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
							AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
							200000 /* 20 ms */, 0, wf, nullptr);
		CoTaskMemFree(wf);
		if (FAILED(init) || f.channels <= 0)
			return fail(logged, "can't open it in shared mode (another program may hold it exclusively)");
		HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!ready || FAILED(client->SetEventHandle(ready)) ||
		    FAILED(client->GetService(IID_PPV_ARGS(&capture))) || FAILED(client->Start())) {
			if (ready)
				CloseHandle(ready);
			return fail(logged, "didn't start");
		}
		blog(LOG_INFO, "[studio-mixer] channels: %ls opened: %d channels, %u Hz%s", id_.c_str(), f.channels, f.rate,
		     raw ? ", raw" : "");
		logged = false;

		std::vector<std::vector<float>> ch(static_cast<size_t>(f.channels));
		/* For the log when it closes: frames taken and each channel's loudest sample. */
		uint64_t framesRun = 0;
		std::vector<float> peaks(static_cast<size_t>(f.channels), 0.0f);
		bool ok = true, stopped = false;
		HANDLE waits[2] = {stopEvent_, ready};
		while (ok) {
			const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 500);
			if (w == WAIT_OBJECT_0) {
				stopped = true;
				break;
			}
			UINT32 next = 0;
			while (ok && SUCCEEDED(capture->GetNextPacketSize(&next)) && next > 0) {
				BYTE *data = nullptr;
				UINT32 frames = 0;
				DWORD flags = 0;
				UINT64 pos = 0, qpc = 0;
				if (FAILED(capture->GetBuffer(&data, &frames, &flags, &pos, &qpc))) {
					ok = false;
					break;
				}
				if (frames) {
					if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
						for (auto &c : ch) {
							if (c.size() < frames)
								c.resize(frames);
							std::fill(c.begin(), c.begin() + frames, 0.0f);
						}
					} else {
						split(data, f, frames, ch);
					}
					/* The device's clock, in 100 ns QPC units: OBS's own clock. */
					const uint64_t ts = qpc ? qpc * 100 : os_gettime_ns();
					push(ch, f, frames, ts);
					framesRun += frames;
					for (int c = 0; c < f.channels; ++c)
						for (UINT32 i = 0; i < frames; ++i)
							peaks[static_cast<size_t>(c)] = (std::max)(peaks[static_cast<size_t>(c)],
												   std::abs(ch[static_cast<size_t>(c)][i]));
				}
				capture->ReleaseBuffer(frames);
			}
			/* GetNextPacketSize failing means the device went away. */
			if (FAILED(capture->GetNextPacketSize(&next)))
				ok = false;
		}
		client->Stop();
		CloseHandle(ready);
		std::string loudest;
		for (float p : peaks) {
			char one[16];
			if (p > 0.0f)
				snprintf(one, sizeof(one), "%.1f", 20.0 * std::log10(p));
			else
				snprintf(one, sizeof(one), "-inf");
			loudest += (loudest.empty() ? "" : ", ") + std::string(one);
		}
		blog(LOG_INFO, "[studio-mixer] channels: %ls closed after %.1f s; loudest input dBFS: %s", id_.c_str(),
		     f.rate ? static_cast<double>(framesRun) / f.rate : 0.0, loudest.c_str());
		if (!stopped)
			blog(LOG_WARNING, "[studio-mixer] channels: %ls stopped (unplugged?); trying again", id_.c_str());
		return stopped;
	}

	bool fail(bool &logged, const char *why)
	{
		if (!logged)
			blog(LOG_WARNING, "[studio-mixer] channels: %ls: %s", id_.c_str(), why);
		logged = true;
		return false;
	}

	void push(const std::vector<std::vector<float>> &ch, const Format &f, UINT32 frames, uint64_t ts)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const Subscriber &s : subs_) {
			if (s.first < 0 || s.first >= f.channels)
				continue;
			const float *l = ch[static_cast<size_t>(s.first)].data();
			const float *r = s.count == 2 && s.first + 1 < f.channels ? ch[static_cast<size_t>(s.first + 1)].data() : l;
			struct obs_source_audio a = {};
			a.data[0] = reinterpret_cast<const uint8_t *>(l);
			a.data[1] = reinterpret_cast<const uint8_t *>(r);
			a.frames = frames;
			a.speakers = SPEAKERS_STEREO;
			a.format = AUDIO_FORMAT_FLOAT_PLANAR;
			a.samples_per_sec = f.rate;
			a.timestamp = ts;
			obs_source_output_audio(s.source, &a);
		}
	}

	std::wstring id_;
	HANDLE stopEvent_ = nullptr;
	std::thread thread_;
	std::mutex mutex_;
	std::vector<Subscriber> subs_;
};

/* Every open device, by endpoint id. */
std::mutex registryMutex;
std::map<std::wstring, std::unique_ptr<Capture>> captures;

void addSubscriber(const std::wstring &id, const Subscriber &sub)
{
	std::lock_guard<std::mutex> lock(registryMutex);
	auto &capture = captures[id];
	if (!capture)
		capture = std::make_unique<Capture>(id);
	capture->add(sub);
}

void removeSubscriber(obs_source_t *source)
{
	std::unique_ptr<Capture> gone;
	{
		std::lock_guard<std::mutex> lock(registryMutex);
		for (auto it = captures.begin(); it != captures.end(); ++it)
			if (it->second->remove(source)) {
				gone = std::move(it->second);
				captures.erase(it);
				break;
			}
	}
	/* Joined outside the lock: the thread may take a moment to see the stop. */
	gone.reset();
}

/* ---------------------------------------------------------------- the source */

struct InputData {
	obs_source_t *source;
};

const char *inputName(void *)
{
	return obs_module_text("Channels.InputType");
}

void inputUpdate(void *data, obs_data_t *settings)
{
	auto *d = static_cast<InputData *>(data);
	removeSubscriber(d->source);
	const char *id = obs_data_get_string(settings, "device_id");
	if (!id || !*id)
		return;
	Subscriber sub;
	sub.source = d->source;
	sub.first = static_cast<int>(obs_data_get_int(settings, "first"));
	sub.count = obs_data_get_int(settings, "count") == 2 ? 2 : 1;
	addSubscriber(QString::fromUtf8(id).toStdWString(), sub);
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
	removeSubscriber(d->source);
	delete d;
}

} // namespace

void subscribe(const QString &deviceId, obs_source_t *source, int first, int count)
{
	removeSubscriber(source);
	Subscriber sub;
	sub.source = source;
	sub.first = first;
	sub.count = count == 2 ? 2 : 1;
	addSubscriber(deviceId.toStdWString(), sub);
}

void unsubscribe(obs_source_t *source)
{
	removeSubscriber(source);
}

namespace {

/* Windows calls this (on its own threads) when an audio device comes, goes,
   changes format or becomes the default: the cached list is read again next
   time. Lives as long as the plugin. */
class DeviceWatch : public IMMNotificationClient {
public:
	std::atomic<bool> dirty{true};

	ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override
	{
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
			*out = static_cast<IMMNotificationClient *>(this);
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}
	HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return mark(); }
	HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return mark(); }
	HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return mark(); }
	HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { return mark(); }
	HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return mark(); }

private:
	HRESULT mark()
	{
		dirty = true;
		return S_OK;
	}
};

DeviceWatch watch;
ComPtr<IMMDeviceEnumerator> watchEnumerator;
std::vector<DeviceInfo> cached;

/* PKEY_Device_EnumeratorName: "USB", "HDAUDIO", "BTHENUM", "SWD"… */
constexpr PROPERTYKEY kEnumeratorName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};

QString stringProp(IPropertyStore *props, const PROPERTYKEY &key)
{
	QString value;
	PROPVARIANT v;
	PropVariantInit(&v);
	if (SUCCEEDED(props->GetValue(key, &v)) && v.vt == VT_LPWSTR)
		value = QString::fromWCharArray(v.pwszVal);
	PropVariantClear(&v);
	return value;
}

/* An audio interface, not a built-in or webcam mic: plugged in (not the
   board's own HD Audio, not Bluetooth or a virtual device), more than two
   inputs, and not named like a camera, headset or mic array. */
bool looksLikeInterface(const QString &name, const QString &bus, int channels)
{
	if (channels <= 2)
		return false;
	const QString b = bus.toUpper();
	if (b == QLatin1String("HDAUDIO") || b == QLatin1String("INTELAUDIO") || b == QLatin1String("BTHENUM") ||
	    b == QLatin1String("BTHHFENUM") || b == QLatin1String("SWD") || b == QLatin1String("ROOT"))
		return false;
	static const char *notInterfaces[] = {"array", "webcam", "camera", " cam", "headset", "hands-free", "iphone"};
	const QString n = name.toLower();
	for (const char *word : notInterfaces)
		if (n.contains(QLatin1String(word)))
			return false;
	return true;
}

} // namespace

QString defaultEndpoint(bool capture)
{
	ComPtr<IMMDeviceEnumerator> enumerator;
	ComPtr<IMMDevice> device;
	LPWSTR id = nullptr;
	QString result;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) &&
	    SUCCEEDED(enumerator->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &device)) &&
	    SUCCEEDED(device->GetId(&id)) && id) {
		result = QString::fromWCharArray(id);
		CoTaskMemFree(id);
	}
	return result;
}

QString resolveDevice(const QString &deviceId, bool capture)
{
	return deviceId.isEmpty() || deviceId == QLatin1String("default") ? defaultEndpoint(capture) : deviceId;
}

std::vector<DeviceInfo> devices()
{
	if (!watch.dirty.exchange(false))
		return cached;
	std::vector<DeviceInfo> list;
	ComPtr<IMMDeviceEnumerator> enumerator;
	ComPtr<IMMDeviceCollection> all;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
	    FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &all))) {
		watch.dirty = true;
		return cached;
	}
	if (!watchEnumerator && SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(&watch)))
		watchEnumerator = enumerator;
	UINT n = 0;
	all->GetCount(&n);
	for (UINT i = 0; i < n; ++i) {
		ComPtr<IMMDevice> device;
		if (FAILED(all->Item(i, &device)))
			continue;
		DeviceInfo info;
		LPWSTR id = nullptr;
		if (SUCCEEDED(device->GetId(&id)) && id) {
			info.id = QString::fromWCharArray(id);
			CoTaskMemFree(id);
		}
		ComPtr<IPropertyStore> props;
		QString bus;
		if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props))) {
			info.name = stringProp(props.Get(), kFriendlyName);
			bus = stringProp(props.Get(), kEnumeratorName);
		}
		ComPtr<IAudioClient> client;
		if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
					       reinterpret_cast<void **>(client.GetAddressOf())))) {
			askRaw(client.Get()); /* the channels a capture will really get */
			WAVEFORMATEX *wf = nullptr;
			if (SUCCEEDED(client->GetMixFormat(&wf)) && wf) {
				info.channels = wf->nChannels;
				CoTaskMemFree(wf);
			}
		}
		info.isInterface = looksLikeInterface(info.name, bus, info.channels);
		if (!info.id.isEmpty() && info.channels > 0)
			list.push_back(info);
	}
	/* Audio interfaces first, then the many-channel ones. */
	std::stable_sort(list.begin(), list.end(), [](const DeviceInfo &a, const DeviceInfo &b) {
		return a.isInterface != b.isInterface ? a.isInterface : a.channels > b.channels;
	});
	cached = list;
	return list;
}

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

void shutdown()
{
	if (watchEnumerator) {
		watchEnumerator->UnregisterEndpointNotificationCallback(&watch);
		watchEnumerator.Reset();
	}
	std::map<std::wstring, std::unique_ptr<Capture>> all;
	{
		std::lock_guard<std::mutex> lock(registryMutex);
		all.swap(captures);
	}
	all.clear();
}

} // namespace studiomixer::channels
