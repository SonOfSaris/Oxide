// SPDX-License-Identifier: GPL-3.0-only
// paddevice.h: whether games that use XInput, DirectInput or Raw Input can see
// Windows' virtual Xbox controllers.
//
// All of them hang under one device, "Xbox Virtual Game Controller". Windows
// makes it for a program's first virtual pad and removes it when the program
// ends. xboxgip.sys attaches to it, and gives each pad a child device there,
// the one XInput, DirectInput and Raw Input read. Windows.Gaming.Input does
// without.
//
// xboxgip.sys accepts only one such device at a time. If any program still has
// a pad open when its device goes, the old device stays on xboxgip.sys's list,
// the next one is refused, and the new pads' children end up under the old
// one, where Windows never looks. From then on every pad works in some games
// and is missing in the rest, until that program lets go and the refused
// device is restarted ("gipbind pads" does both). (Found 2026-12-14:
// Microsoft's XboxService had held one for eight days.)
// See "Pads only some games see" in tools/gipdongle/README.md.
#pragma once

#include "../common/gip.h"

#include <cfgmgr32.h>

#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "cfgmgr32.lib")

namespace paddevice {

enum class State {
    kNone,     // there is no such device, or it has not started yet
    kWorking,  // xboxgip.sys runs it
    kRefused,  // it started without xboxgip.sys
};

// The device, or 0 if there is none.
inline DEVINST Find() {
    const wchar_t* kPads = L"SWD\\XboxgipSynthetic";
    const ULONG present = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, kPads, present) != CR_SUCCESS || len < 2) return 0;
    std::vector<wchar_t> id(len);
    DEVINST dev = 0;
    if (CM_Get_Device_ID_ListW(kPads, id.data(), len, present) != CR_SUCCESS || !id[0] ||
        CM_Locate_DevNodeW(&dev, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return 0;
    return dev;
}

inline State Look() {
    const DEVINST dev = Find();
    ULONG status = 0, problem = 0;
    if (!dev || CM_Get_DevNode_Status(&status, &problem, dev, 0) != CR_SUCCESS || !(status & DN_STARTED))
        return State::kNone;
    // DEVPKEY_Device_Stack: the drivers on the device, as a list of strings
    const DEVPROPKEY kStack = {{0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 14};
    DEVPROPTYPE type = 0;
    wchar_t stack[512] = {};
    ULONG size = sizeof stack - 2 * sizeof(wchar_t);
    if (CM_Get_DevNode_PropertyW(dev, &kStack, &type, reinterpret_cast<BYTE*>(stack), &size, 0) != CR_SUCCESS)
        return State::kNone;
    for (const wchar_t* driver = stack; *driver; driver += wcslen(driver) + 1)
        if (_wcsicmp(driver, L"\\Driver\\xboxgip") == 0) return State::kWorking;
    return State::kRefused;
}

// For just after a pad was made or the device restarted: waits for it to
// start and says how it did. kNone if it is gone or does not start within 5 s.
inline State WaitForStart() {
    for (int i = 0, refused = 0; i < 100; ++i) {
        const State s = Look();
        if (s == State::kWorking) return s;
        refused = s == State::kRefused ? refused + 1 : 0;
        if (refused == 10) return s;  // half a second of it: no passing state
        Sleep(50);
    }
    return State::kNone;
}

}  // namespace paddevice
