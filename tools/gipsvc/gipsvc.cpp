// gipsvc: background helper that turns Xbox controllers off on request, so
// normal programs can do it without a UAC prompt, and (policy permitting)
// turns them all off when the PC goes to sleep.
//
// Runs as the Windows service "XboxGipHelper" under LocalService, or under
// LocalSystem only if LocalService cannot reach the driver. It answers
// one-line requests on \\.\pipe\XboxGipHelper (protocol in common/helper.h):
//   status                  account, driver path, policy, recent actions
//   list                    connected controllers
//   off [all|<id>]          turn controllers off
//   policy [sleep on|off]   show or set "turn controllers off on sleep"
// Only local interactive users and administrators may open the pipe. The
// policy lives in the service's Parameters registry key (OffOnSleep, default 1).
//
// From an elevated terminal:
//   gipsvc install [--system]   copy to Program Files, register, start
//   gipsvc uninstall            stop, unregister, remove the copy
// See tools/gipsvc/README.md.

#include "../common/gip.h"
#include "../common/helper.h"

#include <sddl.h>

#include <atomic>
#include <deque>
#include <mutex>

namespace {

constexpr wchar_t kDisplayName[] = L"Xbox Controller Helper (XboxControllerCustom)";
constexpr wchar_t kDescription[] =
    L"Turns Xbox controllers off on request from local programs. Part of XboxControllerCustom.";
constexpr char kVersion[] = "0.1";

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

void Remember(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_recentMu);
    g_recent.push_back(Now() + "  " + line);
    while (g_recent.size() > 20) g_recent.pop_front();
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

    return "error unknown request (status, list, off [all|<id>], policy [sleep on|off])\n";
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

    std::string response = Handle(request);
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
    s.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_POWEREVENT : 0;
    s.dwWaitHint = state == SERVICE_STOP_PENDING ? 10000 : 0;
    SetServiceStatus(g_statusHandle, &s);
}

DWORD WINAPI Control(DWORD code, DWORD eventType, LPVOID, LPVOID) {
    switch (code) {
    case SERVICE_CONTROL_STOP:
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
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_account = AccountName();
    g_probe = RunProbe();
    g_offOnSleep = LoadOffOnSleep();
    SetState(SERVICE_RUNNING);  // only now accept power events: they use the probe
    Remember("started as " + g_account + ", control path: " + ControlPath(g_probe) +
             ", off on sleep: " + OnOff(g_offOnSleep.load()));
    ServePipe();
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
    if (_wcsicmp(self, dest.c_str()) != 0) {
        bool copied = false;
        for (int i = 0; i < 20 && !copied; ++i) {
            copied = CopyFileW(self, dest.c_str(), FALSE) != FALSE;
            if (!copied) Sleep(250);
        }
        if (!copied) {
            printf("Cannot copy to %ls: %s\n", dest.c_str(), gip::ErrorText(GetLastError()).c_str());
            return 1;
        }
    }
    printf("Binary: %ls\n", dest.c_str());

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
    if (DeleteWithRetry(dir + L"\\gipsvc.exe")) {
        RemoveDirectoryW(dir.c_str());
        printf("Removed %ls.\n", dir.c_str());
    } else {
        printf("Could not delete %ls\\gipsvc.exe; remove it by hand.\n", dir.c_str());
        ok = false;
    }
    return ok ? 0 : 1;
}

void Usage() {
    printf(
        "gipsvc: background helper that turns Xbox controllers off on request\n\n"
        "From an elevated terminal:\n"
        "  gipsvc install [--system]   copy to Program Files, register and start the service\n"
        "                              (LocalService; --system forces LocalSystem)\n"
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
