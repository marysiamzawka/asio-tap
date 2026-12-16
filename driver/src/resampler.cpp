#include "resampler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// controller tuning. err is in seconds of audio; correction is dimensionless (1e-6 = 1 ppm).
// a 10 ms backlog error gives a 1000 ppm proportional correction (P time constant ~10 s);
// the integrator learns the steady clock ratio between the two devices.
constexpr double kP = 0.1;
constexpr double kI = 0.0025;
constexpr double kIntegLimit = 0.002;  // +-2000 ppm learned drift
constexpr double kCorrLimit = 0.005;   // +-0.5 % total step change (about 8.6 cents, never sustained)
constexpr double kFilterTau = 0.5;     // seconds, backlog low-pass

inline float hermite(float xm1, float x0, float x1, float x2, float t) {
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + x0;
}

} // namespace

void AdaptiveResampler::configure(double rate, double target_ms, double max_ms) {
    rate_ = rate;
    target_ = rate * target_ms / 1000.0;
    max_ = rate * max_ms / 1000.0;
    if (max_ < target_ * 2.0) max_ = target_ * 2.0;
    fifo_.reserve(static_cast<size_t>(max_ * 4.0) * 2);
    reset();
}

void AdaptiveResampler::reset() {
    fifo_.assign(2, 0.0f); // one frame of silent history
    pos_ = 1.0;
    filt_ = 0.0;
    running_ = false;
}

void AdaptiveResampler::push(const float *stereo, size_t frames) {
    fifo_.insert(fifo_.end(), stereo, stereo + frames * 2);
}

void AdaptiveResampler::render(float *out, size_t n, double dt) {
    double b = backlog();

    // way too much queued (output stalled, or a burst): jump forward to the target
    if (b > max_) {
        pos_ += b - target_;
        b = target_;
        filt_ = target_;
        skips_++;
        compact();
    }

    if (!running_) {
        if (b < target_) {
            std::memset(out, 0, n * 2 * sizeof(float));
            return;
        }
        // trim any excess so we start exactly at the target latency
        pos_ += b - target_;
        b = target_;
        filt_ = b;
        running_ = true;
        compact();
    }

    // PI controller on the low-passed backlog
    const double a = (dt > 0.0) ? std::min(1.0, dt / kFilterTau) : 0.0;
    filt_ += (b - filt_) * a;
    const double err = (filt_ - target_) / rate_;
    integ_ = std::clamp(integ_ + kI * err * dt, -kIntegLimit, kIntegLimit);
    const double corr = std::clamp(kP * err + integ_, -kCorrLimit, kCorrLimit);
    step_ = 1.0 + corr;

    // need frames up to floor(last pos) + 2 for the interpolator
    const double last = pos_ + step_ * static_cast<double>(n - 1);
    if (static_cast<size_t>(last) + 2 >= frames_in()) {
        std::memset(out, 0, n * 2 * sizeof(float));
        running_ = false;
        underruns_++;
        return;
    }

    const float *f = fifo_.data();
    for (size_t k = 0; k < n; k++) {
        const size_t i = static_cast<size_t>(pos_);
        const float t = static_cast<float>(pos_ - static_cast<double>(i));
        const float *p = f + (i - 1) * 2;
        out[2 * k] = hermite(p[0], p[2], p[4], p[6], t);
        out[2 * k + 1] = hermite(p[1], p[3], p[5], p[7], t);
        pos_ += step_;
    }
    compact();
}

void AdaptiveResampler::compact() {
    // keep one frame of history before the read position
    const size_t whole = static_cast<size_t>(pos_);
    if (whole < 2) return;
    const size_t drop = std::min(whole - 1, frames_in());
    fifo_.erase(fifo_.begin(), fifo_.begin() + static_cast<std::ptrdiff_t>(drop * 2));
    pos_ -= static_cast<double>(drop);
}
