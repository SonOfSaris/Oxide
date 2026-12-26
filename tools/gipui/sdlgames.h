// SPDX-License-Identifier: GPL-3.0-only
// sdlgames.h: makes games built on SDL list each of our controllers once.
//
// SDL (MonoGame games such as Stardew Valley use it) finds one of Windows'
// built-in virtual pads by two routes:
// - Raw Input, as 045E:02FF;
// - Windows.Gaming.Input, as "Xbox Synthetic Game Controller", 045E:0B09.
// It takes the two for one controller only if their product IDs match, so it
// lists every pad twice. SDL_JOYSTICK_WGI=0 in a game's environment turns the
// second route off.
//
// The variable goes into the user's own environment (HKCU\Environment), as
// games are not started by Oxide. A program gets its environment from the one
// that started it, so Steam has to be restarted before its games have it, and
// the variable stays when Oxide closes. SDL's variable for ignoring a device
// (SDL_GAMECONTROLLER_IGNORE_DEVICES) would be narrower, but Steam replaces it
// for every game it starts.
#pragma once

#include <windows.h>

#include <string>
#include <thread>

#pragma comment(lib, "advapi32.lib")

namespace sdlgames {

constexpr wchar_t kKey[] = L"Environment";
constexpr wchar_t kName[] = L"SDL_JOYSTICK_WGI";

enum class Value {
    kNone,   // no such variable: SDL uses both routes
    kOff,    // the second route is off
    kOther,  // someone set it to something else
};

// The variable in the user's environment. `text` gets what it says.
inline Value Read(std::wstring* text = nullptr) {
    wchar_t buf[64] = {};
    DWORD size = sizeof buf;
    const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, kKey, kName, RRF_RT_REG_SZ, nullptr, buf, &size);
    if (text) *text = st == ERROR_SUCCESS ? buf : L"";
    if (st == ERROR_FILE_NOT_FOUND || (st == ERROR_SUCCESS && !buf[0])) return Value::kNone;
    if (st != ERROR_SUCCESS) return Value::kOther;  // too long, or not text
    return buf[0] == L'0' || _wcsicmp(buf, L"false") == 0 ? Value::kOff : Value::kOther;  // as SDL reads it
}

enum class Result {
    kAsAsked,  // it was already
    kChanged,
    kLeft,  // it has another value, which is not ours to change
    kFailed,
};

// Turns SDL's second route off for the user's programs, or lets SDL use it
// again. Only ever sets the variable where there is none, and only ever removes
// one that turns the route off.
inline Result Apply(bool off, LSTATUS* error = nullptr) {
    const Value now = Read();
    if (now == Value::kOther) return off ? Result::kLeft : Result::kAsAsked;
    if ((now == Value::kOff) == off) return Result::kAsAsked;
    const LSTATUS st = off ? RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kName, REG_SZ, L"0", 2 * sizeof(wchar_t))
                           : RegDeleteKeyValueW(HKEY_CURRENT_USER, kKey, kName);
    if (error) *error = st;
    if (st != ERROR_SUCCESS) return Result::kFailed;
    // Tells Explorer, which starts the user's programs, to read its environment
    // again. On a thread of its own, as every window has to answer.
    std::thread([] {
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(kKey), SMTO_ABORTIFHUNG, 1000,
                            nullptr);
    }).detach();
    return Result::kChanged;
}

}  // namespace sdlgames
