// SPDX-License-Identifier: GPL-2.0-or-later
// adapter.h: finds the Xbox Wireless Adapter (045E:02E6) and says which driver
// it is on. It only reads what Windows knows about the device, so it needs no
// admin rights and never disturbs a driver that is using the adapter.
#pragma once

#include "../common/gip.h"  // windows.h, without its min and max

#include <cfgmgr32.h>
#include <setupapi.h>

#include <cwchar>
#include <string>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "setupapi.lib")

namespace adapter {

constexpr wchar_t kHardwareId[] = L"USB\\VID_045E&PID_02E6";
constexpr wchar_t kMicrosoftService[] = L"mt7612US";
constexpr wchar_t kWinUsbService[] = L"WinUSB";

struct Adapter {
    HDEVINFO set = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA data = {sizeof(SP_DEVINFO_DATA)};
    ~Adapter() {
        if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
    }
};

inline std::wstring Prop(const Adapter& a, DWORD prop) {
    wchar_t buf[1024] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), prop, nullptr,
                                           reinterpret_cast<BYTE*>(buf), sizeof buf - sizeof(wchar_t), nullptr))
        return L"";
    return buf;
}

inline bool HasHardwareId(const Adapter& a) {
    wchar_t buf[2048] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), SPDRP_HARDWAREID, nullptr,
                                           reinterpret_cast<BYTE*>(buf), sizeof buf - 2 * sizeof(wchar_t), nullptr))
        return false;
    for (const wchar_t* p = buf; *p; p += wcslen(p) + 1)
        if (_wcsicmp(p, kHardwareId) == 0) return true;
    return false;
}

// Finds the present adapter. Returns false if it is not plugged in.
inline bool FindAdapter(Adapter* a) {
    a->set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (a->set == INVALID_HANDLE_VALUE) return false;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(a->set, i, &a->data); ++i)
        if (HasHardwareId(*a)) return true;
    return false;
}

struct State {
    bool present = false, started = false;
    ULONG problem = 0;
    std::wstring service, cls;
};

inline State Query(const Adapter& a) {
    State s;
    s.present = true;
    s.service = Prop(a, SPDRP_SERVICE);
    s.cls = Prop(a, SPDRP_CLASS);
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, a.data.DevInst, 0) == CR_SUCCESS) {
        s.started = (status & DN_STARTED) != 0;
        s.problem = (status & DN_HAS_PROBLEM) ? problem : 0;
    }
    return s;
}

inline const char* ModeName(const State& s) {
    if (!s.present) return "not plugged in";
    if (_wcsicmp(s.service.c_str(), kMicrosoftService) == 0) return "Microsoft driver";
    if (_wcsicmp(s.service.c_str(), kWinUsbService) == 0) return "WinUSB";
    return "other / no driver";
}

// One look at the adapter, plugged in or not.
inline State Look() {
    Adapter a;
    return FindAdapter(&a) ? Query(a) : State();
}

}  // namespace adapter
