// SPDX-License-Identifier: GPL-2.0
//
// gipdongle: Stage 1 of our own driver for the Xbox Wireless Adapter
// (045E:02E6, MediaTek MT76x2U). Talks to the adapter's chip through WinUSB
// (run `gipbind winusb` first): reads the chip ID and MAC address from EFUSE,
// starts Microsoft's firmware (warm reset, or a full upload after a cold
// start), drives the adapter's LED, and logs events the chip sends.
//
// Register access, EFUSE reads, MCU command framing and the firmware upload
// are ported from xone's transport/mt76.c:
//   Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
//   https://github.com/dlundqvist/xone (GPL-2.0-or-later)
//
//   gipdongle info                 chip ID, MAC, firmware state (read-only)
//   gipdongle demo [--seconds N]   start firmware, LED sequence, log events
// See tools/gipdongle/README.md.

#include "../common/gip.h"

#include <bcrypt.h>
#include <setupapi.h>
#include <winusb.h>

#include <atomic>
#include <cwchar>
#include <thread>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "bcrypt.lib")

namespace {

// ---------------------------------------------------------------------------
// MT76 constants (from xone's transport/mt76.h and mt76_defs.h)
// ---------------------------------------------------------------------------

// USB vendor requests
constexpr UCHAR kVendDevMode = 0x01;
constexpr UCHAR kVendMultiWrite = 0x06;
constexpr UCHAR kVendMultiRead = 0x07;
constexpr UCHAR kVendWriteCfg = 0x46;
constexpr UCHAR kVendReadCfg = 0x47;
constexpr uint32_t kTypeCfg = 1u << 30;  // register lives in the "CFG" space

// Registers
constexpr uint32_t kAsicVersion = 0x0000;
constexpr uint32_t kEfuseCtrl = 0x0024;
constexpr uint32_t kEfuseData = 0x0028;
constexpr uint32_t kRfPatch = 0x0130;
constexpr uint32_t kFceDmaAddr = 0x0230;
constexpr uint32_t kFceDmaLen = 0x0234;
constexpr uint32_t kFcePseCtrl = 0x0800;
constexpr uint32_t kTxCpuFromFceBasePtr = 0x09a0;
constexpr uint32_t kTxCpuFromFceMaxCount = 0x09a4;
constexpr uint32_t kTxCpuFromFceCpuDescIdx = 0x09a8;
constexpr uint32_t kFcePdmaGlobalConf = 0x09c4;
constexpr uint32_t kFceSkipFs = 0x0a6c;
constexpr uint32_t kUsbU3DmaCfg = 0x9018;
constexpr uint32_t kUsbDmaRxBulkEn = 1u << 22;
constexpr uint32_t kUsbDmaTxBulkEn = 1u << 23;

// EFUSE control register fields
constexpr uint32_t kEfuseKick = 1u << 30;
constexpr uint32_t kEfuseAinMask = 0x3FFu << 16;
constexpr uint32_t kEfuseModeMask = 0x3u << 6;  // mode 0 = read
constexpr uint16_t kEeChipId = 0x0000;
constexpr uint16_t kEeMacAddr = 0x0004;

// MCU messages: header = type | port | command | length, then payload padded
// to 4 bytes, then a 4-byte zero trailer.
constexpr uint32_t kMsgTypeCmd = 1u << 30;
constexpr uint32_t kPortCpuRx = 1;
constexpr uint32_t kPortCpuTx = 2;
constexpr uint32_t kCmdFunSetOp = 1;
constexpr uint32_t kCmdLedModeOp = 16;
constexpr uint32_t kCmdPowerSavingOp = 20;
constexpr uint32_t kFunQSelect = 1;
constexpr uint32_t kRadioOn = 0x31;

// LED-related registers, read back after LED commands as evidence.
constexpr uint32_t kLedRegs[] = {0x0770, 0x0774, 0x077c, 0x0780, 0x0784, 0x0788, 0x078c, 0x0790, 0x102c};

// Firmware
constexpr uint32_t kFwIlmOffset = 0x080000;
constexpr uint32_t kFwDlmOffset = 0x110800;
constexpr uint32_t kFwChunk = 0x3800;
constexpr USHORT kFwLoadIvb = 0x12;
constexpr char kFwSha256[] = "080ce4091e53a4ef3e5fe29939f51fd91f46d6a88be6d67eb6e99a5723b3a223";  // xone's, for 02E6

// Endpoints
constexpr UCHAR kEpOut = 0x04;
constexpr UCHAR kEpInEvents = 0x85;
constexpr ULONG kEventBufLen = 0x0654;

enum Led : uint32_t { kLedBlink = 0, kLedOn = 1, kLedOff = 2 };

// GUID_DEVINTERFACE_USB_DEVICE
const GUID kUsbDeviceInterface = {0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};

std::string Err() { return gip::ErrorText(GetLastError()); }

std::string Now() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char b[16];
    snprintf(b, sizeof b, "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return b;
}

std::string Hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        snprintf(b, sizeof b, "%02x ", p[i]);
        s += b;
    }
    return s;
}

// ---------------------------------------------------------------------------
// The adapter over WinUSB
// ---------------------------------------------------------------------------

std::wstring FindDevicePath() {
    HDEVINFO set = SetupDiGetClassDevsW(&kUsbDeviceInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return L"";
    std::wstring found;
    SP_DEVICE_INTERFACE_DATA ifd = {sizeof ifd};
    for (DWORD i = 0; found.empty() && SetupDiEnumDeviceInterfaces(set, nullptr, &kUsbDeviceInterface, i, &ifd); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, nullptr)) continue;
        std::wstring path = detail->DevicePath;
        std::wstring lower = path;
        for (auto& c : lower) c = towlower(c);
        if (lower.find(L"vid_045e&pid_02e6") != std::wstring::npos) found = path;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

class Dongle {
public:
    ~Dongle() { Close(); }

    bool Open(bool quiet = false) {
        std::wstring path = FindDevicePath();
        if (path.empty()) {
            if (!quiet) printf("The adapter (045E:02E6) is not plugged in.\n");
            return false;
        }
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            if (!quiet) printf("Cannot open the adapter: %s\n", Err().c_str());
            return false;
        }
        if (!WinUsb_Initialize(file_, &usb_)) {
            DWORD e = GetLastError();
            if (!quiet) {
                printf("WinUSB cannot drive the adapter: %s\n", gip::ErrorText(e).c_str());
                printf("Is it on WinUSB? Check with 'gipbind status'; switch with 'gipbind winusb' (elevated).\n");
            }
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
            usb_ = nullptr;
            return false;
        }
        ULONG timeout = 1000;
        WinUsb_SetPipePolicy(usb_, kEpOut, PIPE_TRANSFER_TIMEOUT, sizeof timeout, &timeout);
        ULONG readTimeout = 200;
        WinUsb_SetPipePolicy(usb_, kEpInEvents, PIPE_TRANSFER_TIMEOUT, sizeof readTimeout, &readTimeout);
        return true;
    }

    void Close() {
        if (usb_) WinUsb_Free(usb_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
        usb_ = nullptr;
        file_ = INVALID_HANDLE_VALUE;
    }

    void PrintPipes() {
        USB_INTERFACE_DESCRIPTOR desc = {};
        if (!WinUsb_QueryInterfaceSettings(usb_, 0, &desc)) return;
        printf("Interface %u: class %02X/%02X/%02X, %u endpoints:", desc.bInterfaceNumber, desc.bInterfaceClass,
               desc.bInterfaceSubClass, desc.bInterfaceProtocol, desc.bNumEndpoints);
        for (UCHAR i = 0; i < desc.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pipe = {};
            if (WinUsb_QueryPipe(usb_, 0, i, &pipe))
                printf(" %02X(%s,%u)", pipe.PipeId, pipe.PipeType == UsbdPipeTypeBulk ? "bulk" : "other",
                       pipe.MaximumPacketSize);
        }
        printf("\n");
    }

    bool Control(bool in, UCHAR request, USHORT value, USHORT index, void* buf, USHORT len) {
        WINUSB_SETUP_PACKET setup = {};
        setup.RequestType = in ? 0xC0 : 0x40;  // vendor, device, IN or OUT
        setup.Request = request;
        setup.Value = value;
        setup.Index = index;
        setup.Length = len;
        ULONG done = 0;
        return WinUsb_ControlTransfer(usb_, setup, static_cast<PUCHAR>(buf), len, &done, nullptr) && done == len;
    }

    bool Read(uint32_t addr, uint32_t* val) {
        UCHAR req = kVendMultiRead;
        if (addr & kTypeCfg) {
            req = kVendReadCfg;
            addr &= ~kTypeCfg;
        }
        *val = 0;
        return Control(true, req, USHORT(addr >> 16), USHORT(addr), val, sizeof *val);
    }

    bool Write(uint32_t addr, uint32_t val) {
        UCHAR req = kVendMultiWrite;
        if (addr & kTypeCfg) {
            req = kVendWriteCfg;
            addr &= ~kTypeCfg;
        }
        return Control(false, req, USHORT(addr >> 16), USHORT(addr), &val, sizeof val);
    }

    bool Poll(uint32_t addr, uint32_t mask, uint32_t want, int retries = 50) {
        for (int i = 0; i < retries; ++i) {
            uint32_t v = 0;
            if (Read(addr, &v) && (v & mask) == want) return true;
            Sleep(15);
        }
        return false;
    }

    bool ReadEfuse(uint16_t addr, uint8_t* data, int len) {
        uint32_t ctrl = 0;
        if (!Read(kEfuseCtrl, &ctrl)) return false;
        ctrl &= ~(kEfuseAinMask | kEfuseModeMask);
        ctrl |= kEfuseKick | ((uint32_t(addr) & ~0x0Fu) << 16);
        if (!Write(kEfuseCtrl, ctrl) || !Poll(kEfuseCtrl, kEfuseKick, 0)) return false;
        for (int i = 0; i < len; i += 4) {
            uint32_t v = 0;
            if (!Read(kEfuseData + (addr & 0x0Cu) + uint32_t(i), &v)) return false;
            memcpy(data + i, &v, size_t(len - i < 4 ? len - i : 4));
        }
        return true;
    }

    bool SendCommand(uint32_t cmd, const void* payload, size_t n) {
        size_t len = (n + 3) & ~size_t(3);
        std::vector<uint8_t> msg(4 + len + 4, 0);
        uint32_t info = kMsgTypeCmd | (kPortCpuTx << 27) | ((cmd & 0x7F) << 20) | uint32_t(len & 0xFFFF);
        memcpy(msg.data(), &info, 4);
        if (n) memcpy(msg.data() + 4, payload, n);
        ULONG done = 0;
        return WinUsb_WritePipe(usb_, kEpOut, msg.data(), ULONG(msg.size()), &done, nullptr) && done == msg.size();
    }

    bool SelectFunction(uint32_t func, uint32_t val) {
        uint32_t p[2] = {func, val};
        return SendCommand(kCmdFunSetOp, p, sizeof p);
    }

    bool SetLed(Led mode) {
        uint32_t m = mode;
        return SendCommand(kCmdLedModeOp, &m, sizeof m);
    }

    bool SetPowerMode(uint32_t mode) { return SendCommand(kCmdPowerSavingOp, &mode, sizeof mode); }

    std::string LedRegisters() {
        std::string s;
        char b[32];
        for (uint32_t r : kLedRegs) {
            uint32_t v = 0;
            if (Read(r, &v))
                snprintf(b, sizeof b, "%04X=%08X ", r, v);
            else
                snprintf(b, sizeof b, "%04X=???????? ", r);
            s += b;
        }
        return s;
    }

    bool LoadIvb() { return Control(false, kVendDevMode, kFwLoadIvb, 0, nullptr, 0); }

    bool ApplyRfPatch() {
        uint32_t v = 0;
        return Read(kRfPatch | kTypeCfg, &v) && Write(kRfPatch | kTypeCfg, v & ~(1u << 19));
    }

    WINUSB_INTERFACE_HANDLE usb() const { return usb_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE usb_ = nullptr;
};

// ---------------------------------------------------------------------------
// Firmware
// ---------------------------------------------------------------------------

std::wstring FindFirmware() {
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    std::wstring repo = std::wstring(win) + L"\\System32\\DriverStore\\FileRepository\\";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((repo + L"mt7612us.inf_amd64_*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring found;
    do {
        std::wstring candidate = repo + fd.cFileName + L"\\FW_ACC_00U.bin";
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            found = candidate;
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

std::string Sha256(const std::vector<uint8_t>& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    uint8_t digest[32] = {};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return "";
    NTSTATUS st = BCryptHash(alg, nullptr, 0, const_cast<PUCHAR>(data.data()), ULONG(data.size()), digest, 32);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st != 0) return "";
    std::string s;
    char b[3];
    for (uint8_t x : digest) {
        snprintf(b, sizeof b, "%02x", x);
        s += b;
    }
    return s;
}

bool LoadFirmwareFile(std::vector<uint8_t>* fw) {
    std::wstring path = FindFirmware();
    if (path.empty()) {
        printf("FW_ACC_00U.bin not found in the driver store (mt7612us.inf_amd64_*).\n");
        return false;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
        printf("Cannot read %ls\n", path.c_str());
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    fw->resize(size_t(size));
    size_t got = fread(fw->data(), 1, fw->size(), f);
    fclose(f);
    if (got != fw->size()) return false;
    std::string hash = Sha256(*fw);
    printf("Firmware: %ls (%ld bytes)\n  SHA-256 %s %s\n", path.c_str(), size, hash.c_str(),
           hash == kFwSha256 ? "(matches xone's known image)" : "(DIFFERENT from xone's known image)");
    if (fw->size() < 32) return false;
    uint32_t ilm = gip::Rd32(fw->data()), dlm = gip::Rd32(fw->data() + 4);
    printf("  header: ILM %u bytes, DLM %u bytes, build %.16s\n", ilm, dlm,
           reinterpret_cast<const char*>(fw->data() + 16));
    if (fw->size() != 32 + size_t(ilm) + dlm) {
        printf("  size does not match the header; refusing to use it.\n");
        return false;
    }
    return hash == kFwSha256;
}

bool SendFirmwarePart(Dongle& d, uint32_t offset, const uint8_t* data, uint32_t len) {
    for (uint32_t pos = 0; pos < len; pos += kFwChunk) {
        uint32_t n = len - pos < kFwChunk ? len - pos : kFwChunk;
        uint32_t padded = (n + 3) & ~3u;
        if (!d.Write(kFceDmaAddr | kTypeCfg, offset + pos) || !d.Write(kFceDmaLen | kTypeCfg, padded << 16) ||
            !d.SendCommand(0, data + pos, n)) {
            printf("  chunk at 0x%06X failed: %s\n", offset + pos, Err().c_str());
            return false;
        }
        if (!d.Poll(kFceDmaLen | kTypeCfg, 0xFFFFFFFF, 0xC0000000 | (padded << 16))) {
            printf("  chunk at 0x%06X was not acknowledged\n", offset + pos);
            return false;
        }
    }
    return true;
}

// Warm path: firmware already in RAM (e.g. Microsoft's driver ran it); restart it.
bool WarmReset(Dongle& d) {
    if (!d.ApplyRfPatch() || !d.LoadIvb()) {
        printf("  warm reset commands failed: %s\n", Err().c_str());
        return false;
    }
    if (!d.Poll(kFceDmaAddr | kTypeCfg, 0x80000000, 0x80000000)) {
        printf("  firmware did not report ready after the reset\n");
        return false;
    }
    Sleep(500);  // xone: the MCU needs time before it accepts commands
    return true;
}

// Starts the firmware. After a cold upload the chip drops off USB and comes
// back, so this may close and reopen `d`.
bool StartFirmware(Dongle& d, const std::vector<uint8_t>& fw) {
    uint32_t state = 0;
    if (!d.Read(kFceDmaAddr | kTypeCfg, &state)) {
        printf("Cannot read the firmware state: %s\n", Err().c_str());
        return false;
    }
    if (state) {
        printf("Firmware is already in the chip's RAM (FCE_DMA_ADDR=0x%08X): warm reset...\n", state);
        bool ok = WarmReset(d);
        printf(ok ? "  firmware restarted.\n" : "");
        return ok;
    }

    printf("No firmware running (cold start): uploading...\n");
    uint32_t ilm = gip::Rd32(fw.data()), dlm = gip::Rd32(fw.data() + 4);
    bool ok = d.Write(kUsbU3DmaCfg | kTypeCfg, kUsbDmaTxBulkEn | kUsbDmaRxBulkEn) && d.Write(kFcePseCtrl, 0x01) &&
              d.Write(kTxCpuFromFceBasePtr, 0x00400230) && d.Write(kTxCpuFromFceMaxCount, 0x01) &&
              d.Write(kTxCpuFromFceCpuDescIdx, 0x01) && d.Write(kFcePdmaGlobalConf, 0x44) &&
              d.Write(kFceSkipFs, 0x03);
    if (!ok) {
        printf("  DMA setup failed: %s\n", Err().c_str());
        return false;
    }
    ULONGLONG t0 = GetTickCount64();
    if (!SendFirmwarePart(d, kFwIlmOffset, fw.data() + 32, ilm) ||
        !SendFirmwarePart(d, kFwDlmOffset, fw.data() + 32 + ilm, dlm))
        return false;
    printf("  uploaded ILM + DLM in %llu ms\n", GetTickCount64() - t0);
    if (!d.Write(kFceDmaAddr | kTypeCfg, 0) || !d.ApplyRfPatch() || !d.LoadIvb()) {
        printf("  start commands failed: %s\n", Err().c_str());
        return false;
    }
    Sleep(500);
    // The chip normally drops off USB here and re-enumerates.
    if (d.Poll(kFceDmaAddr | kTypeCfg, 0x01, 0x01, 5)) {
        printf("  firmware running (no USB re-enumeration needed).\n");
        return true;
    }
    printf("  waiting for the adapter to re-enumerate...\n");
    d.Close();
    for (int i = 0; i < 40; ++i) {
        Sleep(250);
        if (d.Open(true)) {
            uint32_t v = 0;
            if (d.Read(kFceDmaAddr | kTypeCfg, &v) && v) {
                printf("  back after re-enumeration (FCE_DMA_ADDR=0x%08X); warm reset as xone does...\n", v);
                return WarmReset(d);
            }
            d.Close();
        }
    }
    printf("  the adapter did not come back running the firmware.\n");
    return false;
}

// ---------------------------------------------------------------------------
// Events from the chip (bulk IN 0x85)
// ---------------------------------------------------------------------------

const char* EventName(uint32_t type) {
    switch (type) {
    case 0x04: return "BUTTON (pair button pressed)";
    case 0x0a: return "CHANNELS";
    case 0x0c: return "PACKET_RX";
    case 0x0d: return "COREDUMP";
    case 0x0e: return "CLIENT_LOST";
    default: return "?";
    }
}

void EventReader(WINUSB_INTERFACE_HANDLE usb, std::atomic<bool>* stop, std::atomic<int>* count) {
    std::vector<uint8_t> buf(kEventBufLen);
    while (!stop->load()) {
        ULONG got = 0;
        if (!WinUsb_ReadPipe(usb, kEpInEvents, buf.data(), ULONG(buf.size()), &got, nullptr)) {
            DWORD e = GetLastError();
            if (e == ERROR_SEM_TIMEOUT) continue;
            if (!stop->load()) printf("  [event reader stopped: %s]\n", gip::ErrorText(e).c_str());
            return;
        }
        if (got < 8) continue;
        ++*count;
        uint32_t info = gip::Rd32(buf.data());
        uint32_t port = (info >> 27) & 0x7, seq = (info >> 16) & 0xF, type = (info >> 20) & 0xF;
        size_t shown = got > 40 ? 40 : got;
        if (seq == 1)
            printf("  %s event: command response (%lu bytes): %s\n", Now().c_str(), got, Hex(buf.data(), shown).c_str());
        else
            printf("  %s event: port %u type 0x%02X %s (%lu bytes): %s\n", Now().c_str(), port, type,
                   port == kPortCpuRx ? EventName(type) : "", got, Hex(buf.data(), shown).c_str());
    }
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

bool PrintIdentity(Dongle& d) {
    uint32_t asic = 0;
    if (!d.Read(kAsicVersion, &asic)) {
        printf("Register read failed: %s\n", Err().c_str());
        return false;
    }
    uint8_t id[4] = {}, mac[8] = {};
    bool idOk = d.ReadEfuse(kEeChipId, id, 4);
    bool macOk = d.ReadEfuse(kEeMacAddr, mac, 6);
    uint32_t fw = 0;
    d.Read(kFceDmaAddr | kTypeCfg, &fw);
    printf("ASIC version register: 0x%08X\n", asic);
    if (idOk) printf("Chip ID (EFUSE):       0x%04X\n", (id[1] << 8) | id[2]);
    if (macOk)
        printf("MAC address (EFUSE):   %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4],
               mac[5]);
    printf("Firmware state:        FCE_DMA_ADDR=0x%08X (%s)\n", fw, fw ? "firmware in RAM" : "no firmware");
    return idOk && macOk;
}

int CmdInfo() {
    Dongle d;
    if (!d.Open()) return 1;
    d.PrintPipes();
    return PrintIdentity(d) ? 0 : 1;
}

int CmdDemo(int seconds) {
    std::vector<uint8_t> fw;
    if (!LoadFirmwareFile(&fw)) return 1;

    Dongle d;
    if (!d.Open()) return 1;
    d.PrintPipes();
    if (!PrintIdentity(d)) return 1;
    if (!StartFirmware(d, fw)) return 1;
    // The first two steps of xone's radio init; xone only sends LED commands after them.
    printf("Select queue function: %s\n", d.SelectFunction(kFunQSelect, 1) ? "sent" : Err().c_str());
    printf("Radio power on:        %s\n", d.SetPowerMode(kRadioOn) ? "sent" : Err().c_str());
    Sleep(200);

    std::atomic<bool> stop{false};
    std::atomic<int> events{0};
    std::thread reader(EventReader, d.usb(), &stop, &events);

    struct Step {
        Led mode;
        const char* name;
        DWORD ms;
    };
    // Slow enough to see: five OFF/ON pairs of 3 s each, 10 s of blinking, then ON.
    std::vector<Step> steps;
    for (int i = 0; i < 5; ++i) {
        steps.push_back({kLedOff, "OFF", 3000});
        steps.push_back({kLedOn, "ON", 3000});
    }
    steps.push_back({kLedBlink, "BLINK", 10000});
    steps.push_back({kLedOn, "ON", 0});
    printf("LED registers before: %s\n", d.LedRegisters().c_str());
    printf("LED sequence (watch the adapter): 5x (OFF 3 s, ON 3 s), BLINK 10 s, then ON\n");
    for (const Step& s : steps) {
        bool ok = d.SetLed(s.mode);
        Sleep(150);
        printf("  %s LED %-5s -> %s   %s\n", Now().c_str(), s.name, ok ? "sent" : Err().c_str(),
               d.LedRegisters().c_str());
        if (s.ms > 150) Sleep(s.ms - 150);
    }

    printf("Logging chip events for %d s; press the adapter's pair button now to see if it reports it.\n", seconds);
    Sleep(DWORD(seconds) * 1000);
    stop = true;
    reader.join();
    printf("Done: %d event messages received.\n", events.load());
    return 0;
}

void Usage() {
    printf(
        "gipdongle: talk to the Xbox Wireless Adapter's chip over WinUSB (Stage 1)\n\n"
        "  gipdongle info                 chip ID, MAC, firmware state (read-only)\n"
        "  gipdongle demo [--seconds N]   start firmware, LED sequence, log events (default 10 s)\n\n"
        "The adapter must be on WinUSB first: 'gipbind winusb' (elevated). 'gipbind microsoft'\n"
        "restores Microsoft's driver.\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        Usage();
        return 2;
    }
    std::wstring cmd = argv[1];
    if (cmd == L"info" && argc == 2) return CmdInfo();
    if (cmd == L"demo") {
        int seconds = 10;
        if (argc == 4 && std::wstring(argv[2]) == L"--seconds") seconds = _wtoi(argv[3]);
        else if (argc != 2) {
            Usage();
            return 2;
        }
        return CmdDemo(seconds);
    }
    Usage();
    return 2;
}
