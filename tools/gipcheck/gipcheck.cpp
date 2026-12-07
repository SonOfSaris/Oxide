// gipcheck: what games see. Watches the Xbox controllers that XInput and
// Windows.Gaming.Input (WGI) report, logs every input change from both APIs,
// and can send rumble through both, the way a game would. It needs no admin
// rights, like a game. Used to check Stage 4's virtual pads; works for real
// controllers too. See tools/gipcheck/README.md.
//
//   gipcheck [--seconds N] [--rumble]
//     --rumble: 5 s after the first controller appears, XInput rumbles the
//     left and right motors of every XInput slot in use, then WGI rumbles the
//     left, right, left trigger and right trigger motors of every gamepad.

#include <windows.h>
#include <xinput.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#pragma comment(lib, "xinput.lib")
#pragma comment(lib, "windowsapp.lib")

using namespace winrt;
using namespace winrt::Windows::Gaming::Input;

namespace {

std::string Now() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char b[16];
    snprintf(b, sizeof b, "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return b;
}

// One controller's last printed state, in common units: buttons as names,
// triggers 0-1000, sticks -1000..1000.
struct Shown {
    bool valid = false;
    std::string buttons;
    int lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0;
    int changes = 0;
};

// Prints when buttons change, a trigger moves by 100 (of 1000), or a stick by 200 (of 1000).
void Report(const char* api, int index, Shown& s, const std::string& buttons, int lt, int rt, int lx, int ly, int rx,
            int ry) {
    bool changed = !s.valid || buttons != s.buttons || std::abs(lt - s.lt) >= 100 || std::abs(rt - s.rt) >= 100 ||
                   std::abs(lx - s.lx) >= 200 || std::abs(ly - s.ly) >= 200 || std::abs(rx - s.rx) >= 200 ||
                   std::abs(ry - s.ry) >= 200;
    if (!changed) return;
    s = Shown{true, buttons, lt, rt, lx, ly, rx, ry, s.changes + 1};
    if (s.changes <= 150)
        printf("  %s %-6s %d: [%s] LT %4d RT %4d L(%5d,%5d) R(%5d,%5d)\n", Now().c_str(), api, index, buttons.c_str(), lt,
               rt, lx, ly, rx, ry);
    else if (s.changes == 151)
        printf("  %s %-6s %d: (further changes are only counted)\n", Now().c_str(), api, index);
}

void AddName(std::string* s, bool on, const char* name) {
    if (!on) return;
    if (!s->empty()) *s += ' ';
    *s += name;
}

std::string XInputButtons(WORD b) {
    std::string s;
    AddName(&s, b & XINPUT_GAMEPAD_A, "A");
    AddName(&s, b & XINPUT_GAMEPAD_B, "B");
    AddName(&s, b & XINPUT_GAMEPAD_X, "X");
    AddName(&s, b & XINPUT_GAMEPAD_Y, "Y");
    AddName(&s, b & XINPUT_GAMEPAD_LEFT_SHOULDER, "LB");
    AddName(&s, b & XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB");
    AddName(&s, b & XINPUT_GAMEPAD_BACK, "View");
    AddName(&s, b & XINPUT_GAMEPAD_START, "Menu");
    AddName(&s, b & XINPUT_GAMEPAD_LEFT_THUMB, "LS");
    AddName(&s, b & XINPUT_GAMEPAD_RIGHT_THUMB, "RS");
    AddName(&s, b & XINPUT_GAMEPAD_DPAD_UP, "Up");
    AddName(&s, b & XINPUT_GAMEPAD_DPAD_DOWN, "Down");
    AddName(&s, b & XINPUT_GAMEPAD_DPAD_LEFT, "Left");
    AddName(&s, b & XINPUT_GAMEPAD_DPAD_RIGHT, "Right");
    return s;
}

std::string WgiButtons(GamepadButtons b) {
    auto on = [b](GamepadButtons x) { return (b & x) == x; };
    std::string s;
    AddName(&s, on(GamepadButtons::A), "A");
    AddName(&s, on(GamepadButtons::B), "B");
    AddName(&s, on(GamepadButtons::X), "X");
    AddName(&s, on(GamepadButtons::Y), "Y");
    AddName(&s, on(GamepadButtons::LeftShoulder), "LB");
    AddName(&s, on(GamepadButtons::RightShoulder), "RB");
    AddName(&s, on(GamepadButtons::View), "View");
    AddName(&s, on(GamepadButtons::Menu), "Menu");
    AddName(&s, on(GamepadButtons::LeftThumbstick), "LS");
    AddName(&s, on(GamepadButtons::RightThumbstick), "RS");
    AddName(&s, on(GamepadButtons::DPadUp), "Up");
    AddName(&s, on(GamepadButtons::DPadDown), "Down");
    AddName(&s, on(GamepadButtons::DPadLeft), "Left");
    AddName(&s, on(GamepadButtons::DPadRight), "Right");
    return s;
}

int Scale(double v, double range) { return int(std::lround(v * range)); }

// One step of the rumble test: which API, which motors (0-1), how long.
struct RumbleStep {
    bool wgi;
    double left, right, lt, rt;
    DWORD ms;
    const char* what;
};

const RumbleStep kRumble[] = {
    {false, 0.5, 0, 0, 0, 800, "XInput left motor 50%"},
    {false, 0, 0, 0, 0, 600, nullptr},
    {false, 0, 0.5, 0, 0, 800, "XInput right motor 50%"},
    {false, 0, 0, 0, 0, 1000, nullptr},
    {true, 0.5, 0, 0, 0, 800, "WGI left motor 50%"},
    {true, 0, 0, 0, 0, 600, nullptr},
    {true, 0, 0.5, 0, 0, 800, "WGI right motor 50%"},
    {true, 0, 0, 0, 0, 600, nullptr},
    {true, 0, 0, 0.5, 0, 800, "WGI left trigger 50%"},
    {true, 0, 0, 0, 0, 600, nullptr},
    {true, 0, 0, 0, 0.5, 800, "WGI right trigger 50%"},
    {true, 0, 0, 0, 0, 0, nullptr},
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    int seconds = 60;
    bool rumble = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--seconds" && i + 1 < argc) {
            seconds = _wtoi(argv[++i]);
        } else if (a == L"--rumble") {
            rumble = true;
        } else {
            printf("Usage: gipcheck [--seconds N] [--rumble]\n");
            return 2;
        }
    }
    init_apartment(apartment_type::multi_threaded);
    printf("gipcheck: watching XInput and Windows.Gaming.Input for %d s%s\n", seconds,
           rumble ? "; rumble test 5 s after the first controller appears" : "");

    Shown xin[XUSER_MAX_COUNT], wgi[8];
    bool xinConnected[XUSER_MAX_COUNT] = {};
    int wgiCount = -1, maxXin = 0, maxWgi = 0;
    ULONGLONG start = GetTickCount64(), end = start + ULONGLONG(seconds) * 1000;
    ULONGLONG firstSeen = 0, rumbleAt = 0;
    int rumbleStep = rumble ? 0 : -1;

    while (GetTickCount64() < end) {
        ULONGLONG now = GetTickCount64();
        int xinNow = 0;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
            XINPUT_STATE st = {};
            bool on = XInputGetState(i, &st) == ERROR_SUCCESS;
            if (on != xinConnected[i]) {
                printf("  %s XInput slot %lu %s\n", Now().c_str(), i, on ? "CONNECTED" : "disconnected");
                xinConnected[i] = on;
                xin[i] = Shown{};
            }
            if (!on) continue;
            ++xinNow;
            const XINPUT_GAMEPAD& g = st.Gamepad;
            Report("XInput", int(i), xin[i], XInputButtons(g.wButtons), Scale(g.bLeftTrigger / 255.0, 1000),
                   Scale(g.bRightTrigger / 255.0, 1000), Scale(g.sThumbLX / 32768.0, 1000),
                   Scale(g.sThumbLY / 32768.0, 1000), Scale(g.sThumbRX / 32768.0, 1000),
                   Scale(g.sThumbRY / 32768.0, 1000));
        }
        if (xinNow > maxXin) maxXin = xinNow;

        auto pads = Gamepad::Gamepads();
        int n = int(pads.Size());
        if (n != wgiCount) {
            printf("  %s WGI: %d gamepad(s)\n", Now().c_str(), n);
            wgiCount = n;
            for (auto& s : wgi) s = Shown{};
        }
        if (n > maxWgi) maxWgi = n;
        for (int i = 0; i < n && i < 8; ++i) {
            GamepadReading r = pads.GetAt(uint32_t(i)).GetCurrentReading();
            Report("WGI", i, wgi[i], WgiButtons(r.Buttons), Scale(r.LeftTrigger, 1000), Scale(r.RightTrigger, 1000),
                   Scale(r.LeftThumbstickX, 1000), Scale(r.LeftThumbstickY, 1000), Scale(r.RightThumbstickX, 1000),
                   Scale(r.RightThumbstickY, 1000));
        }

        if ((xinNow || n) && !firstSeen) {
            firstSeen = now;
            rumbleAt = now + 5000;
        }
        if (rumbleStep >= 0 && firstSeen && now >= rumbleAt) {
            const RumbleStep& s = kRumble[rumbleStep];
            if (!s.wgi) {
                XINPUT_VIBRATION v = {WORD(s.left * 65535), WORD(s.right * 65535)};
                for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
                    if (xinConnected[i]) XInputSetState(i, &v);
            } else {
                GamepadVibration v;
                v.LeftMotor = s.left;
                v.RightMotor = s.right;
                v.LeftTrigger = s.lt;
                v.RightTrigger = s.rt;
                for (auto const& p : pads) p.Vibration(v);
            }
            if (s.what) printf("  %s SENT %s\n", Now().c_str(), s.what);
            rumbleAt = now + s.ms;
            if (++rumbleStep == int(sizeof kRumble / sizeof kRumble[0])) {
                rumbleStep = -1;
                printf("  %s rumble test done\n", Now().c_str());
            }
        }
        Sleep(4);
    }

    printf("Summary: XInput slots in use (most at once): %d; WGI gamepads (most at once): %d\n", maxXin, maxWgi);
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
        if (xin[i].changes) printf("  XInput slot %lu: %d input changes\n", i, xin[i].changes);
    for (int i = 0; i < 8; ++i)
        if (wgi[i].changes) printf("  WGI gamepad %d: %d input changes\n", i, wgi[i].changes);
    return 0;
}
