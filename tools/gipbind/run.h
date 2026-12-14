// SPDX-License-Identifier: GPL-2.0-or-later
// run.h: runs gipbind, from the calling program's own folder.
#pragma once

#include "../common/gip.h"

#include <string>
#include <vector>

// Runs gipbind with the given arguments and waits for it. Its output goes
// where this program's does, and it has the same rights. False if it could not
// be started.
inline bool RunGipbind(const std::wstring& args, DWORD* exitCode) {
    wchar_t self[MAX_PATH];
    const std::wstring path(self, GetModuleFileNameW(nullptr, self, MAX_PATH));
    const std::wstring exe = path.substr(0, path.find_last_of(L'\\') + 1) + L"gipbind.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = GetStdHandle(STD_OUTPUT_HANDLE);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, GetConsoleWindow() ? 0 : CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        printf("Cannot run gipbind: %s\n", gip::ErrorText(GetLastError()).c_str());
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
