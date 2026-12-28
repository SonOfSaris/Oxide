// SPDX-License-Identifier: GPL-3.0-only
// smartrumble.h: moves part of a game's rumble to the trigger that caused it.
//
// Most games rumble through XInput, which has two strengths, one for the heavy
// motor in the left grip and one for the light motor in the right grip, and
// none for the motors in the triggers. A Steer guesses from the triggers what
// the rumble is about:
// - Fired: rumble that starts or jumps right after a trigger was pressed
//   belongs to that trigger, for as long as it stays held. Most of it goes there.
// - Held: a trigger is held, but the rumble didn't start with it. Only some of
//   the light motor's share goes there; the heavy motor's stays in the grip.
// - Neither: the rumble stays as the game sent it.
// A jolt much heavier than what the press set off (a crash, a hit) is not the
// trigger's, so it ends Fired until the next press. Games that rumble the
// triggers themselves are left alone.
//
// The two grip motors differ in feel, not only in side, so nothing is moved
// from one to the other. The numbers below are first guesses, to be tuned by feel.
//
// No Windows and no radio in here, so that tests can play whole scenes.
#pragma once

#include <algorithm>
#include <cstdint>

namespace smartrumble {

// Every motor 0-100, as GIP has them.
struct Motors {
    int lt = 0, rt = 0, left = 0, right = 0;
    bool operator==(const Motors& o) const {
        return lt == o.lt && rt == o.rt && left == o.left && right == o.right;
    }
    bool operator!=(const Motors& o) const { return !(*this == o); }
};

struct Options {
    bool on = false;
    int strength = 80;               // 0-100: how much is moved
    bool trigger[2] = {true, true};  // whether LT and RT may be used (a dead motor would swallow its share)
};

constexpr int64_t kPressMs = 200;        // rumble this soon after a press belongs to it
constexpr int64_t kTogetherMs = 30;      // triggers pressed this close together share it
constexpr int64_t kSettleMs = 100;       // how long the first burst's heaviness is measured
constexpr int64_t kTailMs = 500;         // a burst stays in a released trigger at most this long
constexpr int64_t kNativeMs = 120000;    // since the game last rumbled a trigger itself
constexpr int kHeldAt = 100;             // of 1023: a trigger this far in is held
constexpr int kTravel = 200;             // of 1023: in by this much is a press, out by this much arms the next
constexpr int kJump = 8;                 // of 100: rumble up by this much is a new burst
constexpr int kJolt = 30;                // of 100: heavier than the first burst by this much is a jolt

class Steer {
public:
    // The triggers as games get them (0-1023), at each input report. Times are
    // in milliseconds, on any clock that is the same for all calls.
    void Triggers(int lt, int rt, int64_t now) {
        const int v[2] = {lt, rt};
        for (int i = 0; i < 2; ++i) {
            Side& s = sides_[i];
            const bool held = v[i] >= kHeldAt;
            if (s.held && !held) s.releasedAt = now;
            s.held = held;
            if (s.in) {
                s.turn = std::max(s.turn, v[i]);
                if (v[i] <= s.turn - kTravel || !held) {
                    s.in = false;
                    s.turn = v[i];
                }
            } else {
                s.turn = std::min(s.turn, v[i]);
                if (v[i] >= s.turn + kTravel) {
                    s.in = true;
                    s.turn = v[i];
                    s.pressed = true;
                    s.pressedAt = now;
                }
            }
        }
    }

    // What the game wants the motors to do from now on.
    void Game(const Motors& m, int64_t now) {
        if (m.lt || m.rt) {
            native_ = true;
            nativeAt_ = now;
        }
        const bool jump = m.left - game_.left >= kJump || m.right - game_.right >= kJump;
        game_ = m;
        if (jump && Fire(now)) return;
        const bool silent = !m.left && !m.right;
        if (now - firedAt_ <= kSettleMs) heavy_ = std::max(heavy_, m.left);
        const bool jolt = m.left >= heavy_ + kJolt;
        for (Side& s : sides_)
            if (jolt || (!s.held && (silent || jump))) s.fired = false;
    }

    // What the motors should do now. It can change without the game asking, as
    // triggers are let go, so ask often.
    Motors Out(const Options& o, int64_t now) {
        why_ = "as the game sent it";
        for (Side& s : sides_)
            if (s.fired && !s.held && now - s.releasedAt > kTailMs) s.fired = false;
        if (native_ && now - nativeAt_ > kNativeMs) native_ = false;
        if (!o.on || native_ || (!game_.left && !game_.right)) return game_;

        const bool fired = sides_[0].fired || sides_[1].fired;
        bool use[2];
        int used = 0;
        for (int i = 0; i < 2; ++i) {
            use[i] = (fired ? sides_[i].fired : sides_[i].held) && o.trigger[i];
            used += use[i];
        }
        if (!used) return game_;

        const int k = std::clamp(o.strength, 0, 100);
        Motors m = game_;
        int trigger = 0;
        if (fired) {
            trigger = Part(std::max(m.left, m.right), k);
            m.left -= Part(m.left, k * 40 / 100);
            m.right -= Part(m.right, k * 80 / 100);
            why_ = use[0] && use[1] ? "both triggers fired" : use[0] ? "LT fired" : "RT fired";
        } else {
            trigger = Part(m.right, k / 2) / used;
            m.right -= Part(m.right, k * 40 / 100);
            why_ = use[0] && use[1] ? "both triggers held" : use[0] ? "LT held" : "RT held";
        }
        if (use[0]) m.lt = trigger;
        if (use[1]) m.rt = trigger;
        return m;
    }

    // Why the last Out() came out as it did, for the log.
    const char* Why() const { return why_; }

private:
    struct Side {
        bool held = false, in = false, fired = false, pressed = false;
        int turn = 0;  // the furthest reading since `in` last changed
        int64_t pressedAt = 0, releasedAt = 0;
    };

    static int Part(int v, int percent) { return (v * percent + 50) / 100; }

    // A burst began: gives it to the trigger pressed just before, if one was.
    bool Fire(int64_t now) {
        auto recent = [now](const Side& s) {
            return s.pressed && now >= s.pressedAt && now - s.pressedAt <= kPressMs;
        };
        int64_t last = 0;
        bool any = false;
        for (const Side& s : sides_)
            if (recent(s)) {
                last = any ? std::max(last, s.pressedAt) : s.pressedAt;
                any = true;
            }
        if (!any) return false;
        for (Side& s : sides_) s.fired = recent(s) && last - s.pressedAt <= kTogetherMs;
        firedAt_ = now;
        heavy_ = game_.left;
        return true;
    }

    Side sides_[2];  // LT, RT
    Motors game_;
    int heavy_ = 0;          // the heavy motor's strength in the burst that a press set off
    int64_t firedAt_ = 0;    // when that burst began
    bool native_ = false;    // the game rumbles the triggers itself
    int64_t nativeAt_ = 0;
    const char* why_ = "";
};

}  // namespace smartrumble
