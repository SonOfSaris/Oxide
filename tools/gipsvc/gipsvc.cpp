// gipsvc: background helper that turns Xbox controllers off on request, so
// normal programs can do it without a UAC prompt, (policy permitting) turns
// them all off when the PC goes to sleep, and puts the adapter back on
// Microsoft's driver when Oxide ends.
//
// Runs as the Windows service "XboxGipHelper" under LocalService, or under
// LocalSystem only if LocalService cannot reach the driver. It answers
// one-line requests on \\.\pipe\XboxGipHelper (protocol in common/helper.h):
//   status                  account, driver path, policy, guard, recent actions
//   list                    connected controllers
//   off [all|<id>]          turn controllers off
//   policy [sleep on|off]   show or set "turn controllers off on sleep"
//   guard                   (administrators) when the asking program ends, put
//                           the adapter back on Microsoft's driver
// Only local interactive users and administrators may open the pipe. The
// policy lives in the service's Parameters registry key (OffOnSleep, default 1),
// and so does the guard (GuardPid, GuardStarted) until the adapter is back.
//
// From an elevated terminal:
//   gipsvc install [--system]   copy it and gipbind to Program Files, register, start
//   gipsvc uninstall            stop, unregister, remove the copies
// See tools/gipsvc/README.md.

#include "../common/gip.h"
#include "../common/helper.h"
#include "../gipbind/adapter.h"
#include "../gipbind/run.h"

#include <fcntl.h>
#include <io.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace {

constexpr wchar_t kDisplayName[] = L"Xbox Controller Helper (XboxControllerCustom)";
constexpr wchar_t kDescription[] =
    L"Turns Xbox controllers off on request from local programs, and gives the Xbox Wireless Adapter back to "
    L"Microsoft's driver when Oxide ends. Part of XboxControllerCustom.";
constexpr char kVersion[] = "0.2";

// Interactive users get read/write; SYSTEM and Administrators get full access.
// Nobody else, and remote clients are rejected at creation time too.
constexpr wchar_t kPipeSddl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)";

// ---------------------------------------------------------------------------
// Service state. The pipe thread and the service control thread (power
// events) both run requests; g_probe and g_account are set before either.
// ---------------------------------------------------------------------------

struct Probe {
    gip::Result regular;  // control IOCTL on \\.\XboxGIP with a device ID that cannot exist
    gip::Result admin;    // opening \\.\XboxGIP_Admin
    bool regularAllowed = false;
};

Probe g_probe;
std::string g_account;
std::atomic<bool> g_offOnSleep{true};
std::mutex g_recentMu;
std::deque<std::string> g_recent;
HANDLE g_stopEvent = nullptr;
SERVICE_STATUS_HANDLE g_statusHandle = nullptr;

std::string Now() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char b[32];
    snprintf(b, sizeof b, "%04u-%02u-%02u %02u:%02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

// Keeps a line for `status`, and writes it to the log (ServiceMain points
// stdout at gipsvc.log, beside the service's program).
void Remember(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_recentMu);
    g_recent.push_back(Now() + "  " + line);
    while (g_recent.size() > 20) g_recent.pop_front();
    printf("%s\n", g_recent.back().c_str());
}

// The service's own folder, with a trailing backslash: Program Files, where
// only administrators can change what it runs.
std::wstring OwnFolder() {
    wchar_t self[MAX_PATH];
    const std::wstring path(self, GetModuleFileNameW(nullptr, self, MAX_PATH));
    return path.substr(0, path.find_last_of(L'\\') + 1);
}

// The service's output goes to gipsvc.log in its own folder, where only
// administrators can change it. It starts afresh once past 1 MB. Others can
// read it meanwhile: _wfreopen_s would have opened it for the service alone.
void OpenLog() {
    const std::wstring path = OwnFolder() + L"gipsvc.log";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) &&
        (a.nFileSizeHigh || a.nFileSizeLow > 1024 * 1024))
        DeleteFileW(path.c_str());
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILE* f = nullptr;
    freopen_s(&f, "NUL", "w", stdout);  // a service starts without a usable stdout
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_APPEND | _O_TEXT);
    if (fd < 0 || _dup2(fd, _fileno(stdout)) != 0) return;
    setvbuf(stdout, nullptr, _IONBF, 0);
}

// ---------------------------------------------------------------------------
// Policy, stored under the service's own registry key
// ---------------------------------------------------------------------------

std::wstring ParamsKey() {
    return std::wstring(L"SYSTEM\\CurrentControlSet\\Services\\") + helper::kServiceName + L"\\Parameters";
}

bool LoadOffOnSleep() {
    DWORD value = 1, size = sizeof value;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), L"OffOnSleep", RRF_RT_REG_DWORD, nullptr, &value,
                     &size) != ERROR_SUCCESS)
        return true;  // default: on
    return value != 0;
}

LSTATUS SaveOffOnSleep(bool on) {
    HKEY key;
    LSTATUS s = RegCreateKeyExW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                                nullptr);
    if (s != ERROR_SUCCESS) return s;
    DWORD value = on ? 1 : 0;
    s = RegSetValueExW(key, L"OffOnSleep", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof value);
    RegCloseKey(key);
    return s;
}

const char* OnOff(bool on) { return on ? "on" : "off"; }

std::string AccountName() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return "?";
    uint8_t buf[256];
    DWORD n = 0;
    std::string result = "?";
    if (GetTokenInformation(token, TokenUser, buf, sizeof buf, &n)) {
        char name[128], domain[128];
        DWORD nameLen = sizeof name, domainLen = sizeof domain;
        SID_NAME_USE use;
        if (LookupAccountSidA(nullptr, reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, name, &nameLen, domain,
                              &domainLen, &use))
            result = std::string(domain) + "\\" + name;
    }
    CloseHandle(token);
    return result;
}

// Works out which driver path this account can use, without touching a real
// controller: the regular-interface probe targets a device ID that cannot
// exist, so the driver either refuses the caller (error 5) or fails to find it.
Probe RunProbe() {
    Probe p;
    p.regular = gip::ControlRegular(0x00000000DEADBEEFull, gip::kSubTurnOff);
    bool reachedIoctl = std::strcmp(p.regular.stage, "ioctl") == 0;
    p.regularAllowed = p.regular.ok || (reachedIoctl && p.regular.err != ERROR_ACCESS_DENIED &&
                                        p.regular.err != ERROR_PRIVILEGE_NOT_HELD);
    HANDLE h = CreateFileW(gip::kAdminPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        p.admin.ok = true;
        CloseHandle(h);
    } else {
        p.admin.err = GetLastError();
        p.admin.stage = "open";
    }
    return p;
}

const char* ControlPath(const Probe& p) { return p.regularAllowed ? "regular" : p.admin.ok ? "admin" : "none"; }

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

bool IsPresent(uint64_t id) {
    DWORD err = 0;
    for (const auto& d : gip::DiscoverAll(&err))
        if (d.id == id) return true;
    return false;
}

// Polls until the controller stops announcing itself.
bool WaitGone(uint64_t id, DWORD timeoutMs, ULONGLONG* elapsedMs) {
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < timeoutMs) {
        if (!IsPresent(id)) {
            *elapsedMs = GetTickCount64() - start;
            return true;
        }
        if (WaitForSingleObject(g_stopEvent, 300) == WAIT_OBJECT_0) break;
    }
    return false;
}

// Sends the power-off request, trying first the interface the startup probe
// found usable. Returns the interface used, or nullptr if both refused.
const char* SendOff(uint64_t id, std::string* refusal) {
    bool regularFirst = g_probe.regularAllowed;
    for (int i = 0; i < 2; ++i) {
        bool regular = (i == 0) == regularFirst;
        gip::Result r = regular ? gip::ControlRegular(id, gip::kSubTurnOff) : gip::ControlAdmin(id, gip::kSubTurnOff);
        if (r.ok) return regular ? "XboxGIP" : "XboxGIP_Admin";
        if (!refusal->empty()) *refusal += "; ";
        *refusal += std::string(regular ? "XboxGIP " : "XboxGIP_Admin ") + r.Text();
    }
    return nullptr;
}

bool TurnOff(uint64_t id, std::string* line) {
    std::string refusal;
    const char* via = SendOff(id, &refusal);
    if (!via) {
        *line = gip::IdText(id) + ": refused (" + refusal + ")";
        Remember("off " + *line);
        return false;
    }
    ULONGLONG ms = 0;
    bool gone = WaitGone(id, 5000, &ms);
    *line = gip::IdText(id) + ": off via " + via +
            (gone ? ", disconnected after " + std::to_string(ms) + " ms" : ", accepted but still connected after 5 s");
    Remember("off " + *line);
    return gone;
}

// Runs on the service control thread when Windows announces sleep. Windows
// gives only a couple of seconds, so this sends the requests without waiting
// to see the controllers disconnect.
void OnSuspend() {
    if (!g_offOnSleep.load()) {
        Remember("sleep: policy is off, controllers left alone");
        return;
    }
    DWORD err = 0;
    std::vector<gip::Device> devices = gip::DiscoverAll(&err);
    if (devices.empty()) {
        Remember("sleep: no controllers connected");
        return;
    }
    for (const auto& d : devices) {
        std::string refusal;
        const char* via = SendOff(d.id, &refusal);
        Remember("sleep: " + gip::IdText(d.id) +
                 (via ? std::string(" turned off via ") + via : " refused (" + refusal + ")"));
    }
}

// ---------------------------------------------------------------------------
// The adapter guard: Microsoft's driver comes back when Oxide ends
//
// Oxide takes the Xbox Wireless Adapter for our own driver while it runs. It
// asks for the guard first, and the service then holds a handle to Oxide's
// process. When that process ends, however it ends (closed, ended in Task
// Manager, crashed, or closed by a shutdown), the service runs gipbind
// microsoft from its own folder. Nothing in Oxide has to run for that.
//
// The guard is kept in the registry until the adapter is back. If the service
// stops first (a shutdown, a power cut), it puts the adapter back when it next
// starts, unless the same Oxide is still running.
// ---------------------------------------------------------------------------

constexpr int kHandBackTries = 3;         // then wait for the service's next start
constexpr DWORD kPreshutdownMs = 60000;  // how long a shutdown waits for a hand-back under way

struct Guard {
    std::mutex mu;
    std::condition_variable idle;  // a hand-back run ended
    HANDLE process = nullptr;      // the program watched, until it ends
    DWORD pid = 0;
    std::string name;
    bool owed = false;     // it has ended, and the adapter is not back yet
    bool running = false;  // gipbind microsoft is running
    int failures = 0;      // since it ended
};

Guard g_guard;
HANDLE g_guardChanged = nullptr;  // wakes the hand-back thread

void SaveGuard(DWORD pid, ULONGLONG started) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return;
    RegSetValueExW(key, L"GuardPid", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&pid), sizeof pid);
    RegSetValueExW(key, L"GuardStarted", 0, REG_QWORD, reinterpret_cast<const BYTE*>(&started), sizeof started);
    RegCloseKey(key);
}

void ClearGuard() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return;
    RegDeleteValueW(key, L"GuardPid");
    RegDeleteValueW(key, L"GuardStarted");
    RegCloseKey(key);
}

bool LoadGuard(DWORD* pid, ULONGLONG* started) {
    DWORD size = sizeof *pid;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), L"GuardPid", RRF_RT_REG_DWORD, nullptr, pid, &size) !=
        ERROR_SUCCESS)
        return false;
    size = sizeof *started;
    *started = 0;
    RegGetValueW(HKEY_LOCAL_MACHINE, ParamsKey().c_str(), L"GuardStarted", RRF_RT_REG_QWORD, nullptr, started, &size);
    return true;
}

// When the process started: with its id, it names one process for good.
ULONGLONG StartTime(HANDLE process) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (ULONGLONG(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::string ProcessName(HANDLE process) {
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    if (!QueryFullProcessImageNameW(process, 0, path, &n)) return "?";
    const wchar_t* slash = wcsrchr(path, L'\\');
    char name[MAX_PATH];
    snprintf(name, sizeof name, "%ls", slash ? slash + 1 : path);
    return name;
}

bool RunsElevated(HANDLE process) {
    HANDLE token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n = 0;
    const bool elevated = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(token);
    return elevated;
}

std::string PidText(const Guard& g) { return "pid " + std::to_string(g.pid) + " (" + g.name + ")"; }

// Service start: carries on with a guard the registry still holds.
void LoadGuardAtStart() {
    DWORD pid = 0;
    ULONGLONG started = 0;
    if (!LoadGuard(&pid, &started)) return;
    std::lock_guard<std::mutex> lock(g_guard.mu);
    g_guard.pid = pid;
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (p && StartTime(p) == started && WaitForSingleObject(p, 0) == WAIT_TIMEOUT) {
        g_guard.process = p;
        g_guard.name = ProcessName(p);
        Remember("guard: still watching " + PidText(g_guard));
        return;
    }
    if (p) CloseHandle(p);
    g_guard.name = "gone";
    g_guard.owed = true;
    Remember("guard: " + PidText(g_guard) + " ended while the service was stopped; putting the adapter back");
    SetEvent(g_guardChanged);  // nothing else would wake the hand-back thread
}

// The "guard" request. The program asking is the one at the other end of the
// pipe, so it cannot name another.
std::string TakeGuard(HANDLE pipe) {
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid))
        return "error cannot tell which program asked: " + gip::ErrorText(GetLastError()) + "\n";
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return "error cannot open the program that asked: " + gip::ErrorText(GetLastError()) + "\n";
    if (!RunsElevated(p)) {
        CloseHandle(p);
        return "error only a program running as administrator can have the guard\n";
    }
    std::unique_lock<std::mutex> lock(g_guard.mu);
    if (g_guard.process && WaitForSingleObject(g_guard.process, 0) == WAIT_TIMEOUT) {
        CloseHandle(p);
        if (g_guard.pid == pid) return "ok\nalready watching this program\n";
        return "error " + PidText(g_guard) + " has the guard\n";
    }
    // A hand-back under way finishes first, so the program finds the adapter
    // on Microsoft's driver rather than half way there.
    if (!g_guard.idle.wait_for(lock, std::chrono::minutes(2), [] { return !g_guard.running; })) {
        CloseHandle(p);
        return "error still putting the adapter back after the last program\n";
    }
    if (g_guard.owed) Remember("guard: " + PidText(g_guard) + "'s hand-back is no longer needed");
    if (g_guard.process) CloseHandle(g_guard.process);  // ended, not yet seen by the hand-back thread
    g_guard.process = p;
    g_guard.pid = pid;
    g_guard.name = ProcessName(p);
    g_guard.owed = false;
    g_guard.failures = 0;
    SaveGuard(pid, StartTime(p));
    Remember("guard: watching " + PidText(g_guard));
    lock.unlock();
    SetEvent(g_guardChanged);
    return "ok\nwatching pid " + std::to_string(pid) +
           ": when it ends, the adapter goes back to Microsoft's driver\n";
}

std::string GuardText() {
    std::lock_guard<std::mutex> lock(g_guard.mu);
    if (g_guard.process) return "watching " + PidText(g_guard);
    if (g_guard.running) return "putting the adapter back after " + PidText(g_guard);
    if (g_guard.owed && g_guard.failures >= kHandBackTries)
        return "gave up putting the adapter back; tries again when the service starts";
    if (g_guard.owed) return "putting the adapter back after " + PidText(g_guard) + " (waiting for the adapter)";
    return "none";
}

// The adapter is back when it runs on Microsoft's driver with no problem.
bool AdapterHome(const adapter::State& s) {
    return _wcsicmp(s.service.c_str(), adapter::kMicrosoftService) == 0 && s.started && !s.problem;
}

// Waits for the watched program to end, then puts the adapter back. If the
// adapter is not plugged in, it looks again every 5 s; if gipbind fails, it
// tries again after 10 s, three times in all. It finishes a run under way
// before it stops, so a stop or a shutdown never cuts a driver change short.
void HandBackThread() {
    DWORD timeout = INFINITE;
    for (;;) {
        HANDLE waits[3] = {g_stopEvent, g_guardChanged, nullptr};
        DWORD count = 2;
        {
            // A handle of its own to wait on: TakeGuard may close the shared one.
            std::lock_guard<std::mutex> lock(g_guard.mu);
            if (g_guard.process && DuplicateHandle(GetCurrentProcess(), g_guard.process, GetCurrentProcess(),
                                                   &waits[2], SYNCHRONIZE, FALSE, 0))
                ++count;
        }
        const DWORD woke = WaitForMultipleObjects(count, waits, FALSE, timeout);
        if (waits[2]) CloseHandle(waits[2]);
        if (woke == WAIT_OBJECT_0) return;
        timeout = INFINITE;
        {
            std::lock_guard<std::mutex> lock(g_guard.mu);
            if (g_guard.process && WaitForSingleObject(g_guard.process, 0) == WAIT_OBJECT_0) {
                DWORD code = 0;
                GetExitCodeProcess(g_guard.process, &code);
                char text[32];
                snprintf(text, sizeof text, "0x%lX", code);
                Remember("guard: " + PidText(g_guard) + " ended (exit code " + text +
                         "); putting the adapter back on Microsoft's driver");
                CloseHandle(g_guard.process);
                g_guard.process = nullptr;
                g_guard.owed = true;
                g_guard.failures = 0;
            }
            if (!g_guard.owed || g_guard.process || g_guard.failures >= kHandBackTries) continue;
        }
        const adapter::State s = adapter::Look();
        std::unique_lock<std::mutex> lock(g_guard.mu);
        if (!g_guard.owed || g_guard.process) continue;  // a new guard came meanwhile
        if (!s.present) {
            timeout = 5000;
            continue;
        }
        if (AdapterHome(s)) {
            Remember("guard: the adapter is on Microsoft's driver");
            g_guard.owed = false;
            ClearGuard();
            continue;
        }
        g_guard.running = true;
        lock.unlock();
        printf("%s  > gipbind microsoft\n", Now().c_str());
        DWORD code = 1;
        const bool ran = RunGipbind(L"microsoft", &code);
        lock.lock();
        g_guard.running = false;
        if (ran && code == 0) {
            Remember("guard: the adapter is back on Microsoft's driver");
            g_guard.owed = false;
            ClearGuard();
        } else if (++g_guard.failures < kHandBackTries) {
            Remember("guard: gipbind microsoft " + (ran ? "failed (exit code " + std::to_string(code) + ")"
                                                         : std::string("could not run")) +
                     "; trying again in 10 s");
            timeout = 10000;
        } else {
            Remember("guard: gipbind microsoft failed " + std::to_string(kHandBackTries) +
                     " times; trying again when the service next starts");
        }
        lock.unlock();
        g_guard.idle.notify_all();
    }
}

std::string Handle(const std::string& request) {
    std::string cmd = request, arg;
    size_t sp = request.find(' ');
    if (sp != std::string::npos) {
        cmd = request.substr(0, sp);
        arg = request.substr(sp + 1);
    }

    if (cmd == "status" && arg.empty()) {
        std::string s = "ok\n";
        s += "gipsvc " + std::string(kVersion) + "\n";
        s += "account: " + g_account + "\n";
        s += "XboxGIP control: " +
             (g_probe.regularAllowed ? std::string("allowed") : "refused (" + g_probe.regular.Text() + ")") + "\n";
        s += "XboxGIP_Admin: " + (g_probe.admin.ok ? std::string("opens") : "refused (" + g_probe.admin.Text() + ")") +
             "\n";
        s += "control-path: " + std::string(ControlPath(g_probe)) + "\n";
        s += "turn controllers off on sleep: " + std::string(OnOff(g_offOnSleep.load())) + "\n";
        s += "adapter guard: " + GuardText() + "\n";
        char log[MAX_PATH + 8];
        snprintf(log, sizeof log, "log: %lsgipsvc.log\n", OwnFolder().c_str());
        s += log;
        s += "recent:\n";
        std::lock_guard<std::mutex> lock(g_recentMu);
        for (const auto& r : g_recent) s += "  " + r + "\n";
        if (g_recent.empty()) s += "  (none)\n";
        return s;
    }

    if (cmd == "policy") {
        if (arg == "sleep on" || arg == "sleep off") {
            bool on = arg == "sleep on";
            LSTATUS saved = SaveOffOnSleep(on);
            if (saved != ERROR_SUCCESS)
                return "error cannot save the setting: " + gip::ErrorText(DWORD(saved)) + "\n";
            g_offOnSleep = on;
            Remember(std::string("policy: turn controllers off on sleep set ") + OnOff(on));
        } else if (!arg.empty()) {
            return "error usage: policy [sleep on|off]\n";
        }
        return "ok\nturn controllers off on sleep: " + std::string(OnOff(g_offOnSleep.load())) + "\n";
    }

    if ((cmd == "list" && arg.empty()) || cmd == "off") {
        DWORD err = 0;
        std::vector<gip::Device> devices = gip::DiscoverAll(&err);
        if (err != ERROR_SUCCESS) return "error cannot open \\\\.\\XboxGIP: " + gip::ErrorText(err) + "\n";

        if (cmd == "list") {
            std::string s = "ok\n";
            for (const auto& d : devices) {
                char line[96];
                snprintf(line, sizeof line, "%s  %04X:%04X  fw %s\n", gip::IdText(d.id).c_str(), d.vid, d.pid,
                         d.fw.c_str());
                s += line;
            }
            if (devices.empty()) s += "no controllers connected\n";
            return s;
        }

        std::vector<uint64_t> targets;
        if (arg.empty() || arg == "all") {
            for (const auto& d : devices) targets.push_back(d.id);
        } else {
            uint64_t id = 0;
            if (!gip::ParseId(arg, &id)) return "error device id must be 1-16 hex digits\n";
            bool found = false;
            for (const auto& d : devices) found |= d.id == id;
            if (!found) return "error device " + gip::IdText(id) + " is not connected\n";
            targets.push_back(id);
        }
        if (targets.empty()) return "ok\nno controllers connected\n";

        bool allOk = true;
        std::string body;
        for (uint64_t id : targets) {
            std::string line;
            allOk &= TurnOff(id, &line);
            body += line + "\n";
        }
        return (allOk ? "ok\n" : "error not every controller turned off\n") + body;
    }

    return "error unknown request (status, list, off [all|<id>], policy [sleep on|off], guard)\n";
}

// ---------------------------------------------------------------------------
// Named pipe server
// ---------------------------------------------------------------------------

bool PipeIo(HANDLE pipe, bool write, void* buf, DWORD len, DWORD timeoutMs, DWORD* done) {
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL started = write ? WriteFile(pipe, buf, len, nullptr, &ov) : ReadFile(pipe, buf, len, nullptr, &ov);
    DWORD err = 0;
    bool ok = gip::FinishOverlapped(pipe, started, &ov, timeoutMs, done, &err);
    CloseHandle(ov.hEvent);
    return ok;
}

void ServeClient(HANDLE pipe) {
    char req[256];
    DWORD n = 0;
    if (!PipeIo(pipe, false, req, sizeof req, 2000, &n)) return;  // includes oversized requests
    std::string request(req, n);
    while (!request.empty() && (request.back() == '\n' || request.back() == '\r' || request.back() == ' '))
        request.pop_back();
    for (char c : request)
        if (c < 0x20 || c > 0x7E) return;

    std::string response = request == "guard" ? TakeGuard(pipe) : Handle(request);
    PipeIo(pipe, true, response.data(), DWORD(response.size()), 5000, &n);
    char ignored[16];
    PipeIo(pipe, false, ignored, sizeof ignored, 2000, &n);  // wait (bounded) for the client to close
}

void ServePipe() {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeSddl, SDDL_REVISION_1, &sd, nullptr)) {
        Remember("cannot build pipe security descriptor: " + gip::ErrorText(GetLastError()));
        WaitForSingleObject(g_stopEvent, INFINITE);
        return;
    }
    SECURITY_ATTRIBUTES sa = {sizeof sa, sd, FALSE};
    HANDLE pipe = CreateNamedPipeW(helper::kPipeName,
                                   PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                   1, 64 * 1024, 4096, 0, &sa);
    LocalFree(sd);
    if (pipe == INVALID_HANDLE_VALUE) {
        Remember("cannot create pipe: " + gip::ErrorText(GetLastError()));
        WaitForSingleObject(g_stopEvent, INFINITE);
        return;
    }

    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        ResetEvent(ov.hEvent);
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        DWORD err = connected ? ERROR_SUCCESS : GetLastError();
        if (!connected && err == ERROR_IO_PENDING) {
            HANDLE waits[2] = {g_stopEvent, ov.hEvent};
            DWORD bytes = 0;
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &bytes, TRUE);
                break;
            }
            connected = GetOverlappedResult(pipe, &ov, &bytes, FALSE);
        } else if (!connected && err == ERROR_PIPE_CONNECTED) {
            connected = TRUE;
        }
        if (connected) ServeClient(pipe);
        DisconnectNamedPipe(pipe);
    }
    CloseHandle(ov.hEvent);
    CloseHandle(pipe);
}

// ---------------------------------------------------------------------------
// Service plumbing
// ---------------------------------------------------------------------------

void SetState(DWORD state) {
    SERVICE_STATUS s = {};
    s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s.dwCurrentState = state;
    // Preshutdown comes before the shutdown proper, while drivers can still
    // change, and Windows waits for it (kPreshutdownMs, set at install).
    s.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN |
                                                          SERVICE_ACCEPT_PRESHUTDOWN | SERVICE_ACCEPT_POWEREVENT
                                                    : 0;
    s.dwWaitHint = state == SERVICE_STOP_PENDING ? 60000 : 0;  // a hand-back under way finishes first
    SetServiceStatus(g_statusHandle, &s);
}

DWORD WINAPI Control(DWORD code, DWORD eventType, LPVOID, LPVOID) {
    switch (code) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_PRESHUTDOWN:
    case SERVICE_CONTROL_SHUTDOWN:
        SetState(SERVICE_STOP_PENDING);
        SetEvent(g_stopEvent);
        return NO_ERROR;
    case SERVICE_CONTROL_POWEREVENT:
        if (eventType == PBT_APMSUSPEND) OnSuspend();  // before returning, so it happens before sleep
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(helper::kServiceName, Control, nullptr);
    if (!g_statusHandle) return;
    OpenLog();
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_guardChanged = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_account = AccountName();
    g_probe = RunProbe();
    g_offOnSleep = LoadOffOnSleep();
    SetState(SERVICE_RUNNING);  // only now accept power events: they use the probe
    Remember("started as " + g_account + ", control path: " + ControlPath(g_probe) +
             ", off on sleep: " + OnOff(g_offOnSleep.load()) + ", version " + kVersion);
    LoadGuardAtStart();
    std::thread handBack(HandBackThread);
    ServePipe();
    handBack.join();
    Remember("stopped");
    SetState(SERVICE_STOPPED);
}

// ---------------------------------------------------------------------------
// install / uninstall
// ---------------------------------------------------------------------------

std::wstring InstallDir() {
    wchar_t b[MAX_PATH];
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\XboxControllerCustom", b, MAX_PATH);
    return b;
}

bool WaitState(SC_HANDLE svc, DWORD want, DWORD timeoutMs) {
    ULONGLONG end = GetTickCount64() + timeoutMs;
    for (;;) {
        SERVICE_STATUS st = {};
        if (!QueryServiceStatus(svc, &st)) return false;
        if (st.dwCurrentState == want) return true;
        if (want == SERVICE_RUNNING && st.dwCurrentState == SERVICE_STOPPED) return false;
        if (GetTickCount64() >= end) return false;
        Sleep(200);
    }
}

void StopAndWait(SC_HANDLE svc) {
    SERVICE_STATUS st = {};
    if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED) {
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        WaitState(svc, SERVICE_STOPPED, 15000);
    }
}

// Starts the service and fetches its status report over the pipe.
bool StartAndAsk(SC_HANDLE svc, std::string* status) {
    if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        printf("Cannot start the service: %s\n", gip::ErrorText(GetLastError()).c_str());
        return false;
    }
    if (!WaitState(svc, SERVICE_RUNNING, 10000)) {
        printf("The service did not reach the running state.\n");
        return false;
    }
    DWORD err = 0;
    for (int i = 0; i < 40; ++i) {  // the probe runs before the pipe opens
        if (helper::Request("status", status, &err)) return true;
        Sleep(250);
    }
    printf("The service is running but did not answer: %s\n", gip::ErrorText(err).c_str());
    return false;
}

bool RunsAsLocalSystem(SC_HANDLE svc) {
    alignas(QUERY_SERVICE_CONFIGW) uint8_t buf[8192];
    auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf);
    DWORD needed = 0;
    return QueryServiceConfigW(svc, cfg, sizeof buf, &needed) && cfg->lpServiceStartName &&
           _wcsicmp(cfg->lpServiceStartName, L"LocalSystem") == 0;
}

bool DeleteWithRetry(const std::wstring& path) {
    for (int i = 0; i < 20; ++i) {
        if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        Sleep(250);
    }
    return false;
}

// Copies `from` over `to`, retrying while the old copy is still in use.
bool CopyWithRetry(const std::wstring& from, const std::wstring& to) {
    if (_wcsicmp(from.c_str(), to.c_str()) == 0) return true;
    for (int i = 0; i < 20; ++i) {
        if (CopyFileW(from.c_str(), to.c_str(), FALSE)) return true;
        Sleep(250);
    }
    printf("Cannot copy %ls to %ls: %s\n", from.c_str(), to.c_str(), gip::ErrorText(GetLastError()).c_str());
    return false;
}

int Install(bool forceSystem) {
    if (!gip::IsElevated()) {
        printf("Run this from an elevated terminal (Run as administrator).\n");
        return 1;
    }
    std::wstring dir = InstallDir();
    std::wstring dest = dir + L"\\gipsvc.exe";
    CreateDirectoryW(dir.c_str(), nullptr);

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) {
        printf("Cannot open the service manager: %s\n", gip::ErrorText(GetLastError()).c_str());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, helper::kServiceName, SERVICE_ALL_ACCESS);
    if (svc) {
        printf("Updating the existing service.\n");
        if (!forceSystem && RunsAsLocalSystem(svc)) {
            forceSystem = true;
            printf("Keeping LocalSystem (an earlier install found LocalService cannot reach the driver).\n");
        }
        StopAndWait(svc);
    }

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (!CopyWithRetry(self, dest)) return 1;
    printf("Binary: %ls\n", dest.c_str());
    // The service puts the adapter back with gipbind from its own folder, never
    // from a folder a normal user could change.
    const bool bindCopied = CopyWithRetry(OwnFolder() + L"gipbind.exe", dir + L"\\gipbind.exe");
    if (bindCopied)
        printf("gipbind: %ls\\gipbind.exe\n", dir.c_str());
    else
        printf("Without it the service cannot put the adapter back on Microsoft's driver when Oxide ends.\n");

    std::wstring bin = L"\"" + dest + L"\" --service";
    const wchar_t* account = forceSystem ? L"LocalSystem" : L"NT AUTHORITY\\LocalService";
    if (svc) {
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                  bin.c_str(), nullptr, nullptr, nullptr, account, L"", kDisplayName)) {
            printf("Cannot update the service: %s\n", gip::ErrorText(GetLastError()).c_str());
            return 1;
        }
    } else {
        svc = CreateServiceW(scm, helper::kServiceName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr,
                             account, L"");
        if (!svc) {
            printf("Cannot create the service: %s\n", gip::ErrorText(GetLastError()).c_str());
            return 1;
        }
    }
    SERVICE_DESCRIPTIONW desc = {const_cast<LPWSTR>(kDescription)};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    SERVICE_PRESHUTDOWN_INFO pre = {kPreshutdownMs};
    if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_PRESHUTDOWN_INFO, &pre))
        printf("Cannot set the shutdown wait: %s\n", gip::ErrorText(GetLastError()).c_str());
    printf("Service '%ls' registered (automatic start) as %ls.\n", helper::kServiceName, account);

    std::string status;
    bool ok = StartAndAsk(svc, &status);
    if (ok && !forceSystem && status.find("control-path: none") != std::string::npos) {
        printf("LocalService cannot reach the controller driver; switching the service to LocalSystem.\n");
        StopAndWait(svc);
        if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, nullptr, nullptr,
                                  nullptr, nullptr, L"LocalSystem", L"", nullptr)) {
            printf("Cannot change the account: %s\n", gip::ErrorText(GetLastError()).c_str());
            ok = false;
        } else {
            ok = StartAndAsk(svc, &status);
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    ok = ok && bindCopied;

    if (ok) {
        size_t nl = status.find('\n');
        printf("\nService status:\n%s", nl == std::string::npos ? status.c_str() : status.c_str() + nl + 1);
        printf("\nInstalled. Try: gipctl status\n");
    } else {
        printf("\nInstall finished with problems (see above).\n");
    }
    return ok ? 0 : 1;
}

int Uninstall() {
    if (!gip::IsElevated()) {
        printf("Run this from an elevated terminal (Run as administrator).\n");
        return 1;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        printf("Cannot open the service manager: %s\n", gip::ErrorText(GetLastError()).c_str());
        return 1;
    }
    bool ok = true;
    SC_HANDLE svc = OpenServiceW(scm, helper::kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        printf("Service '%ls' is not installed.\n", helper::kServiceName);
    } else {
        StopAndWait(svc);
        if (DeleteService(svc)) {
            printf("Removed service '%ls'.\n", helper::kServiceName);
        } else {
            printf("Cannot remove the service: %s\n", gip::ErrorText(GetLastError()).c_str());
            ok = false;
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);

    std::wstring dir = InstallDir();
    bool removed = true;
    for (const wchar_t* file : {L"\\gipsvc.exe", L"\\gipbind.exe", L"\\gipsvc.log"}) {
        if (DeleteWithRetry(dir + file)) continue;
        printf("Could not delete %ls%ls; remove it by hand.\n", dir.c_str(), file);
        removed = false;
    }
    if (removed) {
        RemoveDirectoryW(dir.c_str());
        printf("Removed %ls.\n", dir.c_str());
    }
    return ok && removed ? 0 : 1;
}

void Usage() {
    printf(
        "gipsvc: background helper that turns Xbox controllers off on request\n\n"
        "From an elevated terminal:\n"
        "  gipsvc install [--system]   copy it and gipbind to Program Files, register and\n"
        "                              start the service (LocalService; --system forces\n"
        "                              LocalSystem)\n"
        "  gipsvc uninstall            stop and remove the service and its files\n\n"
        "Then, from any terminal: gipctl status | list | off [all|<id>] | policy [sleep on|off]\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring(argv[1]) == L"--service") {
        wchar_t name[64];
        wcscpy_s(name, helper::kServiceName);
        SERVICE_TABLE_ENTRYW table[] = {{name, ServiceMain}, {nullptr, nullptr}};
        return StartServiceCtrlDispatcherW(table) ? 0 : 1;
    }
    if (argc >= 2 && std::wstring(argv[1]) == L"install") {
        bool forceSystem = argc == 3 && std::wstring(argv[2]) == L"--system";
        if (argc > 3 || (argc == 3 && !forceSystem)) {
            Usage();
            return 2;
        }
        return Install(forceSystem);
    }
    if (argc == 2 && std::wstring(argv[1]) == L"uninstall") return Uninstall();
    Usage();
    return argc == 1 ? 0 : 2;
}
