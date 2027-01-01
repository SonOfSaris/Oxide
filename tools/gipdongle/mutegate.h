// SPDX-License-Identifier: GPL-3.0-only
//
// Silences a recording while the recorded device is muted. What loopback
// gives for a muted device can't be relied on: it can be the sound at full
// level, without the device's volume. So nothing recorded while muted may be
// let through, not even a few ms of it while fading out.
//
// Nothing here depends on Windows.
#pragma once

#include <algorithm>
#include <cstddef>

namespace loopback {

class MuteGate {
public:
    explicit MuteGate(unsigned rate)
        : fade_(std::max(1u, rate / 500)), hold_(rate / 1000 * kHoldMs), level_(0) {}

    // Call with the device's mute after getting a packet and before Apply, so
    // that a packet recorded after the mute never counts as unmuted.
    void Set(bool muted) {
        if (muted) {
            if (!muted_) tail_ = fade_;
            muted_ = true;
            level_ = wait_ = 0;
        } else if (muted_) {
            muted_ = false;
            wait_ = hold_;
        }
    }

    // `frames` frames of stereo, interleaved, in place. Muting fades out from
    // the last frame let through, never from the new sound.
    void Apply(float* stereo, size_t frames) {
        for (size_t i = 0; i < frames; ++i) {
            float* s = stereo + i * 2;
            if (muted_ || wait_) {
                if (!muted_) --wait_;
                if (tail_) --tail_;
                const float g = float(tail_) / float(fade_);
                s[0] = last_[0] * g;
                s[1] = last_[1] * g;
                continue;
            }
            if (level_ < fade_) ++level_;
            const float g = float(level_) / float(fade_);
            last_[0] = s[0] *= g;
            last_[1] = s[1] *= g;
        }
    }

private:
    // After unmuting, packets recorded while muted can still be waiting.
    static constexpr unsigned kHoldMs = 60;

    unsigned fade_, hold_;              // in frames; the fades take 2 ms
    unsigned level_, wait_ = 0, tail_ = 0;  // frames faded in; left of the hold; left of the fade-out
    bool muted_ = false;
    float last_[2] = {};
};

}  // namespace loopback
