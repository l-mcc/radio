#include "demod.h"
#include <liquid/liquid.h>
#include <rnnoise.h>
#include <specbleach_denoiser.h>
#include <algorithm>
#include <array>
#include <cmath>

/* ==================================================================================
	demodulators implemented here
================================================================================== */


extern int ssb_bw_low, ssb_bw_high;		// control.cpp: the bandwidth preset (bw command)

namespace {
constexpr float pi = 3.14159265358979323846f;

double dc_gain(unsigned int n, float fc) {		// liquid's kaiser taps aren't normalized
	std::vector<float> h(n);
	liquid_firdes_kaiser(n, fc, 60.0f, 0.0f, h.data());
	double sum = 0.0;
	for (float v : h) sum += v;
	return sum;
}

firdecim_crcf decimator(unsigned int m) {		// kaiser, unity DC gain
	firdecim_crcf f = firdecim_crcf_create_kaiser(m, 8, 60.0f);
	firdecim_crcf_set_scale(f, static_cast<float>(1.0 / dc_gain(2 * m * 8 + 1, 0.5f / m)));
	return f;
}

void decimate(firdecim_crcf f, unsigned int m, IQ &pending, IQ &out) {		// whole groups of m; the remainder waits
	size_t groups = pending.size() / m;
	out.resize(groups);
	if (!groups) return;
	firdecim_crcf_execute_block(f, reinterpret_cast<liquid_float_complex*>(pending.data()), groups,
		reinterpret_cast<liquid_float_complex*>(out.data()));
	pending.erase(pending.begin(), pending.begin() + groups * m);
}

class Narrow : public Demod {		// shared front end for SSB and AM: 500 kS/s -> 100 kS/s, dial to DC, -> final rate
public:
	Narrow(unsigned int decim2, const float &vol) : vol(vol), decim2(decim2) {
		decimation = 4;
		offset = 10000;
		audio_rate = 100000.0 / decim2;
		zooms = {500e3, 100e3, audio_rate};
		fir1 = decimator(5);
		fir2 = decimator(decim2);
		nco = nco_crcf_create(LIQUID_NCO);
		nco_crcf_set_frequency(nco, 2.0f * pi * offset / 500000.0f);
	}
	~Narrow() override {
		firdecim_crcf_destroy(fir1);
		firdecim_crcf_destroy(fir2);
		nco_crcf_destroy(nco);
	}
	void tune(double if_hz) override { nco_crcf_set_frequency(nco, 2.0f * pi * if_hz / 500000.0f); }
protected:
	void front(const IQ &iq) {		// leaves this block's 100k and final-rate streams in iq1, iq2
		pending.insert(pending.end(), iq.begin(), iq.end());
		auto *added = reinterpret_cast<liquid_float_complex*>(pending.data() + pending.size() - iq.size());
		nco_crcf_mix_block_up(nco, added, added, iq.size());
		decimate(fir1, 5, pending, iq1);
		if (nb) blank(iq1);		// before the channel filter and AGC, so a click can't pull the gain down
		pending2.insert(pending2.end(), iq1.begin(), iq1.end());
		decimate(fir2, decim2, pending2, iq2);
	}
	const float &vol;
	unsigned int decim2;
	firdecim_crcf fir1, fir2;
	nco_crcf nco;
	IQ pending, pending2, iq1, iq2;
private:
	void blank(IQ &x) {		// impulse blanker: a sample nb_db over the running power zeroes 160 us before it to 200 us after
		float threshold = std::pow(10.0f, nb_db / 10);
		for (auto &v : x) {
			float p = std::norm(v);
			if (nb_avg <= 0) nb_avg = p;
			if (p > threshold * nb_avg) {
				if (!nb_zero) ++nb_pulses;		// a hit inside the current blank is the same pulse
				nb_zero = nb_delay + nb_post + 1;
				++nb_run;
				if (nb_run > nb_max) nb_avg = p, nb_run = 0;		// too long for a click: a signal arrived, take its level
			} else {
				nb_run = 0;
				nb_avg += nb_alpha * (p - nb_avg);
			}
			std::complex<float> out = nb_line[nb_pos];		// nb_delay samples late, so the blank can start before the hit
			nb_line[nb_pos] = v;
			nb_pos = (nb_pos + 1) % nb_delay;
			v = nb_zero > 0 ? std::complex<float>() : out;
			if (nb_zero > 0) --nb_zero;
		}
	}
	static constexpr int nb_delay = 16, nb_post = 20, nb_max = 300;		// 100 kS/s: 160 us, 200 us, 3 ms
	const float nb_alpha = 1.0f - std::exp(-1.0f / (100000.0f * 0.01f));		// 10 ms running power
	std::array<std::complex<float>, nb_delay> nb_line{};
	int nb_pos = 0, nb_zero = 0, nb_run = 0;
	float nb_avg = 0;
};

class Ssb : public Narrow {
public:
	Ssb(bool usb, const float &vol) : Narrow(10, vol), usb(usb) {
		name = "SSB Radio";
		design();
	}
	~Ssb() override { firfilt_cccf_destroy(voice); }
	bool set_mode(const std::string &m) override {
		if (m != "lsb" && m != "usb") return false;
		usb = m == "usb";		// sideband flip: same filter, mirrored
		design();
		return true;
	}
	void process(const IQ &iq, std::vector<float> &audio) override {
		if (ssb_bw_low != low || ssb_bw_high != high) design();
		front(iq);
		audio.resize(iq2.size());
		for (size_t i = 0; i < iq2.size(); ++i) {
			firfilt_cccf_push(voice, static_cast<liquid_float_complex>(iq2[i]));
			liquid_float_complex y;
			firfilt_cccf_execute(voice, &y);
			audio[i] = std::real(y);
			channel_power += 0.5 * std::norm(y);
		}
		channel_count += iq2.size();
		for (float &sample : audio) {
			float hp = hp_alpha * (hp_output + sample - hp_previous);
			hp_previous = sample;
			hp_output = hp;
			float mag = std::fabs(hp);
			int k = std::clamp(agc, 0, 3);
			if (!k) {		// off: the gain stays where it was
			} else if (mag > agc_env) {
				agc_env += agc_attack * (mag - agc_env);
				agc_hang = agc_hangs[k];
			} else if (agc_hang > 0) {
				--agc_hang;
			} else {
				agc_env += agc_releases[k] * (mag - agc_env);
			}
			float gain = std::clamp(agc_target / std::max(agc_env, 1e-9f), agc_min_gain, agc_max_gain);
			sample = hp * gain;
		}
		finish(audio, vol);
	}
private:
	void design() {		// one-sided bandpass, low..high Hz, on the chosen side of DC
		low = ssb_bw_low;
		high = ssb_bw_high;
		std::vector<float> lp(taps);
		liquid_firdes_kaiser(taps, 0.5f * (high - low) / audio_rate, 60.0f, 0.0f, lp.data());
		float lp_sum = 0.0f;
		for (float v : lp) lp_sum += v;
		std::vector<std::complex<float>> bp(taps);
		float f0 = (usb ? 0.5f : -0.5f) * (high + low) / audio_rate;
		for (size_t n = 0; n < bp.size(); ++n)
			bp[n] = lp[n] / lp_sum * std::polar(1.0f, 2.0f * pi * f0 * (n - (taps - 1) / 2.0f));
		auto *h = reinterpret_cast<liquid_float_complex*>(bp.data());
		voice = voice ? firfilt_cccf_recreate(voice, h, bp.size()) : firfilt_cccf_create(h, bp.size());
	}

	static constexpr size_t taps = 121;
	static constexpr float agc_target = 0.5f;		// output peak level before volume
	static constexpr float agc_min_gain = 0.1f;
	static constexpr float agc_max_gain = 500.0f;		// caps how far noise is raised between signals
	static constexpr float hp_alpha = 0.95213f;		// ~80 Hz, below the lowest filter edge
	const float agc_attack = 1.0f - std::exp(-1.0f / (audio_rate * 0.002f));		// 2 ms
	float release(float s) const { return 1.0f - std::exp(-1.0f / (audio_rate * s)); }
	const std::array<float, 4> agc_releases = {0.0f, release(2.0f), release(0.5f), release(0.1f)};		// off, slow 2 s, mid 500 ms, fast 100 ms
	const std::array<int, 4> agc_hangs = {0, static_cast<int>(audio_rate * 1.0f), static_cast<int>(audio_rate * 0.5f), 0};		// held this long before releasing: slow 1 s, mid 500 ms, fast none
	bool usb;
	int low = 0, high = 0;
	firfilt_cccf voice = nullptr;
	float hp_previous = 0, hp_output = 0, agc_env = agc_target / agc_max_gain;
	int agc_hang = 0;
};

class Am : public Narrow {
public:
	explicit Am(const float &vol) : Narrow(5, vol) {
		name = "AM Radio";
		filter = firfilt_crcf_create_kaiser(taps, cutoff, 60.0f, 0.0f);
		firfilt_crcf_set_scale(filter, static_cast<float>(1.0 / dc_gain(taps, cutoff)));
	}
	~Am() override { firfilt_crcf_destroy(filter); }
	void process(const IQ &iq, std::vector<float> &audio) override {
		front(iq);
		audio.resize(iq2.size());
		for (size_t i = 0; i < iq2.size(); ++i) {
			firfilt_crcf_push(filter, static_cast<liquid_float_complex>(iq2[i]));
			liquid_float_complex y;
			firfilt_crcf_execute(filter, &y);
			audio[i] = std::abs(static_cast<std::complex<float>>(y));
			channel_power += 0.5 * std::norm(y);		// signal meter, as SSB
		}
		channel_count += iq2.size();
		for (float &sample : audio) {
			dc += 0.0025f * (sample - dc);		// carrier level, ~20 ms
			sample = (sample - dc) / std::max(dc, carrier_floor) * am_gain;
		}
		finish(audio, vol);
	}
private:
	static constexpr unsigned int taps = 81;
	static constexpr float cutoff = 5000.0f / 20000.0f;
	static constexpr float am_gain = 4.0f;
	static constexpr float carrier_floor = 1e-3f;		// limits gain on weak signals and empty channels
	firfilt_crcf filter;
	float dc = 0;
};

class Nbfm : public Narrow {		// voice FM (NOAA, repeaters, 2 m packet): 20 kS/s, +-8 kHz channel, discriminator for 5 kHz deviation, 3 kHz voice low-pass
public:
	explicit Nbfm(const float &vol) : Narrow(5, vol) {
		name = "NBFM Radio";
		channel = firfilt_crcf_create_kaiser(taps, ch_cut, 60.0f, 0.0f);
		firfilt_crcf_set_scale(channel, static_cast<float>(1.0 / dc_gain(taps, ch_cut)));
		dem = freqdem_create(deviation / audio_rate);		// full deviation -> +-1
		voice = firfilt_rrrf_create_kaiser(taps, voice_cut, 60.0f, 0.0f);
		firfilt_rrrf_set_scale(voice, static_cast<float>(1.0 / dc_gain(taps, voice_cut)));
	}
	~Nbfm() override {
		firfilt_crcf_destroy(channel);
		freqdem_destroy(dem);
		firfilt_rrrf_destroy(voice);
	}
	void process(const IQ &iq, std::vector<float> &audio) override {
		front(iq);
		audio.resize(iq2.size());
		for (size_t i = 0; i < iq2.size(); ++i) {
			firfilt_crcf_push(channel, static_cast<liquid_float_complex>(iq2[i]));
			liquid_float_complex y;
			firfilt_crcf_execute(channel, &y);
			channel_power += 0.5 * std::norm(y);		// signal meter: the channel before the discriminator
			float f;
			freqdem_demodulate(dem, y, &f);
			firfilt_rrrf_push(voice, f);
			firfilt_rrrf_execute(voice, &audio[i]);		// the discriminator's hiss rises with frequency: cut it above the voice
		}
		channel_count += iq2.size();
		for (float &sample : audio) {
			dc += 0.001f * (sample - dc);		// a channel off the dial shows up as DC
			sample = sample - dc;
		}
		finish(audio, vol);
	}
private:
	static constexpr unsigned int taps = 81;
	static constexpr float ch_cut = 8000.0f / 20000.0f;
	static constexpr float voice_cut = 3000.0f / 20000.0f;
	static constexpr float deviation = 5000.0f;
	firfilt_crcf channel;
	freqdem dem;
	firfilt_rrrf voice;
	float dc = 0;
};

class Wbfm : public Demod {		// 1 MS/s, dial to DC, 401-tap 100 kHz LPF -> 250 kS/s, discriminator, 75 us de-emphasis, 24 kHz
public:
	explicit Wbfm(const float &vol) : vol(vol) {
		decimation = 2;
		offset = 150000;
		audio_rate = 24000;
		zooms = {1e6, quad_rate};
		name = "FM Radio";
		std::vector<float> taps(401);
		liquid_firdes_kaiser(taps.size(), 100000.0f / 1e6f, 60.0f, 0.0f, taps.data());
		float sum = 0.0f;
		for (float v : taps) sum += v;
		for (float &v : taps) v /= sum;
		lpf = firdecim_crcf_create(decim, taps.data(), taps.size());
		dem = freqdem_create(75000.0f / quad_rate);
		resampler = msresamp_rrrf_create(audio_rate / quad_rate, 60.0f);
		nco = nco_crcf_create(LIQUID_NCO);
		nco_crcf_set_frequency(nco, 2.0f * pi * offset / 1e6f);
	}
	~Wbfm() override {
		msresamp_rrrf_destroy(resampler);
		freqdem_destroy(dem);
		firdecim_crcf_destroy(lpf);
		nco_crcf_destroy(nco);
	}
	void tune(double if_hz) override { nco_crcf_set_frequency(nco, 2.0f * pi * if_hz / 1e6f); }
	void process(const IQ &iq, std::vector<float> &audio) override {
		pending.insert(pending.end(), iq.begin(), iq.end());
		auto *added = reinterpret_cast<liquid_float_complex*>(pending.data() + pending.size() - iq.size());
		nco_crcf_mix_block_up(nco, added, added, iq.size());
		decimate(lpf, decim, pending, channel);
		for (auto &x : channel) channel_power += 0.5 * std::norm(x);		// signal meter: the 200 kHz channel before the discriminator
		channel_count += channel.size();
		demodulated.resize(channel.size());
		if (!channel.empty())
			freqdem_demodulate_block(dem, reinterpret_cast<liquid_float_complex*>(channel.data()), channel.size(), demodulated.data());
		for (float &sample : demodulated) {
			deemph += alpha * (sample - deemph);
			sample = deemph;
		}
		audio.resize(static_cast<size_t>(std::ceil(1.0f + 2.0f * (audio_rate / quad_rate) * channel.size())) + 64);		// resampler output varies per block
		unsigned int produced = 0;
		msresamp_rrrf_execute(resampler, demodulated.data(), demodulated.size(), audio.data(), &produced);
		audio.resize(produced);
		for (float &sample : audio) {
			dc += 0.001f * (sample - dc);
			sample = sample - dc;
		}
		finish(audio, vol, false, false);		// no RNNoise on broadcast FM: it chops up music
	}
private:
	static constexpr unsigned int decim = 4;
	static constexpr float quad_rate = 250000.0f;
	const float alpha = 1.0f - std::exp(-1.0f / (quad_rate * 75e-6f));
	const float &vol;
	firdecim_crcf lpf;
	freqdem dem;
	msresamp_rrrf resampler;
	nco_crcf nco;
	IQ pending, channel;
	std::vector<float> demodulated;
	float deemph = 0, dc = 0;
};
}

// ---------------------------------------------------------
//
// ---------------------------------------------------------

class Denoise {		// noise reduction on the audio, in place; the length may vary a little per call, the rate doesn't
	public:
		virtual ~Denoise() = default;
		virtual void run(std::vector<float> &audio, int db) = 0;		// db: the most reduction, for the kinds that take one
};		// class Denoise

// ---------------------------------------------------------
//
// ---------------------------------------------------------

class Rnn : public Denoise {		// RNNoise (speech-trained noise suppression) only runs at 48 kHz in 480-sample (10 ms) frames: up to 48 kHz, frames, back down
	public:
		explicit Rnn(double rate) : r_up(48000.0f / rate), r_down(rate / 48000.0f),
			up(msresamp_rrrf_create(r_up, 60.0f)), down(msresamp_rrrf_create(r_down, 60.0f)), st(rnnoise_create(nullptr)) {}
		~Rnn() override {
			msresamp_rrrf_destroy(up);
			msresamp_rrrf_destroy(down);
			rnnoise_destroy(st);
		}
		void run(std::vector<float> &audio, int) override {		// whole frames only, so the length varies a little
			size_t n0 = in48.size();
			unsigned int k = 0;
			in48.resize(n0 + static_cast<size_t>(audio.size() * r_up) + 64);
			msresamp_rrrf_execute(up, audio.data(), audio.size(), in48.data() + n0, &k);
			in48.resize(n0 + k);
			size_t frames = in48.size() / frame;
			out48.resize(frames * frame);
			for (size_t f = 0; f < frames; ++f) {
				for (size_t i = 0; i < frame; ++i) x[i] = in48[f * frame + i] * 32768.0f;		// it wants 16-bit sample values
				rnnoise_process_frame(st, y.data(), x.data());
				for (size_t i = 0; i < frame; ++i) out48[f * frame + i] = y[i] / 32768.0f;
			}
			in48.erase(in48.begin(), in48.begin() + frames * frame);		// the partial frame waits for the next block
			audio.resize(static_cast<size_t>(out48.size() * r_down) + 64);
			msresamp_rrrf_execute(down, out48.data(), out48.size(), audio.data(), &k);
			audio.resize(k);
		}

	private:
		static constexpr size_t frame = 480;
		float r_up, r_down;
		msresamp_rrrf up, down;
		DenoiseState *st;
		std::vector<float> in48, out48;
		std::array<float, frame> x{}, y{};
};		// class Rnn

// ---------------------------------------------------------
//
// ---------------------------------------------------------

class Bleach : public Denoise {		// libspecbleach: spectral subtraction under a running noise-floor estimate, no speech model; at the audio rate, 25.6 ms frames (that much delay)
	public:
		explicit Bleach(double rate) : st(specbleach_denoiser_initialize(static_cast<uint32_t>(rate), 25.6f, SPECBLEACH_INIT_LOW_LATENCY)),
			p(specbleach_denoiser_get_default_parameters()) {
			p.adaptive_noise = true;		// keeps learning the noise floor; no noise-only stretch to capture first
		}
		~Bleach() override { specbleach_denoiser_free(st); }
		void run(std::vector<float> &audio, int db) override {
			if (db != loaded) {
				float gain = std::pow(10.0f, -db / 20.0f);
				p.reduction_gain = gain;		// broadband noise floor
				p.tonal_reduction_gain = gain;		// steady tones (carriers) get the same, not more
				specbleach_denoiser_load_parameters(st, &p, sizeof p);
				loaded = db;
			}
			if (!audio.empty()) specbleach_denoiser_process(st, static_cast<uint32_t>(audio.size()), audio.data(), audio.data());		// a failed initialize leaves st null: then it does nothing
		}

	private:
		specbleach_denoiser *st;
		SpecbleachDenoiserParameters p;
		int loaded = -1;
};		// class Bleach

// ---------------------------------------------------------
//
// ---------------------------------------------------------

class Emnr : public Denoise {		// Ephraim-Malah log-spectral-amplitude gain under Martin's minimum-statistics noise estimate (the pair WDSP's EMNR / NR2 uses); ~25 ms frames at 75% overlap, that much delay
	public:
		explicit Emnr(double rate) {
			while (n < 0.0256 * rate) n *= 2;		// 256 at 10 kHz, 512 at 20 kHz: hop 6.4 ms either way
			hop = n / 4;
			bins = n / 2 + 1;
			w.resize(n);
			for (size_t i = 0; i < n; ++i) w[i] = std::sqrt(0.5f - 0.5f * std::cos(2 * pi * i / n));		// sqrt-Hann in and out: Hann at 75% overlap sums to 2
			in.assign(n, 0.0f);
			ola.assign(n, 0.0f);
			buf.resize(n);
			spec.resize(n);
			fwd = fft_create_plan(n, reinterpret_cast<liquid_float_complex*>(buf.data()), reinterpret_cast<liquid_float_complex*>(spec.data()), LIQUID_FFT_FORWARD, 0);
			inv = fft_create_plan(n, reinterpret_cast<liquid_float_complex*>(spec.data()), reinterpret_cast<liquid_float_complex*>(buf.data()), LIQUID_FFT_BACKWARD, 0);
			for (auto *v : {&y2, &p, &pbar, &p2bar, &sig2, &actmin, &actsub, &pmin, &a2, &bd, &bv})
				v->assign(bins, 0.0f);
			lmin.assign(bins, 0);
			store.assign(u * bins, big);
			float t = static_cast<float>(hop / rate);		// frame step, s
			amax = std::pow(0.96f, t / 0.010f);		// Martin's 0.96 / 0.3 are per 10 ms
			amin = std::pow(0.3f, t / 0.010f);
		}
		~Emnr() override {
			fft_destroy_plan(fwd);
			fft_destroy_plan(inv);
		}
		void run(std::vector<float> &audio, int db) override {		// whole hops only, so the length varies a little
			gmin = std::pow(10.0f, -db / 20.0f);
			pending.insert(pending.end(), audio.begin(), audio.end());
			size_t hops = pending.size() / hop;
			audio.resize(hops * hop);
			for (size_t h = 0; h < hops; ++h) {
				std::copy(in.begin() + hop, in.end(), in.begin());
				std::copy(pending.begin() + h * hop, pending.begin() + (h + 1) * hop, in.end() - hop);
				frame();
				std::copy(ola.begin(), ola.begin() + hop, audio.begin() + h * hop);
				std::copy(ola.begin() + hop, ola.end(), ola.begin());
				std::fill(ola.end() - hop, ola.end(), 0.0f);
			}
			pending.erase(pending.begin(), pending.begin() + hops * hop);
		}

	private:
		void frame() {
			for (size_t i = 0; i < n; ++i) buf[i] = in[i] * w[i];
			fft_execute(fwd);
			for (size_t k = 0; k < bins; ++k) y2[k] = std::norm(spec[k]) + 1e-12f;
			noise();
			for (size_t k = 0; k < bins; ++k) {
				float gamma = std::min(y2[k] / sig2[k], 1000.0f);		// a posteriori SNR
				float xi = dd * a2[k] / sig2[k] + (1 - dd) * std::max(gamma - 1, 0.0f);		// a priori SNR, decision-directed
				xi = std::max(xi, ximin);
				float v = xi * gamma / (1 + xi);
				float g = xi / (1 + xi) * std::exp(0.5f * e1(v));		// log-spectral amplitude estimator
				g = std::clamp(g, gmin, 1.0f);
				a2[k] = g * g * y2[k];		// this frame's speech power, for next frame's xi
				spec[k] *= g;
				if (k && k < n - k) spec[n - k] *= g;		// the mirror half: keeps the output real
			}
			fft_execute(inv);
			float scale = 0.5f / n;		// liquid's inverse isn't normalized; 0.5 for the overlap
			for (size_t i = 0; i < n; ++i) ola[i] += buf[i].real() * w[i] * scale;
		}
		void noise() {		// Martin 2001: optimally smoothed periodogram, bias-corrected minimum over d = u*v frames, tracked in u subwindows of v
			if (first) {
				p = sig2 = pbar = y2;
				for (size_t k = 0; k < bins; ++k) p2bar[k] = y2[k] * y2[k];
				std::fill(actmin.begin(), actmin.end(), big);
				std::fill(actsub.begin(), actsub.end(), big);
				std::fill(pmin.begin(), pmin.end(), big);
				first = false;
			}
			float sp = 0, sy = 0;
			for (size_t k = 0; k < bins; ++k) {
				sp += p[k];
				sy += y2[k];
			}
			float r = sp / sy - 1;
			ac = 0.7f * ac + 0.3f * std::max(1 / (1 + r * r), 0.7f);		// pulls the smoothing back when P lags the input overall
			float qmean = 0;
			for (size_t k = 0; k < bins; ++k) {
				float q = p[k] / sig2[k] - 1;
				float a = std::max(amax * ac / (1 + q * q), amin);		// less smoothing where P is far from the noise (speech)
				p[k] = a * p[k] + (1 - a) * y2[k];
				float b = std::min(a * a, 0.8f);
				pbar[k] = b * pbar[k] + (1 - b) * p[k];
				p2bar[k] = b * p2bar[k] + (1 - b) * p[k] * p[k];
				float qinv = std::clamp((p2bar[k] - pbar[k] * pbar[k]) / (2 * sig2[k] * sig2[k]), 1e-6f, 0.5f);		// 1 / equivalent degrees of freedom
				qmean += qinv;
				float qd = (1 / qinv - 2 * md) / (1 - md);
				float qv = (1 / qinv - 2 * mv) / (1 - mv);
				bd[k] = 1 + (d - 1) * 2 / qd;		// bias of a minimum over d frames
				bv[k] = 1 + (v - 1) * 2 / qv;		// and over one subwindow
			}
			qmean /= bins;
			float bc = 1 + 2.12f * std::sqrt(qmean);
			float slope = qmean < 0.03f ? 8.0f : qmean < 0.05f ? 4.0f : qmean < 0.06f ? 2.0f : 1.2f;		// how far the noise may rise in one subwindow
			++subwc;
			for (size_t k = 0; k < bins; ++k) {
				float pb = p[k] * bc;
				bool kmod = pb * bd[k] < actmin[k];
				if (kmod) {
					actmin[k] = pb * bd[k];
					actsub[k] = pb * bv[k];
				}
				if (subwc == v) {
					if (kmod) lmin[k] = 0;
					store[slot * bins + k] = actmin[k];
					float m = big;
					for (size_t j = 0; j < u; ++j) m = std::min(m, store[j * bins + k]);
					pmin[k] = m;
					if (lmin[k] && actsub[k] < slope * pmin[k] && actsub[k] > pmin[k]) {		// a rise in the noise: jump to it rather than wait a whole window
						pmin[k] = actsub[k];
						for (size_t j = 0; j < u; ++j) store[j * bins + k] = pmin[k];
					}
					lmin[k] = 0;
					actmin[k] = actsub[k] = big;
					sig2[k] = pmin[k];
				} else {
					if (subwc > 1 && kmod) lmin[k] = 1;
					pmin[k] = std::min(actsub[k], pmin[k]);
					sig2[k] = pmin[k];
				}
			}
			if (subwc == v) {
				subwc = 0;
				slot = (slot + 1) % u;
			}
		}
		static float e1(float x) {		// exponential integral E1, Abramowitz & Stegun 5.1.53 / 5.1.56
			if (x < 1e-8f) x = 1e-8f;
			if (x <= 1)
				return -std::log(x) - 0.57721566f + x * (0.99999193f + x * (-0.24991055f + x * (0.05519968f + x * (-0.00976004f + x * 0.00107857f))));
			if (x > 30) return 0.0f;
			return std::exp(-x) / x * (x * x + 2.334733f * x + 0.250621f) / (x * x + 3.330657f * x + 1.681534f);
		}

		static constexpr float big = 1e30f;
		static constexpr size_t u = 8, v = 20, d = u * v;		// 160 frames = about 1 s of minimum search
		static constexpr float md = 0.91f, mv = 0.705f;		// Martin's M(D) at d = 160 and v = 20
		static constexpr float dd = 0.98f;		// decision-directed weight
		static constexpr float ximin = 0.003f;		// -25 dB: the a priori SNR floor, keeps musical noise down
		size_t n = 64, hop, bins;
		std::vector<float> w, in, ola, pending;
		std::vector<std::complex<float>> buf, spec;
		fftplan fwd, inv;
		std::vector<float> y2, p, pbar, p2bar, sig2, actmin, actsub, pmin, a2, store, bd, bv;
		std::vector<char> lmin;
		float amax, amin, ac = 1, gmin = 0.3f;
		size_t subwc = 0, slot = 0;
		bool first = true;
};		// class Emnr

Demod::~Demod() = default;		// here, where Denoise is complete

void Demod::finish(std::vector<float> &audio, float vol, bool limit, bool denoise) {
	if (tap) {
		lim.run(audio, clean, audio_rate);
	}
	int kind = nr && denoise ? nr_kind : -1;		// -1: none
	if (kind != den_kind) {
		den.reset();
		if (kind == 0) den = std::make_unique<Rnn>(audio_rate);
		if (kind == 1) den = std::make_unique<Bleach>(audio_rate);
		if (kind == 2) den = std::make_unique<Emnr>(audio_rate);
		den_kind = kind;
	}
	if (den) den->run(audio, nr_db);
	for (float &s : audio) s = limit ? std::clamp(s * vol, -0.9f, 0.9f) : s * vol;
}

std::unique_ptr<Demod> make_demod(const std::string &mode, const float &vol) {
	if (mode == "lsb" || mode == "usb") return std::make_unique<Ssb>(mode == "usb", vol);
	if (mode == "am") return std::make_unique<Am>(vol);
	if (mode == "nbfm") return std::make_unique<Nbfm>(vol);
	if (mode == "wbfm") return std::make_unique<Wbfm>(vol);
	return nullptr;
}
