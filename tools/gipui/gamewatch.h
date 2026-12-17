// SPDX-License-Identifier: GPL-2.0-or-later
// gamewatch.h: whether a game is using the controllers, for the desktop
// controls (gipdongle's Radio::SetDesktop).
//
// A game here is the program in front, while virtual pads exist, if it has
// one of them open (IsGame):
// - a pad's own devices: an "Xbox Virtual Game Controller", or a device
//   Windows makes under one. XInput and DirectInput open those.
// - \Device\XboxGIP, Windows' Xbox controller driver, which
//   Windows.Gaming.Input opens instead. Chrome, Edge and the apps built on
//   them (Electron) open it too as soon as a pad exists, whether or not
//   anything reads it, so it doesn't count for a program that runs as several
//   processes of its own program file, as those do and games don't.
// Only the program in front counts, as Steam holds the pads whenever it runs,
// and Oxide never counts, as it reads XInput to draw them. A program that
// can't be looked into (anti-cheat protects some games) counts as a game.
//
// Include after gipdongle's driver.h, for Now().
#pragma once

#include "../gipbind/holders.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace gamewatch {

struct State {
    bool known = false;  // a program has been looked at
    bool game = false;   // the program in front uses the controllers
    bool sure = true;    // false: it couldn't be looked into, so it counts as a game
    std::wstring exe;    // the program in front, without its folder
};

// Windows' Xbox controller driver, which Windows.Gaming.Input reads through.
const std::wstring kGipDevice = L"\\device\\xboxgip";

// Whether a program counts as a game, from which of the controller devices it
// has open (`opened`: pad devices, kGipDevice) and whether it runs as several
// processes of its own program file.
inline bool IsGame(const std::set<std::wstring>& opened, bool severalProcesses) {
    for (const auto& d : opened)
        if (d != kGipDevice) return true;
    return opened.count(kGipDevice) && !severalProcesses;
}

// The virtual pads' devices, as device object names in lower case.
inline std::set<std::wstring> PadDevices() {
    std::set<std::wstring> names;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return names;
    SP_DEVINFO_DATA d = {sizeof d};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
        wchar_t id[512] = {}, pdo[256] = {};
        if (!SetupDiGetDeviceInstanceIdW(set, &d, id, 512, nullptr)) continue;
        const std::wstring up = holders::detail::Lower(id);
        if (up.rfind(L"swd\\xboxgipsynthetic\\", 0) != 0 && up.find(L"vid_045e&pid_02ff&ig_") == std::wstring::npos)
            continue;
        if (SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, nullptr,
                                              reinterpret_cast<BYTE*>(pdo), sizeof pdo - sizeof(wchar_t), nullptr))
            names.insert(holders::detail::Lower(pdo));
    }
    SetupDiDestroyDeviceInfoList(set);
    return names;
}

// Which of `devices` `name` (lower case) is, or is a path below; null if none.
inline const std::wstring* Match(const std::wstring& name, const std::set<std::wstring>& devices) {
    for (const auto& t : devices)
        if (name == t || (name.size() > t.size() && name.compare(0, t.size(), t) == 0 && name[t.size()] == L'\\'))
            return &t;
    return nullptr;
}

// Reads which devices a process has open.
class HandleReader {
public:
    HandleReader() {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        queryProcess_ = reinterpret_cast<QueryProcessFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
        queryObject_ = reinterpret_cast<holders::detail::QueryObjectFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryObject")));
        if (queryObject_) reader_ = std::make_unique<holders::detail::NameReader>(queryObject_);
        // the object type index of files, from a file of our own
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (nul == INVALID_HANDLE_VALUE) return;
        for (const Entry& e : Snapshot(GetCurrentProcess()))
            if (e.handle == nul) fileType_ = e.type;
        CloseHandle(nul);
    }

    // Which of `devices` process `pid` has open. *opened is false if it
    // couldn't be looked into.
    //
    // A name can't be read while another thread of the process waits on the
    // same handle (a pipe, mostly): each try waits kNameTimeoutMs, and such a
    // handle is not tried again. Busy programs have a dozen of them, and
    // without this, looking into one took 2 s every time.
    std::set<std::wstring> Find(DWORD pid, const std::set<std::wstring>& devices, bool* opened) {
        std::set<std::wstring> found;
        *opened = false;
        if (!reader_ || !fileType_) return found;
        HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_DUP_HANDLE, FALSE, pid);
        if (!p) return found;
        if (stuck_.size() > 64) stuck_.clear();  // mostly programs that have ended
        std::set<std::pair<HANDLE, ULONG>>& stuck = stuck_[pid];
        bool read = false;
        for (const Entry& e : Snapshot(p, &read)) {
            if (e.type != fileType_ || stuck.count({e.handle, e.access})) continue;
            HANDLE dup = nullptr;
            if (!DuplicateHandle(p, e.handle, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) continue;
            std::wstring name;
            if (reader_->Read(dup, &name, kNameTimeoutMs)) {
                if (const std::wstring* d = Match(holders::detail::Lower(name), devices)) found.insert(*d);
            } else {
                stuck.insert({e.handle, e.access});
            }
            CloseHandle(dup);
        }
        CloseHandle(p);
        *opened = read;
        return found;
    }

private:
    struct Entry {
        HANDLE handle;
        ULONG type, access;
    };
    // PROCESS_HANDLE_SNAPSHOT_INFORMATION and its entries (Windows 8 and later)
    struct RawEntry {
        HANDLE handle;
        ULONG_PTR handleCount, pointerCount;
        ULONG grantedAccess, objectTypeIndex, handleAttributes, reserved;
    };
    struct RawSnapshot {
        ULONG_PTR count, reserved;
        RawEntry handles[1];
    };
    using QueryProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static constexpr ULONG kProcessHandleInformation = 51;
    static constexpr DWORD kNameTimeoutMs = 25;  // a name that can be read takes microseconds

    std::vector<Entry> Snapshot(HANDLE p, bool* ok = nullptr) {
        std::vector<Entry> out;
        if (ok) *ok = false;
        if (!queryProcess_) return out;
        std::vector<BYTE> buf(1 << 16);
        ULONG need = 0;
        LONG status;
        while ((status = queryProcess_(p, kProcessHandleInformation, buf.data(), ULONG(buf.size()), &need)) ==
               holders::detail::kStatusInfoLengthMismatch)
            buf.resize(std::max<size_t>(need, buf.size()) + 4096);
        if (status < 0) return out;
        const auto* s = reinterpret_cast<const RawSnapshot*>(buf.data());
        for (ULONG_PTR i = 0; i < s->count; ++i)
            out.push_back({s->handles[i].handle, s->handles[i].objectTypeIndex, s->handles[i].grantedAccess});
        if (ok) *ok = true;
        return out;
    }

    QueryProcessFn queryProcess_ = nullptr;
    holders::detail::QueryObjectFn queryObject_ = nullptr;
    std::unique_ptr<holders::detail::NameReader> reader_;
    ULONG fileType_ = 0;
    std::map<DWORD, std::set<std::pair<HANDLE, ULONG>>> stuck_;  // by process: handles whose name can't be read
};

// A process's program file, without its folder; empty if it can't be read.
inline std::wstring ExeName(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    wchar_t path[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring exe;
    if (QueryFullProcessImageNameW(p, 0, path, &n)) {
        exe = path;
        exe = exe.substr(exe.find_last_of(L'\\') + 1);
    }
    CloseHandle(p);
    return exe;
}

// True if a child of process `pid` runs the same program file (`exe`, without
// its folder), as Chrome, Edge and Electron apps do.
inline bool RunsAsSeveral(DWORD pid, const std::wstring& exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {sizeof pe};
    bool several = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !several; ok = Process32NextW(snap, &pe))
        several = pe.th32ParentProcessID == pid && pe.th32ProcessID != pid && _wcsicmp(pe.szExeFile, exe.c_str()) == 0;
    CloseHandle(snap);
    return several;
}

// The process behind the window in front. For a Store app that is the app's
// own process, not the frame Windows draws around it.
inline DWORD ForegroundProcess(HWND* window) {
    HWND w = *window = GetForegroundWindow();
    DWORD pid = 0;
    if (!w || !GetWindowThreadProcessId(w, &pid)) return 0;
    if (holders::detail::Lower(ExeName(pid)) != L"applicationframehost.exe") return pid;
    struct Find {
        DWORD frame, app;
    } f = {pid, 0};
    EnumChildWindows(
        w,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* f = reinterpret_cast<Find*>(lp);
            DWORD p = 0;
            GetWindowThreadProcessId(child, &p);
            if (p && p != f->frame) {
                f->app = p;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&f));
    return f.app ? f.app : pid;
}

// Whether process `pid` is a game, given the pads' devices (PadDevices).
inline State Judge(HandleReader& handles, DWORD pid, const std::set<std::wstring>& pads) {
    State s;
    s.known = true;
    s.exe = ExeName(pid);
    if (pid == GetCurrentProcessId() || pads.empty()) return s;
    std::set<std::wstring> devices = pads;
    devices.insert(kGipDevice);
    bool opened = false;
    const std::set<std::wstring> open = handles.Find(pid, devices, &opened);
    s.game = IsGame(open, open.count(kGipDevice) && RunsAsSeveral(pid, s.exe));
    if (!opened) {
        s.game = true;
        s.sure = false;
    }
    return s;
}

// Watches the program in front on a thread of its own: at once when another
// window comes to the front, and every second meanwhile, as a game opens the
// pads a moment after it starts.
class Watch {
public:
    ~Watch() { Stop(); }

    // `report` gets whether desktop controls should be on: when that changes,
    // and every 2 s, so that a driver started since hears it too.
    void Start(std::function<void(bool desktop)> report) {
        if (thread_.joinable()) return;
        stop_ = false;
        thread_ = std::thread([this, report] { Run(report); });
    }

    // Waits for the thread to end, so `report` is never called after this.
    void Stop() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }

    State Get() {
        std::lock_guard<std::mutex> lock(mu_);
        return state_;
    }

private:
    void Run(std::function<void(bool)> report) {
        holders::detail::EnableDebugPrivilege();
        HandleReader handles;
        std::set<std::wstring> pads;
        HWND lastWindow = nullptr;
        ULONGLONG devicesAt = 0, checkAt = 0, reportAt = 0;
        bool desktop = false, reported = false;
        while (!stop_) {
            const ULONGLONG now = GetTickCount64();
            if (now >= devicesAt) {  // pads come and go with the controllers
                pads = PadDevices();
                devicesAt = now + 5000;
            }
            HWND window = nullptr;
            const DWORD pid = ForegroundProcess(&window);
            if (pid && (window != lastWindow || now >= checkAt)) {
                lastWindow = window;
                checkAt = now + 1000;
                const State s = Judge(handles, pid, pads);
                bool changed;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    changed = s.game != state_.game || !state_.known;
                    state_ = s;
                }
                if (changed && s.game)
                    printf("  %s %ls is in front and %s\n", Now().c_str(), s.exe.c_str(),
                           s.sure ? "has the controllers open: it's a game" : "can't be looked into: it counts as a game");
                if (!reported || desktop != !s.game) {
                    desktop = !s.game;
                    reported = true;
                    reportAt = 0;  // now
                }
            }
            if (reported && now >= reportAt) {
                report(desktop);
                reportAt = now + 2000;
            }
            Sleep(100);
        }
    }

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    State state_;
};

}  // namespace gamewatch
