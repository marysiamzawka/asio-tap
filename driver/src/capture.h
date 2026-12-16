// Read-only capture of the host's finished output buffers.
//
// Realtime side (on_buffer): one memcpy per output channel into a preallocated ring slot,
// then one release store. No locks, allocation, logging or system calls. If the ring is
// full the block is dropped; the device path is never delayed by the capture side.
//
// Consumer side: a normal thread drains the ring, converts to float, optionally writes a
// WAV of the raw tap, and streams it live through an adaptive resampler to a WASAPI
// endpoint (see wasapi_out.h / resampler.h).
#pragma once

#include "asio_abi.h"
#include "wav.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

struct CaptureOptions {
    std::wstring wav_path;      // empty = no WAV
    bool output = true;         // stream live to WASAPI
    std::wstring output_device; // endpoint name substring; empty = default endpoint
    double target_ms = 40.0;    // resampler backlog target
    double max_ms = 200.0;      // backlog above this is skipped
};

class Capture {
public:
    using ChannelBuffers = std::array<void *, 2>;

    // non-realtime: validates the format, allocates the ring and starts the consumer thread.
    // returns nullptr (and logs why) if the format is unsupported or allocation fails
    static std::unique_ptr<Capture> create(const std::vector<ChannelBuffers> &outputs, ASIOSampleType type,
                                           long frames, double rate, const CaptureOptions &opts);

    // stops the consumer, drains what's left, finalizes the WAV and logs a summary.
    // the caller must guarantee on_buffer is no longer running (buffers disposed first)
    ~Capture();

    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;

    // realtime: copy the half the host just finished
    void on_buffer(long index) noexcept;

private:
    Capture() = default;
    void consumer_main();
    void log_stats(const char *tag);

    // fixed after create()
    std::vector<ChannelBuffers> outputs_;
    ASIOSampleType type_ = 0;
    size_t sample_bytes_ = 0;
    size_t frames_ = 0;
    size_t chan_bytes_ = 0;
    size_t block_bytes_ = 0;
    uint64_t slots_ = 0; // power of two
    double rate_ = 0.0;
    double qpc_per_us_ = 1.0;
    uint64_t slow_ticks_ = 0;
    CaptureOptions opts_;
    std::unique_ptr<uint8_t[]> ring_;

    // producer-owned counters (single writer, read by the consumer)
    alignas(64) std::atomic<uint64_t> write_{0};
    std::atomic<uint64_t> callbacks_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> tap_ticks_total_{0};
    std::atomic<uint64_t> tap_ticks_max_{0};
    std::atomic<uint64_t> tap_slow_{0}; // tap windows > 2 us
    // control: an empty timed window (one QPC call) right before the tap window. if its
    // outlier rate per second of window time matches the tap's, outliers are preemption
    std::atomic<uint64_t> ctl_ticks_total_{0};
    std::atomic<uint64_t> ctl_ticks_max_{0};
    std::atomic<uint64_t> ctl_slow_{0};

    // consumer-owned
    alignas(64) std::atomic<uint64_t> read_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
    WavWriter wav_;
    std::vector<float> decoded_; // one block, all channels interleaved
    std::vector<float> stereo_;  // one block, stereo interleaved
    uint64_t blocks_pulled_ = 0;
    uint64_t frames_rendered_ = 0;
    std::string output_device_; // for stats; empty while not streaming
    // filled by the consumer thread for log_stats
    double last_backlog_ms_ = 0.0, last_drift_ppm_ = 0.0, last_corr_ppm_ = 0.0;
    uint64_t underruns_ = 0, skips_ = 0;
};
