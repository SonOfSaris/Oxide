// gipbind: switch the Xbox Wireless Adapter (045E:02E6) between Microsoft's
// driver (mt7612US) and Windows' inbox WinUSB driver, without Device Manager.
//
//   gipbind status      which driver the adapter is on (no admin needed)
//   gipbind winusb      bind the inbox "WinUsb Device" driver from winusb.inf
//   gipbind microsoft   reinstall Microsoft's own driver for the adapter, and
//                       repair an adapter stuck with problem code 31
//   gipbind cycle       power-cycle the adapter's USB port (a soft replug)
//   gipbind holders     list processes holding the adapter, a controller or
//                       the XboxGIP interface open
//
// "winusb" does what Device Manager's Update driver -> Let me pick ->
// Universal Serial Bus devices -> WinUsb Device does: it builds a class driver
// list from winusb.inf for the adapter, moving the adapter into the USB device
// setup class first if that is the only way the driver is offered, selects
// "WinUsb Device" and installs it. "microsoft" builds the adapter's compatible
// driver list, which contains Microsoft's signed Xbox adapter driver, and
// installs that node the same way. Nothing needs signing: both INFs are
// already in the driver store.
//
// Before either install, the adapter is stopped the way a safe removal does it.
// Windows' GameInput services keep every controller open and refuse; they are
// paused for the change and started again afterwards. Anything else that
// refuses (Steam, for one) is named and nothing is changed. Changing the driver
// while something holds the adapter leaves Microsoft's old driver instance
// stuck in memory and the adapter failing with problem code 31; "microsoft"
// repairs that without a reboot (see RepairStuck).
//
// If Windows still asks for a reboot, both switches power-cycle the adapter's
// own hub port (IOCTL_USB_HUB_CYCLE_PORT), which finishes the change like a
// replug would. Removing the device instead is a trap: the hub keeps the old
// device and a rescan never brings it back until a reboot or a physical replug.
// See tools/gipbind/README.md.

#include "../common/gip.h"
#include "holders.h"

#include <cfgmgr32.h>
#include <newdev.h>
#include <objbase.h>
#include <setupapi.h>
#include <winusb.h>

#include <cwchar>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "winusb.lib")

namespace {

constexpr wchar_t kHardwareId[] = L"USB\\VID_045E&PID_02E6";
constexpr wchar_t kMicrosoftService[] = L"mt7612US";
constexpr wchar_t kWinUsbService[] = L"WinUSB";
// "Universal Serial Bus devices" setup class (USBDevice), winusb.inf's class.
const GUID kUsbDeviceClass = {0x88BAE032, 0x5A81, 0x49F0, {0xBC, 0x3D, 0xA4, 0xFF, 0x13, 0x82, 0x16, 0xD6}};
// GUID_DEVINTERFACE_USB_HUB
const GUID kUsbHubInterface = {0xF18A0E88, 0xC30C, 0x11D0, {0x88, 0x15, 0x00, 0xA0, 0xC9, 0x06, 0xBE, 0xD8}};
// CTL_CODE(FILE_DEVICE_USB, USB_HUB_CYCLE_PORT = 273, METHOD_BUFFERED, FILE_ANY_ACCESS), from usbioctl.h
constexpr DWORD kIoctlUsbHubCyclePort = 0x220444;
struct UsbCyclePortParams {
    ULONG connectionIndex;
    ULONG statusReturned;
};

std::string Err() { return gip::ErrorText(GetLastError()); }

// Windows' GameInput services keep every controller open and do not let go
// when the adapter is asked to stop. A driver change pauses them and starts
// them again when gipbind exits. (XboxService, "XBOX Input Service", is a
// Microsoft-signed copy of the GameInput service.)
constexpr const wchar_t* kGameInputServices[] = {L"XboxService", L"GameInputRedistService", L"GameInputSvc"};

bool WaitForServiceState(SC_HANDLE svc, DWORD state, DWORD timeoutMs) {
    ULONGLONG end = GetTickCount64() + timeoutMs;
    SERVICE_STATUS st = {};
    while (QueryServiceStatus(svc, &st) && st.dwCurrentState != state) {
        if (GetTickCount64() >= end) return false;
        Sleep(250);
    }
    return st.dwCurrentState == state;
}

class PausedServices {
public:
    // Stops whichever GameInput services are running.
    void Pause() {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!scm) {
            printf("  cannot open the service manager: %s\n", Err().c_str());
            return;
        }
        for (const wchar_t* name : kGameInputServices) {
            SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_QUERY_STATUS);
            if (!svc) continue;  // not installed
            SERVICE_STATUS st = {};
            if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_RUNNING) {
                printf("  pausing service %ls\n", name);
                if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
                    stopped_.push_back(name);
                    if (!WaitForServiceState(svc, SERVICE_STOPPED, 20000)) printf("    it did not stop in time\n");
                } else {
                    printf("    cannot stop it: %s\n", Err().c_str());
                }
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    // Starts again the services Pause stopped.
    void Resume() {
        if (stopped_.empty()) return;
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        for (auto it = stopped_.rbegin(); it != stopped_.rend(); ++it) {
            SC_HANDLE svc = scm ? OpenServiceW(scm, it->c_str(), SERVICE_START) : nullptr;
            if (svc && (StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING))
                printf("Started service %ls again.\n", it->c_str());
            else
                printf("Could not start service %ls again (%s); Windows starts it at the next sign-in.\n",
                       it->c_str(), Err().c_str());
            if (svc) CloseServiceHandle(svc);
        }
        if (scm) CloseServiceHandle(scm);
        stopped_.clear();
    }

private:
    std::vector<std::wstring> stopped_;
};

PausedServices g_paused;

// Whether a kernel driver service is loaded.
bool DriverLoaded(const wchar_t* service) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, service, SERVICE_QUERY_STATUS);
    SERVICE_STATUS st = {};
    bool loaded = svc && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED;
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return loaded;
}

bool WaitForUnload(const wchar_t* service, DWORD timeoutMs) {
    ULONGLONG end = GetTickCount64() + timeoutMs;
    while (DriverLoaded(service)) {
        if (GetTickCount64() >= end) return false;
        Sleep(250);
    }
    return true;
}

struct Adapter {
    HDEVINFO set = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA data = {sizeof(SP_DEVINFO_DATA)};
    ~Adapter() {
        if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
    }
};

std::wstring Prop(const Adapter& a, DWORD prop) {
    wchar_t buf[1024] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), prop, nullptr,
                                           reinterpret_cast<BYTE*>(buf), sizeof buf - sizeof(wchar_t), nullptr))
        return L"";
    return buf;
}

bool HasHardwareId(const Adapter& a) {
    wchar_t buf[2048] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), SPDRP_HARDWAREID, nullptr,
                                           reinterpret_cast<BYTE*>(buf), sizeof buf - 2 * sizeof(wchar_t), nullptr))
        return false;
    for (const wchar_t* p = buf; *p; p += wcslen(p) + 1)
        if (_wcsicmp(p, kHardwareId) == 0) return true;
    return false;
}

// Finds the present adapter. Returns false if it is not plugged in.
bool FindAdapter(Adapter* a) {
    a->set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (a->set == INVALID_HANDLE_VALUE) return false;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(a->set, i, &a->data); ++i)
        if (HasHardwareId(*a)) return true;
    return false;
}

std::wstring InstanceId(const Adapter& a) {
    wchar_t buf[512] = {};
    SetupDiGetDeviceInstanceIdW(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), buf, 512, nullptr);
    return buf;
}

std::wstring DriverValue(const Adapter& a, const wchar_t* name) {
    HKEY key = SetupDiOpenDevRegKey(a.set, const_cast<SP_DEVINFO_DATA*>(&a.data), DICS_FLAG_GLOBAL, 0, DIREG_DRV,
                                    KEY_READ);
    if (key == INVALID_HANDLE_VALUE) return L"";
    wchar_t buf[512] = {};
    DWORD size = sizeof buf - sizeof(wchar_t);
    RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, buf, &size);
    RegCloseKey(key);
    return buf;
}

struct State {
    bool present = false, started = false;
    ULONG problem = 0;
    std::wstring service, cls;
};

State Query(const Adapter& a) {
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

const char* ModeName(const State& s) {
    if (!s.present) return "not plugged in";
    if (_wcsicmp(s.service.c_str(), kMicrosoftService) == 0) return "Microsoft driver";
    if (_wcsicmp(s.service.c_str(), kWinUsbService) == 0) return "WinUSB";
    return "other / no driver";
}

void PrintStatus() {
    Adapter a;
    if (!FindAdapter(&a)) {
        printf("Adapter %ls is not plugged in.\n", kHardwareId);
        return;
    }
    State s = Query(a);
    printf("Adapter:   %ls\n", InstanceId(a).c_str());
    printf("Mode:      %s\n", ModeName(s));
    printf("Name:      %ls\n", Prop(a, SPDRP_FRIENDLYNAME).empty() ? Prop(a, SPDRP_DEVICEDESC).c_str()
                                                                  : Prop(a, SPDRP_FRIENDLYNAME).c_str());
    printf("Class:     %ls\n", s.cls.c_str());
    printf("Service:   %ls\n", s.service.empty() ? L"(none)" : s.service.c_str());
    printf("INF:       %ls [%ls]\n", DriverValue(a, L"InfPath").c_str(), DriverValue(a, L"InfSection").c_str());
    printf("Running:   %s%s\n", s.started ? "yes" : "no",
           s.problem ? (" (problem code " + std::to_string(s.problem) + ")").c_str() : "");
    if (s.problem && _wcsicmp(s.service.c_str(), kMicrosoftService) == 0) {
        if (DriverLoaded(kMicrosoftService))
            printf("Note:      an old instance of Microsoft's driver is still loaded and blocks this one.\n");
        printf("Fix:       run 'gipbind microsoft' from an elevated terminal; it repairs this without a reboot.\n");
    }
}

// Waits for the adapter to come back in the wanted mode after a change.
bool WaitForMode(const wchar_t* service, DWORD timeoutMs) {
    ULONGLONG end = GetTickCount64() + timeoutMs;
    for (;;) {
        Adapter a;
        if (FindAdapter(&a)) {
            State s = Query(a);
            if (_wcsicmp(s.service.c_str(), service) == 0 && s.started) return true;
        }
        if (GetTickCount64() >= end) return false;
        Sleep(500);
    }
}

// Where the adapter is plugged in: its parent hub's interface path and port.
struct Port {
    std::wstring hubPath;
    ULONG number = 0;
};

bool FindPort(const Adapter& a, Port* port) {
    std::wstring location = Prop(a, SPDRP_LOCATION_INFORMATION);  // e.g. "Port_#0001.Hub_#0005"
    if (swscanf_s(location.c_str(), L"Port_#%lu", &port->number) != 1 || port->number == 0) return false;
    DEVINST parent = 0;
    if (CM_Get_Parent(&parent, a.data.DevInst, 0) != CR_SUCCESS) return false;
    wchar_t parentId[MAX_DEVICE_ID_LEN];
    if (CM_Get_Device_IDW(parent, parentId, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) return false;
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, const_cast<GUID*>(&kUsbHubInterface), parentId,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len <= 1)
        return false;
    std::vector<wchar_t> list(len);
    if (CM_Get_Device_Interface_ListW(const_cast<GUID*>(&kUsbHubInterface), parentId, list.data(), len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return false;
    port->hubPath = list.data();  // first (only) hub interface
    return !port->hubPath.empty();
}

// Power-cycles one hub port: the adapter disconnects and re-enumerates, like
// a replug. Other devices on the same hub are not affected.
bool CyclePort(const Port& port) {
    HANDLE hub = CreateFileW(port.hubPath.c_str(), GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hub == INVALID_HANDLE_VALUE) {
        printf("  cannot open the hub: %s\n", Err().c_str());
        return false;
    }
    UsbCyclePortParams params = {port.number, 0};
    DWORD bytes = 0;
    BOOL ok = DeviceIoControl(hub, kIoctlUsbHubCyclePort, &params, sizeof params, &params, sizeof params, &bytes,
                              nullptr);
    if (!ok) printf("  port cycle failed: %s\n", Err().c_str());
    CloseHandle(hub);
    return ok != FALSE;
}

// After a driver change: wait for the adapter in the wanted mode; if Windows
// wanted a reboot or the adapter does not come up, cycle its port and wait again.
bool Settle(const wchar_t* service, bool rebootRequested, const Port& port, bool havePort) {
    if (!rebootRequested && WaitForMode(service, 15000)) return true;
    printf("%s, so power-cycling the adapter's USB port (port %lu)...\n",
           rebootRequested ? "Windows asked for a reboot to finish" : "The adapter did not come up",
           port.number);
    if (!havePort) {
        printf("  the adapter's hub port is unknown; unplug and replug it instead.\n");
        return false;
    }
    if (!CyclePort(port)) return false;
    // The old device stays visible for a moment after the cycle; checking
    // right away once reported success before the adapter had re-enumerated.
    Sleep(4000);
    return WaitForMode(service, 30000);
}

const char* VetoName(PNP_VETO_TYPE t) {
    switch (t) {
    case PNP_VetoWindowsApp: return "a program";
    case PNP_VetoWindowsService: return "a service";
    case PNP_VetoOutstandingOpen: return "an open handle";
    case PNP_VetoDevice: return "a device";
    case PNP_VetoDriver: return "a driver";
    case PNP_VetoPendingClose: return "a handle being closed";
    case PNP_VetoLegacyDevice: return "a legacy device";
    case PNP_VetoNonDisableable: return "a device that cannot be disabled";
    default: return "something";
    }
}

void AddSubtreeObjects(DEVINST dn, std::vector<std::wstring>* out) {
    wchar_t name[256] = {};
    ULONG size = sizeof name - sizeof(wchar_t);
    if (CM_Get_DevNode_Registry_PropertyW(dn, CM_DRP_PHYSICAL_DEVICE_OBJECT_NAME, nullptr, name, &size, 0) ==
        CR_SUCCESS)
        out->push_back(name);
    DEVINST child = 0;
    if (CM_Get_Child(&child, dn, 0) != CR_SUCCESS) return;
    do AddSubtreeObjects(child, out);
    while (CM_Get_Sibling(&child, child, 0) == CR_SUCCESS);
}

// Lists the processes holding the adapter or a device under it (the
// controllers), or the XboxGIP interface, open. `orphans` also counts devices
// that are gone but still held: what keeps a stuck driver instance loaded.
void PrintHolders(const Adapter* a, bool orphans) {
    std::vector<std::wstring> targets = {L"\\Device\\XboxGIP", L"\\Device\\XboxGIP_Admin"};
    if (a) AddSubtreeObjects(a->data.DevInst, &targets);
    std::string error;
    std::vector<holders::Holder> list = holders::Find(targets, orphans, &error);
    if (!error.empty()) {
        printf("  (cannot list them: %s)\n", error.c_str());
        return;
    }
    if (list.empty()) {
        printf("  none found.\n");
        return;
    }
    for (const auto& h : list) {
        printf("  %ls (pid %lu)", h.exe.c_str(), h.pid);
        if (!h.services.empty()) printf(" [service %ls]", h.services.c_str());
        printf(":");
        for (const auto& d : h.devices) printf(" %ls", d.c_str());
        printf("\n");
    }
}

CONFIGRET TryRelease(const Adapter& a, PNP_VETO_TYPE* veto, wchar_t* vetoName) {
    *veto = PNP_VetoTypeUnknown;
    vetoName[0] = L'\0';
    return CM_Query_And_Remove_SubTreeW(a.data.DevInst, veto, vetoName, MAX_PATH,
                                        CM_REMOVE_UI_NOT_OK | CM_REMOVE_NO_RESTART);
}

// Asks Windows to stop the adapter and everything under it (the controllers),
// the way a safe removal does. If something refuses, the GameInput services
// are paused and it is asked again; if something still refuses, nothing
// changes and we say who has the adapter open. Changing the driver while
// something still holds the stack leaves the old driver instance stuck.
bool ReleaseAdapter(const Adapter& a) {
    PNP_VETO_TYPE veto;
    wchar_t vetoName[MAX_PATH];
    CONFIGRET cr = TryRelease(a, &veto, vetoName);
    if (cr == CR_REMOVE_VETOED) {
        printf("  %s is holding it (%ls); pausing Windows' GameInput services and asking again...\n",
               VetoName(veto), vetoName[0] ? vetoName : L"name not reported");
        g_paused.Pause();
        cr = TryRelease(a, &veto, vetoName);
    }
    if (cr == CR_SUCCESS) return true;
    if (cr == CR_REMOVE_VETOED) {
        printf("Windows still could not stop the adapter: %s is holding it (%ls).\n"
               "Processes with the adapter, a controller or the XboxGIP interface open:\n",
               VetoName(veto), vetoName[0] ? vetoName : L"name not reported");
        PrintHolders(&a, false);
        printf("Nothing was changed. Close those programs (Steam, for one) and try again.\n");
    } else {
        printf("Windows could not stop the adapter (CONFIGRET %lu). Nothing was changed.\n", cr);
    }
    return false;
}

// Brings a stopped adapter back so the newly installed driver starts.
void StartAdapter(const Adapter& a) {
    CM_Setup_DevNode(a.data.DevInst, CM_SETUP_DEVNODE_READY);
    DEVINST parent = 0;
    if (CM_Get_Parent(&parent, a.data.DevInst, 0) == CR_SUCCESS)
        CM_Reenumerate_DevNode(parent, CM_REENUMERATE_SYNCHRONOUS);
}

// Builds the class driver list from winusb.inf and returns the "WinUsb Device"
// node, if this device's setup class lets it be offered.
bool FindWinUsbDriver(Adapter& a, SP_DRVINFO_DATA_W* chosen) {
    wchar_t inf[MAX_PATH];
    GetWindowsDirectoryW(inf, MAX_PATH);
    wcscat_s(inf, L"\\INF\\winusb.inf");

    SetupDiDestroyDriverInfoList(a.set, &a.data, SPDIT_CLASSDRIVER);
    SP_DEVINSTALL_PARAMS_W params = {sizeof params};
    if (!SetupDiGetDeviceInstallParamsW(a.set, &a.data, &params)) {
        printf("  cannot read install parameters: %s\n", Err().c_str());
        return false;
    }
    params.Flags |= DI_ENUMSINGLEINF;
    params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    wcscpy_s(params.DriverPath, inf);
    if (!SetupDiSetDeviceInstallParamsW(a.set, &a.data, &params)) {
        printf("  cannot set install parameters: %s\n", Err().c_str());
        return false;
    }
    if (!SetupDiBuildDriverInfoList(a.set, &a.data, SPDIT_CLASSDRIVER)) {
        printf("  cannot build the driver list from %ls: %s\n", inf, Err().c_str());
        return false;
    }

    bool found = false;
    SP_DRVINFO_DATA_W d = {sizeof d};
    for (DWORD i = 0; SetupDiEnumDriverInfoW(a.set, &a.data, SPDIT_CLASSDRIVER, i, &d); ++i) {
        printf("  offered: \"%ls\" by %ls\n", d.Description, d.ProviderName);
        if (!found && _wcsicmp(d.Description, L"WinUsb Device") == 0) {
            *chosen = d;
            found = true;
        }
    }
    return found;
}

int BindWinUsb() {
    Adapter a;
    if (!FindAdapter(&a)) {
        printf("Adapter %ls is not plugged in.\n", kHardwareId);
        return 1;
    }
    State before = Query(a);
    printf("Adapter %ls is on: %s\n", InstanceId(a).c_str(), ModeName(before));
    if (_wcsicmp(before.service.c_str(), kWinUsbService) == 0 && before.started) {
        printf("Already on WinUSB.\n");
        return 0;
    }

    SP_DRVINFO_DATA_W chosen = {sizeof chosen};
    printf("Looking for \"WinUsb Device\" in the adapter's current class (%ls)...\n", before.cls.c_str());
    bool found = FindWinUsbDriver(a, &chosen);
    if (!found) {
        printf("Not offered there. Moving the adapter into the USB device class, as Device Manager does when you\n"
               "pick \"Universal Serial Bus devices\"...\n");
        wchar_t guid[64];
        StringFromGUID2(kUsbDeviceClass, guid, 64);
        if (!SetupDiSetDeviceRegistryPropertyW(a.set, &a.data, SPDRP_CLASSGUID, reinterpret_cast<const BYTE*>(guid),
                                               DWORD((wcslen(guid) + 1) * sizeof(wchar_t)))) {
            printf("  cannot change the setup class: %s\n", Err().c_str());
            return 1;
        }
        found = FindWinUsbDriver(a, &chosen);
    }
    if (!found) {
        printf("winusb.inf did not offer \"WinUsb Device\". Run 'gipbind microsoft' to restore the adapter.\n");
        return 1;
    }

    if (!SetupDiSetSelectedDriverW(a.set, &a.data, &chosen)) {
        printf("Cannot select the driver: %s\n", Err().c_str());
        return 1;
    }
    Port port;
    bool havePort = FindPort(a, &port);
    printf("Stopping the adapter (programs holding a controller are asked to let go)...\n");
    if (!ReleaseAdapter(a)) {
        StartAdapter(a);
        return 1;
    }
    printf("Installing \"WinUsb Device\"...\n");
    BOOL reboot = FALSE;
    if (!DiInstallDevice(nullptr, a.set, &a.data, &chosen, DIIDFLAG_NOFINISHINSTALLUI, &reboot)) {
        printf("  DiInstallDevice failed: %s\n", Err().c_str());
        printf("Run 'gipbind microsoft' to restore the adapter.\n");
        StartAdapter(a);
        return 1;
    }
    StartAdapter(a);
    bool ok = Settle(kWinUsbService, reboot != FALSE, port, havePort);
    printf(ok ? "The adapter is now on WinUSB.\n" : "The adapter did not come up on WinUSB.\n");
    return ok ? 0 : 1;
}

// Finds Microsoft's Xbox adapter driver in the adapter's compatible driver list.
bool FindMicrosoftDriver(Adapter& a, SP_DRVINFO_DATA_W* chosen) {
    SetupDiDestroyDriverInfoList(a.set, &a.data, SPDIT_COMPATDRIVER);
    SP_DEVINSTALL_PARAMS_W params = {sizeof params};
    if (SetupDiGetDeviceInstallParamsW(a.set, &a.data, &params)) {  // search the whole driver store
        params.Flags &= ~DI_ENUMSINGLEINF;
        params.DriverPath[0] = L'\0';
        SetupDiSetDeviceInstallParamsW(a.set, &a.data, &params);
    }
    if (!SetupDiBuildDriverInfoList(a.set, &a.data, SPDIT_COMPATDRIVER)) {
        printf("  cannot build the compatible driver list: %s\n", Err().c_str());
        return false;
    }
    bool found = false;
    SP_DRVINFO_DATA_W d = {sizeof d};
    for (DWORD i = 0; SetupDiEnumDriverInfoW(a.set, &a.data, SPDIT_COMPATDRIVER, i, &d); ++i) {
        printf("  offered: \"%ls\" by %ls\n", d.Description, d.ProviderName);
        if (!found && wcsstr(d.Description, L"Xbox Wireless Adapter") && _wcsicmp(d.ProviderName, L"Microsoft") == 0) {
            *chosen = d;
            found = true;
        }
    }
    return found;
}

// Microsoft's driver is selected but the adapter fails to start. Two causes seen:
// - Problem code 31 (status 0xC00002F0) follows a driver change Windows could
//   only finish at a reboot: the old driver instance stays loaded, kept alive by
//   programs still holding the controllers it had, and the adapter's network
//   registration is left half deleted. A replug does not clear it. Pausing the
//   GameInput services lets the old instance unload, and passing through WinUSB
//   makes Windows drop and rebuild the network registration.
// - Problem code 10 (status 0xC0000001): the chip's firmware was left in a state
//   Microsoft's driver cannot start from. RestoreMicrosoft resets the chip while
//   the adapter is on WinUSB (see ResetChip).
// Either way, no reboot and no replug.
bool RepairStuck(const State& before) {
    printf("The adapter is on Microsoft's driver but failed to start (problem code %lu); repairing it.\n",
           before.problem);
    if (DriverLoaded(kMicrosoftService)) {
        printf("An old instance of the driver is still loaded, kept by programs holding controllers that are gone.\n"
               "Pausing Windows' GameInput services so it can unload...\n");
        g_paused.Pause();
        if (!WaitForUnload(kMicrosoftService, 10000)) {
            printf("It is still loaded. Processes holding Xbox devices that are gone, or the XboxGIP interface:\n");
            PrintHolders(nullptr, true);
            printf("Close them and run 'gipbind microsoft' again (a reboot also clears it).\n");
            return false;
        }
        printf("  the old instance unloaded.\n");
    }
    printf("Passing through WinUSB, which rebuilds the adapter's network registration and lets us reset its chip...\n");
    return BindWinUsb() == 0;
}

// GUID_DEVINTERFACE_USB_DEVICE, the interface WinUSB devices expose
const GUID kUsbDeviceInterface = {0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};

// Resets the adapter chip's MCU over WinUSB: Linux mt76's "vendor reset" (vendor
// request DEV_MODE, value 0x01), which it sends before every firmware upload.
// Whatever ran while the adapter was on WinUSB can leave its firmware in a state
// Microsoft's driver cannot start from (problem code 10, status 0xC0000001), and
// a port cycle does not clear that because the chip keeps power. After the reset
// Microsoft's driver starts the firmware fresh.
bool ResetChip() {
    HDEVINFO set = SetupDiGetClassDevsW(&kUsbDeviceInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;
    std::wstring path;
    SP_DEVICE_INTERFACE_DATA ifd = {sizeof ifd};
    for (DWORD i = 0; path.empty() && SetupDiEnumDeviceInterfaces(set, nullptr, &kUsbDeviceInterface, i, &ifd); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, nullptr)) continue;
        std::wstring p = detail->DevicePath;
        std::wstring lower = p;
        for (auto& c : lower) c = towlower(c);
        if (lower.find(L"vid_045e&pid_02e6") != std::wstring::npos) path = p;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (path.empty()) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    WINUSB_INTERFACE_HANDLE usb = nullptr;
    bool ok = false;
    if (WinUsb_Initialize(file, &usb)) {
        WINUSB_SETUP_PACKET setup = {};
        setup.RequestType = 0x40;  // vendor, device, OUT
        setup.Request = 0x01;      // DEV_MODE
        setup.Value = 0x01;        // MCU reset
        ULONG done = 0;
        ok = WinUsb_ControlTransfer(usb, setup, nullptr, 0, &done, nullptr) != FALSE;
        WinUsb_Free(usb);
    }
    CloseHandle(file);
    if (ok) Sleep(50);
    return ok;
}

int RestoreMicrosoft() {
    {
        Adapter a;
        if (!FindAdapter(&a)) {
            printf("Adapter %ls is not plugged in. Plug it in (or replug it) and Windows will pick its driver.\n",
                   kHardwareId);
            return 1;
        }
        State s = Query(a);
        if (s.problem && _wcsicmp(s.service.c_str(), kMicrosoftService) == 0 && !RepairStuck(s)) return 1;
    }
    Adapter a;
    if (!FindAdapter(&a)) {
        printf("Adapter %ls is not plugged in.\n", kHardwareId);
        return 1;
    }
    State before = Query(a);
    printf("Adapter %ls is on: %s\n", InstanceId(a).c_str(), ModeName(before));
    if (_wcsicmp(before.service.c_str(), kMicrosoftService) == 0 && before.started &&
        _wcsicmp(before.cls.c_str(), L"Net") == 0) {
        printf("Already on Microsoft's driver.\n");
        return 0;
    }
    if (_wcsicmp(before.service.c_str(), kWinUsbService) == 0 && before.started) {
        printf("Resetting the adapter's chip so Microsoft's driver starts its firmware fresh... %s\n",
               ResetChip() ? "done" : "not possible (continuing)");
    }

    SP_DRVINFO_DATA_W chosen = {sizeof chosen};
    printf("Looking for Microsoft's Xbox adapter driver...\n");
    if (!FindMicrosoftDriver(a, &chosen)) {
        printf("Microsoft's driver was not offered. Unplug and replug the adapter.\n");
        return 1;
    }
    if (!SetupDiSetSelectedDriverW(a.set, &a.data, &chosen)) {
        printf("Cannot select the driver: %s\n", Err().c_str());
        return 1;
    }
    Port port;
    bool havePort = FindPort(a, &port);
    // A stuck or failed adapter (e.g. problem code 31) is not running, so there
    // is nothing to stop; only ask when it is up.
    if (before.started) {
        printf("Stopping the adapter (programs holding it are asked to let go)...\n");
        if (!ReleaseAdapter(a)) {
            StartAdapter(a);
            return 1;
        }
    }
    printf("Installing \"%ls\"...\n", chosen.Description);
    BOOL reboot = FALSE;
    if (!DiInstallDevice(nullptr, a.set, &a.data, &chosen, DIIDFLAG_NOFINISHINSTALLUI, &reboot)) {
        printf("  DiInstallDevice failed: %s\n", Err().c_str());
        StartAdapter(a);
        return 1;
    }
    StartAdapter(a);
    bool ok = Settle(kMicrosoftService, reboot != FALSE, port, havePort);
    printf(ok ? "The adapter is back on Microsoft's driver.\n"
              : "The adapter did not come back on Microsoft's driver; unplug and replug it.\n");
    return ok ? 0 : 1;
}

int CycleCommand() {
    Adapter a;
    if (!FindAdapter(&a)) {
        printf("Adapter %ls is not plugged in.\n", kHardwareId);
        return 1;
    }
    Port port;
    if (!FindPort(a, &port)) {
        printf("Cannot work out the adapter's hub port.\n");
        return 1;
    }
    printf("Power-cycling hub port %lu...\n", port.number);
    if (!CyclePort(port)) return 1;
    Sleep(3000);
    PrintStatus();
    return 0;
}

int HoldersCommand() {
    Adapter a;
    bool have = FindAdapter(&a);
    printf("Processes holding the adapter, a controller (present or gone) or the XboxGIP interface open:\n");
    PrintHolders(have ? &a : nullptr, true);
    return 0;
}

void Usage() {
    printf(
        "gipbind: switch the Xbox Wireless Adapter between drivers\n\n"
        "  gipbind status      which driver the adapter is on\n"
        "  gipbind winusb      bind Windows' inbox WinUSB driver   (elevated)\n"
        "  gipbind microsoft   restore Microsoft's Xbox driver,    (elevated)\n"
        "                      repairing a stuck adapter (code 31)\n"
        "  gipbind cycle       power-cycle the adapter's USB port  (elevated)\n"
        "  gipbind holders     who holds the adapter or controllers open (elevated)\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 2) {
        Usage();
        return 2;
    }
    std::wstring cmd = argv[1];
    if (cmd == L"status") {
        PrintStatus();
        return 0;
    }
    if (cmd != L"winusb" && cmd != L"microsoft" && cmd != L"cycle" && cmd != L"holders") {
        Usage();
        return 2;
    }
    if (!gip::IsElevated()) {
        printf("'%ls' needs administrator rights; run it from an elevated terminal.\n", cmd.c_str());
        return 1;
    }
    int rc;
    if (cmd == L"winusb")
        rc = BindWinUsb();
    else if (cmd == L"microsoft")
        rc = RestoreMicrosoft();
    else if (cmd == L"holders")
        rc = HoldersCommand();
    else
        rc = CycleCommand();
    g_paused.Resume();
    return rc;
}
