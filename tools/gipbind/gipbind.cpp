// gipbind: switch the Xbox Wireless Adapter (045E:02E6) between Microsoft's
// driver (mt7612US) and Windows' inbox WinUSB driver, without Device Manager.
//
//   gipbind status      which driver the adapter is on (no admin needed)
//   gipbind winusb      bind the inbox "WinUsb Device" driver from winusb.inf
//   gipbind microsoft   reinstall Microsoft's own driver for the adapter
//   gipbind cycle       power-cycle the adapter's USB port (a soft replug)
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
// Microsoft's network driver does not always unload cleanly, and Windows then
// asks for a reboot. Both switches then power-cycle the adapter's own hub port
// (IOCTL_USB_HUB_CYCLE_PORT), which finishes the change like a replug would.
// Removing the device instead is a trap: the hub keeps the old device and a
// rescan never brings it back until a reboot or a physical replug.
// See tools/gipbind/README.md.

#include "../common/gip.h"

#include <cfgmgr32.h>
#include <newdev.h>
#include <objbase.h>
#include <setupapi.h>

#include <cwchar>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "cfgmgr32.lib")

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
    return WaitForMode(service, 30000);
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
    printf("Installing \"WinUsb Device\"...\n");
    BOOL reboot = FALSE;
    if (!DiInstallDevice(nullptr, a.set, &a.data, &chosen, DIIDFLAG_NOFINISHINSTALLUI, &reboot)) {
        printf("  DiInstallDevice failed: %s\n", Err().c_str());
        printf("Run 'gipbind microsoft' to restore the adapter.\n");
        return 1;
    }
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

int RestoreMicrosoft() {
    Adapter a;
    if (!FindAdapter(&a)) {
        printf("Adapter %ls is not plugged in. Plug it in (or replug it) and Windows will pick its driver.\n",
               kHardwareId);
        return 1;
    }
    State before = Query(a);
    printf("Adapter %ls is on: %s\n", InstanceId(a).c_str(), ModeName(before));
    if (_wcsicmp(before.service.c_str(), kMicrosoftService) == 0 && before.started &&
        _wcsicmp(before.cls.c_str(), L"Net") == 0) {
        printf("Already on Microsoft's driver.\n");
        return 0;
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
    printf("Installing \"%ls\"...\n", chosen.Description);
    BOOL reboot = FALSE;
    if (!DiInstallDevice(nullptr, a.set, &a.data, &chosen, DIIDFLAG_NOFINISHINSTALLUI, &reboot)) {
        printf("  DiInstallDevice failed: %s\n", Err().c_str());
        return 1;
    }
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

void Usage() {
    printf(
        "gipbind: switch the Xbox Wireless Adapter between drivers\n\n"
        "  gipbind status      which driver the adapter is on\n"
        "  gipbind winusb      bind Windows' inbox WinUSB driver   (elevated)\n"
        "  gipbind microsoft   restore Microsoft's Xbox driver     (elevated)\n"
        "  gipbind cycle       power-cycle the adapter's USB port  (elevated)\n");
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
    if (cmd != L"winusb" && cmd != L"microsoft" && cmd != L"cycle") {
        Usage();
        return 2;
    }
    if (!gip::IsElevated()) {
        printf("'%ls' changes a device driver; run it from an elevated terminal.\n", cmd.c_str());
        return 1;
    }
    if (cmd == L"winusb") return BindWinUsb();
    if (cmd == L"microsoft") return RestoreMicrosoft();
    return CycleCommand();
}
