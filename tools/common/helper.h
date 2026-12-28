// Client side of the gipsvc helper's named pipe.
//
// Protocol: the client sends one request line ("status", "list", "off all",
// "off <device id>", "policy", "policy sleep on|off", "guard") as a single
// pipe message. The helper answers with one message: a first line "ok" or
// "error <reason>", then plain-text lines.
//
// "guard" is for Oxide, run as administrator: the helper watches the program
// that asked, and when it ends, however it ends, puts the adapter back on
// Microsoft's driver. The answer can take a while if it is still putting the
// adapter back after the last program it watched.
#pragma once

#include "gip.h"

namespace helper {

constexpr wchar_t kServiceName[] = L"XboxGipHelper";
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\XboxGipHelper";

inline bool Request(const std::string& request, std::string* response, DWORD* err) {
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        // SECURITY_IDENTIFICATION: the server may identify, not impersonate, us.
        h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        *err = GetLastError();
        if (*err != ERROR_PIPE_BUSY) return false;
        WaitNamedPipeW(kPipeName, 5000);
    }
    if (h == INVALID_HANDLE_VALUE) return false;

    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(h, &mode, nullptr, nullptr);

    DWORD written = 0;
    if (!WriteFile(h, request.data(), DWORD(request.size()), &written, nullptr)) {
        *err = GetLastError();
        CloseHandle(h);
        return false;
    }

    response->clear();
    char buf[4096];
    for (;;) {
        DWORD read = 0;
        BOOL ok = ReadFile(h, buf, sizeof buf, &read, nullptr);
        DWORD e = ok ? ERROR_SUCCESS : GetLastError();
        response->append(buf, read);
        if (ok) break;                     // whole message received
        if (e == ERROR_MORE_DATA) continue;  // message continues
        *err = e;
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);
    *err = ERROR_SUCCESS;
    return true;
}

}  // namespace helper
