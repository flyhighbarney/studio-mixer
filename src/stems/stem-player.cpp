/*
Studio Mixer: stems as tracks (see stem-player.hpp).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "stem-player.hpp"

#include <obs.h>
#include <plugin-support.h>

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace studiomixer::stems {

namespace {

uint32_t obsRate()
{
	const audio_t *audio = obs_get_audio();
	return audio ? audio_output_get_sample_rate(audio) : 48000u;
}

uint16_t u16(const uchar *p)
{
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t u32(const uchar *p)
{
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
	       (static_cast<uint32_t>(p[3]) << 24);
}

/* One sample of the given format as a float in -1..1. */
float sampleAt(const uchar *p, int tag, int bits)
{
	if (tag == 3) {
		if (bits == 32) {
			float f;
			std::memcpy(&f, p, 4);
			return std::isfinite(f) ? f : 0.0f;
		}
		double d;
		std::memcpy(&d, p, 8);
		return std::isfinite(d) ? static_cast<float>(d) : 0.0f;
	}
	switch (bits) {
	case 16:
		return static_cast<float>(static_cast<int16_t>(u16(p))) / 32768.0f;
	case 24: {
		int32_t v = p[0] | (p[1] << 8) | (p[2] << 16);
		if (v & 0x800000)
			v -= 0x1000000;
		return static_cast<float>(v) / 8388608.0f;
	}
	case 32:
		return static_cast<float>(static_cast<int32_t>(u32(p))) / 2147483648.0f;
	default:
		return 0.0f;
	}
}

/* Linear interpolation to OBS's rate (stems are usually at it already). */
std::vector<float> resample(const std::vector<float> &x, uint32_t from, uint32_t to)
{
	if (from == to || x.empty())
		return x;
	const double step = static_cast<double>(from) / static_cast<double>(to);
	const size_t n = static_cast<size_t>(static_cast<double>(x.size()) / step);
	std::vector<float> y(n);
	for (size_t i = 0; i < n; ++i) {
		const double at = static_cast<double>(i) * step;
		const size_t k = static_cast<size_t>(at);
		const double f = at - static_cast<double>(k);
		const float a = x[std::min(k, x.size() - 1)], b = x[std::min(k + 1, x.size() - 1)];
		y[i] = static_cast<float>(a + (b - a) * f);
	}
	return y;
}

/* Files already read, shared by the tracks that use them (UI thread). */
std::map<QString, std::weak_ptr<const Clip>> &cache()
{
	static std::map<QString, std::weak_ptr<const Clip>> c;
	return c;
}

} // namespace

std::shared_ptr<const Clip> load(const QString &path, QString *why)
{
	auto say = [why](const QString &w) {
		if (why)
			*why = w;
		return std::shared_ptr<const Clip>();
	};
	const QString key = QFileInfo(path).absoluteFilePath();
	const uint32_t rate = obsRate();
	if (auto hit = cache()[key].lock(); hit && hit->rate == rate)
		return hit;

	QFile f(path);
	if (!f.open(QIODevice::ReadOnly))
		return say(QStringLiteral("can't open %1").arg(path));
	const QByteArray data = f.readAll();
	const auto *b = reinterpret_cast<const uchar *>(data.constData());
	const qsizetype size = data.size();
	if (size < 12 || std::memcmp(b, "RIFF", 4) != 0 || std::memcmp(b + 8, "WAVE", 4) != 0)
		return say(QStringLiteral("not a WAV file"));

	int tag = 0, channels = 0, bits = 0;
	uint32_t fileRate = 0;
	const uchar *pcm = nullptr;
	qsizetype pcmBytes = 0;
	for (qsizetype at = 12; at + 8 <= size;) {
		const uint32_t len = u32(b + at + 4);
		const uchar *body = b + at + 8;
		const qsizetype avail = std::min<qsizetype>(len, size - at - 8);
		if (std::memcmp(b + at, "fmt ", 4) == 0 && avail >= 16) {
			tag = u16(body);
			channels = u16(body + 2);
			fileRate = u32(body + 4);
			bits = u16(body + 14);
			if (tag == 0xFFFE && avail >= 26)
				tag = u16(body + 24); /* WAVE_FORMAT_EXTENSIBLE: the sub-format */
		} else if (std::memcmp(b + at, "data", 4) == 0) {
			pcm = body;
			pcmBytes = avail;
		}
		at += 8 + static_cast<qsizetype>(len) + (len & 1);
	}
	const bool okFormat = (tag == 1 && (bits == 16 || bits == 24 || bits == 32)) || (tag == 3 && (bits == 32 || bits == 64));
	const bool okRate = fileRate >= 8000 && fileRate <= 384000; /* a damaged header must not ask for endless memory */
	if (!pcm || channels < 1 || !okRate || !okFormat)
		return say(QStringLiteral("unsupported WAV (format %1, %2-bit, %3 channels)").arg(tag).arg(bits).arg(channels));

	const int width = bits / 8;
	const qsizetype frames = pcmBytes / (width * channels);
	std::vector<float> l(static_cast<size_t>(frames)), r;
	bool same = true;
	if (channels >= 2)
		r.resize(static_cast<size_t>(frames));
	for (qsizetype i = 0; i < frames; ++i) {
		const uchar *p = pcm + i * width * channels;
		l[static_cast<size_t>(i)] = sampleAt(p, tag, bits);
		if (channels >= 2) {
			const float v = sampleAt(p + width, tag, bits);
			r[static_cast<size_t>(i)] = v;
			same = same && v == l[static_cast<size_t>(i)];
		}
	}
	if (same)
		r.clear(); /* mono in two channels: keep one */

	auto clip = std::make_shared<Clip>();
	clip->path = key;
	clip->left = resample(l, fileRate, rate);
	clip->right = resample(r, fileRate, rate);
	clip->frames = clip->left.size();
	clip->rate = rate;
	clip->fileRate = fileRate;
	clip->fileChannels = channels;
	obs_log(LOG_INFO, "stem '%s': %d ch, %u Hz, %.1f s%s%s", QFileInfo(path).fileName().toUtf8().constData(), channels,
		fileRate, static_cast<double>(clip->frames) / rate, clip->right.empty() ? ", mono" : "",
		fileRate != rate ? ", resampled" : "");
	cache()[key] = clip;
	return clip;
}

QString trackName(const QString &path)
{
	const QString base = QFileInfo(path).completeBaseName();
	static const QRegularExpression stamp(QStringLiteral("\\d{1,2}-\\d{2}-\\d{2}_(.+)$"));
	const QRegularExpressionMatch m = stamp.match(base);
	return m.hasMatch() ? m.captured(1).trimmed() : base;
}

Transport &Transport::instance()
{
	static Transport t;
	return t;
}

void Transport::seekSeconds(double s)
{
	const double at = std::max(0.0, s) * static_cast<double>(rate_.load());
	const uint64_t len = length_.load();
	uint64_t f = static_cast<uint64_t>(at);
	if (len && f >= len)
		f = len - 1;
	position_.store(f);
}

double Transport::positionSeconds() const
{
	return static_cast<double>(position_.load()) / static_cast<double>(std::max<uint32_t>(1, rate_.load()));
}

double Transport::lengthSeconds() const
{
	return static_cast<double>(length_.load()) / static_cast<double>(std::max<uint32_t>(1, rate_.load()));
}

void Transport::setLength(uint64_t frames, uint32_t rate)
{
	rate_.store(rate ? rate : 48000u);
	length_.store(frames);
	if (!frames)
		playing_.store(false);
	else if (position_.load() >= frames)
		position_.store(0);
}

void Transport::advance(uint64_t from, uint64_t frames)
{
	if (!playing_.load())
		return;
	const uint64_t len = length_.load();
	uint64_t next = from + frames;
	if (len && next >= len) {
		if (loop_.load()) {
			next %= len;
		} else {
			next = 0;
			playing_.store(false);
		}
	}
	uint64_t expected = from;
	position_.compare_exchange_strong(expected, next, std::memory_order_acq_rel);
}

void readClip(const Clip &clip, uint64_t from, size_t n, uint64_t length, bool loop, float *l, float *r)
{
	const float *a = clip.left.data();
	const float *b = clip.right.empty() ? a : clip.right.data();
	for (size_t i = 0; i < n; ++i) {
		uint64_t at = from + i;
		if (loop && length)
			at %= length;
		if (at < clip.frames) {
			l[i] = a[at];
			r[i] = b[at];
		} else {
			l[i] = r[i] = 0.0f;
		}
	}
}

} // namespace studiomixer::stems
