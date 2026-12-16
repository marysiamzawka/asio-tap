#include "capture.h"

#include "log.h"
#include "resampler.h"
#include "sample_convert.h"
#include "wasapi_out.h"

#include <cstring>
#include <new>

namespace {

uint64_t next_pow2(uint64_t v) {
    uint64_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

inline uint64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(t.QuadPart);
}

std::string narrow(const std::wstring &w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

// single-writer counter bump without a locked RMW
inline void bump(std::atomic<uint64_t> &a, uint64_t by = 1) {
    a.store(a.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
}

inline void bump_max(std::atomic<uint64_t> &a, uint64_t v) {
    if (v > a.load(std::memory_order_relaxed)) a.store(v, std::memory_order_relaxed);
}

} // namespace

std::unique_ptr<Capture> Capture::create(const std::vector<ChannelBuffers> &outputs, ASIOSampleType type,
                                         long frames, double rate, const CaptureOptions &opts) {
    const size_t bytes = asio_sample_bytes(type);
    if (bytes == 0) {
        logf("capture: sample type %ld is not supported, capture disabled", type);
        return nullptr;
    }
    if (outputs.empty() || frames <= 0 || rate <= 0.0) {
        logf("capture: nothing to capture (outputs=%zu frames=%ld rate=%.0f)", outputs.size(), frames, rate);
        return nullptr;
    }

    std::unique_ptr<Capture> c(new (std::nothrow) Capture());
    if (!c) return nullptr;
    c->outputs_ = outputs;
    c->type_ = type;
    c->sample_bytes_ = bytes;
    c->frames_ = static_cast<size_t>(frames);
    c->chan_bytes_ = bytes * c->frames_;
    c->block_bytes_ = c->chan_bytes_ * outputs.size();
    c->rate_ = rate;
    c->opts_ = opts;
    // about 2 s of audio, at least 64 slots
    const uint64_t want = static_cast<uint64_t>(2.0 * rate / static_cast<double>(frames)) + 1;
    c->slots_ = next_pow2(want < 64 ? 64 : want);
    c->ring_.reset(new (std::nothrow) uint8_t[c->slots_ * c->block_bytes_]);
    if (!c->ring_) {
        logf("capture: cannot allocate %llu bytes for the ring", c->slots_ * c->block_bytes_);
        return nullptr;
    }
    // touch every page now so the realtime thread never takes a first-touch page fault
    std::memset(c->ring_.get(), 0, c->slots_ * c->block_bytes_);
    c->decoded_.resize(c->frames_ * outputs.size());
    c->stereo_.resize(c->frames_ * 2);

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    c->qpc_per_us_ = static_cast<double>(f.QuadPart) / 1e6;
    c->slow_ticks_ = static_cast<uint64_t>(2.0 * c->qpc_per_us_);

    if (!opts.wav_path.empty() &&
        !c->wav_.open(opts.wav_path, static_cast<uint16_t>(outputs.size()), static_cast<uint32_t>(rate + 0.5))) {
        logf("capture: cannot open WAV '%s'", narrow(opts.wav_path).c_str());
    }

    logf("capture: %zu output(s), %s, %ld frames/buffer, %.0f Hz, ring %llu slots x %zu bytes (%.2f s), "
         "wav '%s', output %s device '%s' target %.0f ms",
         outputs.size(), asio_sample_type_name(type), frames, rate, c->slots_, c->block_bytes_,
         static_cast<double>(c->slots_) * frames / rate, narrow(opts.wav_path).c_str(), opts.output ? "on" : "off",
         narrow(opts.output_device).c_str(), opts.target_ms);

    c->thread_ = std::thread(&Capture::consumer_main, c.get());
    return c;
}

Capture::~Capture() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    log_stats("final");
    wav_.close();
}

void Capture::on_buffer(long index) noexcept {
    if (index != 0 && index != 1) return;
    const uint64_t c0 = qpc_now();
    const uint64_t t0 = qpc_now();

    const uint64_t w = write_.load(std::memory_order_relaxed);
    const uint64_t r = read_.load(std::memory_order_acquire);
    if (w - r >= slots_) {
        bump(dropped_);
    } else {
        uint8_t *dst = ring_.get() + (w & (slots_ - 1)) * block_bytes_;
        for (const ChannelBuffers &ch : outputs_) {
            std::memcpy(dst, ch[static_cast<size_t>(index)], chan_bytes_);
            dst += chan_bytes_;
        }
        write_.store(w + 1, std::memory_order_release);
    }

    const uint64_t t1 = qpc_now();
    const uint64_t dt = t1 - t0;
    const uint64_t dc = t0 - c0;
    bump(callbacks_);
    bump(tap_ticks_total_, dt);
    bump_max(tap_ticks_max_, dt);
    if (dt > slow_ticks_) bump(tap_slow_);
    bump(ctl_ticks_total_, dc);
    bump_max(ctl_ticks_max_, dc);
    if (dc > slow_ticks_) bump(ctl_slow_);
}

void Capture::consumer_main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    WasapiOut out;
    AdaptiveResampler rs;
    rs.configure(rate_, opts_.target_ms, opts_.max_ms);
    std::vector<float> render_buf;

    const size_t nch = outputs_.size();
    ULONGLONG last_stats = GetTickCount64();
    ULONGLONG last_flush = last_stats;
    ULONGLONG next_open = 0;
    uint64_t last_qpc = qpc_now();

    // decodes every available ring block; returns false if nothing was there
    auto drain = [&](bool feed) {
        const uint64_t w = write_.load(std::memory_order_acquire);
        uint64_t r = read_.load(std::memory_order_relaxed);
        while (r < w) {
            const uint8_t *block = ring_.get() + (r & (slots_ - 1)) * block_bytes_;
            for (size_t c = 0; c < nch; c++) {
                const uint8_t *src = block + c * chan_bytes_;
                for (size_t i = 0; i < frames_; i++) {
                    decoded_[i * nch + c] = asio_sample_to_float(src + i * sample_bytes_, type_);
                }
            }
            r++;
            read_.store(r, std::memory_order_release);
            blocks_pulled_++;
            wav_.write(decoded_.data(), frames_);
            if (feed) {
                // first two outputs -> L/R; a mono output is duplicated
                for (size_t i = 0; i < frames_; i++) {
                    stereo_[2 * i] = decoded_[i * nch];
                    stereo_[2 * i + 1] = decoded_[i * nch + (nch > 1 ? 1 : 0)];
                }
                rs.push(stereo_.data(), frames_);
            }
        }
    };

    while (!stop_.load()) {
        const ULONGLONG now = GetTickCount64();
        if (opts_.output && !out.is_open() && now >= next_open) {
            if (out.open(opts_.output_device, static_cast<uint32_t>(rate_ + 0.5))) {
                output_device_ = out.device_name();
                rs.reset();
                last_qpc = qpc_now();
            } else {
                next_open = now + 3000;
            }
        }

        if (out.is_open()) {
            WaitForSingleObject(out.event(), 20);
        } else {
            Sleep(5);
        }

        drain(out.is_open());

        if (out.is_open()) {
            const long n = out.writable();
            if (n < 0) {
                out.close();
                output_device_.clear();
                next_open = GetTickCount64() + 1000;
            } else if (n > 0) {
                const uint64_t q = qpc_now();
                const double dt = static_cast<double>(q - last_qpc) / (qpc_per_us_ * 1e6);
                last_qpc = q;
                if (float *p = out.acquire(static_cast<uint32_t>(n))) {
                    rs.render(p, static_cast<size_t>(n), dt);
                    out.release(static_cast<uint32_t>(n));
                    frames_rendered_ += static_cast<uint64_t>(n);
                }
            }
            last_backlog_ms_ = rs.filtered_backlog_ms();
            last_drift_ppm_ = rs.drift_ppm();
            last_corr_ppm_ = rs.correction_ppm();
            underruns_ = rs.underruns();
            skips_ = rs.skips();
        }

        const ULONGLONG t = GetTickCount64();
        if (t - last_flush >= 2000) {
            wav_.flush_header();
            last_flush = t;
        }
        if (t - last_stats >= 10000) {
            log_stats("running");
            last_stats = t;
        }
    }

    drain(false);
    out.close();
    CoUninitialize();
}

void Capture::log_stats(const char *tag) {
    const uint64_t cb = callbacks_.load(std::memory_order_relaxed);
    const double tap_s = static_cast<double>(tap_ticks_total_.load(std::memory_order_relaxed)) / (qpc_per_us_ * 1e6);
    const double ctl_s = static_cast<double>(ctl_ticks_total_.load(std::memory_order_relaxed)) / (qpc_per_us_ * 1e6);
    const uint64_t tap_slow = tap_slow_.load(std::memory_order_relaxed);
    const uint64_t ctl_slow = ctl_slow_.load(std::memory_order_relaxed);
    const double period_us = 1e6 * static_cast<double>(frames_) / rate_;

    logf("capture %s: callbacks=%llu pulled=%llu dropped=%llu | tap avg=%.3f us max=%.1f us >2us=%llu (%.0f/s of window)"
         " | control avg=%.3f us max=%.1f us >2us=%llu (%.0f/s of window) | period %.1f us",
         tag, cb, blocks_pulled_, dropped_.load(std::memory_order_relaxed), cb ? 1e6 * tap_s / cb : 0.0,
         static_cast<double>(tap_ticks_max_.load(std::memory_order_relaxed)) / qpc_per_us_, tap_slow,
         tap_s > 0 ? tap_slow / tap_s : 0.0, cb ? 1e6 * ctl_s / cb : 0.0,
         static_cast<double>(ctl_ticks_max_.load(std::memory_order_relaxed)) / qpc_per_us_, ctl_slow,
         ctl_s > 0 ? ctl_slow / ctl_s : 0.0, period_us);
    if (opts_.output) {
        logf("output %s: device '%s' rendered=%.1f s backlog=%.1f ms (target %.0f) drift=%+.1f ppm corr=%+.1f ppm "
             "underruns=%llu skips=%llu",
             tag, output_device_.empty() ? "(not open)" : output_device_.c_str(),
             static_cast<double>(frames_rendered_) / rate_, last_backlog_ms_, opts_.target_ms, last_drift_ppm_,
             last_corr_ppm_, underruns_, skips_);
    }
}
