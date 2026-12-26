// SPDX-License-Identifier: GPL-3.0-only
// players.h: which XInput players are in use. The driver watches this to give
// each virtual slot's pad the player number of its slot (Radio::FollowPads).
//
// Windows gives a controller the lowest free player number when it arrives.
// The number is kept with the device (its driver holds it as the light ring
// state of an Xbox 360 controller), so every program sees the same one, and it
// stays until the device goes, whatever comes and goes below it.
#pragma once

#include "../common/gip.h"

#include <xinput.h>

#pragma comment(lib, "xinput.lib")

namespace players {

constexpr unsigned kAll = (1u << XUSER_MAX_COUNT) - 1;

// The players in use, as bits (player 1 is bit 0), and what each reports.
struct Seen {
    unsigned inUse = 0;
    XINPUT_GAMEPAD pad[XUSER_MAX_COUNT] = {};
};

// Looks at every player. It can block while a pad is being made or removed.
inline Seen Look() {
    Seen seen;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE state = {};
        if (XInputGetState(i, &state) == ERROR_SUCCESS) {
            seen.inUse |= 1u << i;
            seen.pad[i] = state.Gamepad;
        }
    }
    return seen;
}

inline unsigned InUse() { return Look().inUse; }

// XInput shows a report a little after the pad was sent it. So a state read
// from XInput only tells whose pad it is if the pad's report had not changed
// for this long before the read, nor since: only then is the pad's own player
// sure to be among those that look the same. Without this, a controller just
// back at rest looks like the other one at rest: its own player still shows it
// moving.
constexpr unsigned long long kSettleMs = 50;

// True when an XInput state is what a pad was sent, as a GIP input report:
// the same buttons and sticks, and the triggers at 8 bits instead of 10. The
// same test as the window's "Games see XInput player N".
inline bool Same(const uint8_t* gip, const XINPUT_GAMEPAD& g) {
    static const struct {
        WORD x;
        uint16_t gip;
    } kMap[] = {{XINPUT_GAMEPAD_START, 1u << 2},     {XINPUT_GAMEPAD_BACK, 1u << 3},
                {XINPUT_GAMEPAD_A, 1u << 4},         {XINPUT_GAMEPAD_B, 1u << 5},
                {XINPUT_GAMEPAD_X, 1u << 6},         {XINPUT_GAMEPAD_Y, 1u << 7},
                {XINPUT_GAMEPAD_DPAD_UP, 1u << 8},   {XINPUT_GAMEPAD_DPAD_DOWN, 1u << 9},
                {XINPUT_GAMEPAD_DPAD_LEFT, 1u << 10}, {XINPUT_GAMEPAD_DPAD_RIGHT, 1u << 11},
                {XINPUT_GAMEPAD_LEFT_SHOULDER, 1u << 12}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, 1u << 13},
                {XINPUT_GAMEPAD_LEFT_THUMB, 1u << 14}, {XINPUT_GAMEPAD_RIGHT_THUMB, 1u << 15}};
    uint16_t buttons = 0;
    for (const auto& m : kMap)
        if (g.wButtons & m.x) buttons = uint16_t(buttons | m.gip);
    auto close = [](int a, int b, int tolerance) { return a - b <= tolerance && b - a <= tolerance; };
    return buttons == (gip::Rd16(gip) & 0xFFFC) &&  // the lowest two bits are none that games see
           close(g.bLeftTrigger * 1023 / 255, gip::Rd16(gip + 2), 8) &&
           close(g.bRightTrigger * 1023 / 255, gip::Rd16(gip + 4), 8) &&
           close(g.sThumbLX, int16_t(gip::Rd16(gip + 6)), 2) && close(g.sThumbLY, int16_t(gip::Rd16(gip + 8)), 2) &&
           close(g.sThumbRX, int16_t(gip::Rd16(gip + 10)), 2) && close(g.sThumbRY, int16_t(gip::Rd16(gip + 12)), 2);
}

}  // namespace players
