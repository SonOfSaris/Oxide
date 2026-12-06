// gippower: try the known ways to turn an Xbox controller off from Windows.
//
// Methods, from least to most privilege:
//   gip-write  WriteFile a GIP power packet to \\.\XboxGIP          (no admin)
//   gip-ioctl  control IOCTL 0x40001C4C on \\.\XboxGIP              (no admin)
//   xinput     XInputPowerOffController, xinput1_4.dll ordinal 103 (no admin)
//   admin      control IOCTL 0x40001C4C on \\.\XboxGIP_Admin       (elevated; falls back
//              to running as SYSTEM through a temporary service)
//
// After each attempt the tool watches XInput to see whether the controller
// actually disconnected. Only sub-commands off (0x02) and idle-disconnect
// on/off (0x03/0x04) are exposed; reset and firmware-update modes are not.
// This is the experiment tool; day-to-day power-off goes through gipsvc/gipctl.
// See tools/gippower/README.md.

#include "../common/gip.h"

#include <xinput.h>

#include <cwchar>

namespace {

constexpr wchar_t kServiceName[] = L"gippower_tmp";

bool AllowedSubcommand(unsigned sub) {
    return sub == gip::kSubTurnOff || sub == gip::kSubIdleDisconnectOn || sub == gip::kSubIdleDisconnectOff;
}

const char* SubcommandName(unsigned sub) {
    switch (sub) {
    case gip::kSubTurnOff: return "turn off";
    case gip::kSubIdleDisconnectOn: return "enable idle disconnect";
    case gip::kSubIdleDisconnectOff: return "disable idle disconnect";
    default: return "?";
    }
}

// ---------------------------------------------------------------------------
// XInput
// ---------------------------------------------------------------------------

struct XInput {
    HMODULE module = nullptr;
    DWORD(WINAPI* getState)(DWORD, XINPUT_STATE*) = nullptr;
    DWORD(WINAPI* powerOff)(DWORD) = nullptr;  // undocumented, ordinal 103
};

template <typename T>
T ProcAs(HMODULE m, const char* name) {
    return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

bool LoadXInput(XInput& x) {
    x.module = LoadLibraryW(L"xinput1_4.dll");
    if (!x.module) return false;
    x.getState = ProcAs<decltype(x.getState)>(x.module, "XInputGetState");
    x.powerOff = ProcAs<decltype(x.powerOff)>(x.module, MAKEINTRESOURCEA(103));
    return x.getState != nullptr;
}

std::vector<DWORD> ConnectedSlots(const XInput& x) {
    std::vector<DWORD> slots;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE s;
        if (x.getState(i, &s) == ERROR_SUCCESS) slots.push_back(i);
    }
    return slots;
}

// Watches XInput for a controller disappearing. Returns true if one did.
bool WaitForDisconnect(const XInput& x, size_t before, DWORD timeoutMs) {
    ULONGLONG end = GetTickCount64() + timeoutMs;
    while (GetTickCount64() < end) {
        if (ConnectedSlots(x).size() < before) return true;
        Sleep(250);
    }
    return false;
}

// ---------------------------------------------------------------------------
// The temporary SYSTEM service used when the admin interface refuses an
// elevated administrator (as reported on Windows 11).
// ---------------------------------------------------------------------------

struct ServiceArgs {
    uint64_t deviceId = 0;
    unsigned sub = 0;
    std::wstring resultPath;
} g_svc;

SERVICE_STATUS_HANDLE g_svcHandle = nullptr;

void SetSvcState(DWORD state, DWORD exitCode) {
    SERVICE_STATUS s = {};
    s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s.dwCurrentState = state;
    s.dwWin32ExitCode = exitCode;
    SetServiceStatus(g_svcHandle, &s);
}

DWORD WINAPI SvcHandler(DWORD, DWORD, LPVOID, LPVOID) { return NO_ERROR; }

void WINAPI SvcMain(DWORD, LPWSTR*) {
    g_svcHandle = RegisterServiceCtrlHandlerExW(kServiceName, SvcHandler, nullptr);
    if (!g_svcHandle) return;
    SetSvcState(SERVICE_RUNNING, NO_ERROR);
    gip::Result r = gip::ControlAdmin(g_svc.deviceId, uint8_t(g_svc.sub));
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_svc.resultPath.c_str(), L"w") == 0 && f) {
        fprintf(f, "%s (as SYSTEM): %s\n", r.ok ? "ok" : "failed", r.Text().c_str());
        fclose(f);
    }
    SetSvcState(SERVICE_STOPPED, r.ok ? NO_ERROR : ERROR_GEN_FAILURE);
}

// Registers this exe as a demand-start LocalSystem service, runs it once with
// the request on its command line, waits for it to stop, then deletes it.
bool RunAsSystem(uint64_t deviceId, unsigned sub) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring result = std::wstring(temp) + L"gippower-svc-result.txt";
    DeleteFileW(result.c_str());

    wchar_t idText[32];
    swprintf_s(idText, L"%016llX", static_cast<unsigned long long>(deviceId));
    std::wstring bin = L"\"" + std::wstring(exe) + L"\" --svc --device " + idText + L" --subcmd " +
                       std::to_wstring(sub) + L" --result \"" + result + L"\"";

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        printf("  cannot open the service manager: %s\n", gip::ErrorText(GetLastError()).c_str());
        return false;
    }
    DWORD access = SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG | DELETE;
    SC_HANDLE svc = CreateServiceW(scm, kServiceName, L"gippower (temporary)", access, SERVICE_WIN32_OWN_PROCESS,
                                   SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE, bin.c_str(), nullptr, nullptr, nullptr,
                                   nullptr, nullptr);
    if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) {  // left over from an interrupted run
        svc = OpenServiceW(scm, kServiceName, access);
        if (svc)
            ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE,
                                 bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    }
    if (!svc) {
        printf("  cannot create the temporary service: %s\n", gip::ErrorText(GetLastError()).c_str());
        CloseServiceHandle(scm);
        return false;
    }
    printf("  created temporary service '%ls'\n", kServiceName);

    bool started = StartServiceW(svc, 0, nullptr) != FALSE;
    if (!started) printf("  cannot start the service: %s\n", gip::ErrorText(GetLastError()).c_str());
    for (int i = 0; started && i < 60; ++i) {
        SERVICE_STATUS st = {};
        if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
        Sleep(250);
    }
    bool deleted = DeleteService(svc) != FALSE;
    printf("  %s temporary service\n", deleted ? "deleted" : "COULD NOT DELETE");
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    FILE* f = nullptr;
    bool ok = false;
    if (_wfopen_s(&f, result.c_str(), L"r") == 0 && f) {
        char line[512] = {};
        if (fgets(line, sizeof line, f)) {
            printf("  service reported: %s", line);
            ok = strncmp(line, "ok", 2) == 0;
        }
        fclose(f);
        DeleteFileW(result.c_str());
    } else if (started) {
        printf("  the service left no result file\n");
    }
    return ok;
}

// Admin sub-command: directly if we can, else through the temporary service.
bool AdminWithFallback(uint64_t id, unsigned sub) {
    gip::Result r = gip::ControlAdmin(id, uint8_t(sub));
    printf("  as %s: %s\n", gip::IsSystem() ? "SYSTEM" : "administrator", r.Text().c_str());
    if (r.ok || gip::IsSystem()) return r.ok;
    printf("  retrying as SYSTEM through a temporary service\n");
    return RunAsSystem(id, sub);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

struct Options {
    std::wstring command, method, idleState;
    bool haveDevice = false;
    uint64_t device = 0;
    int slot = -1;
};

void Usage() {
    printf(
        "gippower: turn an Xbox controller off from Windows (experimental)\n\n"
        "  gippower list\n"
        "  gippower off <method> [--device <id>] [--slot <n>]\n"
        "      methods: gip-write, gip-ioctl, xinput, admin\n"
        "  gippower idle <on|off> [--device <id>]     (admin; experimental)\n\n"
        "--device takes the 16-hex-digit ID shown by 'list'. --slot is the XInput\n"
        "slot (0-3) used by the xinput method. Both default to the only connected\n"
        "controller. 'admin' and 'idle' must run from an elevated terminal.\n");
}

// Picks the target device: --device if given, else the single connected one.
bool PickDevice(const Options& o, uint64_t* id) {
    if (o.haveDevice) {
        *id = o.device;
        return true;
    }
    DWORD err = 0;
    std::vector<gip::Device> devices = gip::DiscoverAll(&err);
    if (err != ERROR_SUCCESS) {
        printf("No controller found (cannot open \\\\.\\XboxGIP: %s)\n", gip::ErrorText(err).c_str());
        return false;
    }
    if (devices.size() == 1) {
        *id = devices[0].id;
        printf("Target: device %s (%04X:%04X, fw %s)\n", gip::IdText(devices[0].id).c_str(), devices[0].vid,
               devices[0].pid, devices[0].fw.c_str());
        return true;
    }
    printf(devices.empty() ? "No controller announced itself.\n"
                           : "More than one controller is connected; pick one with --device.\n");
    return false;
}

int CmdList() {
    DWORD err = 0;
    std::vector<gip::Device> devices = gip::DiscoverAll(&err);
    if (err != ERROR_SUCCESS) {
        printf("Cannot open \\\\.\\XboxGIP: %s\n", gip::ErrorText(err).c_str());
    } else {
        printf("GIP devices: %zu\n", devices.size());
        for (const auto& d : devices)
            printf("  device %s  %04X:%04X  fw %s\n", gip::IdText(d.id).c_str(), d.vid, d.pid, d.fw.c_str());
    }
    XInput x;
    if (LoadXInput(x)) {
        std::vector<DWORD> slots = ConnectedSlots(x);
        printf("XInput slots in use:");
        for (DWORD s : slots) printf(" %lu", s);
        printf(slots.empty() ? " none\n" : "\n");
    }
    return 0;
}

// Reports whether the controller dropped off XInput after an attempt.
int Verify(const XInput& x, size_t before, bool callOk) {
    if (!callOk) {
        printf("Result: refused, controller left on.\n");
        return 1;
    }
    printf("Watching for the controller to disconnect (5 s)...\n");
    if (WaitForDisconnect(x, before, 5000)) {
        printf("Result: controller DISCONNECTED. Press the Xbox button to turn it back on.\n");
        return 0;
    }
    printf("Result: call succeeded but the controller is still connected.\n");
    return 1;
}

int CmdOff(const Options& o) {
    XInput x;
    if (!LoadXInput(x)) {
        printf("Cannot load xinput1_4.dll: %s\n", gip::ErrorText(GetLastError()).c_str());
        return 1;
    }
    size_t before = ConnectedSlots(x).size();

    if (o.method == L"xinput") {
        printf("Method xinput: XInputPowerOffController (xinput1_4.dll ordinal 103)\n");
        if (!x.powerOff) {
            printf("Ordinal 103 is not exported by this xinput1_4.dll.\n");
            return 1;
        }
        std::vector<DWORD> slots = ConnectedSlots(x);
        DWORD slot;
        if (o.slot >= 0) {
            slot = DWORD(o.slot);
        } else if (slots.size() == 1) {
            slot = slots[0];
        } else {
            printf(slots.empty() ? "No XInput controller connected.\n" : "Several slots in use; pick one with --slot.\n");
            return 1;
        }
        DWORD r = x.powerOff(slot);
        printf("  slot %lu -> returned %s\n", slot, r == ERROR_SUCCESS ? "ERROR_SUCCESS" : gip::ErrorText(r).c_str());
        return Verify(x, before, r == ERROR_SUCCESS);
    }

    uint64_t id = 0;
    if (!PickDevice(o, &id)) return 1;

    if (o.method == L"gip-write") {
        printf("Method gip-write: WriteFile of GIP POWER (0x05) mode OFF (0x04) to \\\\.\\XboxGIP\n");
        DWORD err = 0;
        HANDLE h = gip::Open(&err);
        if (h == INVALID_HANDLE_VALUE) {
            printf("Cannot open \\\\.\\XboxGIP: %s\n", gip::ErrorText(err).c_str());
            return 1;
        }
        gip::Ioctl(h, gip::kIoctlReenumerate, nullptr, 0, &err);  // register as a caller, as xbledctl does
        uint8_t pkt[21] = {};
        memcpy(pkt, &id, 8);
        pkt[8] = 0x05;   // command: power
        pkt[9] = 0x20;   // options: internal
        pkt[10] = 1;     // sequence
        pkt[12] = 1;     // payload length
        pkt[20] = 0x04;  // mode: off
        bool ok = gip::Write(h, pkt, sizeof pkt, &err);
        CloseHandle(h);
        printf("  -> %s\n", ok ? "accepted" : gip::ErrorText(err).c_str());
        return Verify(x, before, ok);
    }

    if (o.method == L"gip-ioctl") {
        printf("Method gip-ioctl: IOCTL 0x40001C4C (turn off) on \\\\.\\XboxGIP\n");
        gip::Result r = gip::ControlRegular(id, gip::kSubTurnOff);
        printf("  -> %s\n", r.Text().c_str());
        return Verify(x, before, r.ok);
    }

    if (o.method == L"admin") {
        printf("Method admin: IOCTL 0x40001C4C (turn off) on \\\\.\\XboxGIP_Admin\n");
        if (!gip::IsElevated() && !gip::IsSystem()) {
            printf("  This method needs an elevated terminal (Run as administrator).\n");
            return 1;
        }
        return Verify(x, before, AdminWithFallback(id, gip::kSubTurnOff));
    }

    printf("Unknown method.\n\n");
    Usage();
    return 2;
}

int CmdIdle(const Options& o) {
    unsigned sub = o.idleState == L"on"    ? gip::kSubIdleDisconnectOn
                   : o.idleState == L"off" ? gip::kSubIdleDisconnectOff
                                           : 0;
    if (!sub) {
        Usage();
        return 2;
    }
    if (!gip::IsElevated() && !gip::IsSystem()) {
        printf("'idle' needs an elevated terminal (Run as administrator).\n");
        return 1;
    }
    uint64_t id = 0;
    if (!PickDevice(o, &id)) return 1;
    printf("Admin sub-command 0x%02X (%s) for device %s\n", sub, SubcommandName(sub), gip::IdText(id).c_str());
    bool ok = AdminWithFallback(id, sub);
    printf(ok ? "Accepted. The effect is not verified; it only shows over idle time.\n" : "Refused.\n");
    return ok ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    Options o;
    bool svcMode = false;
    std::vector<std::wstring> positional;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--svc") {
            svcMode = true;
        } else if (a == L"--device" && i + 1 < argc) {
            o.device = wcstoull(argv[++i], nullptr, 16);
            o.haveDevice = true;
        } else if (a == L"--slot" && i + 1 < argc) {
            o.slot = _wtoi(argv[++i]);
        } else if (a == L"--subcmd" && i + 1 < argc) {
            g_svc.sub = unsigned(_wtoi(argv[++i]));
        } else if (a == L"--result" && i + 1 < argc) {
            g_svc.resultPath = argv[++i];
        } else if (a == L"-h" || a == L"--help") {
            Usage();
            return 0;
        } else {
            positional.push_back(a);
        }
    }

    if (svcMode) {
        if (!o.haveDevice || !AllowedSubcommand(g_svc.sub) || g_svc.resultPath.empty()) return 2;
        g_svc.deviceId = o.device;
        wchar_t name[32];
        wcscpy_s(name, kServiceName);
        SERVICE_TABLE_ENTRYW table[] = {{name, SvcMain}, {nullptr, nullptr}};
        return StartServiceCtrlDispatcherW(table) ? 0 : 1;
    }

    if (positional.empty()) {
        Usage();
        return 2;
    }
    o.command = positional[0];
    if (o.command == L"list") return CmdList();
    if (o.command == L"off" && positional.size() == 2) {
        o.method = positional[1];
        return CmdOff(o);
    }
    if (o.command == L"idle" && positional.size() == 2) {
        o.idleState = positional[1];
        return CmdIdle(o);
    }
    Usage();
    return 2;
}
