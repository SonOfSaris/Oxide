// Shared helpers for xboxgip.sys's \\.\XboxGIP and \\.\XboxGIP_Admin interfaces.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")

namespace gip {

constexpr wchar_t kPath[] = L"\\\\.\\XboxGIP";
constexpr wchar_t kAdminPath[] = L"\\\\.\\XboxGIP_Admin";

// CTL_CODE(0x4000, 0x734, METHOD_BUFFERED, FILE_ANY_ACCESS): makes the driver
// replay announce/descriptor/status messages for connected devices to this handle.
// Send it before the first read.
constexpr DWORD kIoctlReenumerate = 0x40001CD0;

// Device control. Input: u64 device ID, then one sub-command byte.
constexpr DWORD kIoctlControlDevice = 0x40001C4C;

enum : uint8_t {
    kSubTurnOff = 0x02,
    kSubIdleDisconnectOn = 0x03,
    kSubIdleDisconnectOff = 0x04,
};

inline uint16_t Rd16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t Rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t Rd64(const uint8_t* p) { return uint64_t(Rd32(p)) | (uint64_t(Rd32(p + 4)) << 32); }

inline std::string IdText(uint64_t id) {
    char b[24];
    snprintf(b, sizeof b, "%016llX", static_cast<unsigned long long>(id));
    return b;
}

// Parses 1-16 hex digits.
inline bool ParseId(const std::string& s, uint64_t* id) {
    if (s.empty() || s.size() > 16) return false;
    uint64_t v = 0;
    for (char c : s) {
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        v = (v << 4) | uint64_t(d);
    }
    *id = v;
    return true;
}

inline std::string ErrorText(DWORD err) {
    char* buf = nullptr;
    DWORD n = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, err, 0, reinterpret_cast<char*>(&buf), 0, nullptr);
    std::string s = n ? std::string(buf, n) : std::string("unknown error");
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
    char head[32];
    snprintf(head, sizeof head, "error %lu: ", err);
    return head + s;
}

// Outcome of a driver request: which step failed, and how.
struct Result {
    bool ok = false;
    DWORD err = ERROR_SUCCESS;
    const char* stage = "";  // "open" or "ioctl" when !ok
    std::string Text() const { return ok ? std::string("accepted") : std::string(stage) + " " + ErrorText(err); }
};

struct Device {
    uint64_t id;
    uint16_t vid, pid;
    std::string fw;
};

inline HANDLE Open(DWORD* err) {
    HANDLE h = CreateFileW(kPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    *err = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    return h;
}

// Completes an overlapped operation that `started` describes, or times out.
inline bool FinishOverlapped(HANDLE h, BOOL started, OVERLAPPED* ov, DWORD timeoutMs, DWORD* bytes, DWORD* err) {
    *bytes = 0;
    if (started) {
        *err = ERROR_SUCCESS;
        GetOverlappedResult(h, ov, bytes, FALSE);
        return true;
    }
    DWORD e = GetLastError();
    if (e != ERROR_IO_PENDING) {
        *err = e;
        return false;
    }
    if (WaitForSingleObject(ov->hEvent, timeoutMs) != WAIT_OBJECT_0) {
        CancelIoEx(h, ov);
        GetOverlappedResult(h, ov, bytes, TRUE);
        *err = ERROR_TIMEOUT;
        return false;
    }
    if (!GetOverlappedResult(h, ov, bytes, FALSE)) {
        *err = GetLastError();
        return false;
    }
    *err = ERROR_SUCCESS;
    return true;
}

inline bool Ioctl(HANDLE h, DWORD code, const void* in, DWORD inLen, DWORD* err) {
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD bytes = 0;
    BOOL started = DeviceIoControl(h, code, const_cast<void*>(in), inLen, nullptr, 0, nullptr, &ov);
    bool ok = FinishOverlapped(h, started, &ov, 3000, &bytes, err);
    CloseHandle(ov.hEvent);
    return ok;
}

inline bool Write(HANDLE h, const void* data, DWORD len, DWORD* err) {
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD bytes = 0;
    BOOL started = WriteFile(h, data, len, nullptr, &ov);
    bool ok = FinishOverlapped(h, started, &ov, 3000, &bytes, err);
    CloseHandle(ov.hEvent);
    return ok;
}

// Asks the driver to replay arrivals on `h`, then collects every ANNOUNCE (0x02).
inline std::vector<Device> Discover(HANDLE h) {
    std::vector<Device> devices;
    DWORD err = 0;
    Ioctl(h, kIoctlReenumerate, nullptr, 0, &err);
    std::vector<uint8_t> buf(64 * 1024);
    for (int i = 0; i < 32; ++i) {
        OVERLAPPED ov = {};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD bytes = 0;
        BOOL started = ReadFile(h, buf.data(), DWORD(buf.size()), nullptr, &ov);
        bool ok = FinishOverlapped(h, started, &ov, 400, &bytes, &err);
        CloseHandle(ov.hEvent);
        if (!ok) break;  // quiet for 400 ms: the replay is over
        if (bytes < 20) continue;
        const uint8_t* p = buf.data();
        uint32_t len = Rd32(p + 12);
        if (p[8] != 0x02 || len < 20 || bytes < 20 + len) continue;
        uint64_t id = Rd64(p);
        bool seen = false;
        for (const auto& d : devices) seen |= d.id == id;
        if (seen) continue;
        const uint8_t* a = p + 20;
        char fw[48];
        snprintf(fw, sizeof fw, "%u.%u.%u.%u", Rd16(a + 12), Rd16(a + 14), Rd16(a + 16), Rd16(a + 18));
        devices.push_back({id, Rd16(a + 8), Rd16(a + 10), fw});
    }
    return devices;
}

// Opens the normal interface and returns the connected devices (empty on failure).
inline std::vector<Device> DiscoverAll(DWORD* err) {
    HANDLE h = Open(err);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::vector<Device> devices = Discover(h);
    CloseHandle(h);
    return devices;
}

// Control sub-command through the normal interface. xboxgip.sys refuses this
// (error 5) unless the caller is SYSTEM or LocalService.
inline Result ControlRegular(uint64_t id, uint8_t sub) {
    Result r;
    HANDLE h = Open(&r.err);
    if (h == INVALID_HANDLE_VALUE) {
        r.stage = "open";
        return r;
    }
    DWORD ignored = 0;
    Ioctl(h, kIoctlReenumerate, nullptr, 0, &ignored);
    uint8_t in[9];
    memcpy(in, &id, 8);
    in[8] = sub;
    r.ok = Ioctl(h, kIoctlControlDevice, in, sizeof in, &r.err);
    r.stage = "ioctl";
    CloseHandle(h);
    return r;
}

// Control sub-command through the admin interface (administrator or SYSTEM).
inline Result ControlAdmin(uint64_t id, uint8_t sub) {
    Result r;
    HANDLE h = CreateFileW(kAdminPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        r.err = GetLastError();
        r.stage = "open";
        return r;
    }
    uint8_t in[9];
    memcpy(in, &id, 8);
    in[8] = sub;
    DWORD bytes = 0;
    r.ok = DeviceIoControl(h, kIoctlControlDevice, in, sizeof in, nullptr, 0, &bytes, nullptr) != FALSE;
    r.err = r.ok ? ERROR_SUCCESS : GetLastError();
    r.stage = "ioctl";
    CloseHandle(h);
    return r;
}

// ---------------------------------------------------------------------------
// Privilege helpers
// ---------------------------------------------------------------------------

inline bool IsElevated() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n = 0;
    bool elevated = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(token);
    return elevated;
}

inline bool IsSystem() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    uint8_t buf[256];
    DWORD n = 0;
    bool system = GetTokenInformation(token, TokenUser, buf, sizeof buf, &n) &&
                  IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, WinLocalSystemSid);
    CloseHandle(token);
    return system;
}

}  // namespace gip
