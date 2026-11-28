/*
Studio Mixer: dsp-render runs one Sound Desk device over a WAV file, offline,
so offline analysis tools can measure the C++ devices like any other.

  dsp-render <type> <in.wav> <out.wav> [id=value ...] [--off] [--off-between=A,B] [--compensate]
  dsp-render --list

--list prints every device type and its parameters as JSON. Values are in the
units the device shows (dB, Hz, ms, %, enum index). --off-between=A,B switches
the device off from A to B seconds. --compensate removes the device's reported
latency (the output lines up with the input; the tail is rendered for it).
Reads WAV (16/24-bit PCM or 32-bit float, mono or stereo; mono is duplicated),
writes 32-bit float stereo. The sample rate is the file's.
Exit codes: 0 ok, 1 file error, 2 usage (unknown type or parameter).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "../../src/dsp/device.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace studiomixer::dsp;

namespace {

struct Wav {
	int rate = 48000;
	int channels = 2;
	std::vector<float> l, r;
};

uint32_t rd32(const unsigned char *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t rd16(const unsigned char *p)
{
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

bool readWav(const char *path, Wav &wav)
{
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return false;
	unsigned char riff[12];
	f.read(reinterpret_cast<char *>(riff), 12);
	if (!f || std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0)
		return false;
	int format = 0, bits = 0;
	while (f) {
		unsigned char head[8];
		f.read(reinterpret_cast<char *>(head), 8);
		if (!f)
			break;
		const uint32_t size = rd32(head + 4);
		if (std::memcmp(head, "fmt ", 4) == 0 && size >= 16) {
			std::vector<unsigned char> fmt(size);
			f.read(reinterpret_cast<char *>(fmt.data()), size);
			format = rd16(&fmt[0]);
			wav.channels = rd16(&fmt[2]);
			wav.rate = static_cast<int>(rd32(&fmt[4]));
			bits = rd16(&fmt[14]);
			if (format == 0xFFFE && size >= 26)
				format = rd16(&fmt[24]);
			if (size & 1)
				f.seekg(1, std::ios::cur);
		} else if (std::memcmp(head, "data", 4) == 0) {
			const bool pcm = format == 1 && (bits == 16 || bits == 24);
			if (!(pcm || (format == 3 && bits == 32)) || wav.channels < 1 || wav.channels > 2) {
				std::cerr << "need 16/24-bit PCM or 32-bit float WAV, mono or stereo\n";
				return false;
			}
			std::vector<unsigned char> raw(size);
			f.read(reinterpret_cast<char *>(raw.data()), size);
			const size_t got = static_cast<size_t>(f.gcount());
			const size_t bytes = static_cast<size_t>(bits / 8);
			const size_t chans = static_cast<size_t>(wav.channels);
			const size_t frames = got / (bytes * chans);
			wav.l.resize(frames);
			wav.r.resize(frames);
			for (size_t i = 0; i < frames; ++i) {
				float s[2] = {0, 0};
				for (size_t ch = 0; ch < chans; ++ch) {
					const unsigned char *p = &raw[(i * chans + ch) * bytes];
					if (bits == 32) {
						std::memcpy(&s[ch], p, 4);
					} else if (bits == 16) {
						s[ch] = static_cast<int16_t>(rd16(p)) / 32768.0f;
					} else {
						int32_t v = p[0] | (p[1] << 8) | (p[2] << 16);
						if (v & 0x800000)
							v -= 0x1000000;
						s[ch] = static_cast<float>(v) / 8388608.0f;
					}
				}
				wav.l[i] = s[0];
				wav.r[i] = chans == 1 ? s[0] : s[1];
			}
			return true;
		} else {
			f.seekg(size + (size & 1), std::ios::cur);
		}
	}
	return false;
}

bool writeWav(const char *path, const Wav &wav)
{
	std::ofstream f(path, std::ios::binary);
	if (!f)
		return false;
	std::vector<float> data(wav.l.size() * 2);
	for (size_t i = 0; i < wav.l.size(); ++i) {
		data[2 * i] = wav.l[i];
		data[2 * i + 1] = wav.r[i];
	}
	const uint32_t bytes = static_cast<uint32_t>(data.size() * 4);
	auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char *>(&v), 4); };
	auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char *>(&v), 2); };
	f.write("RIFF", 4);
	u32(36 + bytes);
	f.write("WAVEfmt ", 8);
	u32(16);
	u16(3);
	u16(2);
	u32(static_cast<uint32_t>(wav.rate));
	u32(static_cast<uint32_t>(wav.rate * 8));
	u16(8);
	u16(32);
	f.write("data", 4);
	u32(bytes);
	f.write(reinterpret_cast<const char *>(data.data()), bytes);
	return static_cast<bool>(f);
}

std::string jsonString(const std::string &s)
{
	std::string out = "\"";
	for (const char c : s) {
		if (c == '"' || c == '\\') {
			out += '\\';
			out += c;
		} else if (static_cast<unsigned char>(c) < 0x20) {
			char b[8];
			std::snprintf(b, sizeof b, "\\u%04x", c);
			out += b;
		} else {
			out += c;
		}
	}
	return out + "\"";
}

int listDevices()
{
	std::printf("{\n");
	const auto &types = deviceTypes();
	for (size_t t = 0; t < types.size(); ++t) {
		auto d = createDevice(types[t].first);
		if (!d)
			continue;
		std::printf("  %s: {\"name\": %s, \"params\": [\n", jsonString(types[t].first).c_str(),
			    jsonString(types[t].second).c_str());
		const auto &ps = d->params();
		for (size_t i = 0; i < ps.size(); ++i) {
			const ParamInfo &p = ps[i];
			const char *scale = p.scale == Scale::Log      ? "log"
					    : p.scale == Scale::Enum   ? "enum"
					    : p.scale == Scale::Toggle ? "toggle"
								       : "linear";
			std::printf("    {\"id\": %s, \"name\": %s, \"min\": %.9g, \"max\": %.9g, \"default\": %.9g, "
				    "\"unit\": %s, \"scale\": \"%s\", \"choices\": [",
				    jsonString(p.id).c_str(), jsonString(p.name).c_str(), p.min, p.max, p.def,
				    jsonString(p.unit).c_str(), scale);
			for (size_t c = 0; c < p.choices.size(); ++c)
				std::printf("%s%s", c ? ", " : "", jsonString(p.choices[c]).c_str());
			std::printf("]}%s\n", i + 1 < ps.size() ? "," : "");
		}
		std::printf("  ]}%s\n", t + 1 < types.size() ? "," : "");
	}
	std::printf("}\n");
	return 0;
}

/* A number, or false when the text is not one (a letter, NaN, inf, empty, trailing junk). */
bool parseNumber(const std::string &text, double &out)
{
	if (text.empty())
		return false;
	char *end = nullptr;
	const double v = std::strtod(text.c_str(), &end);
	if (end == text.c_str() || *end != '\0' || !std::isfinite(v))
		return false;
	out = v;
	return true;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc == 2 && std::strcmp(argv[1], "--list") == 0)
		return listDevices();
	if (argc < 4) {
		std::cerr << "usage: dsp-render <type> <in.wav> <out.wav> [id=value ...] [--off] "
			     "[--off-between=A,B] [--compensate]\n       dsp-render --list\n";
		return 2;
	}
	auto device = createDevice(argv[1]);
	if (!device) {
		std::cerr << "unknown device " << argv[1] << " (try --list)\n";
		return 2;
	}
	Wav wav;
	if (!readWav(argv[2], wav)) {
		std::cerr << "cannot read WAV " << argv[2] << "\n";
		return 1;
	}
	device->prepare(wav.rate);
	double offFrom = -1, offTo = -1;
	bool compensate = false;
	for (int a = 4; a < argc; ++a) {
		const std::string arg = argv[a];
		if (arg == "--off") {
			device->setOn(false);
			continue;
		}
		if (arg == "--compensate") {
			compensate = true;
			continue;
		}
		if (arg.rfind("--off-between=", 0) == 0) {
			const std::string v = arg.substr(14);
			const size_t comma = v.find(',');
			if (comma == std::string::npos) {
				std::cerr << "bad --off-between, want A,B\n";
				return 2;
			}
			if (!parseNumber(v.substr(0, comma), offFrom) || !parseNumber(v.substr(comma + 1), offTo)) {
				std::cerr << "bad --off-between, A and B must be numbers\n";
				return 2;
			}
			continue;
		}
		const size_t eq = arg.find('=');
		const int index = eq == std::string::npos ? -1 : device->find(arg.substr(0, eq));
		if (index < 0) {
			std::cerr << "unknown parameter " << arg << " on " << argv[1] << " (try --list)\n";
			return 2;
		}
		double value = 0;
		if (!parseNumber(arg.substr(eq + 1), value)) {
			std::cerr << "bad value in " << arg << ": not a finite number\n";
			return 2;
		}
		device->set(static_cast<size_t>(index), value);
		const double got = device->get(static_cast<size_t>(index));
		if (std::fabs(got - value) > 1e-9)
			std::cerr << "note: " << arg.substr(0, eq) << "=" << arg.substr(eq + 1) << " is out of range, used "
				  << got << "\n";
	}

	/* The console's block size. */
	constexpr size_t kBlock = 1024;
	const size_t frames = wav.l.size();
	std::vector<float> outL, outR;
	outL.reserve(frames);
	outR.reserve(frames);
	std::vector<float> l(kBlock), r(kBlock);
	size_t pos = 0;
	size_t total = frames; /* grows by the latency when compensating, to render the tail */
	bool extended = false;
	while (pos < total) {
		const size_t n = std::min(kBlock, total - pos);
		if (offFrom >= 0) {
			const double t = static_cast<double>(pos) / wav.rate;
			device->setOn(!(t >= offFrom && t < offTo));
		}
		for (size_t i = 0; i < n; ++i) {
			const size_t k = pos + i;
			l[i] = k < frames ? wav.l[k] : 0.0f;
			r[i] = k < frames ? wav.r[k] : 0.0f;
		}
		device->process(l.data(), r.data(), static_cast<int>(n));
		outL.insert(outL.end(), l.begin(), l.begin() + static_cast<std::ptrdiff_t>(n));
		outR.insert(outR.end(), r.begin(), r.begin() + static_cast<std::ptrdiff_t>(n));
		pos += n;
		if (compensate && !extended) {
			/* The first block applied the parameters, so the latency is known now. */
			extended = true;
			total = frames + static_cast<size_t>(std::max(0, device->latency()));
		}
	}
	const int latency = device->latency();
	if (compensate && latency > 0) {
		const size_t drop = std::min(static_cast<size_t>(latency), outL.size());
		outL.erase(outL.begin(), outL.begin() + static_cast<std::ptrdiff_t>(drop));
		outR.erase(outR.begin(), outR.begin() + static_cast<std::ptrdiff_t>(drop));
	}
	wav.l = std::move(outL);
	wav.r = std::move(outR);
	std::printf("%s: %zu frames, latency %d samples%s\n", argv[1], frames, latency, compensate ? " (compensated)" : "");
	return writeWav(argv[3], wav) ? 0 : 1;
}
