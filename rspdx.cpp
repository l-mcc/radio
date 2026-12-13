#include "rsp.h"
#include "control.h"
#include "audio.h"
#include "waterfall.h"
#include "demod.h"
#include <liquid/liquid.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <memory>
#include <thread>
#include <unistd.h>
#include <sys/resource.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <numeric>
#include <vector>

namespace {
class Resample {		// exact rational resampler (up/down) for the decoder feed: one filter phase per output position, so no phase rounding (liquid's msresamp left copies of every tone 4 kHz away, 60 dB down)
	public:
		Resample(unsigned int up, unsigned int down) : up(up), down(down), taps(up * n), line(n) {
			const double beta = 0.1102 * (80.0 - 8.7), mid = (up * n - 1) / 2.0;		// Kaiser window, 80 dB; low-pass at half the lower of the two rates
			std::vector<double> h(up * n);
			for (unsigned int t = 0; t < up * n; ++t) {
				double u = (t - mid) / std::max(up, down), r = (t - mid) / mid;
				h[t] = (u == 0 ? 1.0 : std::sin(M_PI * u) / (M_PI * u)) * std::cyl_bessel_i(0.0, beta * std::sqrt(std::max(0.0, 1.0 - r * r)));
			}
			for (unsigned int p = 0; p < up; ++p) {		// phase p: every up'th tap from p, unity gain
				double sum = 0;
				for (unsigned int k = 0; k < n; ++k) sum += h[p + k * up];
				for (unsigned int k = 0; k < n; ++k) taps[p * n + k] = static_cast<float>(h[p + k * up] / sum);
			}
		}
		void run(const std::vector<float> &x, std::vector<float> &y) {		// appends to y
			for (float v : x) {
				line[pos] = v;
				for (; phase < up; phase += down) {
					const float *g = &taps[phase * n];
					float acc = 0;
					for (unsigned int k = 0; k < n; ++k) acc += g[k] * line[(pos + n - k) % n];
					y.push_back(acc);
				}
				phase -= up;
				pos = (pos + 1) % n;
			}
		}

	private:
		static constexpr unsigned int n = 32;		// taps per phase
		unsigned int up, down, phase = 0, pos = 0;
		std::vector<float> taps, line;
};		// class Resample

class DigiOut {		// decoder feed: 48 kHz s16le mono over UDP to 127.0.0.1:7355, gqrx's format (direwolf reads udp:7355)
	public:
		explicit DigiOut(double rate) : rs(48000 / std::gcd(48000u, unsigned(std::lround(rate))), unsigned(std::lround(rate)) / std::gcd(48000u, unsigned(std::lround(rate)))) {		// 10 kHz (SSB): 24/5, 20 kHz (AM): 12/5, 24 kHz (WBFM): 2/1
			fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			to.sin_family = AF_INET;
			to.sin_port = htons(7355);
			to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		}
		~DigiOut() {
			if (fd >= 0) close(fd);
		}
		void write(std::vector<float> &x) {
			if (x.empty() || fd < 0) return;
			out.clear();
			rs.run(x, out);
			for (float v : out) pcm.push_back(static_cast<int16_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767)));
			size_t sent = 0;
			for (; pcm.size() - sent >= packet; sent += packet)		// nobody listening is fine: the datagrams just drop
				sendto(fd, pcm.data() + sent, packet * 2, MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&to), sizeof to);
			pcm.erase(pcm.begin(), pcm.begin() + sent);
		}

	private:
		static constexpr size_t packet = 480;		// 10 ms per datagram
		Resample rs;
		int fd = -1;
		sockaddr_in to{};
		std::vector<float> out;
		std::vector<int16_t> pcm;
};		// class DigiOut

class Squelch {		// the speaker's gate: opens when the channel's level (the signal meter, dBFS, over 20 ms) reaches sq_db, closes 2 dB under it after a 300 ms hang; 5 ms fades, so no clicks
	public:
		void run(std::vector<float> &audio, double power, int db, double rate) {		// power: this block's channel power, as the signal meter adds it up
			if (audio.empty()) return;
			double n = static_cast<double>(audio.size());
			level += (1.0 - std::exp(-n / (rate * 0.02))) * (power - level);
			double now = 10.0 * std::log10(std::max(1e-15, level));
			if (!db || now >= db) open = true, hang = rate * 0.3;
			else if ((hang -= n) <= 0 && now < db - 2) open = false;
			float want = open ? 1.0f : 0.0f, step = static_cast<float>(1.0 / (rate * 0.005));
			for (float &v : audio) {
				gain += std::clamp(want - gain, -step, step);
				v *= gain;
			}
		}

	private:
		bool open = true;
		double level = 0, hang = 0;
		float gain = 1;
};		// class Squelch

class Scan {		// band survey from the IQ already flowing: 5 s of averaged spectrum over the part of a band of interest inside the span; noise floor, signals above it, how strong
	public:
		struct Result {
			const char *band;
			double lo_khz, hi_khz;		// the part of the band that was in view
			double floor;		// dBFS/Hz, 20th percentile of the bins
			int sig;		// signals 10 dB or more over the floor (MW: channels with a carrier)
			double busy, snr, top;		// % of bins over that line; median and strongest signal peak over the floor, dB
		};
		Scan() {
			for (int i = 0; i < n; ++i) w[i] = 0.5f - 0.5f * std::cos(2 * float(M_PI) * i / n);
			for (float v : w) w2 += v * v;
			plan = fft_create_plan(n, reinterpret_cast<liquid_float_complex*>(buf.data()), reinterpret_cast<liquid_float_complex*>(spec.data()), LIQUID_FFT_FORWARD, 0);
		}
		~Scan() { fft_destroy_plan(plan); }
		void start() { want = true; }
		static const char *in_view(double rate, double lo_hz) {		// the band of interest a scan would cover now, or null
			double a, z;
			const Band *b = find(rate, lo_hz, a, z);
			return b ? b->name : nullptr;
		}
		bool running() const { return want || need; }
		bool push(const IQ &block, double rate, double lo_hz, Result &r) {		// true when a scan just finished, r filled (r.band null: no band of interest in view)
			if (want || rate != rate0 || lo_hz != lo0) {		// a new scan, or the span moved under it: start over
				if (!want && !need) return false;
				want = false;
				rate0 = rate;
				lo0 = lo_hz;
				if (!pick(rate, lo_hz)) {		// no band of interest in view: done, r.band null
					need = 0;
					r.band = nullptr;
					return true;
				}
				std::fill(acc.begin(), acc.end(), 0.0);
				frames = fill = 0;
				need = static_cast<size_t>(5 * rate);
			}
			if (!need) return false;
			for (const auto &x : block) {
				buf[fill] = x * w[fill];
				if (++fill == n) {
					fft_execute(plan);
					for (int k = 0; k < n; ++k) acc[(k + n / 2) % n] += std::norm(spec[k]);		// DC in the middle
					++frames;
					fill = 0;
				}
			}
			need = need > block.size() ? need - block.size() : 0;
			if (need) return false;
			measure(rate, lo_hz, r);
			return true;
		}

	private:
		struct Band { const char *name; double lo, hi; };
		static constexpr Band bands[] = {{"MW", 530e3, 1700e3}, {"80m", 3.5e6, 4.0e6}, {"40m", 7.0e6, 7.3e6}, {"20m", 14.0e6, 14.35e6}};		// bands of interest, Hz
		static const Band *find(double rate, double lo_hz, double &a, double &z) {		// the band with the most of itself inside the span's flat middle (80%), and that part
			double best = 20e3;		// less than 20 kHz in view isn't worth a number
			const Band *in = nullptr;
			for (const auto &b : bands) {
				double a1 = std::max(b.lo, lo_hz - 0.4 * rate), z1 = std::min(b.hi, lo_hz + 0.4 * rate);
				if (z1 - a1 > best) {
					best = z1 - a1;
					in = &b;
					a = a1;
					z = z1;
				}
			}
			return in;
		}
		bool pick(double rate, double lo_hz) {
			band = find(rate, lo_hz, f0, f1);
			return band != nullptr;
		}
		void measure(double rate, double lo_hz, Result &r) {
			double hz = rate / n, scale = 0.5 / (w2 * rate * frames);		// to dBFS/Hz: the meter's 0.5 |x|^2 spread over the bins
			auto bin = [&](double f) { return static_cast<int>(std::lround((f - lo_hz) / hz)) + n / 2; };
			int k0 = bin(f0), k1 = bin(f1);
			std::vector<float> db(n, -300.0f), sorted;
			for (int k = k0; k <= k1; ++k) {
				if (std::abs(k - n / 2) <= 3) continue;		// the LO's DC spur isn't a signal
				db[k] = static_cast<float>(10 * std::log10(std::max(1e-30, acc[k] * scale)));
				sorted.push_back(db[k]);
			}
			std::sort(sorted.begin(), sorted.end());
			float floor = sorted[sorted.size() / 5], line = floor + 10;
			std::vector<float> peaks;
			int over = 0;
			for (int k = k0; k <= k1; ++k) over += db[k] >= line;
			if (std::string(band->name) == "MW") {		// carriers sit on the 10 kHz channels
				for (double f = std::ceil(f0 / 10e3) * 10e3; f <= f1; f += 10e3) {
					int c = bin(f);
					float p = *std::max_element(db.begin() + std::max(0, c - 2), db.begin() + std::min(n, c + 3));
					if (p >= line) peaks.push_back(p - floor);
				}
			} else {		// runs of bins over the line, gaps under 500 Hz bridged
				int gap = static_cast<int>(500 / hz), last = -1000000;
				for (int k = k0; k <= k1; ++k) {
					if (db[k] < line) continue;
					if (k - last > gap) peaks.push_back(db[k] - floor);
					else peaks.back() = std::max(peaks.back(), db[k] - floor);
					last = k;
				}
			}
			std::vector<float> s = peaks;
			std::sort(s.begin(), s.end());
			r.band = band->name;
			r.lo_khz = f0 / 1e3;
			r.hi_khz = f1 / 1e3;
			r.floor = floor;
			r.sig = static_cast<int>(peaks.size());
			r.busy = 100.0 * over / (k1 - k0 + 1);
			r.snr = s.empty() ? 0 : s[s.size() / 2];
			r.top = s.empty() ? 0 : s.back();
		}

		static constexpr int n = 8192;		// 61 Hz bins at 500 kS/s
		std::array<float, n> w{};
		std::array<std::complex<float>, n> buf{}, spec{};
		std::array<double, n> acc{};
		float w2 = 0;
		fftplan plan;
		const Band *band = nullptr;
		double f0 = 0, f1 = 0, rate0 = 0, lo0 = 0;
		bool want = false;
		size_t need = 0;
		int fill = 0, frames = 0;
};		// class Scan

// ---------------------------------------------------------
//
// ---------------------------------------------------------

const char *const AGC_NAMES[] = {"off", "slow", "mid", "fast"};		// agc_speed 0-3, as the state line says it
const uint64_t IQ_MAX = 1ull << 30;		// bytes: an I/Q recording stops itself here (about 4 minutes at 500 kS/s)

std::string state_json(const Control::State &s) {		// rspdx -n stdout line; same fields as the waterfall page gets, plus ovln, nb, nr, nrk, nrdb, digi, bw, bwc, wf, agc, sq and scan
	std::string mode = s.mode;
	for (auto &ch : mode) ch = toupper(ch);
	char b[512];
	snprintf(b, sizeof b, "{\"type\":\"state\",\"state\":{\"mhz\":%.6f,\"mode\":\"%s\",\"v\":%.2f,\"if\":%d,\"lna\":%d,\"ant\":\"%c\","
		"\"notch\":%d,\"dab\":%d,\"hdr\":%d,\"ovl\":%d,\"ovln\":%llu,\"ref\":%.1f,\"zoom\":%d,\"nb\":%d,\"nr\":%d,\"nrk\":\"%s\",\"nrdb\":%d,\"digi\":%d,\"bw\":%d,\"bwc\":[%d,%d],\"wf\":%d,\"agc\":\"%s\",\"sq\":%d,\"scan\":%d}}", s.mhz, mode.c_str(),
		s.volume, s.if_reduction, s.lna, s.antenna, s.rf_notch, s.dab_notch, s.hdr, s.overload, static_cast<unsigned long long>(s.overload_count),
		s.ref, s.zoom, nb_on ? nb_db : 0, int(nr_on), NR_NAMES[nr_kind], nr_db, int(digi_on), ssb_bw_index, custom_bw_low(), custom_bw_high(), int(wf_on), AGC_NAMES[agc_speed & 3], sq_db, scan_secs);		// ovln: overloads since start, so short ones aren't missed
	return b;
}

// ---------------------------------------------------------
//
// ---------------------------------------------------------

std::string json_text(const std::string &t) {		// a quoted JSON string; bookmark names are user text
	std::string o = "\"";
	for (unsigned char c : t)
		if (c == '"' || c == '\\') o += '\\', o += c;
		else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
		else o += c;
	return o + '"';
}

// ---------------------------------------------------------
//
// ---------------------------------------------------------

std::string bookmarks_json(Control &c) {		// rspdx -n: the whole list, most picked first; an empty name gets its band label
	std::string o = "{\"type\":\"bookmarks\",\"list\":[";
	for (auto &b : c.bookmarks()) {
		char f[96];
		snprintf(f, sizeof f, "{\"hz\":%lld,\"mode\":\"%s\",\"hits\":%d,\"name\":", static_cast<long long>(b.hz), b.mode.c_str(), b.hits);
		o += (o.back() == '[' ? "" : ",") + std::string(f) + json_text(b.name.empty() ? band_name(b.hz / 1e6) : b.name) + "}";
	}
	return o + "]}";
}

// ---------------------------------------------------------
//
// ---------------------------------------------------------

double thread_cpu_seconds() {
	timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

#ifndef SHARE_DIR
#define SHARE_DIR "/usr/local/share/rspdx"		// rspdx.make sets it from PREFIX
#endif

std::string page_dir() {		// waterfall page files: the current directory if it has them (a radio checkout), else the installed copy
	return access("index.html", R_OK) == 0 ? "." : SHARE_DIR;
}
}

volatile std::sig_atomic_t running = 1;
volatile std::sig_atomic_t stopping = 0;

void signal_handler(int) {
	if (stopping) _exit(130);
	running = 0;
}

// ---------------------------------------------------------
//
// ---------------------------------------------------------

int main(int argc, char** argv) {
	auto wall_start = std::chrono::steady_clock::now();
	bool want_wf = false, headless = false;
	for (int i = 1; i < argc; )		// -w: start with the waterfall on; -n: driven by shack.py (stdin commands, stdout JSON)
		if (std::strcmp(argv[i], "-w") == 0 || std::strcmp(argv[i], "-n") == 0) {
			(argv[i][1] == 'w' ? want_wf : headless) = true;
			std::copy(argv + i + 1, argv + argc, argv + i);
			argv[--argc] = nullptr;
		} else ++i;
	bool raw = argc > 2 && std::strcmp(argv[2], "raw") == 0;
	double mhz = argc > 1 ? std::atof(argv[1]) : 7.175;
	std::string mode = argc > 2 && !raw ? argv[2] : "";		// empty: Control picks (last save, saved at mhz, band plan)
	float vol = 0.10f;
	if (argc > 3 || (headless && raw) || (!mode.empty() && !make_demod(mode, vol))) {
		fprintf(stderr, "Usage: rspdx [-w] [-n] [frequency_MHz] [lsb|usb|am|nbfm|wbfm|raw]   (-n and raw both want stdout)\n");
		return 1;
	}

	std::signal(SIGINT, signal_handler);
	std::signal(SIGTERM, signal_handler);		// shack.py stopping rspdx: same clean shutdown as Ctrl-C
	if (headless) std::signal(SIGPIPE, SIG_IGN);		// shack.py gone: writes fail, stdin hits EOF, rspdx quits

	RSP rsp(mhz * 1e6 + 10000);
	if (!rsp.open()) return 1;
	rsp.set_stdout(raw);
	IQQueue queue;
	rsp.set_iq_callback(iq_enqueue, &queue);
	rsp.set_antenna('a');
	rsp.set_gain(50, 5);

	Control control(rsp, vol, mode, mhz * 1e6, 10000);
	if (!control.open(headless ? ":memory:" : "", argc < 2)) return 1;		// no arguments: restore the last s/save, mode included. -n: shack.py keeps the bookmarks (bookmarks.db), settings.db stays untouched
	if (want_wf) wf_on = true;
	mode = control.state().mode;
	auto demod = make_demod(mode, vol);
	if (!demod) {
		fprintf(stderr, "No demodulator for mode %s\n", mode.c_str());
		return 1;
	}
	control.set_offset(demod->offset);
	demod->tune((control.state().rf_mhz - control.state().mhz) * 1e6);
	rsp.set_decimation(demod->decimation);
	if (!raw) fprintf(stderr, "Streaming %s %.6f MHz at %.0f kS/s\n", mode.c_str(), control.state().mhz, demod->rate() / 1e3);

	auto speaker = std::make_unique<Audio>(static_cast<unsigned int>(demod->audio_rate), demod->name);
	if (!speaker->open()) return 1;
	std::unique_ptr<Waterfall> wf;		// created and dropped to follow wf_on (-w, wf command, saved stations); serves index.html, app.js from the current directory

	if (!rsp.start()) return 1;

	if (headless) control.set_ui_active(true);		// shack.py gets notices on stdout, no per-command chatter on stderr
	std::string last_state;
	auto last_out = std::chrono::steady_clock::now();
	auto last_meter = std::chrono::steady_clock::now();
	auto last_report = last_meter;
	IQ iq;
	double last_if_hz = (control.state().rf_mhz - control.state().mhz) * 1e6;
	std::vector<float> audio;
	uint64_t consumed = 0;
	double signal_seconds = 0, dsp_seconds = 0, meter_power = 0;
	uint64_t meter_count = 0;

	Squelch sq;
	Scan scan;		// follows scan_secs / scan_now (scan command)
	Scan::Result sr{};
	bool scan_asked = false;		// a scan command started this one: say so even when there's nothing to scan
	const char *scan_band = nullptr;		// the band of interest in view: a new one gets a scan right away
	auto last_scan = std::chrono::steady_clock::now() - std::chrono::seconds(55);		// the first one about 5 s in
	std::unique_ptr<DigiOut> digi;		// follows digi_on (d key, :digi); not saved
	FILE *iqf = nullptr;		// I/Q recording: follows iq_path (iq command); the blocks as they come from the API, 16-bit I, Q pairs
	std::string iq_open;
	uint64_t iq_count = 0;
	double iq_rate = 0, iq_hz = 0;
	std::vector<int16_t> iq16;
	auto iq_close = [&](const char *why) {		// tells shack.py what the file holds
		if (iqf) fclose(iqf);
		if (headless && (iqf || *why)) {
			printf("{\"type\":\"iq\",\"file\":%s,\"rate\":%.0f,\"hz\":%.0f,\"n\":%llu,\"why\":%s}\n", json_text(iq_open).c_str(), iq_rate, iq_hz, static_cast<unsigned long long>(iq_count), json_text(why).c_str());
			fflush(stdout);
		}
		iqf = nullptr;
		iq_open = iq_path = "";
	};
	auto process = [&](const IQ &block) {
		double t0 = thread_cpu_seconds();
		for (const auto &sample : block) meter_power += 0.5 * std::norm(sample);
		meter_count += block.size();
		double p0 = demod->channel_power;
		uint64_t n0 = demod->channel_count;
		demod->process(block, audio);
		if (demod->channel_count > n0) sq.run(audio, (demod->channel_power - p0) / (demod->channel_count - n0), sq_db, demod->audio_rate);		// after the decoder tap: Digital out stays open
		dsp_seconds += thread_cpu_seconds() - t0;
		if (digi) digi->write(demod->clean);
		consumed += block.size();
		signal_seconds += block.size() / demod->rate();
		speaker->write(audio);
	};

	while (running) {
		if (!control.poll()) break;
		if (headless && control.stdin_closed()) break;		// shack.py closed the pipe or died
		auto s = control.state();
		if (s.mode != mode) {
			if (!demod->set_mode(s.mode)) {		// lsb <-> usb happens in place; anything else gets a new chain
				auto next = make_demod(s.mode, vol);
				if (next->decimation != demod->decimation) rsp.set_decimation(next->decimation);
				demod = std::move(next);
				control.set_offset(demod->offset);
				last_if_hz = 1e99;
				speaker = std::make_unique<Audio>(static_cast<unsigned int>(demod->audio_rate), demod->name);
				speaker->open();
				while (queue.pop(iq)) {}		// old rate, old LO
				if (iqf) iq_close("the mode changed");		// another sample rate
				if (wf) wf->configure(demod->zooms);
				if (digi) digi = std::make_unique<DigiOut>(demod->audio_rate);		// new audio rate
			}
			mode = s.mode;
			s = control.state();
		}
		double if_hz = (s.rf_mhz - s.mhz) * 1e6;
		if (std::abs(if_hz - last_if_hz) >= 0.5) {
			demod->tune(if_hz);
			last_if_hz = if_hz;
		}
		if (queue.pop(iq)) {
			process(iq);
			if (wf) wf->push(iq.data(), iq.size());		// outside the DSP timing so the figure stays comparable
			if (scan.push(iq, demod->rate(), s.rf_mhz * 1e6, sr)) {
				if (!sr.band) {
					const char *why = "Scan: no band of interest in view (MW, 80m, 40m, 20m)";
					if (scan_asked && headless) printf("{\"type\":\"notice\",\"msg\":%s}\n", json_text(why).c_str());
					else if (scan_asked) fprintf(stderr, "%s\n", why);
				} else if (headless) {
					printf("{\"type\":\"scan\",\"band\":\"%s\",\"khz\":[%.0f,%.0f],\"floor\":%.1f,\"sig\":%d,\"busy\":%.1f,\"snr\":%.1f,\"top\":%.1f,\"if\":%d,\"lna\":%d}\n",
						sr.band, sr.lo_khz, sr.hi_khz, sr.floor, sr.sig, sr.busy, sr.snr, sr.top, s.if_reduction, s.lna);
					fflush(stdout);
				} else {
					fprintf(stderr, "Scan %s %.0f-%.0f kHz: floor %.1f dBFS/Hz, %d signals (%.0f%% busy), median %.1f dB, top %.1f dB over it; IF %d dB, LNA %d\n",
						sr.band, sr.lo_khz, sr.hi_khz, sr.floor, sr.sig, sr.busy, sr.snr, sr.top, s.if_reduction, s.lna);
				}
				scan_asked = false;
			}
			if (iqf) {
				iq16.resize(2 * iq.size());
				for (size_t i = 0; i < iq.size(); i++) {		// back to the API's own 16-bit samples
					iq16[2 * i] = static_cast<int16_t>(std::lrint(std::clamp(iq[i].real() * 32768.0f, -32768.0f, 32767.0f)));
					iq16[2 * i + 1] = static_cast<int16_t>(std::lrint(std::clamp(iq[i].imag() * 32768.0f, -32768.0f, 32767.0f)));
				}
				iq_count += iq.size();
				if (fwrite(iq16.data(), sizeof(int16_t), iq16.size(), iqf) != iq16.size()) iq_close(std::strerror(errno));
				else if (iq_count * 4 >= IQ_MAX) iq_close("1 GB");
			}
		} else {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		auto now = std::chrono::steady_clock::now();
		const char *in_view = Scan::in_view(demod->rate(), s.rf_mhz * 1e6);
		bool new_band = in_view != scan_band;
		if (new_band) {
			scan_band = in_view;
			if (!in_view && headless) {		// out of the bands of interest: shack blanks its number
				printf("{\"type\":\"scan\",\"band\":null}\n");
				fflush(stdout);
			}
		}
		if (scan_now || (scan_secs && in_view && new_band) || (scan_secs && !scan.running() && now - last_scan >= std::chrono::seconds(scan_secs))) {
			scan_asked = scan_now;
			scan_now = false;
			scan.start();
			last_scan = now;
		}
		if (digi_on != bool(digi)) digi = digi_on ? std::make_unique<DigiOut>(demod->audio_rate) : nullptr;
		if (iq_path != iq_open) {		// iq command: start, stop, or another file
			std::string want = iq_path;
			if (iqf) iq_close("");
			if (!want.empty()) {
				iq_open = iq_path = want;
				iq_count = 0;
				iq_rate = demod->rate();
				iq_hz = control.state().rf_mhz * 1e6;		// the file's 0 Hz
				iqf = fopen(want.c_str(), "wb");
				if (!iqf) iq_close(std::strerror(errno));
			}
		}
		demod->tap = bool(digi);
		demod->nb = nb_on;
		demod->agc = agc_speed;
		demod->nb_db = nb_db;
		demod->nr = nr_on;
		demod->nr_kind = nr_kind;
		demod->nr_db = nr_db;

		// ----------------------------------------
		// state, notice and bookmark lines to stdout every 50 ms (meter lines every 250 ms, below)
		// read by class Rspdx in shack.py
		// ----------------------------------------

		if (headless && now - last_out >= std::chrono::milliseconds(50)) {
			auto st = state_json(control.state()), note = control.take_notice();
			if (st != last_state) printf("%s\n", (last_state = st).c_str());
			if (!note.empty()) printf("{\"type\":\"notice\",\"msg\":%s}\n", json_text(note).c_str());
			if (control.take_list_request()) printf("%s\n", bookmarks_json(control).c_str());
			fflush(stdout);
			last_out = now;
		}
		if (wf_on != bool(wf)) wf = wf_on ? std::make_unique<Waterfall>(demod->zooms, 8700, page_dir()) : nullptr;
		if (wf) wf->poll(control);		// page commands, retunes
		if (now - last_meter >= std::chrono::milliseconds(250)) {
			if (headless && meter_count) {		// ADC (broadband) and signal (passband) in dBFS, blanker pulses/s
				printf("{\"type\":\"meter\",\"adc\":%.1f,\"sig\":%.1f,\"nbr\":%.1f}\n", 10.0 * std::log10(std::max(1e-12, meter_power / meter_count)),
					demod->channel_count ? 10.0 * std::log10(std::max(1e-15, demod->channel_power / demod->channel_count)) : -150.0,
					demod->nb_pulses / std::chrono::duration<double>(now - last_meter).count());
				fflush(stdout);
			}
			demod->nb_pulses = 0;
			meter_power = demod->channel_power = 0;
			meter_count = demod->channel_count = 0;
			last_meter = now;
		}
		if (now - last_report >= std::chrono::seconds(5)) {
			auto qs = queue.stats(true);
			if (!headless)
				fprintf(stderr, "Queue: depth=%zu peak=%zu dropped=%llu\n", qs.depth, qs.peak, (unsigned long long)qs.dropped);
			last_report = now;
		}
	}		// while(running)



	double audio_latency = speaker->latency_ms();
	stopping = 1;
	rsp.stop();
	while (queue.pop(iq)) process(iq);
	if (iqf) iq_close("rspdx stopped");
	speaker->flush();
	speaker->close();

	auto qs = queue.stats();
	fprintf(stderr, "Queue: pushed=%llu popped=%llu dropped=%llu peak=%zu depth=%zu\n",
		(unsigned long long)qs.pushed, (unsigned long long)qs.popped, (unsigned long long)qs.dropped, qs.peak, qs.depth);
	fprintf(stderr, "Consumed samples: %llu\n", static_cast<unsigned long long>(consumed));
	if (wf) fprintf(stderr, "Waterfall dropped pushes: %llu\n", static_cast<unsigned long long>(wf->dropped()));
	double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();
	rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	double proc_cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
	fprintf(stderr, "Audio latency: %.0f ms\n", audio_latency);
	fprintf(stderr, "Wall time: %.1f s\n", wall);
	fprintf(stderr, "Process CPU: %.1f%%\n", 100.0 * proc_cpu / wall);		// all threads, incl. RSP driver
	fprintf(stderr, "Main thread CPU: %.1f%%\n", 100.0 * thread_cpu_seconds() / wall);
	if (consumed)
		fprintf(stderr, "DSP: %.2f s CPU, %.2f%% of real time, %.1f ns/sample\n",
			dsp_seconds, 100.0 * dsp_seconds / signal_seconds, 1e9 * dsp_seconds / consumed);
	return 0;
}
