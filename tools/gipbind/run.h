// SPDX-License-Identifier: GPL-2.0-or-later
// run.h: runs gipbind, from the calling program's own folder.
#pragma once

#include "../common/gip.h"

#include <string>
#include <vector>

// Runs gipbind with the given arguments and waits for it. It has this
// program's rights, and its output is printed here, line by line, so it goes
// wherever this program's own output does. (Handing it this program's
// standard output handle instead lost all of it in Oxide on 2026-12-14, while
// Oxide's own lines came through.) False if it could not be started.
inline bool RunGipbind(const std::wstring& args, DWORD* exitCode) {
    wchar_t self[MAX_PATH];
    const std::wstring path(self, GetModuleFileNameW(nullptr, self, MAX_PATH));
    const std::wstring exe = path.substr(0, path.find_last_of(L'\\') + 1) + L"gipbind.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        printf("Cannot run gipbind: %s\n", gip::ErrorText(GetLastError()).c_str());
        return false;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    // gipbind gets this pipe and no other handle of ours, so that its end
    // closes when gipbind exits, even while another gipbind runs.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<uint8_t> attrs(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof wr, nullptr, nullptr);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
    si.lpAttributeList = list;
    PROCESS_INFORMATION pi = {};
    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | (GetConsoleWindow() ? 0 : CREATE_NO_WINDOW);
    const bool started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr,
                                        &si.StartupInfo, &pi);
    const DWORD error = GetLastError();
    DeleteProcThreadAttributeList(list);
    CloseHandle(wr);  // gipbind has its own; the reads below end when it exits
    if (!started) {
        CloseHandle(rd);
        printf("Cannot run gipbind: %s\n", gip::ErrorText(error).c_str());
        return false;
    }
    char buf[1024];
    DWORD n = 0;
    std::string partial;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
        partial.append(buf, n);
        for (size_t end; (end = partial.find('\n')) != std::string::npos; partial.erase(0, end + 1)) {
            size_t len = end;
            if (len && partial[len - 1] == '\r') --len;
            printf("%.*s\n", int(len), partial.data());
        }
    }
    if (!partial.empty()) printf("%s\n", partial.c_str());
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
