// gipvpad: prototype for Windows' built-in virtual Xbox controller
// (xboxgipsynthetic.dll, present since Windows 10 2004). It creates one
// virtual controller, connects it, and drives it with a fixed pattern so
// other programs can check what they see. See tools/gipvpad/README.md.
//
// The DLL is undocumented. Signatures come from GipSyntheticEx (MIT) and from
// reading the DLL's disassembly on Windows 10 19045:
//   CreateController(ULONG type, void** controller)  type must be 0
//   Connect(void* controller)
//   GetDeviceId(void* controller, UINT64* id)        out type assumed
//   SendReport(void* controller, ULONG type, void* buf, ULONG size)
//       type 0: gamepad report, at least 14 bytes; type 1: at least 4 bytes;
//       size at most 0x800; fails with ERROR_NOT_CONNECTED before Connect
//   Disconnect(void* controller), RemoveController(void* controller)
//   RegisterReportCallback(void* controller, LONG kind /* 0 or -1 */, callback, void* context)
//       callback(controller, kind, const BYTE* buf, ULONG size), as observed:
//       kind 0  = rumble from games, 12 bytes: motor mask (0x0F), left
//                 trigger, right trigger, left, right (each 0-100), 7 more bytes
//       kind -1 = 8-byte state message at connect and disconnect
//       The context pointer is not among the first four arguments.

#include "../common/gip.h"

#include <objbase.h>
#include <xinput.h>

#include <cmath>
#include <cwchar>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "xinput.lib")

namespace {

using CreateFn = HRESULT (*)(ULONG, void**);
using HandleFn = HRESULT (*)(void*);
using DeviceIdFn = HRESULT (*)(void*, UINT64*);
using SendFn = HRESULT (*)(void*, ULONG, void*, ULONG);
// (pad, kind, callback, context). kind is 0 or -1; the DLL keeps one callback
// and context per kind and sizes a buffer for it (12 bytes for kind 0, 8 for
// kind -1). The callback is declared with four raw arguments so the probe can
// log them; they turned out to be (controller, kind, buffer, size).
using ProbeCallback = HRESULT (*)(ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR);
using RegisterFn = HRESULT (*)(void*, LONG, ProbeCallback, void*);

struct Synthetic {
    CreateFn create = nullptr;
    HandleFn connect = nullptr, disconnect = nullptr, remove = nullptr;
    DeviceIdFn deviceId = nullptr;
    SendFn send = nullptr;
    RegisterFn registerCallback = nullptr;
};

bool g_probeCallbacks = false;
int g_forwardSlot = -1;  // XInput slot of a real controller to receive the virtual pad's rumble

// Kind-0 callback for --forward-rumble. Buffer: motor mask, left trigger,
// right trigger, left, right, each motor 0-100. XInput has no trigger motors,
// so only the two main motors are forwarded.
HRESULT ForwardRumble(ULONG_PTR, ULONG_PTR kind, ULONG_PTR buf, ULONG_PTR size) {
    if (kind != 0 || size < 5 || !buf) return S_OK;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(buf);
    auto toXInput = [](uint8_t pct) { return WORD(pct >= 100 ? 65535 : pct * 65535u / 100); };
    XINPUT_VIBRATION vib = {toXInput(b[3]), toXInput(b[4])};
    DWORD r = XInputSetState(DWORD(g_forwardSlot), &vib);
    SYSTEMTIME t;
    GetLocalTime(&t);
    printf("  %02u:%02u:%02u.%03u rumble left %3u%% right %3u%% (triggers %u%%/%u%%) -> slot %d: %s\n", t.wHour,
           t.wMinute, t.wSecond, t.wMilliseconds, b[3], b[4], b[1], b[2], g_forwardSlot,
           r == ERROR_SUCCESS ? "ok" : gip::ErrorText(r).c_str());
    return S_OK;
}

// --- Callback probe -------------------------------------------------------
// The callback's signature is unknown. On x64 the first four arguments travel
// in registers and the caller cleans up, so a four-argument function can log
// whatever the DLL passes. Arguments that point at readable memory get their
// first bytes dumped; nothing else is dereferenced.

struct CallbackTag {
    const char* name;
};
CallbackTag g_tagKind0{"kind 0"};
CallbackTag g_tagKindMinus1{"kind -1"};

std::string DumpIfReadable(ULONG_PTR p, size_t n) {
    if (p < 0x10000) return "";
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return "";
    DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                     PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & readable) || (mbi.Protect & PAGE_GUARD)) return "";
    ULONG_PTR end = reinterpret_cast<ULONG_PTR>(mbi.BaseAddress) + mbi.RegionSize;
    if (p + n > end) n = size_t(end - p);
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        char b[4];
        snprintf(b, sizeof b, "%02x ", reinterpret_cast<const uint8_t*>(p)[i]);
        s += b;
    }
    return s;
}

std::string DescribeArg(ULONG_PTR v) {
    char b[64];
    if (v == reinterpret_cast<ULONG_PTR>(&g_tagKind0) || v == reinterpret_cast<ULONG_PTR>(&g_tagKindMinus1)) {
        snprintf(b, sizeof b, "<our context: %s>", reinterpret_cast<CallbackTag*>(v)->name);
        return b;
    }
    if (v < 0x10000) {
        snprintf(b, sizeof b, "%llu", static_cast<unsigned long long>(v));
        return b;
    }
    snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    std::string bytes = DumpIfReadable(v, 24);
    return bytes.empty() ? std::string(b) : std::string(b) + " -> [ " + bytes + "]";
}

HRESULT ProbeReportCallback(ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    printf("  CALLBACK %02u:%02u:%02u.%03u\n    arg1 %s\n    arg2 %s\n    arg3 %s\n    arg4 %s\n", t.wHour, t.wMinute,
           t.wSecond, t.wMilliseconds, DescribeArg(a).c_str(), DescribeArg(b).c_str(), DescribeArg(c).c_str(),
           DescribeArg(d).c_str());
    return S_OK;
}

template <typename T>
T ProcAs(HMODULE m, const char* name) {
    return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

bool Load(Synthetic& s) {
    HMODULE m = LoadLibraryW(L"xboxgipsynthetic.dll");
    if (!m) return false;
    s.create = ProcAs<CreateFn>(m, "SyntheticController_CreateController");
    s.connect = ProcAs<HandleFn>(m, "SyntheticController_Connect");
    s.disconnect = ProcAs<HandleFn>(m, "SyntheticController_Disconnect");
    s.remove = ProcAs<HandleFn>(m, "SyntheticController_RemoveController");
    s.deviceId = ProcAs<DeviceIdFn>(m, "SyntheticController_GetDeviceId");
    s.send = ProcAs<SendFn>(m, "SyntheticController_SendReport");
    s.registerCallback = ProcAs<RegisterFn>(m, "SyntheticController_RegisterReportCallback");
    return s.create && s.connect && s.disconnect && s.remove && s.deviceId && s.send && s.registerCallback;
}

std::string Hr(HRESULT hr) {
    char b[24];
    snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) return std::string(b) + " (ok)";
    std::string text = gip::ErrorText(DWORD(hr));  // "error N: message"
    size_t colon = text.find(": ");
    return std::string(b) + (colon == std::string::npos ? "" : " " + text.substr(colon + 2));
}

void Put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}

struct Pattern {
    uint16_t buttons, lt, rt;
    int16_t lx, ly, rx, ry;
};

// A 4-second cycle: A held for the first half, B for the second; left
// trigger ramps up while the right ramps down; left stick circles; right
// stick stays at (+10000, -10000) so a reader can check exact values.
Pattern PatternAt(ULONGLONG ms) {
    constexpr double kTwoPi = 6.283185307179586;
    double phase = double(ms % 4000) / 4000.0;
    Pattern p;
    p.buttons = phase < 0.5 ? 0x0010 : 0x0020;  // GIP: A = 0x10, B = 0x20
    p.lt = uint16_t(phase * 1023.0);
    p.rt = uint16_t(1023 - p.lt);
    p.lx = int16_t(20000.0 * std::cos(kTwoPi * phase));
    p.ly = int16_t(20000.0 * std::sin(kTwoPi * phase));
    p.rx = 10000;
    p.ry = -10000;
    return p;
}

// GIP gamepad input report: buttons, LT, RT (0-1023), LX, LY, RX, RY.
void Encode(const Pattern& p, uint8_t* r) {
    Put16(r + 0, p.buttons);
    Put16(r + 2, p.lt);
    Put16(r + 4, p.rt);
    Put16(r + 6, uint16_t(p.lx));
    Put16(r + 8, uint16_t(p.ly));
    Put16(r + 10, uint16_t(p.rx));
    Put16(r + 12, uint16_t(p.ry));
}

// One full lifetime of a virtual controller: create, connect, drive, remove.
// Returns the number of failed reports, or -1 if setup failed.
int RunCycle(const Synthetic& s, int seconds) {
    void* pad = nullptr;
    HRESULT hr = s.create(0, &pad);
    printf("CreateController(0)  -> %s, handle %p\n", Hr(hr).c_str(), pad);
    if (FAILED(hr)) return -1;

    if (g_forwardSlot >= 0) {
        hr = s.registerCallback(pad, 0, ForwardRumble, nullptr);
        printf("RegisterReportCallback(kind 0, forward to slot %d) -> %s\n", g_forwardSlot, Hr(hr).c_str());
    } else if (g_probeCallbacks) {
        hr = s.registerCallback(pad, 0, ProbeReportCallback, &g_tagKind0);
        printf("RegisterReportCallback(kind 0)  -> %s\n", Hr(hr).c_str());
    }
    if (g_probeCallbacks) {
        hr = s.registerCallback(pad, -1, ProbeReportCallback, &g_tagKindMinus1);
        printf("RegisterReportCallback(kind -1) -> %s\n", Hr(hr).c_str());
    }

    hr = s.connect(pad);
    printf("Connect              -> %s\n", Hr(hr).c_str());
    if (FAILED(hr)) {
        s.remove(pad);
        return -1;
    }

    UINT64 id = 0;
    hr = s.deviceId(pad, &id);
    printf("GetDeviceId          -> %s, id %s\n", Hr(hr).c_str(), gip::IdText(id).c_str());

    printf("Sending the pattern for %d s (A/B alternate every 2 s, RS fixed at +10000,-10000)\n", seconds);
    ULONGLONG start = GetTickCount64(), nextPrint = 0;
    unsigned sent = 0, failed = 0;
    HRESULT lastFail = S_OK;
    for (;;) {
        ULONGLONG ms = GetTickCount64() - start;
        if (ms >= ULONGLONG(seconds) * 1000) break;
        Pattern p = PatternAt(ms);
        uint8_t report[14];
        Encode(p, report);
        hr = s.send(pad, 0, report, sizeof report);
        if (SUCCEEDED(hr)) {
            ++sent;
        } else {
            ++failed;
            lastFail = hr;
        }
        if (ms >= nextPrint) {
            printf("  t=%5.1fs sent %u failed %u%s  %s LT %4u RT %4u LS(%+6d,%+6d) RS(%+6d,%+6d)\n", ms / 1000.0, sent,
                   failed, failed ? (" last " + Hr(lastFail)).c_str() : "", p.buttons == 0x10 ? "A" : "B", p.lt,
                   p.rt, p.lx, p.ly, p.rx, p.ry);
            nextPrint += 2000;
        }
        Sleep(16);
    }

    printf("Disconnect           -> %s\n", Hr(s.disconnect(pad)).c_str());
    printf("RemoveController     -> %s\n", Hr(s.remove(pad)).c_str());
    if (g_forwardSlot >= 0) {  // never leave the real controller buzzing
        XINPUT_VIBRATION stop = {0, 0};
        XInputSetState(DWORD(g_forwardSlot), &stop);
    }
    printf("Cycle done: %u reports sent, %u failed.\n", sent, failed);
    return int(failed);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    int seconds = 20, cycles = 1;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--seconds" && i + 1 < argc) {
            seconds = _wtoi(argv[++i]);
        } else if (a == L"--cycles" && i + 1 < argc) {
            cycles = _wtoi(argv[++i]);
        } else if (a == L"--callbacks") {
            g_probeCallbacks = true;
        } else if (a == L"--forward-rumble" && i + 1 < argc) {
            g_forwardSlot = _wtoi(argv[++i]);
            if (g_forwardSlot < 0 || g_forwardSlot > 3) {
                printf("--forward-rumble takes an XInput slot, 0-3.\n");
                return 2;
            }
        } else {
            printf(
                "Usage: gipvpad [--seconds N] [--cycles N] [--callbacks] [--forward-rumble <slot>]\n"
                "  defaults: 20 s, 1 cycle. --forward-rumble sends the virtual pad's rumble to the\n"
                "  real controller in that XInput slot.\n");
            return 2;
        }
    }
    setvbuf(stdout, nullptr, _IONBF, 0);  // output may go to a file while other tools watch
    printf("gipvpad: elevated=%s\n", gip::IsElevated() ? "yes" : "no");

    // The DLL uses COM internally and fails with CO_E_NOTINITIALIZED without
    // this. COM is deliberately never uninitialized: the DLL keeps COM objects
    // alive after RemoveController, and process exit cleans up.
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    printf("CoInitializeEx(MTA)  -> %s\n", Hr(co).c_str());

    Synthetic s;
    if (!Load(s)) {
        printf("Cannot load xboxgipsynthetic.dll or its exports: %s\n", gip::ErrorText(GetLastError()).c_str());
        return 1;
    }

    int totalFailed = 0;
    for (int c = 1; c <= cycles; ++c) {
        printf("--- cycle %d of %d\n", c, cycles);
        int failed = RunCycle(s, seconds);
        if (failed < 0) return 1;
        totalFailed += failed;
        if (c < cycles) Sleep(1500);
    }
    printf("All cycles done; exiting (%d failed reports).\n", totalFailed);
    return totalFailed ? 1 : 0;
}
