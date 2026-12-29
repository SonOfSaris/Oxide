// SPDX-License-Identifier: GPL-3.0-only
// holders.h: which processes hold handles to given device objects.
//
// Windows only says "an open handle" when it refuses to stop a device. This
// walks the system handle table instead (as Process Explorer's "Find handle"
// does), names every file handle, and reports the processes whose handles point
// at the devices we care about. It needs an elevated caller to see into
// services.
#pragma once

#include <windows.h>
#include <setupapi.h>
#include <tlhelp32.h>

#include <cwctype>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "setupapi.lib")

namespace holders {

struct Holder {
    DWORD pid = 0;
    std::wstring exe;
    std::wstring services;           // services the process hosts, comma-separated
    std::set<std::wstring> devices;  // the matching device objects it holds
};

namespace detail {

// SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX / SYSTEM_HANDLE_INFORMATION_EX
struct HandleEntry {
    PVOID object;
    ULONG_PTR pid;
    ULONG_PTR handle;
    ULONG access;
    USHORT backTrace;
    USHORT typeIndex;
    ULONG attributes;
    ULONG reserved;
};
struct HandleTable {
    ULONG_PTR count;
    ULONG_PTR reserved;
    HandleEntry handles[1];
};
struct UnicodeString {
    USHORT length, maximumLength;
    PWSTR buffer;
};
using QuerySystemFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
using QueryObjectFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kSystemExtendedHandleInformation = 64;
constexpr ULONG kObjectNameInformation = 1;
constexpr LONG kStatusInfoLengthMismatch = LONG(0xC0000004);

inline std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(towlower(c));
    return s;
}

// NtQueryObject can block forever on some handles (synchronous named pipes),
// so names are read on a worker thread that is killed if it stalls.
//
// It is only ever killed once it has reached Run, which makes plain system
// calls and takes no lock. Before that, Windows is still starting the thread,
// which can mean waiting for the loader's lock. Killed there, it leaves an entry
// on its own freed stack in Windows' list of waiting threads, and whichever
// thread next walks that list crashes. That is most likely what ended Oxide on
// 2026-12-28: its window's thread, in RtlWaitOnAddress, at such an entry.
class NameReader {
public:
    explicit NameReader(QueryObjectFn query) : query_(query) {}
    ~NameReader() {
        Kill();
        CloseHandle(go_);
        CloseHandle(done_);
        CloseHandle(started_);
    }
    bool Read(HANDLE h, std::wstring* out, DWORD timeoutMs = 200) {
        if (!thread_) thread_ = CreateThread(nullptr, 0, Run, this, 0, nullptr);
        if (!thread_) return false;
        WaitForSingleObject(started_, INFINITE);  // Windows' part of the start doesn't count as a stall
        target_ = h;
        SetEvent(go_);
        if (WaitForSingleObject(done_, timeoutMs) != WAIT_OBJECT_0) {
            Kill();
            return false;
        }
        if (status_ < 0) return false;
        auto s = reinterpret_cast<UnicodeString*>(buf_);
        out->assign(s->buffer ? s->buffer : L"", s->length / sizeof(wchar_t));
        return true;
    }

private:
    static DWORD WINAPI Run(void* p) {
        auto self = static_cast<NameReader*>(p);
        SetEvent(self->started_);
        for (;;) {
            WaitForSingleObject(self->go_, INFINITE);
            ULONG len = 0;
            self->status_ = self->query_(self->target_, kObjectNameInformation, self->buf_, sizeof self->buf_, &len);
            SetEvent(self->done_);
        }
    }
    void Kill() {
        if (!thread_) return;
        WaitForSingleObject(started_, INFINITE);
        TerminateThread(thread_, 0);
        CloseHandle(thread_);
        thread_ = nullptr;
        ResetEvent(go_);
        ResetEvent(done_);
        ResetEvent(started_);
    }
    QueryObjectFn query_;
    HANDLE go_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE done_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE started_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // the thread is in Run; stays set
    HANDLE thread_ = nullptr;
    HANDLE target_ = nullptr;
    LONG status_ = 0;
    ULONGLONG buf_[512] = {};  // 4 KiB, 8-byte aligned for UNICODE_STRING
};

inline void EnableDebugPrivilege() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) return;
    TOKEN_PRIVILEGES tp = {1};
    if (LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &tp.Privileges[0].Luid)) {
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
    }
    CloseHandle(token);
}

inline std::map<DWORD, std::wstring> ProcessNames() {
    std::map<DWORD, std::wstring> names;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return names;
    PROCESSENTRY32W pe = {sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        names[pe.th32ProcessID] = pe.szExeFile;
    CloseHandle(snap);
    return names;
}

inline std::map<DWORD, std::wstring> ServicesByProcess() {
    std::map<DWORD, std::wstring> out;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm) return out;
    DWORD need = 0, count = 0, resume = 0;
    EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, nullptr, 0, &need, &count, &resume,
                          nullptr);
    std::vector<BYTE> buf(need + 4096);
    resume = 0;
    if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, buf.data(), DWORD(buf.size()),
                              &need, &count, &resume, nullptr)) {
        auto svc = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
        for (DWORD i = 0; i < count; ++i) {
            std::wstring& s = out[svc[i].ServiceStatusProcess.dwProcessId];
            if (!s.empty()) s += L", ";
            s += svc[i].lpServiceName;
        }
    }
    CloseServiceHandle(scm);
    return out;
}

// True for an auto-generated device object name such as \Device\0000004d.
inline bool IsAutoNamed(const std::wstring& name) {
    const std::wstring prefix = L"\\device\\";
    if (name.size() != prefix.size() + 8 || name.compare(0, prefix.size(), prefix) != 0) return false;
    for (size_t i = prefix.size(); i < name.size(); ++i)
        if (!iswxdigit(name[i])) return false;
    return true;
}

}  // namespace detail

// Device object names (lower case) of every present device.
inline std::set<std::wstring> PresentDeviceObjects() {
    std::set<std::wstring> names;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return names;
    SP_DEVINFO_DATA d = {sizeof d};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
        wchar_t buf[256] = {};
        if (SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, nullptr,
                                              reinterpret_cast<BYTE*>(buf), sizeof buf - sizeof(wchar_t), nullptr))
            names.insert(detail::Lower(buf));
    }
    SetupDiDestroyDeviceInfoList(set);
    return names;
}

// Lists the processes holding a handle to one of `targets` (device object
// names such as \Device\XboxGIP; a handle to a path below one counts too).
// With `orphans`, handles to auto-named device objects that no present device
// owns also count: that is what a driver instance which could not unload
// leaves behind, and its holders are what keeps it from unloading.
inline std::vector<Holder> Find(const std::vector<std::wstring>& targets, bool orphans, std::string* error) {
    std::vector<Holder> result;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto querySystem = reinterpret_cast<detail::QuerySystemFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    auto queryObject =
        reinterpret_cast<detail::QueryObjectFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryObject")));
    if (!querySystem || !queryObject) {
        *error = "ntdll does not export the handle queries";
        return result;
    }
    detail::EnableDebugPrivilege();

    std::vector<std::wstring> wanted;
    for (const auto& t : targets) wanted.push_back(detail::Lower(t));
    std::set<std::wstring> present = orphans ? PresentDeviceObjects() : std::set<std::wstring>();
    auto matches = [&](const std::wstring& name) {
        for (const auto& t : wanted)
            if (name == t || (name.size() > t.size() && name.compare(0, t.size(), t) == 0 && name[t.size()] == L'\\'))
                return true;
        return orphans && detail::IsAutoNamed(name) && present.count(name) == 0;
    };

    // A handle of our own to find which object type index means "File".
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    std::vector<BYTE> table(1 << 20);
    ULONG need = 0;
    LONG status;
    while ((status = querySystem(detail::kSystemExtendedHandleInformation, table.data(), ULONG(table.size()), &need)) ==
           detail::kStatusInfoLengthMismatch)
        table.resize(table.size() * 2);
    if (status < 0) {
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        *error = "cannot read the system handle table";
        return result;
    }
    auto info = reinterpret_cast<detail::HandleTable*>(table.data());
    const DWORD self = GetCurrentProcessId();
    USHORT fileType = 0;
    for (ULONG_PTR i = 0; i < info->count; ++i)
        if (info->handles[i].pid == self && info->handles[i].handle == ULONG_PTR(nul)) fileType = info->handles[i].typeIndex;
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!fileType) {
        *error = "cannot tell which handles are files";
        return result;
    }

    std::map<DWORD, HANDLE> processes;
    std::map<DWORD, Holder> found;
    detail::NameReader reader(queryObject);
    for (ULONG_PTR i = 0; i < info->count; ++i) {
        const auto& e = info->handles[i];
        DWORD pid = DWORD(e.pid);
        if (e.typeIndex != fileType || pid == self) continue;
        auto p = processes.find(pid);
        if (p == processes.end()) p = processes.emplace(pid, OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid)).first;
        if (!p->second) continue;
        HANDLE dup = nullptr;
        if (!DuplicateHandle(p->second, HANDLE(e.handle), GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
            continue;
        std::wstring name;
        bool named = reader.Read(dup, &name);
        CloseHandle(dup);
        if (!named) continue;
        name = detail::Lower(name);
        if (matches(name)) found[pid].devices.insert(name);
    }
    for (auto& [pid, h] : processes)
        if (h) CloseHandle(h);

    auto names = detail::ProcessNames();
    auto services = detail::ServicesByProcess();
    for (auto& [pid, h] : found) {
        h.pid = pid;
        h.exe = names.count(pid) ? names[pid] : L"?";
        if (services.count(pid)) h.services = services[pid];
        result.push_back(h);
    }
    return result;
}

}  // namespace holders
