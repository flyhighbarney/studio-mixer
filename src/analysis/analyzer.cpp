/*
Studio Mixer: the Analyzer (see analyzer.hpp).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "analyzer.hpp"

#include "../console/console.hpp"

#include <obs.h>
#include <util/platform.h>

#include <cstdio>
#include <string>

#include <QCoreApplication>
#include <QHash>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <complex>
#include <deque>
#include <limits>
#include <memory>

namespace studiomixer::analysis {

using console::Console;
using console::StripState;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kFft = 8192;           /* 5.9 Hz bins at 48 kHz */
constexpr int kTickMs = 100;         /* loudness and taps */
constexpr int kFftEvery = 2;         /* a spectrum every 200 ms */
constexpr int kIdleTicks = 100;      /* 10 s without a request: stop */
constexpr double kGateLufs = -50.0;  /* playing, for "active" and the long average */
constexpr double kSpectrumTau = 1.0; /* seconds, the "spectrum" average */
constexpr double kFloorDb = -120.0;
constexpr size_t kMomentaryBlocks = 4; /* 400 ms of 100 ms blocks */
constexpr size_t kShortBlocks = 30;    /* 3 s */
constexpr size_t kPeakBlocks = 10;     /* 1 s */

double toDb(double power)
{
	return power > 1e-12 ? 10.0 * std::log10(power) : kFloorDb;
}

/* Transposed direct form II, one state per channel. */
struct Biquad {
	double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
	double z1[2] = {0, 0}, z2[2] = {0, 0};
	double run(int ch, double x)
	{
		const double y = b0 * x + z1[ch];
		z1[ch] = b1 * x - a1 * y + z2[ch];
		z2[ch] = b2 * x - a2 * y;
		return y;
	}
};

/* ITU-R BS.1770 K-weighting at any sample rate, from its analogue
   prototype (the two stages' published f0, gain and Q). */
void kWeighting(double rate, Biquad &shelf, Biquad &highPass)
{
	{
		const double f0 = 1681.974450955533, gainDb = 3.999843853973347, q = 0.7071752369554196;
		const double k = std::tan(kPi * f0 / rate);
		const double vh = std::pow(10.0, gainDb / 20.0);
		const double vb = std::pow(vh, 0.4996667741545416);
		const double a0 = 1.0 + k / q + k * k;
		shelf.b0 = (vh + vb * k / q + k * k) / a0;
		shelf.b1 = 2.0 * (k * k - vh) / a0;
		shelf.b2 = (vh - vb * k / q + k * k) / a0;
		shelf.a1 = 2.0 * (k * k - 1.0) / a0;
		shelf.a2 = (1.0 - k / q + k * k) / a0;
	}
	{
		const double f0 = 38.13547087602444, q = 0.5003270373238773;
		const double k = std::tan(kPi * f0 / rate);
		const double a0 = 1.0 + k / q + k * k;
		highPass.b0 = 1.0;
		highPass.b1 = -2.0;
		highPass.b2 = 1.0;
		highPass.a1 = 2.0 * (k * k - 1.0) / a0;
		highPass.a2 = (1.0 - k / q + k * k) / a0;
	}
}

/* Radix-2, in place, size kFft. */
class Fft {
public:
	Fft() : rev_(kFft), twiddle_(kFft / 2), window_(kFft)
	{
		int bits = 0;
		while ((1 << bits) < kFft)
			++bits;
		for (int i = 0; i < kFft; ++i) {
			int r = 0;
			for (int b = 0; b < bits; ++b)
				if (i & (1 << b))
					r |= 1 << (bits - 1 - b);
			rev_[static_cast<size_t>(i)] = r;
		}
		for (int i = 0; i < kFft / 2; ++i)
			twiddle_[static_cast<size_t>(i)] = std::polar(1.0, -2.0 * kPi * i / kFft);
		for (int i = 0; i < kFft; ++i) {
			const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / kFft); /* Hann */
			window_[static_cast<size_t>(i)] = w;
			windowPower_ += w * w;
		}
	}
	void run(std::vector<std::complex<double>> &x) const
	{
		for (int i = 0; i < kFft; ++i) {
			const int r = rev_[static_cast<size_t>(i)];
			if (r > i)
				std::swap(x[static_cast<size_t>(i)], x[static_cast<size_t>(r)]);
		}
		for (int len = 2; len <= kFft; len <<= 1) {
			const int half = len / 2, step = kFft / len;
			for (int i = 0; i < kFft; i += len)
				for (int j = 0; j < half; ++j) {
					const std::complex<double> t =
						twiddle_[static_cast<size_t>(j * step)] * x[static_cast<size_t>(i + j + half)];
					x[static_cast<size_t>(i + j + half)] = x[static_cast<size_t>(i + j)] - t;
					x[static_cast<size_t>(i + j)] += t;
				}
		}
	}
	double window(int i) const { return window_[static_cast<size_t>(i)]; }
	double windowPower() const { return windowPower_; }

private:
	std::vector<int> rev_;
	std::vector<std::complex<double>> twiddle_;
	std::vector<double> window_;
	double windowPower_ = 0;
};

struct TrackState {
	std::weak_ptr<StripState> strip; /* the strip this was measured on */
	bool started = false;
	uint64_t read = 0;
	Biquad shelf, highPass;
	size_t blockLen = 4800;
	size_t blockFill = 0;
	double blockSum = 0;
	float blockPeak = 0;
	std::deque<double> blocks; /* K-weighted mean square of each 100 ms */
	std::deque<float> peaks;
	double momentary = kFloorDb, shortTerm = kFloorDb;
	std::vector<double> spectrum; /* band power, smoothed */
	std::vector<double> longSum;  /* band power x seconds, while active */
	double longSeconds = 0;
	bool active = false;
	std::vector<float> cap; /* the recorder: interleaved stereo */
};

class Analyzer {
public:
	static Analyzer &instance()
	{
		static Analyzer a;
		return a;
	}

	void touch()
	{
		idle_ = 0;
		if (!timer_) {
			timer_ = new QTimer(QCoreApplication::instance());
			timer_->setInterval(kTickMs);
			QObject::connect(timer_, &QTimer::timeout, [this]() { tick(); });
		}
		if (!timer_->isActive()) {
			for (auto &t : tracks_)
				t.started = false;
			tapping = true;
			timer_->start();
		}
	}

	void resetLong()
	{
		for (auto &t : tracks_) {
			std::fill(t.longSum.begin(), t.longSum.end(), 0.0);
			t.longSeconds = 0;
		}
	}

	void startCapture(double seconds, const char *folder, bool post, bool outs)
	{
		touch();
		capSeconds_ = std::clamp(seconds, 1.0, 60.0);
		capFolder_ = folder ? folder : "";
		capPost_ = post;
		capOuts_ = outs;
		capFiles_.clear();
		for (auto *map : {&tracks_, &post_})
			for (auto &t : *map)
				t.cap.clear();
		capStart_ = os_gettime_ns();
		capState_ = 1;
	}

	void captureState(obs_data_t *out)
	{
		static const char *names[] = {"idle", "recording", "done"};
		obs_data_set_string(out, "state", names[capState_]);
		obs_data_set_double(out, "seconds", capSeconds_);
		obs_data_set_double(out, "recorded",
				    capState_ == 1 ? std::min(capSeconds_, (os_gettime_ns() - capStart_) / 1e9)
						   : (capState_ == 2 ? capSeconds_ : 0.0));
		obs_data_set_bool(out, "post", capPost_);
		obs_data_array_t *list = obs_data_array_create();
		for (const auto &f : capFiles_) {
			obs_data_t *o = obs_data_create();
			obs_data_set_string(o, "id", f.id.toUtf8().constData());
			obs_data_set_string(o, "name", f.name.toUtf8().constData());
			obs_data_set_string(o, "role", f.role.toUtf8().constData());
			obs_data_set_string(o, "path", f.path.c_str());
			if (f.out)
				obs_data_set_bool(o, "out", true);
			obs_data_array_push_back(list, o);
			obs_data_release(o);
		}
		obs_data_set_array(out, "files", list);
		obs_data_array_release(list);
	}

	void stop()
	{
		tapping = false;
		if (timer_)
			timer_->stop();
	}

	void shutdown()
	{
		stop();
		delete timer_;
		timer_ = nullptr;
		tracks_.clear();
	}

	void report(obs_data_t *out)
	{
		const auto &centres = bandCentres();
		obs_data_set_int(out, "rate", static_cast<long long>(rate_));
		obs_data_set_double(out, "gate_lufs", kGateLufs);
		obs_data_array_t *bands = obs_data_array_create();
		for (double c : centres) {
			obs_data_t *v = obs_data_create();
			obs_data_set_double(v, "hz", c);
			obs_data_array_push_back(bands, v);
			obs_data_release(v);
		}
		obs_data_set_array(out, "bands", bands);
		obs_data_array_release(bands);

		Console *c = Console::instance();
		obs_data_array_t *tracks = strips(c->tracks());
		obs_data_set_array(out, "tracks", tracks);
		obs_data_array_release(tracks);
		/* The outs after their racks (what goes to OBS: the Master's loudness
		   for the stream). */
		obs_data_array_t *outs = strips(c->outs());
		obs_data_set_array(out, "outs", outs);
		obs_data_array_release(outs);
	}

private:
	obs_data_array_t *strips(const std::vector<std::unique_ptr<console::Strip>> &strips)
	{
		const auto &centres = bandCentres();
		obs_data_array_t *list = obs_data_array_create();
		for (size_t i = 0; i < strips.size(); ++i) {
			const console::Strip &s = *strips[i];
			obs_data_t *o = obs_data_create();
			obs_data_set_int(o, "index", static_cast<long long>(i));
			obs_data_set_string(o, "id", s.id.toUtf8().constData());
			obs_data_set_string(o, "name", s.name.toUtf8().constData());
			obs_data_set_string(o, "role", s.role.toUtf8().constData());
			auto it = tracks_.find(s.id);
			const TrackState *t = it != tracks_.end() && it->strip.lock() == s.state ? &*it : nullptr;
			obs_data_set_bool(o, "active", t && t->active);
			obs_data_set_double(o, "momentary_lufs", t ? t->momentary : kFloorDb);
			obs_data_set_double(o, "short_lufs", t ? t->shortTerm : kFloorDb);
			float peak = 0;
			if (t)
				for (float p : t->peaks)
					peak = std::max(peak, p);
			obs_data_set_double(o, "peak_db", peak > 0 ? 20.0 * std::log10(peak) : kFloorDb);
			obs_data_array_t *spec = obs_data_array_create();
			obs_data_array_t *lng = obs_data_array_create();
			for (size_t b = 0; b < centres.size(); ++b) {
				obs_data_t *v = obs_data_create();
				obs_data_set_double(v, "db", t && b < t->spectrum.size() ? toDb(t->spectrum[b]) : kFloorDb);
				obs_data_array_push_back(spec, v);
				obs_data_release(v);
				obs_data_t *w = obs_data_create();
				const double avg = t && t->longSeconds > 0 && b < t->longSum.size()
							   ? t->longSum[b] / t->longSeconds
							   : 0.0;
				obs_data_set_double(w, "db", toDb(avg));
				obs_data_array_push_back(lng, w);
				obs_data_release(w);
			}
			obs_data_set_array(o, "spectrum", spec);
			obs_data_set_array(o, "long", lng);
			obs_data_array_release(spec);
			obs_data_array_release(lng);
			obs_data_set_double(o, "long_seconds", t ? t->longSeconds : 0.0);
			/* After the rack, before the fader (tracks only). */
			auto pt = post_.find(s.id);
			if (s.kind == console::Kind::Track) {
				const TrackState *q = pt != post_.end() && pt->strip.lock() == s.state ? &*pt : nullptr;
				obs_data_set_double(o, "post_momentary_lufs", q ? q->momentary : kFloorDb);
				obs_data_set_double(o, "post_short_lufs", q ? q->shortTerm : kFloorDb);
				float pp = 0;
				if (q)
					for (float p : q->peaks)
						pp = std::max(pp, p);
				obs_data_set_double(o, "post_peak_db", pp > 0 ? 20.0 * std::log10(pp) : kFloorDb);
			}
			obs_data_array_push_back(list, o);
			obs_data_release(o);
		}
		return list;
	}

	void tick()
	{
		if (capState_ == 1)
			idle_ = 0; /* the recorder keeps the Analyzer running */
		if (++idle_ > kIdleTicks) {
			stop();
			return;
		}
		Console *c = Console::instance();
		if (!c->running())
			return;
		const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
		if (!rate)
			return;
		if (rate != rate_) {
			rate_ = rate;
			tracks_.clear();
		}
		const bool doFft = ++fftTick_ % kFftEvery == 0;

		QHash<QString, bool> seen;
		for (auto *list : {&c->tracks(), &c->outs()}) {
			for (auto &sp : *list) {
				const console::Strip &s = *sp;
				seen.insert(s.id, true);
				TrackState &t = tracks_[s.id];
				if (t.strip.lock() != s.state) {
					t = TrackState();
					t.strip = s.state;
				}
				const bool isTrack = list == &c->tracks();
				const bool rec = capState_ == 1 && isTrack;
				measure(t, *s.state, doFft, false, (rec && !capPost_) || (capState_ == 1 && !isTrack && capOuts_));
				if (isTrack) {
					TrackState &q = post_[s.id];
					if (q.strip.lock() != s.state) {
						q = TrackState();
						q.strip = s.state;
					}
					measure(q, *s.state, false, true, rec && capPost_);
				}
			}
		}
		for (auto it = tracks_.begin(); it != tracks_.end();)
			it = seen.contains(it.key()) ? std::next(it) : tracks_.erase(it);
		for (auto it = post_.begin(); it != post_.end();)
			it = seen.contains(it.key()) ? std::next(it) : post_.erase(it);
		if (capState_ == 1 && (os_gettime_ns() - capStart_) / 1e9 >= capSeconds_ + 0.2)
			finishCapture(c);
	}

	/* Writes each track's recording as a 32-bit float stereo WAV. */
	void finishCapture(Console *c)
	{
		const std::string folder = capFolder_.empty() ? std::string(".") : capFolder_;
		os_mkdirs(folder.c_str());
		const size_t frames = static_cast<size_t>(capSeconds_ * rate_);
		int n = 0;
		for (auto &sp : c->tracks()) {
			TrackState &t = capPost_ ? post_[sp->id] : tracks_[sp->id];
			std::vector<float> &x = t.cap;
			x.resize(std::min(x.size(), frames * 2) / 2 * 2);
			QString safe = sp->name;
			for (QChar &ch : safe)
				if (!ch.isLetterOrNumber() && ch != QLatin1Char(' ') && ch != QLatin1Char('-'))
					ch = QLatin1Char('_');
			char prefix[8];
			std::snprintf(prefix, sizeof(prefix), "%02d ", ++n);
			const std::string path = folder + "/" + prefix + safe.toUtf8().constData() + ".wav";
			if (writeWav(path, x, rate_))
				capFiles_.push_back({sp->id, sp->name, sp->role, path});
			std::vector<float>().swap(x);
		}
		if (capOuts_)
			for (auto &sp : c->outs()) {
				std::vector<float> &x = tracks_[sp->id].cap;
				x.resize(std::min(x.size(), frames * 2) / 2 * 2);
				QString safe = sp->name;
				for (QChar &ch : safe)
					if (!ch.isLetterOrNumber() && ch != QLatin1Char(' ') && ch != QLatin1Char('-'))
						ch = QLatin1Char('_');
				const std::string path = folder + "/out-" + safe.toUtf8().constData() + ".wav";
				if (writeWav(path, x, rate_))
					capFiles_.push_back({sp->id, sp->name, QString(), path, true});
				std::vector<float>().swap(x);
			}
		capState_ = 2;
	}

	static bool writeWav(const std::string &path, const std::vector<float> &x, uint32_t rate)
	{
		FILE *f = os_fopen(path.c_str(), "wb");
		if (!f)
			return false;
		auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
		auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
		const uint32_t bytes = static_cast<uint32_t>(x.size() * sizeof(float));
		std::fwrite("RIFF", 1, 4, f);
		u32(36 + bytes);
		std::fwrite("WAVEfmt ", 1, 8, f);
		u32(16);
		u16(3); /* IEEE float */
		u16(2);
		u32(rate);
		u32(rate * 8);
		u16(8);
		u16(32);
		std::fwrite("data", 1, 4, f);
		u32(bytes);
		const bool ok = std::fwrite(x.data(), sizeof(float), x.size(), f) == x.size();
		std::fclose(f);
		return ok;
	}

	/* post: read the after-the-rack ring (loudness and peak only). */
	void measure(TrackState &t, StripState &st, bool doFft, bool post = false, bool record = false)
	{
		const size_t capMax = static_cast<size_t>(capSeconds_ * rate_) * 2;
		constexpr uint64_t size = StripState::kTapSize;
		auto &ring = post ? st.postTap : st.tap;
		const uint64_t written = (post ? st.postWritten : st.tapWritten).load(std::memory_order_acquire);
		if (!t.started) {
			kWeighting(rate_, t.shelf, t.highPass);
			t.blockLen = std::max<size_t>(1, rate_ / 10);
			t.read = written;
			t.started = true;
			t.spectrum.assign(bandCentres().size(), 0.0);
			if (t.longSum.size() != bandCentres().size())
				t.longSum.assign(bandCentres().size(), 0.0);
		}
		/* Behind by more than the tap holds: skip what was overwritten. */
		if (written - t.read > size - static_cast<uint64_t>(rate_ / 10))
			t.read = written - (size - rate_ / 10);
		for (uint64_t i = t.read; i < written; ++i) {
			double energy = 0;
			for (int ch = 0; ch < 2; ++ch) {
				const float x = ring[ch][i % size].load(std::memory_order_relaxed);
				if (record && t.cap.size() < capMax)
					t.cap.push_back(x);
				t.blockPeak = std::max(t.blockPeak, std::abs(x));
				const double y = t.highPass.run(ch, t.shelf.run(ch, x));
				energy += y * y;
			}
			t.blockSum += energy;
			if (++t.blockFill >= t.blockLen) {
				t.blocks.push_back(t.blockSum / static_cast<double>(t.blockLen));
				t.peaks.push_back(t.blockPeak);
				while (t.blocks.size() > kShortBlocks)
					t.blocks.pop_front();
				while (t.peaks.size() > kPeakBlocks)
					t.peaks.pop_front();
				t.blockSum = 0;
				t.blockFill = 0;
				t.blockPeak = 0;
			}
		}
		t.read = written;

		auto loudness = [&](size_t n) {
			if (t.blocks.empty())
				return kFloorDb;
			n = std::min(n, t.blocks.size());
			double sum = 0;
			for (size_t i = t.blocks.size() - n; i < t.blocks.size(); ++i)
				sum += t.blocks[i];
			const double ms = sum / static_cast<double>(n);
			return ms > 1e-12 ? -0.691 + 10.0 * std::log10(ms) : kFloorDb;
		};
		t.momentary = loudness(kMomentaryBlocks);
		t.shortTerm = loudness(kShortBlocks);
		t.active = t.momentary > kGateLufs;

		if (post || !doFft || written < static_cast<uint64_t>(kFft))
			return;
		spectrum(t, st, written);
	}

	void spectrum(TrackState &t, StripState &st, uint64_t written)
	{
		constexpr uint64_t size = StripState::kTapSize;
		/* Both channels in one transform: left real, right imaginary. */
		buf_.resize(kFft);
		const uint64_t from = written - kFft;
		for (int i = 0; i < kFft; ++i) {
			const uint64_t at = (from + static_cast<uint64_t>(i)) % size;
			const double w = fft_.window(i);
			buf_[static_cast<size_t>(i)] = {w * st.tap[0][at].load(std::memory_order_relaxed),
							w * st.tap[1][at].load(std::memory_order_relaxed)};
		}
		fft_.run(buf_);
		/* One-sided power spectral density (per Hz), the mean of the two channels. */
		psd_.assign(kFft / 2 + 1, 0.0);
		const double scale = 1.0 / (static_cast<double>(rate_) * fft_.windowPower());
		for (int k = 0; k <= kFft / 2; ++k) {
			const std::complex<double> z = buf_[static_cast<size_t>(k)];
			const std::complex<double> zc = std::conj(buf_[static_cast<size_t>((kFft - k) % kFft)]);
			const std::complex<double> l = 0.5 * (z + zc);
			const std::complex<double> r = std::complex<double>(0, -0.5) * (z - zc);
			const double one = (k == 0 || k == kFft / 2) ? 1.0 : 2.0;
			psd_[static_cast<size_t>(k)] = one * scale * 0.5 * (std::norm(l) + std::norm(r));
		}
		/* Band power: the band's width times its mean density (pink noise
		   reads flat). A band narrower than a bin uses the density at its centre. */
		const double binHz = static_cast<double>(rate_) / kFft;
		const auto &centres = bandCentres();
		const double half = std::pow(2.0, 1.0 / 12.0);
		const double alpha = 1.0 - std::exp(-(kTickMs * kFftEvery / 1000.0) / kSpectrumTau);
		const double dt = kTickMs * kFftEvery / 1000.0;
		for (size_t b = 0; b < centres.size(); ++b) {
			const double lo = centres[b] / half, hi = centres[b] * half;
			double sum = 0;
			int n = 0;
			for (int k = std::max(1, static_cast<int>(std::ceil(lo / binHz)));
			     k <= std::min(kFft / 2, static_cast<int>(std::floor(hi / binHz))); ++k) {
				sum += psd_[static_cast<size_t>(k)];
				++n;
			}
			double density;
			if (n > 0) {
				density = sum / n;
			} else {
				const double pos = centres[b] / binHz;
				const int k0 = std::clamp(static_cast<int>(pos), 0, kFft / 2 - 1);
				const double f = pos - k0;
				density = psd_[static_cast<size_t>(k0)] * (1.0 - f) + psd_[static_cast<size_t>(k0 + 1)] * f;
			}
			const double power = density * (hi - lo);
			t.spectrum[b] += alpha * (power - t.spectrum[b]);
			if (t.active)
				t.longSum[b] += power * dt;
		}
		if (t.active)
			t.longSeconds += dt;
	}

	QTimer *timer_ = nullptr;
	int idle_ = 0;
	int fftTick_ = 0;
	uint32_t rate_ = 0;
	QHash<QString, TrackState> tracks_;
	QHash<QString, TrackState> post_; /* tracks after their racks */
	struct CapFile {
		QString id, name, role;
		std::string path;
		bool out = false;
	};
	int capState_ = 0; /* 0 idle, 1 recording, 2 done */
	double capSeconds_ = 0;
	bool capPost_ = true;
	bool capOuts_ = false;
	std::string capFolder_;
	uint64_t capStart_ = 0;
	std::vector<CapFile> capFiles_;
	Fft fft_;
	std::vector<std::complex<double>> buf_;
	std::vector<double> psd_;
};

} // namespace

const std::vector<double> &bandCentres()
{
	static const std::vector<double> list = [] {
		std::vector<double> v;
		for (int k = -32; k <= 25; ++k)
			v.push_back(1000.0 * std::pow(2.0, k / 6.0));
		return v;
	}();
	return list;
}

void touch()
{
	Analyzer::instance().touch();
}

void resetLong()
{
	Analyzer::instance().resetLong();
}

void report(obs_data_t *out)
{
	Analyzer::instance().report(out);
}

void startCapture(double seconds, const char *folder, bool post, bool outs)
{
	Analyzer::instance().startCapture(seconds, folder, post, outs);
}

void captureState(obs_data_t *out)
{
	Analyzer::instance().captureState(out);
}

void shutdown()
{
	Analyzer::instance().shutdown();
}

} // namespace studiomixer::analysis
