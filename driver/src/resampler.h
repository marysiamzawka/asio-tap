// Adaptive resampler for the capture side: absorbs clock drift between the ASIO device
// (which produces input) and the WASAPI endpoint (which consumes output).
//
// Input frames are queued in a FIFO; output frames are read from it at a fractional step
// close to 1.0 using 4-point Hermite interpolation. A PI controller nudges the step so the
// FIFO backlog stays at a target latency. Large errors are handled by priming (start /
// underrun: output silence until the backlog reaches the target) and skipping (backlog
// far above target: jump forward). Stereo only. Runs on the consumer thread, never realtime.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

class AdaptiveResampler {
public:
    void configure(double rate, double target_ms, double max_ms);
    void reset(); // drop all queued audio and re-prime (keeps the learned drift)

    void push(const float *stereo, size_t frames);

    // writes exactly n stereo frames; dt = seconds since the previous call
    void render(float *out, size_t n, double dt);

    double backlog_ms() const { return 1000.0 * backlog() / rate_; }
    double filtered_backlog_ms() const { return 1000.0 * filt_ / rate_; }
    double correction_ppm() const { return (step_ - 1.0) * 1e6; }
    double drift_ppm() const { return integ_ * 1e6; } // integrator = learned clock ratio
    bool running() const { return running_; }
    uint64_t underruns() const { return underruns_; }
    uint64_t skips() const { return skips_; }

private:
    double backlog() const { return static_cast<double>(frames_in()) - pos_; }
    size_t frames_in() const { return fifo_.size() / 2; }
    void compact();

    double rate_ = 44100.0;
    double target_ = 0.0; // frames
    double max_ = 0.0;    // frames

    std::vector<float> fifo_; // interleaved stereo
    double pos_ = 1.0;        // read position in frames; index 0 is kept as history
    double step_ = 1.0;
    double filt_ = 0.0;
    double integ_ = 0.0;
    bool running_ = false;
    uint64_t underruns_ = 0;
    uint64_t skips_ = 0;
};
