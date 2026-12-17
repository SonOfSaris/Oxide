// SPDX-License-Identifier: GPL-3.0-only
//
// The sound between its recording and the controllers' headset jacks: one
// writer (the recording thread) and one reader per jack.
//
// Each controller plays at the pace of its own clock and says how much sound
// it wants per packet, so each jack reads at its own pace. Windows' clock
// differs too, so a reader resamples: a windowed sinc, with its speed nudged
// by at most 0.5 % (8 cents) to keep little sound waiting. Little waiting
// means little delay; too little and a late packet leaves a hole. So a
// reader starts with kStartTargetMs waiting on average, and after a hole
// keeps kTargetStepMs more.
//
// Nothing here depends on Windows; the caller does the locking.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace loopback {

class SoundBuffer {
public:
    static constexpr unsigned kOutRate = 48000;  // what Read gives: 48 kHz stereo
    static constexpr double kStartTargetMs = 20, kTargetStepMs = 4, kMaxTargetMs = 60;
    static constexpr double kMaxSpeed = 0.005;  // the most a reader speeds up or slows down
    static constexpr double kSettleMs = 100;    // a recording's timing is uneven at first; no reader starts before

    struct Reader {
        double pos = 0;  // the next input frame to play, counted from the first ever written
        bool started = false;
        bool fresh = true;  // not played yet (or the source started over): start at the newest sound
        double targetMs = kStartTargetMs;
        double waitMs = kStartTargetMs;  // sound waiting before each Read, averaged over about a second
        double drift = 0;                // the part of the speed that makes up for the clocks' difference
        double speed = 0;                // the speed in use, as a deviation from 1
        double waits[5] = {};            // the waits before the last Reads
        unsigned reads = 0;
        int holes = 0, jumps = 0;        // ran dry; too much waiting, so jumped ahead
        float last[2] = {}, edge[2] = {};  // the last frame played; the one before the sound broke off
        unsigned fade = 0;                 // frames left of the fade from `edge` to what comes after it
    };

    // A new source format. Readers start over.
    void Reset(unsigned rate) {
        rate_ = rate;
        written_ = 0;
        std::fill(ring_.begin(), ring_.end(), 0.0f);
        BuildFilter();
    }

    unsigned Rate() const { return rate_; }

    void Write(const float* stereo, size_t frames) {
        if (!rate_) return;
        for (size_t i = 0; i < frames; ++i) {
            size_t at = size_t(written_ + i) & (kRing - 1);
            ring_[at * 2] = stereo[i * 2];
            ring_[at * 2 + 1] = stereo[i * 2 + 1];
        }
        written_ += frames;
    }

    // `frames` frames of 48 kHz stereo, interleaved; silence while nothing
    // waits. Wherever the sound breaks off or starts, it fades over 2 ms from
    // the last frame played, so that a hole or a jump doesn't click.
    void Read(Reader& r, float* out, size_t frames) {
        double step = 1;
        const size_t ready = Prepare(r, frames, &step);
        for (size_t i = 0; i < frames; ++i) {
            float l = 0, rr = 0;
            if (i < ready) {
                const double base = std::floor(r.pos);
                const double phase = (r.pos - base) * kPhases;
                const unsigned p0 = unsigned(phase);
                const float pf = float(phase - p0);
                const float* c0 = &filter_[size_t(p0) * taps_];
                const float* c1 = c0 + taps_;
                const int64_t first = int64_t(base) - int64_t(half_) + 1;
                for (unsigned k = 0; k < taps_; ++k) {
                    const float c = c0[k] + pf * (c1[k] - c0[k]);
                    const size_t at = size_t(first + int64_t(k)) & (kRing - 1);
                    l += c * ring_[at * 2];
                    rr += c * ring_[at * 2 + 1];
                }
                r.pos += step;
            } else if (i == ready) {  // nothing more to play in this block
                StartFade(r);
            }
            if (r.fade) {
                const float g = float(r.fade--) / kFade;
                l += (r.edge[0] - l) * g;
                rr += (r.edge[1] - rr) * g;
            }
            out[i * 2] = r.last[0] = l;
            out[i * 2 + 1] = r.last[1] = rr;
        }
    }

private:
    static constexpr size_t kRing = size_t(1) << 17;  // frames; power of two; 0.68 s at 192 kHz
    static constexpr unsigned kPhases = 256, kFade = 96;  // 2 ms
    static constexpr double kJumpMs = 80;
    static constexpr double kKp = 0.1, kKi = 0.0025;  // per second, per second²

    static void StartFade(Reader& r) {
        r.edge[0] = r.last[0];
        r.edge[1] = r.last[1];
        r.fade = kFade;
    }

    // Decides where the next `frames` frames come from: how many of them there
    // is sound for, and the input frames per output frame.
    size_t Prepare(Reader& r, size_t frames, double* stepOut) {
        if (!rate_ || !frames) return 0;
        const double perMs = rate_ / 1000.0, dt = double(frames) / kOutRate;
        if (r.pos > double(written_)) {  // the source started over (Reset)
            r.started = false;
            r.fresh = true;
        }
        if (!r.started) {
            if (r.fresh) {  // begin with the newest sound
                if (double(written_) < std::max(r.targetMs, kSettleMs) * perMs + half_) return 0;
                // Right after a write (10 ms at a time) the wait is at its
                // longest, 5 ms over its average.
                r.pos = double(written_) - (r.targetMs + 5) * perMs;
            } else if (double(written_) - r.pos < r.targetMs * perMs) {
                return 0;  // after a hole: go on where it stopped, once enough waits again
            }
            r.started = true;
            r.fresh = false;
            r.waitMs = (double(written_) - r.pos) / perMs;
            r.reads = 0;
            StartFade(r);
        }
        double wait = (double(written_) - r.pos) / perMs;
        if (wait > r.targetMs + kJumpMs) {  // far behind, after a stall: jump rather than race
            r.pos = double(written_) - r.targetMs * perMs;
            r.waitMs = wait = r.targetMs;
            r.reads = 0;
            StartFade(r);
            ++r.jumps;
        }
        // Keep the average wait at the target: a proportional part, and an
        // integral part that learns how far apart the two clocks run. Windows
        // writes 10 ms at a time and a jack reads 8, a cycle of 40 ms, so the
        // mean of 5 waits is free of its ripple (which would wobble the pitch).
        r.waits[r.reads++ % 5] = wait;
        if (r.reads >= 5) {
            double mean = 0;
            for (double w : r.waits) mean += w / 5;
            r.waitMs += (mean - r.waitMs) * std::min(1.0, dt / 1.0);
        }
        const double err = (r.waitMs - r.targetMs) / 1000.0;  // seconds too much
        r.drift = std::clamp(r.drift + kKi * err * dt, -kMaxSpeed, kMaxSpeed);
        r.speed = std::clamp(kKp * err + r.drift, -kMaxSpeed, kMaxSpeed);
        const double step = *stepOut = double(rate_) / kOutRate * (1.0 + r.speed);
        if (r.pos + step * double(frames) + half_ <= double(written_)) return frames;
        // A hole: play out what is there, then wait.
        r.started = false;
        r.targetMs = std::min(r.targetMs + kTargetStepMs, kMaxTargetMs);
        ++r.holes;
        const double left = (double(written_) - half_ - r.pos) / step;
        return left > 0 ? std::min(frames, size_t(left)) : 0;
    }

    // kPhases + 1 rows of a Kaiser-windowed sinc, each summing to 1. For a
    // source faster than 48 kHz it cuts off at 48 kHz's range, with
    // proportionally more taps.
    void BuildFilter() {
        constexpr double kPi = 3.14159265358979323846, kBeta = 8.0;
        const double ratio = std::max(1.0, double(rate_) / kOutRate);
        half_ = unsigned(std::ceil(16 * ratio));
        taps_ = half_ * 2;
        const double cut = 0.5 / ratio * 0.95;  // cycles per input frame
        filter_.assign(size_t(kPhases + 1) * taps_, 0.0f);
        auto bessel = [](double x) {  // I0
            double s = 1, t = 1;
            for (int k = 1; k < 40; ++k) {
                t *= (x / (2 * k)) * (x / (2 * k));
                s += t;
            }
            return s;
        };
        for (unsigned p = 0; p <= kPhases; ++p) {
            double sum = 0;
            for (unsigned k = 0; k < taps_; ++k) {
                const double x = double(k) - (half_ - 1) - double(p) / kPhases;  // distance from the output point
                const double w = x / half_;
                const double win = std::fabs(w) >= 1 ? 0 : bessel(kBeta * std::sqrt(1 - w * w)) / bessel(kBeta);
                const double s = x == 0 ? 2 * cut : std::sin(2 * kPi * cut * x) / (kPi * x);
                filter_[size_t(p) * taps_ + k] = float(s * win);
                sum += s * win;
            }
            for (unsigned k = 0; k < taps_; ++k) filter_[size_t(p) * taps_ + k] = float(filter_[size_t(p) * taps_ + k] / sum);
        }
    }

    unsigned rate_ = 0, half_ = 16, taps_ = 32;
    uint64_t written_ = 0;
    std::vector<float> ring_ = std::vector<float>(kRing * 2, 0.0f);  // stereo
    std::vector<float> filter_;
};

}  // namespace loopback
