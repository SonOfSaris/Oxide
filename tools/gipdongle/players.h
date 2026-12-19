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

// The players in use, as bits: player 1 is bit 0. It can block while a pad is
// being made or removed.
inline unsigned InUse() {
    unsigned bits = 0;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE state = {};
        if (XInputGetState(i, &state) == ERROR_SUCCESS) bits |= 1u << i;
    }
    return bits;
}

}  // namespace players
