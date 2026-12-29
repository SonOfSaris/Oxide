// SPDX-License-Identifier: GPL-3.0-only
//
// The driver core for the Xbox Wireless Adapter (045E:02E6, MediaTek MT7612U)
// over WinUSB, shared by the gipdongle command-line tool and the gipui app:
// chip access, firmware start, radio, pairing, controller sessions (GIP) and
// Windows' built-in virtual Xbox controllers. Include it from exactly one .cpp
// per program; everything lives in an unnamed namespace.
//
// Register access, EFUSE reads, MCU command framing, the firmware upload and
// the radio init are ported from xone's transport/mt76.c; event, frame and
// client handling from transport/dongle.c; the GIP session from
// bus/protocol.c and driver/gamepad.c:
//   Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
//   https://github.com/dlundqvist/xone (GPL-2.0-or-later)
//   Modified for this project, starting 2026-12-07; see the git history.
// See tools/gipdongle/README.md.

#pragma once

#include "../common/gip.h"
#include "../gipbind/run.h"
#include "auth.h"
#include "battery.h"
#include "loopback.h"
#include "paddevice.h"
#include "players.h"
#include "smartrumble.h"
#include "telemetry.h"

#include <bcrypt.h>
#include <objbase.h>
#include <setupapi.h>
#include <winusb.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include <timeapi.h>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")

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
constexpr uint32_t kUsbDmaRxBusy = 1u << 30, kUsbDmaTxBusy = 1u << 31;

// EFUSE control register fields
constexpr uint32_t kEfuseKick = 1u << 30;
constexpr uint32_t kEfuseAinMask = 0x3FFu << 16;
constexpr uint32_t kEfuseModeMask = 0x3u << 6;  // mode 0 = read
constexpr uint16_t kEeChipId = 0x0000;
constexpr uint16_t kEeMacAddr = 0x0004;

// MCU messages: header = type | port | command | length, then payload padded
// to 4 bytes, then a 4-byte zero trailer.
constexpr uint32_t kMsgTypeCmd = 1u << 30;
constexpr uint32_t kPortWlan = 0;
constexpr uint32_t kPortCpuRx = 1;
constexpr uint32_t kPortCpuTx = 2;
constexpr uint32_t kCmdFunSetOp = 1;
constexpr uint32_t kCmdLedModeOp = 16;
constexpr uint32_t kCmdPowerSavingOp = 20;
constexpr uint32_t kFunQSelect = 1;
constexpr uint32_t kRadioOn = 0x31;
constexpr uint32_t kRadioOff = 0x30;

// More MCU commands (Stage 2)
constexpr uint32_t kCmdLoadCr = 2;
constexpr uint32_t kCmdInitGainOp = 3;  // carries the commands of Microsoft's own firmware
constexpr uint32_t kCmdBurstWrite = 8;
constexpr uint32_t kCmdWowFeature = 24;
constexpr uint32_t kCmdSwitchChannelOp = 30;
constexpr uint32_t kCmdCalibrationOp = 31;
constexpr uint32_t kRfBbpCr = 2;  // load_cr mode
constexpr uint32_t kMcuMemmapWlan = 0x410000;
constexpr uint32_t kCalTempSensor = 2, kCalRxdcoc = 3, kCalRc = 4;
constexpr uint32_t kWowEnable = 0x01, kWowTraffic = 0x03, kWowToFirmware = 0x00;

// Commands of Microsoft's adapter firmware (xone_mt76_ms_command)
constexpr uint32_t kMsSetMacAddress = 0x00;
constexpr uint32_t kMsAddClient = 0x01;
constexpr uint32_t kMsRemoveClient = 0x02;
constexpr uint32_t kMsSetIdleTime = 0x05;
constexpr uint32_t kMsSetChanCandidates = 0x07;

// MAC and baseband registers (xone's mt76_defs.h)
constexpr uint32_t kCmbCtrl = 0x0020;
constexpr uint32_t kLdoCtrl1 = 0x0070;
constexpr uint32_t kXoCtrl5 = 0x0114;
constexpr uint32_t kXoCtrl5C2Val = 0x7F00;
constexpr uint32_t kXoCtrl6 = 0x0118;
constexpr uint32_t kXoCtrl6C2Ctrl = 0x7F00;
constexpr uint32_t kWpdmaGloCfg = 0x0208;
constexpr uint32_t kWmmAifsn = 0x0214, kWmmCwmin = 0x0218, kWmmCwmax = 0x021c;
constexpr uint32_t kUsbDmaCfg = 0x0238;
constexpr uint32_t kTsoCtrl = 0x0250;
constexpr uint32_t kPbfSysCtrl = 0x0400, kPbfCfg = 0x0404, kPbfTxMaxPcnt = 0x0408;
constexpr uint32_t kRfBypass0 = 0x0504, kRfSetting0 = 0x050c;
constexpr uint32_t kFceL2Stuff = 0x080c;
constexpr uint32_t kPauseEnableControl1 = 0x0a38;
constexpr uint32_t kMacSysCtrl = 0x1004;
constexpr uint32_t kMacSysResetCsr = 1u << 0, kMacSysResetBbp = 1u << 1;
constexpr uint32_t kMacSysEnableTx = 1u << 2, kMacSysEnableRx = 1u << 3;
constexpr uint32_t kMacStatus = 0x1200, kMacStatusTx = 1u << 0, kMacStatusRx = 1u << 1;
constexpr uint32_t kBbpCoreBase = 0x2000, kBbpIbiBase = 0x2100;
constexpr uint32_t kMacAddrDw0 = 0x1008, kMacBssidDw0 = 0x1010;
constexpr uint32_t kMaxLenCfg = 0x1018;
constexpr uint32_t kAmpduMaxLen20M1S = 0x1030, kAmpduMaxLen20M2S = 0x1034;
constexpr uint32_t kXifsTimeCfg = 0x1100, kBkoffSlotCfg = 0x1104, kChTimeCfg = 0x110c;
// Channel timers in microseconds, cleared when read (CH_TIME_CFG 0x015f): busy counts the air as
// busy (CCA, NAV, EIFS) and every frame sent or received; idle is the rest.
constexpr uint32_t kChIdle = 0x1130, kChBusy = 0x1134;
constexpr uint32_t kTsfLow = 0x111c, kTsfHigh = 0x1120;  // the beacon clock (TSF), microseconds
constexpr uint32_t kBeaconTimeCfg = 0x1114;
// BEACON_TX | TBTT_EN | SYNC_MODE (AP) | TIMER_EN | interval 0x640
constexpr uint32_t kBeaconTimeOn = (1u << 20) | (1u << 19) | (3u << 17) | (1u << 16) | 0x0640;
constexpr uint32_t kPwrPinCfg = 0x1204;
constexpr uint32_t kRfPaModeAdj0 = 0x1228, kRfPaModeAdj1 = 0x122c;
constexpr uint32_t kDacclkEnDlyCfg = 0x1264;
constexpr uint32_t kEdcaCfgBase = 0x1300;
constexpr uint32_t kTxPinCfg = 0x1328, kTxSwCfg0 = 0x1330, kTxSwCfg1 = 0x1334;
constexpr uint32_t kTxopCtrlCfg = 0x1340, kTxRtsCfg = 0x1344, kTxTimeoutCfg = 0x1348, kTxRetryCfg = 0x134c;
constexpr uint32_t kCckProtCfg = 0x1364, kOfdmProtCfg = 0x1368, kMm20ProtCfg = 0x136c;
constexpr uint32_t kGf20ProtCfg = 0x1374, kGf40ProtCfg = 0x1378;
constexpr uint32_t kExpAckTime = 0x1380;
constexpr uint32_t kTx0RfGainCorr = 0x13a0, kTx1RfGainCorr = 0x13a4;
constexpr uint32_t kTxAlcCfg2 = 0x13a8, kTxAlcCfg3 = 0x13ac, kTxAlcCfg0 = 0x13b0, kTxAlcCfg4 = 0x13c0;
constexpr uint32_t kTxProtCfg6 = 0x13e0, kTxProtCfg7 = 0x13e4, kTxProtCfg8 = 0x13e8;
constexpr uint32_t kPifsTxCfg = 0x13ec;
constexpr uint32_t kRxFiltrCfg = 0x1400;
constexpr uint32_t kRxFilterPairing = 0x014f13;  // promiscuous
constexpr uint32_t kRxFilterNormal = 0x017f17;
constexpr uint32_t kAutoRspCfg = 0x1404, kLegacyBasicRate = 0x1408, kHtBasicRate = 0x140c;
constexpr uint32_t kExtCcaCfg = 0x141c;
constexpr uint32_t kPnPadMode = 0x150c;
constexpr uint32_t kTxopHldrEt = 0x1608;
constexpr uint32_t kBbpAgcBase = 0x2300;

// Chip memory reached with burst writes
constexpr uint32_t kWcidAddrBase = 0x1800;  // 8 bytes per WCID
constexpr uint32_t kWcidKeyBase = 0x8000;   // 32 bytes per WCID
constexpr uint32_t kWcidIvBase = 0xa000;    // 8 bytes per WCID
constexpr uint32_t kWcidAttrBase = 0xa800;  // 4 bytes per WCID
constexpr uint32_t kSkeyBase0 = 0xac00, kSkeyBase1 = 0xb400;
constexpr uint32_t kSkeyModeBase0 = 0xb000, kSkeyModeBase1 = 0xb3f0;
constexpr uint32_t kBeaconBase = 0xc000;

// EFUSE offsets
constexpr uint16_t kEeXtalTrim1 = 0x003a;
constexpr uint16_t kEeXtalTrim2 = 0x009e;
constexpr uint16_t kEeTxPower2G = 0x0056;
constexpr uint16_t kEeTxPower5G = 0x0062;
constexpr uint16_t kTxPowerGroupSize5G = 5;

// TXWI (transmit descriptor) fields
constexpr uint16_t kTxwiFlagsTs = 1u << 3;                   // insert a beacon timestamp
constexpr uint16_t kTxwiFlagsMpduDensity4 = 5u << 5;         // IEEE80211_HT_MPDU_DENSITY_4
constexpr uint16_t kTxwiRateOfdm = 1u << 13;                 // PHY type OFDM
constexpr uint8_t kTxwiAckReq = 1u << 0, kTxwiAckNseq = 1u << 1;
// TXD info for 802.11 frames: port WLAN, queue EDCA, WIV, 802.11
constexpr uint32_t kTxdWlanFrame = (2u << 25) | (1u << 24) | (1u << 19);

// RXWI (receive descriptor)
constexpr size_t kRxwiLen = 32;
constexpr uint32_t kRxinfoL2Pad = 1u << 14;
constexpr uint32_t kRxinfoIcvErr = 1u << 9, kRxinfoMicErr = 1u << 10, kRxinfoDecrypt = 1u << 16;

// WCID attributes: AES-CCMP as the pairwise cipher (MT_WCID_ATTR_PKEY_MODE = 4, PAIRWISE)
constexpr uint32_t kWcidAttrAesPairwise = (4u << 1) | 1u;

// 802.11 frame control values
constexpr uint16_t kFcTypeSubtype = 0x00FC;
constexpr uint16_t kFcAssocReq = 0x0000, kFcAssocResp = 0x0010, kFcBeacon = 0x0080, kFcDisassoc = 0x00A0;
constexpr uint16_t kFcQosData = 0x0088;
constexpr uint16_t kFcReserved = 0x0070;  // management, reserved subtype: Microsoft's client commands
constexpr uint16_t kFcProtected = 0x4000;
constexpr uint8_t kWlanReserved = 0x70;

// Client commands inside reserved frames (xone_mt76_client_command)
constexpr uint8_t kClientPairReq = 0x01, kClientPairResp = 0x02, kClientEnableEncryption = 0x10;
// A controller's congestion report: three contention delays, each followed by its limit (350, 400,
// 1000 so far). Named after Microsoft's driver, mt7612US.sys, whose cmmFillDrgnRspStatistics reads
// them and, when one is at or over its limit, runs cmCheckContDelayForChnlChange to move channel.
constexpr uint8_t kClientContentionDelay = 0x0e;
constexpr size_t kContentionDelayLen = 2 + 16;
// Moving channel with controllers connected, as Microsoft's cmStartChnlChange does: CHANGE_CHAN_REQ to
// each, with the beacon clock now, the new channel and the clock time to switch at; the controller
// answers CHANGE_CHAN_RESP (status, channel, that time's low 32 bits).
constexpr uint8_t kClientChangeChanReq = 0x03, kClientChangeChanResp = 0x04;
constexpr uint32_t kMoveDelayUs = 200000;  // Microsoft's

// MCU events (port CPU_RX)
constexpr uint32_t kEvtButton = 0x04, kEvtChannels = 0x0a, kEvtPacketRx = 0x0c, kEvtCoredump = 0x0d,
                   kEvtClientLost = 0x0e, kEvtSwitchDone = 0x0f;  // 0x0f: at a timed switch (MoveChannel)

// Sending GIP over the radio (xone_dongle_prep_packet)
constexpr uint16_t kFcFromDs = 0x0200;
constexpr size_t kQosHeaderLen = 26;
constexpr uint8_t kQueueData = 0x00, kQueueAudio = 0x02;

// GIP (xone's bus/protocol.c)
constexpr uint32_t kGipMaxPacket = 58;  // longer packets go in acknowledged chunks
constexpr uint8_t kGipAcknowledge = 0x01, kGipAnnounce = 0x02, kGipStatus = 0x03, kGipIdentify = 0x04,
                  kGipPower = 0x05, kGipAuthenticate = 0x06, kGipVirtualKey = 0x07, kGipRumble = 0x09,
                  kGipLed = 0x0a, kGipExtended = 0x1e, kGipInput = 0x20;
// Audio (xone's bus/protocol.c, MS-GIPUSB 3.2.5.1): control subcommands and
// the samples command. Format codes 0x01-0x10 step through 8, 12, 16, 20,
// 24, 32, 40 and 48 kHz; odd is mono, even stereo; all 16-bit PCM.
constexpr uint8_t kGipAudioControl = 0x08, kGipAudioSamples = 0x60;
constexpr uint8_t kGipAudioFormat = 0x02, kGipAudioVolume = 0x03;
constexpr uint8_t kGipAudioUnmuted = 0x04;
constexpr uint32_t kGipAudioIntervalMs = 8;
// The jack's speaker volume in the --jack-test, 0-100. Low on purpose: the
// first sound is listened to off the ear.
constexpr uint8_t kJackTestVolume = 30;
// Extended command subcommands (xone's gip_extended_command). The reply
// repeats the subcommand, then a status byte (0 = OK), then the data.
constexpr uint8_t kGipExtCapabilities = 0x00, kGipExtTelemetry = 0x01, kGipExtSerialNumber = 0x04;
// When to ask for telemetry: first once it has settled, then a minute later,
// then every 5 minutes, and at once when the battery level changes.
constexpr ULONGLONG kTelemetryFirstMs = 3000, kTelemetrySecondMs = 60 * 1000, kTelemetryMs = 5 * 60 * 1000;
// While someone watches it live (WatchTelemetry): a second after the last
// question, or after 3 if that one was not answered.
constexpr ULONGLONG kTelemetryLiveMs = 1000, kTelemetryLostMs = 3000;
constexpr uint8_t kGipOptAcknowledge = 0x10, kGipOptInternal = 0x20, kGipOptChunkStart = 0x40, kGipOptChunk = 0x80;
constexpr uint8_t kGipPowerOn = 0x00, kGipPowerSleep = 0x01, kGipPowerFull = 0x03, kGipPowerOff = 0x04;
constexpr uint8_t kGipLedOn = 0x01;

constexpr int kMaxClients = 16;  // WCIDs 1..16
constexpr ULONGLONG kPairingMs = 60000;

// LED-related registers, read back after LED commands as evidence.
constexpr uint32_t kLedRegs[] = {0x0770, 0x0774, 0x077c, 0x0780, 0x0784, 0x0788, 0x078c, 0x0790, 0x102c};

// Firmware
constexpr uint32_t kFwIlmOffset = 0x080000;
constexpr uint32_t kFwDlmOffset = 0x110800;
constexpr uint32_t kFwChunk = 0x3800;
constexpr USHORT kFwLoadIvb = 0x12;
constexpr USHORT kVendResetMcu = 0x01;  // DEV_MODE value for an MCU reset
constexpr char kFwSha256[] = "080ce4091e53a4ef3e5fe29939f51fd91f46d6a88be6d67eb6e99a5723b3a223";  // xone's, for 02E6

// Endpoints
constexpr UCHAR kEpOut = 0x04;
constexpr UCHAR kEpInEvents = 0x85;  // MCU events
constexpr UCHAR kEpInWlan = 0x84;    // received 802.11 frames
constexpr ULONG kEventBufLen = 0x0654;
constexpr ULONG kWlanBufLen = 0x8400;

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
            openError_ = GetLastError();
            if (!quiet) printf("Cannot open the adapter: %s\n", gip::ErrorText(openError_).c_str());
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
        WinUsb_SetPipePolicy(usb_, kEpInWlan, PIPE_TRANSFER_TIMEOUT, sizeof readTimeout, &readTimeout);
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

    // Header with the padded length, payload padded to 4 bytes, 4-byte zero trailer.
    bool SendMessage(uint32_t info, const void* payload, size_t n) {
        size_t len = (n + 3) & ~size_t(3);
        std::vector<uint8_t> msg(4 + len + 4, 0);
        info |= uint32_t(len & 0xFFFF);
        memcpy(msg.data(), &info, 4);
        if (n) memcpy(msg.data() + 4, payload, n);
        ULONG done = 0;
        return WinUsb_WritePipe(usb_, kEpOut, msg.data(), ULONG(msg.size()), &done, nullptr) && done == msg.size();
    }

    bool SendCommand(uint32_t cmd, const void* payload, size_t n) {
        return SendMessage(kMsgTypeCmd | (kPortCpuTx << 27) | ((cmd & 0x7F) << 20), payload, n);
    }

    bool SendCommand(uint32_t cmd, const std::vector<uint8_t>& payload) {
        return SendCommand(cmd, payload.data(), payload.size());
    }

    // Writes chip memory through the MCU (xone_mt76_write_burst).
    bool WriteBurst(uint32_t offset, const void* data, size_t n) {
        std::vector<uint8_t> p(4 + n);
        uint32_t addr = offset + kMcuMemmapWlan;
        memcpy(p.data(), &addr, 4);
        memcpy(p.data() + 4, data, n);
        return SendCommand(kCmdBurstWrite, p);
    }

    void FlushInPipes() {
        WinUsb_FlushPipe(usb_, kEpInEvents);
        WinUsb_FlushPipe(usb_, kEpInWlan);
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

    // Linux mt76's "vendor reset" (mt76x02u_mcu_fw_reset), sent before every firmware upload.
    bool ResetMcu() { return Control(false, kVendDevMode, kVendResetMcu, 0, nullptr, 0); }

    bool ApplyRfPatch() {
        uint32_t v = 0;
        return Read(kRfPatch | kTypeCfg, &v) && Write(kRfPatch | kTypeCfg, v & ~(1u << 19));
    }

    WINUSB_INTERFACE_HANDLE usb() const { return usb_; }

    // Why the last Open could not open the adapter's device; ERROR_ACCESS_DENIED
    // means another program has it open (WinUSB lets one program at a time).
    DWORD OpenError() const { return openError_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE usb_ = nullptr;
    DWORD openError_ = 0;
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
        // Linux mt76 resets the MCU before every firmware start. A warm reset
        // alone once left the chip passing on nonsense instead of frames, so
        // that no controller could connect, after the driver was stopped and
        // started again (2026-12-14); the MCU reset cleared that.
        printf("Firmware is already in the chip's RAM (FCE_DMA_ADDR=0x%08X): MCU reset, then warm reset...\n", state);
        if (d.ResetMcu()) {
            Sleep(50);
            for (int i = 0; i < 20 && !d.Read(kFceDmaAddr | kTypeCfg, &state); ++i) Sleep(50);
        } else {
            printf("  MCU reset failed (%s); warm reset only\n", Err().c_str());
        }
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
// Stage 2: radio, pairing and clients (xone's mt76.c and dongle.c)
// ---------------------------------------------------------------------------

void Put8(std::vector<uint8_t>* v, uint8_t x) { v->push_back(x); }
void Put16(std::vector<uint8_t>* v, uint16_t x) {
    v->push_back(uint8_t(x));
    v->push_back(uint8_t(x >> 8));
}
void Put32(std::vector<uint8_t>* v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v->push_back(uint8_t(x >> (8 * i)));
}
void PutBytes(std::vector<uint8_t>* v, const uint8_t* p, size_t n) { v->insert(v->end(), p, p + n); }

using Mac = std::array<uint8_t, 6>;

std::string MacText(const uint8_t* m) {
    char b[20];
    snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

// 802.11 header with three addresses (24 bytes); duration and sequence are 0.
void PutHeader(std::vector<uint8_t>* v, uint16_t fc, const uint8_t* a1, const uint8_t* a2, const uint8_t* a3) {
    Put16(v, fc);
    Put16(v, 0);
    PutBytes(v, a1, 6);
    PutBytes(v, a2, 6);
    PutBytes(v, a3, 6);
    Put16(v, 0);
}

// TXWI, the chip's transmit descriptor (20 bytes).
void PutTxwi(std::vector<uint8_t>* v, uint16_t flags, uint8_t ackCtl, uint8_t wcid, uint16_t len) {
    Put16(v, flags);
    Put16(v, kTxwiRateOfdm);
    Put8(v, ackCtl);
    Put8(v, wcid);
    Put16(v, len);
    Put32(v, 0);  // iv
    Put32(v, 0);  // eiv
    Put32(v, 0);  // aid, txstream, ctl2, pktid
}

// Length of an 802.11 header, as ieee80211_hdrlen computes it; 0 for control frames.
size_t HeaderLength(uint16_t fc) {
    uint16_t type = fc & 0x000C;
    if (type == 0x0000) return 24 + ((fc & 0x8000) ? 4 : 0);  // management (+HT control)
    if (type != 0x0008) return 0;                             // control frames: not ours
    size_t n = 24;
    if ((fc & 0x0300) == 0x0300) n += 6;  // four addresses
    if (fc & 0x0080) {                    // QoS
        n += 2;
        if (fc & 0x8000) n += 4;
    }
    return n;
}

struct Channel {
    uint8_t index;
    uint8_t band;
    uint8_t bandwidth;  // 0 = 20 MHz, 1 = 40 MHz, 2 = 80 MHz
    uint8_t group;      // 5 GHz calibration group
    bool scan;
    uint8_t power;
};

// xone's channel table: 2.4 GHz 1/6/11, then 5 GHz.
constexpr Channel kChannels[] = {
    {0x01, 1, 0, 0, true, 0},  {0x06, 2, 0, 0, true, 0},  {0x0b, 3, 0, 0, true, 0},  {0x24, 1, 1, 1, true, 0},
    {0x28, 1, 1, 1, false, 0}, {0x2c, 2, 1, 1, true, 0},  {0x30, 2, 1, 1, false, 0}, {0x95, 1, 2, 5, true, 0},
    {0x99, 1, 2, 5, false, 0}, {0x9d, 2, 2, 5, true, 0},  {0xa1, 2, 2, 5, false, 0}, {0xa5, 2, 2, 5, false, 0},
};
constexpr int kNumChannels = int(sizeof kChannels / sizeof kChannels[0]);

// Channel choice at start (see the README's Channels). busy[i] is channel i's busy share in percent,
// or below 0 if it was not measured; remembered is the index of the channel where a controller last
// connected, or -1. Stays on the remembered channel, since a controller comes back there fastest,
// unless a 5 GHz channel is at least kQuieterBy points quieter. Without a remembered channel, the
// quietest 5 GHz channel. -1 if nothing was measured and nothing is remembered.
constexpr int kBusyDwellMs = 250;
constexpr double kQuieterBy = 1.0;
inline int ChooseChannel(const Channel* ch, const double* busy, int n, int remembered) {
    int best = -1;
    for (int i = 0; i < n; ++i)
        if (ch[i].bandwidth != 0 && busy[i] >= 0 && (best < 0 || busy[i] < busy[best])) best = i;
    if (remembered < 0) return best;
    if (best < 0 || busy[remembered] < 0) return remembered;
    return busy[remembered] - busy[best] >= kQuieterBy ? best : remembered;
}

// Moving while running (see the README's Channels). Time to move: kCongestionReports over-limit
// congestion reports within kCongestionWindowMs, and kMoveGapMs since the last move or the start.
constexpr int kCongestionReports = 3;
constexpr ULONGLONG kCongestionWindowMs = 30000, kMoveGapMs = 30000, kLeftForMs = 600000;
inline bool TimeToMove(const std::deque<ULONGLONG>& overReports, ULONGLONG now, ULONGLONG lastMove) {
    int recent = 0;
    for (ULONGLONG t : overReports)
        if (now - t < kCongestionWindowMs) ++recent;
    return recent >= kCongestionReports && now - lastMove >= kMoveGapMs;
}

// The block of 5 GHz channels one Wi-Fi network may span: 36-48, 149-161, 165. -1 for 2.4 GHz.
inline int ChannelBlock(uint8_t channel) {
    if (channel < 36) return -1;
    return channel <= 48 ? 0 : channel <= 161 ? 1 : 2;
}

// Where to move: a 5 GHz channel other than the current one, preferring, in order, one whose block
// nothing was left from for congestion within kLeftForMs, one outside the current channel's block,
// and the quietest at the start survey (busy below 0: not measured, last). If every block was left
// from recently: a channel never left, else the one left longest ago. -1 if there is none.
inline int ChooseMoveTarget(const Channel* ch, const double* busy, const ULONGLONG* leftAt, int n, int current,
                            ULONGLONG now) {
    auto recentlyLeft = [&](int block) {
        for (int k = 0; k < n; ++k)
            if (leftAt[k] && now - leftAt[k] < kLeftForMs && ChannelBlock(ch[k].index) == block) return true;
        return false;
    };
    const int here = ChannelBlock(ch[current].index);
    int best = -1;
    double bestKey[3] = {};
    for (int i = 0; i < n; ++i) {
        if (ch[i].bandwidth == 0 || i == current) continue;
        const int block = ChannelBlock(ch[i].index);
        const bool recent = recentlyLeft(block);
        const double quiet = busy[i] < 0 ? 1e9 : busy[i];
        const double key[3] = {recent ? 1.0 : 0.0, recent ? double(leftAt[i]) : block == here ? 1.0 : 0.0, quiet};
        if (best < 0 || std::lexicographical_compare(key, key + 3, bestKey, bestKey + 3)) {
            best = i;
            memcpy(bestKey, key, sizeof key);
        }
    }
    return best;
}

const char* GipCommandName(uint8_t cmd) {
    switch (cmd) {
    case 0x01: return "ACKNOWLEDGE";
    case 0x02: return "ANNOUNCE";
    case 0x03: return "STATUS";
    case 0x04: return "IDENTIFY";
    case 0x05: return "POWER";
    case 0x06: return "AUTHENTICATE";
    case 0x07: return "VIRTUAL_KEY";
    case 0x08: return "AUDIO_CTRL";
    case 0x09: return "RUMBLE";
    case 0x0a: return "LED";
    case 0x1e: return "EXTENDED";
    case 0x20: return "INPUT";
    case 0x60: return "AUDIO";
    default: return "?";
    }
}

// Microsoft's radio-level client commands (xone_mt76_client_command)
const char* ClientCommandName(uint8_t cmd) {
    switch (cmd) {
    case 0x01: return "PAIR_REQ";
    case 0x02: return "PAIR_RESP";
    case 0x03: return "CHANGE_CHAN_REQ";
    case 0x04: return "CHANGE_CHAN_RESP";
    case 0x05: return "STATISTICS_REQ";
    case 0x06: return "STATISTICS_RESP";
    case 0x07: return "SCAN_CHAN_REQ";
    case 0x08: return "SCAN_CHAN_RESP";
    case kClientEnableEncryption: return "ENABLE_ENCRYPTION";
    case kClientContentionDelay: return "CONTENTION_DELAY";
    default: return "?";
    }
}

LONGLONG QpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double QpcToUs(LONGLONG ticks) {
    static const double perUs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1e6;
    }();
    return double(ticks) / perUs;
}
int64_t QpcToMs(LONGLONG ticks) { return int64_t(QpcToUs(ticks) / 1000); }

// A message from one of the IN pipes, stamped when the USB read returned.
struct Message {
    LONGLONG rxQpc = 0;
    std::vector<uint8_t> data;
};

// Messages from both IN pipes, handed to the main thread, which does all the
// sending. Wake() rouses the main thread without a message (rumble from a game).
class Inbox {
public:
    void Push(Message m) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            q_.push_back(std::move(m));
        }
        cv_.notify_one();
    }
    void Wake() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            woken_ = true;
        }
        cv_.notify_one();
    }
    // Drops what is left from an earlier run of the driver.
    void Clear() {
        std::lock_guard<std::mutex> lock(mu_);
        q_.clear();
        woken_ = false;
    }
    // True if a message was popped; false on timeout or a wake-up.
    bool Pop(Message* m, DWORD waitMs) {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, std::chrono::milliseconds(waitMs), [this] { return !q_.empty() || woken_; });
        woken_ = false;
        if (q_.empty()) return false;
        *m = std::move(q_.front());
        q_.pop_front();
        return true;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Message> q_;
    bool woken_ = false;
};

// While it lives, the calling thread goes ahead of a game's threads: an input
// should not wait for a game that overloads the PC. It makes no difference
// until then (0.02 ms either way). With 32 busy threads on 16 cores, 8 of them
// at high priority, normal priority held packets up for as long as 384 ms and
// this for 8 (some earlier runs of that load still saw 0.3 s). Windows' audio
// priority (MMCSS) never took more than 2 ms there, but it lets other threads
// go first for 2 ms of every 10, so 19 % of packets waited that long whenever
// every core was busy.
class RaisedThread {
public:
    RaisedThread() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); }
    ~RaisedThread() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); }
    RaisedThread(const RaisedThread&) = delete;
    RaisedThread& operator=(const RaisedThread&) = delete;
};

// Windows slows down programs it takes for background work, and lets a
// minimized one's 1 ms timer go coarse; a driver is neither. Call once.
inline void KeepProcessResponsive() {
    // PROCESS_POWER_THROTTLING_STATE, with a flag newer than some SDKs.
    struct {
        ULONG version = 1, control = 0, state = 0;
    } t;
    constexpr ULONG kExecutionSpeed = 0x1, kIgnoreTimerResolution = 0x4;
    t.control = kExecutionSpeed | kIgnoreTimerResolution;  // state 0: off
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &t, sizeof t)) {
        t.control = kExecutionSpeed;  // Windows 10
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &t, sizeof t);
    }
}

// Reads one of the adapter's IN pipes into `inbox` until `stop`. Several
// reads are always queued, so the next packet never waits for this thread to
// ask for it.
void PipeReader(WINUSB_INTERFACE_HANDLE usb, UCHAR pipe, ULONG bufLen, std::atomic<bool>* stop, Inbox* inbox) {
    RaisedThread raised;
    constexpr int kReads = 8;
    struct Read {
        OVERLAPPED ov = {};
        std::vector<uint8_t> buf;
        bool pending = false;
    } reads[kReads];
    ULONG wait = 0;  // the queued reads have no time limit; the stop below aborts them
    WinUsb_SetPipePolicy(usb, pipe, PIPE_TRANSFER_TIMEOUT, sizeof wait, &wait);
    DWORD failed = 0;
    auto submit = [&](Read& r) {
        r.ov.Internal = r.ov.InternalHigh = 0;
        ResetEvent(r.ov.hEvent);
        ULONG got = 0;
        r.pending = WinUsb_ReadPipe(usb, pipe, r.buf.data(), bufLen, &got, &r.ov) || GetLastError() == ERROR_IO_PENDING;
        if (!r.pending && !failed) failed = GetLastError();
    };
    for (auto& r : reads) {
        r.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        r.buf.resize(bufLen);
        submit(r);
    }
    // They complete in the order they were queued.
    for (int i = 0; !stop->load() && !failed;) {
        Read& r = reads[i];
        if (WaitForSingleObject(r.ov.hEvent, 200) == WAIT_TIMEOUT) continue;
        LONGLONG at = QpcNow();
        ULONG got = 0;
        r.pending = false;
        if (!WinUsb_GetOverlappedResult(usb, &r.ov, &got, FALSE)) {
            DWORD e = GetLastError();
            if (e != ERROR_SEM_TIMEOUT && e != ERROR_OPERATION_ABORTED) failed = e;
        } else if (got) {
            inbox->Push(Message{at, std::vector<uint8_t>(r.buf.begin(), r.buf.begin() + got)});
        }
        if (!failed) submit(r);
        i = (i + 1) % kReads;
    }
    if (failed && !stop->load()) printf("  [reader for pipe %02X stopped: %s]\n", pipe, gip::ErrorText(failed).c_str());
    WinUsb_AbortPipe(usb, pipe);
    for (auto& r : reads) {
        ULONG got = 0;
        if (r.pending) WinUsb_GetOverlappedResult(usb, &r.ov, &got, TRUE);
        CloseHandle(r.ov.hEvent);
    }
    wait = 200;  // as Open sets it
    WinUsb_SetPipePolicy(usb, pipe, PIPE_TRANSFER_TIMEOUT, sizeof wait, &wait);
}

// ---------------------------------------------------------------------------
// Stage 4: Windows' built-in virtual Xbox controller (xboxgipsynthetic.dll).
// The exports and the callback's arguments were worked out in tools/gipvpad.
// Its gamepad report is the GIP input report, except that it takes the
// triggers as 0-65535 (see PadReport); game rumble comes
// back through a callback as a GIP-style rumble payload.
// ---------------------------------------------------------------------------

struct Synthetic {
    using CreateFn = HRESULT (*)(ULONG, void**);
    using HandleFn = HRESULT (*)(void*);
    using SendFn = HRESULT (*)(void*, ULONG, void*, ULONG);
    // callback(controller, kind, buffer, size); the context pointer is not passed
    using Callback = HRESULT (*)(ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR);
    using RegisterFn = HRESULT (*)(void*, LONG, Callback, void*);
    CreateFn create = nullptr;
    HandleFn connect = nullptr, disconnect = nullptr, remove = nullptr;
    SendFn send = nullptr;
    RegisterFn registerCallback = nullptr;

    bool Load() {
        HMODULE m = LoadLibraryW(L"xboxgipsynthetic.dll");
        if (!m) return false;
        auto proc = [m](const char* name) { return reinterpret_cast<void*>(GetProcAddress(m, name)); };
        create = reinterpret_cast<CreateFn>(proc("SyntheticController_CreateController"));
        connect = reinterpret_cast<HandleFn>(proc("SyntheticController_Connect"));
        disconnect = reinterpret_cast<HandleFn>(proc("SyntheticController_Disconnect"));
        remove = reinterpret_cast<HandleFn>(proc("SyntheticController_RemoveController"));
        send = reinterpret_cast<SendFn>(proc("SyntheticController_SendReport"));
        registerCallback = reinterpret_cast<RegisterFn>(proc("SyntheticController_RegisterReportCallback"));
        return create && connect && disconnect && remove && send && registerCallback;
    }
};

// The virtual pad's gamepad report for a GIP input report. The pad takes each
// trigger as 0-65535, where a controller sends 0-1023: XInput passes on the
// top 8 bits, so a trigger sent as it comes reached games as at most 3 of 255
// (2026-12-14). The buttons and sticks are the same in both.
struct PadReport {
    uint8_t bytes[14];
    explicit PadReport(const uint8_t* gip) {
        memcpy(bytes, gip, sizeof bytes);
        for (int at : {2, 4}) {
            const uint32_t v = std::min<uint32_t>(gip::Rd16(gip + at), 1023);
            const uint32_t wide = (v * 65535 + 511) / 1023;
            bytes[at] = uint8_t(wide);
            bytes[at + 1] = uint8_t(wide >> 8);
        }
    }
};

// Rumble that games sent to a virtual pad, waiting for the main thread to send
// it over the radio. Filled on the DLL's callback thread.
struct PendingRumble {
    uint8_t lt = 0, rt = 0, left = 0, right = 0;
    LONGLONG qpc = 0;  // when the callback ran
    uint8_t raw[12] = {};
    ULONG rawLen = 0;
};
std::mutex g_rumbleMu;
std::map<void*, PendingRumble> g_rumble;  // by virtual pad
Inbox* g_inbox = nullptr;

// The call into the virtual pad DLL in progress (null when none), and since
// when, so the UI can say which one is hung if one never returns.
std::atomic<const char*> g_padCall{nullptr};
std::atomic<ULONGLONG> g_padCallSince{0};
struct PadCall {
    explicit PadCall(const char* what) {
        g_padCallSince = GetTickCount64();
        g_padCall = what;
    }
    ~PadCall() { g_padCall = nullptr; }
    PadCall(const PadCall&) = delete;
    PadCall& operator=(const PadCall&) = delete;
};

HRESULT OnPadReport(ULONG_PTR pad, ULONG_PTR kind, ULONG_PTR buf, ULONG_PTR size) {
    if (kind != 0 || !buf || size < 5) return S_OK;  // kind 0: rumble
    const uint8_t* b = reinterpret_cast<const uint8_t*>(buf);
    PendingRumble r;
    r.lt = b[1];
    r.rt = b[2];
    r.left = b[3];
    r.right = b[4];
    r.qpc = QpcNow();
    r.rawLen = ULONG(size > sizeof r.raw ? sizeof r.raw : size);
    memcpy(r.raw, b, r.rawLen);
    {
        std::lock_guard<std::mutex> lock(g_rumbleMu);
        g_rumble[reinterpret_cast<void*>(pad)] = r;
    }
    if (g_inbox) g_inbox->Wake();
    return S_OK;
}

struct GipHeader {
    uint8_t cmd = 0, opts = 0, seq = 0;
    uint32_t length = 0, chunkOffset = 0;
};

// Which rumble test runs once a session starts.
enum class RumbleTest { kNone, kShort, kTriggers, kCheck };

// One measurement window of the motor check.
struct Window {
    const char* label = "";
    ULONGLONG start = 0, end = 0;
    int reports = 0, status = 0;
    int32_t min[6] = {}, max[6] = {};  // LT, RT, LX, LY, RX, RY
    // per trigger: direction reversals (vibration flips fast, a drifting finger does not)
    int reversals[2] = {}, lastSign[2] = {};
    int32_t last[2] = {};
    bool pinned[2] = {};  // the trigger touched 0 or 1023, where it cannot wobble
};

// A sub-device behind a controller: GIP packets whose header carries a
// nonzero expansion index. Index 1 is the 3.5 mm jack (MS-GIPUSB 2.2.1.4).
// Each one is its own GIP session, with its own sequence numbers and chunks.
struct SubDevice {
    uint8_t nextSeq = 1;
    bool chunkActive = false;
    uint8_t chunkCmd = 0, chunkOpts = 0;
    std::vector<uint8_t> chunk;
    int packets = 0, shown = 0, announces = 0;
    bool identified = false;
    // --jack-test: starting the jack's audio as xone's driver/headset.c does
    enum class Audio { kOff, kFormat, kStarting, kStreaming } audio = Audio::kOff;
    uint8_t formatIn = 0, formatOut = 0;  // capture (mic) and render (headphones)
    int startTries = 0;
    ULONGLONG nextStart = 0;
    bool gotVolume = false;
    int samplesIn = 0;  // audio packets from the jack (the mic stream)
    ULONGLONG lastAudioIn = 0;  // when the last one came; they stop when the headset is unplugged
    uint8_t audioSeq = 0;
    uint64_t packetsOut = 0;
    bool headset = false;          // identified as Windows.Xbox.Input.Headset
    uint8_t prefIn = 0, prefOut = 0;  // its preferred formats
    int speaker = -1, sidetone = -1;  // as the jack last reported them
    // Each mic packet says how many bytes of sound per packet the controller
    // wants, by how full its own buffer is (MS-GIPUSB 3.2.5.1.5), and comes at
    // its clock's pace.
    uint16_t flow = 0;
    std::map<uint16_t, int> flowSeen;  // since the last report
    uint8_t micSeq = 0;
    uint64_t micPackets = 0, micLost = 0;
    LONGLONG micFirstQpc = 0, micLastQpc = 0;
    loopback::SoundBuffer::Reader reader;  // where this jack is in the recording
    uint64_t framesOut = 0;                // 48 kHz frames sent, for the test signal
};

// A connected controller and its GIP session.
struct Client {
    Mac addr = {};
    uint8_t gipId = 0;    // the controller's expansion index in the GIP header: always 0
    std::map<uint8_t, SubDevice> subs;  // by expansion index
    // --auth: the security handshake, once started; then the session key in
    // the chip, then encrypted frames both ways once the controller asks
    std::shared_ptr<gipauth::Handshake> auth;
    bool keyLoaded = false, encrypted = false, authFailCounted = false;
    // a packet longer than kGipMaxPacket being sent in chunks (xone's chunk_buf_in)
    bool outActive = false;
    uint8_t outCmd = 0, outOpts = 0, outSeq = 0;
    std::vector<uint8_t> out;
    uint8_t nextSeq = 1;  // our sequence numbers, never 0
    bool identified = false;
    bool spoke = false;  // it has sent a GIP packet (see StalledCheck)
    // a chunked packet being received
    bool chunkActive = false;
    uint8_t chunkCmd = 0, chunkOpts = 0;
    std::vector<uint8_t> chunk;
    // what was last printed
    bool haveInput = false;
    uint16_t buttons = 0, lt = 0, rt = 0;
    int16_t sticks[4] = {};
    int lastStatus = -1;
    int announces = 0, authPackets = 0, otherPackets = 0, inputs = 0, inputPrints = 0;
    LONGLONG lastInputQpc = 0;  // when the last input report came
    // rumble test
    int rumbleStep = -1;
    ULONGLONG rumbleAt = 0;
    // motor check
    std::vector<Window> windows;
    int window = -1;  // index into windows while a window is open
    // the check waits until both triggers are held part-way
    bool checkStarted = false;
    uint16_t lastLt = 0, lastRt = 0;
    ULONGLONG triggersReadySince = 0, checkWaitStart = 0;
    RumbleTest test = RumbleTest::kNone;  // which rumble test this controller runs
    // what the controller told us, for display
    uint16_t vid = 0, pid = 0, fw[4] = {}, hw[4] = {};
    uint8_t input[14] = {};  // the latest input report
    bool guide = false;      // the Xbox button (sent as a virtual key)
    ULONGLONG connectedAt = 0;
    std::string serial;  // from the extended "get serial number" command, if it answers
    // Stage 4: the virtual slot whose pad this controller feeds, or -1
    int slot = -1;
    LONGLONG lastRumbleQpc = 0;  // xone sends rumble at most every 10 ms (a firmware bug)
    smartrumble::Steer steer;    // which motors game rumble goes to (smartrumble.h)
    smartrumble::Motors steered;  // what it last came to, and for which virtual pad
    void* steeredPad = nullptr;
    std::string steeredWhy;      // why, as last logged
    double rumble = 0;           // how hard the motors were last told to work, 0-1 (for battery.h)
    int led = -1;                // the guide button LED's brightness as last sent, -1 before
    // Telemetry (telemetry.h): whether it has none to give, when to ask next
    // (0 before the first time), how often it was asked without an answer, and
    // what it last said.
    bool telemetryOff = false, telemetryTold = false;
    ULONGLONG telemetryAt = 0;
    int telemetryAsked = 0;
    telemetry::Records telemetry;
    // When it was last asked, until when it is watched live, whether the next
    // answer is one for the log, and what was pressed since the last one.
    ULONGLONG telemetryAskedAt = 0, telemetryLiveUntil = 0;
    bool telemetryKeep = false;
    telemetry::Moved moved;
    // Idle power-off (IdleCheck): when it was last used, the input then, when
    // it was last kept awake, and whether it has been turned off for idling.
    ULONGLONG activeAt = 0, keptAwakeAt = 0;
    uint16_t activeButtons = 0, activeLt = 0, activeRt = 0;
    int16_t activeSticks[4] = {};
    int keptAwake = 0;
    bool idleOff = false;
    // Desktop controls (SetDesktop): the triggers past the click line, the
    // buttons Windows was told are down, the pointer's fraction of a pixel
    // and the wheel's fraction of a notch still to go, which way it scrolls
    // (0 not), and when either last went.
    bool ltClick = false, rtClick = false, leftDown = false, rightDown = false;
    double pointerX = 0, pointerY = 0, scroll = 0;
    int scrollDir = 0;
    LONGLONG pointerQpc = 0;
};

// Per-controller settings, kept by radio address across connections.
struct ControllerSettings {
    std::string name;            // a nickname; empty shows the model
    bool rumble = true;          // pass game rumble on to the controller
    // Smart Rumble (smartrumble.h): part of it moves to the trigger that caused it.
    // The strength is 0-100; smartTrigger is whether LT and RT may be used.
    bool smartRumble = false;
    uint8_t smartStrength = 80;
    bool smartTrigger[2] = {true, true};
    bool rechargeable = false;   // its AAs are rechargeable (NiMH): see BatteryLevel
    bool ledFollowsBattery = true;  // the guide button LED shows the battery level (LedBrightness)
    uint8_t ledBrightness = 20;     // guide button LED, 0-50, when it doesn't (xone's default is 20)
    // Deadzones, in percent of full travel, applied before games see the
    // controller: inner (ignored around rest) and outer (full output reached
    // that far short of the end). [0] is left / LT, [1] right / RT. All 0
    // passes the input through untouched.
    uint8_t stickInner[2] = {0, 0}, stickOuter[2] = {0, 0};      // 0-50 each
    uint8_t triggerInner[2] = {0, 0}, triggerOuter[2] = {0, 0};  // 0-50 each
    // Headphones in the controller's jack, when the radio's headphones are on:
    // whether it gets sound, the jack's speaker volume and sidetone (hearing
    // your own mic), each 0-100. The volume is the ceiling: Windows' volume,
    // applied to the recording, turns it down from there. 100, as xone sets it.
    bool headphones = true;
    uint8_t headphoneVolume = 100, sidetone = 0;
    // Minutes without use before the driver turns it off, 0 for never. 15 is
    // about what the controller does on its own.
    uint8_t idleOffMinutes = 15;
    // Desktop controls, while no game is using the controllers (SetDesktop):
    // the right stick moves the pointer, RT or A left-clicks, LT or X
    // right-clicks. The pointer's top speed is pointerSpeed x kPointerPxPerS.
    bool desktop = true;
    uint8_t pointerSpeed = 50;  // 1-100
};

// Idle power-off. A controller turns itself off after about 15 minutes
// without use. GIP's Set Device State "full power" (MS-GIPUSB 3.1.5.5.5)
// "resets idle user timer to prevent wireless devices from turning off", so
// the driver sends it every minute, and turns the controller off itself once
// it has gone unused for as long as its settings say. Use is a button, the
// Xbox button, or a stick or trigger moved this far from where it was last
// used (a drifting stick at rest stays well inside this).
constexpr ULONGLONG kKeepAwakeMs = 60000;
constexpr int kIdleStickMove = 3000;   // of 32767, about 9%
constexpr int kIdleTriggerMove = 64;   // of 1023, about 6%

// Desktop controls (ControllerSettings::desktop). The pointer's speed grows
// with the square of how far the right stick is pushed past its deadzone
// (this one, or the stick's own inner deadzone if larger), for fine control
// near the middle: at 50 the top speed is 1,500 pixels a second. The left
// stick scrolls the same way, up and down only, in whole wheel notches (some
// programs ignore less than one). A trigger clicks past kClickPress and lets
// go below kClickRelease, so a trigger resting near the line doesn't chatter.
#pragma comment(lib, "user32.lib")
constexpr double kPointerDeadzone = 0.15;  // of the stick's travel
constexpr double kPointerPxPerS = 30.0;
constexpr uint16_t kClickPress = 300, kClickRelease = 200;  // of 1023
constexpr uint16_t kGipButtonA = 0x0010, kGipButtonX = 0x0040;
constexpr DWORD kPointerTickMs = 8;  // how often the pointer moves while the stick is pushed
constexpr double kScrollNotchesPerS = 12.0;  // the left stick pushed all the way

// The pointer's speed in pixels a second along each axis, for a right stick
// position. Screen y grows downwards, the stick's upwards.
inline void PointerVelocity(int16_t x, int16_t y, int speed, int innerDeadzone, double* vx, double* vy) {
    *vx = *vy = 0;
    const double fx = x / 32767.0, fy = y / 32767.0, mag = sqrt(fx * fx + fy * fy);
    const double dz = std::max(kPointerDeadzone, innerDeadzone / 100.0);
    if (mag <= dz || dz >= 1) return;
    const double t = (std::min(mag, 1.0) - dz) / (1 - dz), v = t * t * speed * kPointerPxPerS;
    *vx = fx / mag * v;
    *vy = -fy / mag * v;
}

// The scroll speed in wheel notches a second for a left stick position, up
// positive. Sideways doesn't count.
inline double ScrollRate(int16_t y, int innerDeadzone) {
    const double fy = y / 32767.0, dz = std::max(kPointerDeadzone, innerDeadzone / 100.0);
    if (fabs(fy) <= dz || dz >= 1) return 0;
    const double t = (std::min(fabs(fy), 1.0) - dz) / (1 - dz);
    return (fy > 0 ? 1 : -1) * t * t * kScrollNotchesPerS;
}

// Where desktop controls go: Windows' input, or a test's record.
struct PointerOutput {
    virtual ~PointerOutput() = default;
    virtual void Move(int dx, int dy) = 0;  // pixels
    virtual void Button(bool right, bool down) = 0;
    virtual void Wheel(int notches) = 0;  // up positive
};

// Windows' input, as from a mouse. Moves are absolute, to the pixel, so that
// Windows' pointer acceleration ("Enhance pointer precision") leaves the
// speed curve alone.
struct SendInputPointer : PointerOutput {
    void Move(int dx, int dy) override {
        POINT p;
        if (!GetCursorPos(&p)) return;
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (w <= 0 || h <= 0) return;
        const int x = std::clamp(int(p.x) + dx, left, left + w - 1), y = std::clamp(int(p.y) + dy, top, top + h - 1);
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dx = LONG(AbsoluteCoord(x - left, w));
        in.mi.dy = LONG(AbsoluteCoord(y - top, h));
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        SendInput(1, &in, sizeof in);
    }
    void Button(bool right, bool down) override {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = right ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                              : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
        SendInput(1, &in, sizeof in);
    }
    void Wheel(int notches) override {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.mouseData = DWORD(notches * WHEEL_DELTA);
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        SendInput(1, &in, sizeof in);
    }
    // SendInput's 0-65535 for a pixel, aimed at its middle: Windows takes
    // the pixel as the coordinate times the size, over 65536, rounded down.
    static int64_t AbsoluteCoord(int pixel, int size) { return (int64_t(pixel) * 65536 + 32768) / size; }
};

// The battery level a GIP status byte means: 0 critical, 1 low, 2 medium, 3
// full. The controller goes by the voltage of ordinary 1.5 V AAs. Rechargeable
// ones (NiMH, such as eneloop) have about 1.2 V, so at best they report medium,
// and a controller can't tell which kind it has. With `rechargeable` set, or
// `learned` by its battery profile (battery.h), medium is taken as full. A
// battery kit is not affected.
inline int BatteryLevel(const ControllerSettings& s, int status, bool learned = false) {
    const int level = status & 3, type = (status >> 2) & 3;
    return (s.rechargeable || learned) && type == 1 && level == 2 ? 3 : level;
}

// The guide button LED's brightness for each battery level (critical, low,
// medium, full), doubling each step so that each looks different. Medium is
// xone's 20.
constexpr uint8_t kBatteryLed[4] = {5, 10, 20, 40};

// The guide button LED's brightness for a controller with these settings and
// this GIP status byte (-1 before the first one). Following the battery, it
// uses the level, full with no batteries (powered by its cable) and medium
// until the first report.
inline uint8_t LedBrightness(const ControllerSettings& s, int status, bool learned = false) {
    if (!s.ledFollowsBattery) return s.ledBrightness;
    if (status < 0) return kBatteryLed[2];
    if (((status >> 2) & 3) == 0) return kBatteryLed[3];
    return kBatteryLed[BatteryLevel(s, status, learned)];
}

// A radial stick deadzone: nothing within `inner` percent of the centre, full
// deflection from `outer` percent short of the edge, and a straight ramp in
// between, keeping the stick's direction.
void ApplyStickDeadzone(int16_t* x, int16_t* y, int inner, int outer) {
    if (!inner && !outer) return;
    const double fx = *x / 32767.0, fy = *y / 32767.0, mag = sqrt(fx * fx + fy * fy);
    const double lo = inner / 100.0, hi = 1.0 - outer / 100.0;
    if (mag <= lo || mag <= 0) {
        *x = *y = 0;
        return;
    }
    const double scaled = std::min(1.0, (mag - lo) / std::max(hi - lo, 0.01));
    auto to16 = [](double v) { return int16_t(std::clamp(std::lround(v * 32767.0), -32768L, 32767L)); };
    *x = to16(fx / mag * scaled);
    *y = to16(fy / mag * scaled);
}

// The same for a trigger (0-1023).
uint16_t ApplyTriggerDeadzone(uint16_t v, int inner, int outer) {
    if (!inner && !outer) return v;
    const double t = v / 1023.0, lo = inner / 100.0, hi = 1.0 - outer / 100.0;
    if (t <= lo) return 0;
    return uint16_t(std::lround(std::min(1.0, (t - lo) / std::max(hi - lo, 0.01)) * 1023.0));
}

// A 14-byte GIP input report with a controller's deadzones applied.
void ApplyDeadzones(uint8_t* r, const ControllerSettings& s) {
    auto put = [&](int at, uint16_t v) {
        r[at] = uint8_t(v);
        r[at + 1] = uint8_t(v >> 8);
    };
    put(2, ApplyTriggerDeadzone(gip::Rd16(r + 2), s.triggerInner[0], s.triggerOuter[0]));
    put(4, ApplyTriggerDeadzone(gip::Rd16(r + 4), s.triggerInner[1], s.triggerOuter[1]));
    for (int k = 0; k < 2; ++k) {
        int16_t x = int16_t(gip::Rd16(r + 6 + 4 * k)), y = int16_t(gip::Rd16(r + 8 + 4 * k));
        ApplyStickDeadzone(&x, &y, s.stickInner[k], s.stickOuter[k]);
        put(6 + 4 * k, uint16_t(x));
        put(8 + 4 * k, uint16_t(y));
    }
}

// A virtual slot: one of Windows' built-in virtual Xbox controllers, fed by the
// controller assigned to it. Slot N's pad is XInput player N, whichever
// controller connects first, unless another controller has that number already
// (see FollowPads).
constexpr int kSlots = 4;
struct Slot {
    bool assigned = false;
    Mac addr = {};         // the controller assigned to this slot
    bool reserve = false;  // keep the pad (neutral) while that controller is away
    void* pad = nullptr;
    bool wantPad = false;  // it should get a pad: FollowPads makes it
    int player = -1;       // the pad's XInput player, 0-3; -1 while not known
    uint8_t wcid = 0;  // the connected controller feeding it, 0 if none
    int reportsSent = 0, reportsFailed = 0;
    uint8_t lastReport[14] = {};  // what the pad was last sent, as a GIP report (all zero is neutral)
    ULONGLONG changedAt = 0;      // when that last changed (GetTickCount64)
};

// What the UI shows, copied out under the driver's lock.
struct ControllerView {
    uint8_t wcid = 0;
    Mac addr = {};
    uint16_t vid = 0, pid = 0, fw[4] = {}, hw[4] = {};
    bool identified = false;
    int status = -1;  // the GIP status byte (battery), -1 if none yet
    battery::Estimate battery;  // what its profile makes of it
    telemetry::Records telemetry;  // its lifetime counters as last told, empty before
    bool telemetryOff = false;     // it has none to give
    uint8_t input[14] = {};
    bool guide = false, haveInput = false;
    int inputs = 0, slot = -1;
    bool testRunning = false;
    ULONGLONG connectedAt = 0;
    std::string serial;
    // the headset jack (sub-device), when headphones are on
    bool headset = false, headphonesPlaying = false;
    int jackSpeaker = -1, jackSidetone = -1;
};
struct SlotView {
    bool assigned = false, reserve = false, padActive = false;
    Mac addr = {};
    uint8_t wcid = 0;
    int reportsSent = 0, reportsFailed = 0;
    uint8_t sent[14] = {};  // the report the pad was last sent
    ULONGLONG sentAt = 0;   // when that last changed (GetTickCount64)
    bool shown = false;     // XInput has shown the pad (or was given up on), so it can be looked for there
};
// The channel where a controller last connected, kept for the next start in
// %ProgramData%\XboxControllerCustom\radio-channel.txt (gipui and gipdongle
// share it). A controller comes back on the channel it last used, so the
// radio starts there; 0 when none is saved.
inline std::wstring ChannelFile() {
    wchar_t base[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    std::wstring dir = std::wstring(base) + L"\\XboxControllerCustom";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\radio-channel.txt";
}

// How long every controller was in use at each battery level (battery.h),
// beside it. gipui and gipdongle share this one too.
inline std::wstring BatteryLogFile() {
    const std::wstring channel = ChannelFile();
    return channel.substr(0, channel.rfind(L'\\') + 1) + L"battery-log.csv";
}

// What the controllers give as telemetry (telemetry.h), beside those.
inline std::wstring TelemetryLogFile() {
    const std::wstring channel = ChannelFile();
    return channel.substr(0, channel.rfind(L'\\') + 1) + L"telemetry-log.csv";
}

inline int LoadSavedChannel() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, ChannelFile().c_str(), L"r") != 0 || !f) return 0;
    int ch = 0;
    if (fscanf_s(f, "%d", &ch) != 1) ch = 0;
    fclose(f);
    return ch;
}

inline bool SaveChannel(int ch) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, ChannelFile().c_str(), L"w") != 0 || !f) return false;
    bool ok = fprintf(f, "%d\n", ch) > 0;
    return fclose(f) == 0 && ok;
}

struct RadioView {
    bool up = false, pairing = false, bridge = false, autoAssign = true;
    bool padsFreeing = false, padsBlocked = false;  // see FollowPadDevice
    bool deaf = false;                               // see HearingCheck
    Mac addr = {};
    uint8_t channel = 0;
    int pairingSecondsLeft = 0, associations = 0, gipSent = 0, rumblesForwarded = 0;
    std::map<uint8_t, int> gipCounts;
    bool headphones = false;
    std::string headphonesSource;   // what is being recorded, or why nothing is
    bool headphonesSwitched = false;  // Windows' output is the controllers' device while they play
    std::string headphonesSpeakers;   // the speakers that play along (copy), or empty
};

// Both triggers part-way in (of 0-1023): at either end the reading cannot wobble.
constexpr uint16_t kTriggerMid0 = 40, kTriggerMid1 = 980;
// Direction reversals per second on a trigger: quiet hands gave 0-1.8, a running
// motor 7.8-15.2 (One S controller, 2026-12-06).
constexpr double kVibrationSeen = 4.0, kVibrationQuiet = 2.5;

class Radio {
public:
    explicit Radio(Dongle& d) : d_(d) {}

    void SetRumbleTest(RumbleTest t) { rumbleTest_ = t; }
    // Run the security handshake with each controller (xone's auth), so its
    // sub-devices, such as the headset jack, show up, and so that Microsoft's
    // driver lets it in later (TellMicrosoft). Off by default.
    void SetAuth(bool on) { auth_ = on; }
    // Also start the headset jack's audio and play a quiet test tone
    // (StartJackAudio). Needs the handshake, so it turns that on too.
    void SetJackTest(bool on) {
        jackTest_ = on;
        if (on) auth_ = true;
    }

    // Headphones: what Windows plays goes to every controller's headset jack.
    // `device` is the controllers' own output, one that plays nowhere (such as
    // a Voicemeeter input no strip takes): while any controller plays, it is
    // made Windows' default output and recorded, so the sound is in the
    // headsets only; the default goes back after. An empty `device` means
    // automatic (loopback::AutomaticOutput). With `copy`, the recording also
    // plays on the output that was the default, so turning that on or off
    // changes nothing for the headsets. When automatic finds nothing,
    // Windows' default output is recorded as it is and keeps playing. The
    // recorded device's volume and mute apply to the headsets. The jack needs
    // the security handshake, so controllers connected without it start one now.
    void SetHeadphones(bool on, const std::wstring& device, bool copy) {
        std::wstring record = device;
        const bool running = capture_ && capture_->Describe() != "not started";
        if (on && device.empty() && running && headphonesAutomatic_) {
            record = headphonesRecord_;  // keep what was picked
        } else if (on && device.empty()) {
            std::string why;
            const loopback::OutputDevice o = loopback::AutomaticOutput(loopback::ListOutputDevices(), &why);
            record = o.id;
            if (o.id.empty())
                printf("  %s HEADPHONES: no device picked, and none found that plays nowhere (%s): copying "
                       "Windows' output\n", Now().c_str(), why.c_str());
            else
                printf("  %s HEADPHONES: no device picked: using %s (%s)\n", Now().c_str(), o.name.c_str(),
                       why.c_str());
        }
        bool restart = on && headphones_ && record != headphonesRecord_;
        headphones_ = on;
        headphonesDevice_ = device;
        headphonesCopy_ = copy;
        headphonesRecord_ = record;
        headphonesAutomatic_ = device.empty() && !record.empty();
        if (!on) {
            capture_.reset();
            for (auto& kv : clients_)
                for (auto& sub : kv.second.subs) StopJackAudio(kv.first, kv.second, sub.first);
            return;
        }
        if (!capture_) capture_ = std::make_unique<loopback::Capture>();
        capture_->SetSpeakers(copy);
        if (restart || !running) capture_->Start(record);
        for (auto& kv : clients_) {
            Client& c = kv.second;
            if (c.identified && !c.auth) StartAuth(kv.first, c);
            if (!SettingsFor(c.addr).headphones) continue;
            for (auto& sub : c.subs)
                if (sub.second.headset) StartJackAudio(kv.first, c, sub.first, sub.second.prefIn, sub.second.prefOut);
        }
    }

    static void PrintLatency(const char* what, std::vector<double> us) {
        if (us.empty()) {
            printf("  latency, %s: no samples\n", what);
            return;
        }
        std::sort(us.begin(), us.end());
        double sum = 0;
        for (double v : us) sum += v;
        auto at = [&us](double q) { return us[size_t(q * double(us.size() - 1))]; };
        printf("  latency, %s: %zu samples, median %.0f us, mean %.0f us, 99%% under %.0f us, max %.0f us\n", what,
               us.size(), at(0.5), sum / double(us.size()), at(0.99), us.back());
    }

    // Stage 4: virtual pads for the controllers, through the virtual slots. Needs
    // admin and COM. Turning it on attaches every connected controller to a slot;
    // turning it off removes every pad (assignments stay).
    bool SetBridge(bool on) {
        if (on == bridge_) return true;
        if (on) {
            if (!synthLoaded_ && !(synthLoaded_ = synth_.Load())) {
                printf("Cannot load xboxgipsynthetic.dll or its exports: %s\n", Err().c_str());
                return false;
            }
            bridge_ = true;
            printf("  %s virtual pads ON\n", Now().c_str());
            for (int i = 0; i < kSlots; ++i)
                if (slots_[size_t(i)].assigned && slots_[size_t(i)].reserve) EnsurePad(i);
            for (auto& kv : clients_)
                if (kv.second.identified) AttachClient(kv.first, kv.second);
        } else {
            for (auto& kv : clients_) kv.second.slot = -1;
            for (int i = 0; i < kSlots; ++i) {
                slots_[size_t(i)].wcid = 0;
                RemoveSlotPad(i);
            }
            DropPlaceholders();
            bridge_ = false;
            printf("  %s virtual pads OFF\n", Now().c_str());
        }
        return true;
    }
    bool EnableBridge() { return SetBridge(true); }

    // The USB read time of the message about to be handled, for the latency figures.
    void SetRxTime(LONGLONG qpc) { rxQpc_ = qpc; }

    // Rumble games sent to the virtual pads, sent on over the radio (at most every 10 ms).
    void PumpRumble() {
        if (!bridge_) return;
        std::map<void*, PendingRumble> pending;
        {
            std::lock_guard<std::mutex> lock(g_rumbleMu);
            pending.swap(g_rumble);
        }
        LONGLONG now = QpcNow();
        for (auto& kv : pending) {
            int s = 0;
            while (s < kSlots && slots_[size_t(s)].pad != kv.first) ++s;
            if (s == kSlots || !slots_[size_t(s)].wcid) continue;  // nobody is feeding that pad now
            uint8_t wcid = slots_[size_t(s)].wcid;
            auto it = clients_.find(wcid);
            if (it == clients_.end()) continue;
            Client& c = it->second;
            const PendingRumble& r = kv.second;
            if (!SettingsFor(c.addr).rumble) {
                c.steer.Game({r.lt, r.rt, r.left, r.right}, QpcToMs(r.qpc));  // so that it isn't stale once turned on
                c.steeredPad = kv.first;
                continue;
            }
            if (c.lastRumbleQpc && QpcToUs(now - c.lastRumbleQpc) < 10000) {
                std::lock_guard<std::mutex> lock(g_rumbleMu);  // too soon: keep it, unless newer arrived
                g_rumble.emplace(kv.first, kv.second);
                continue;
            }
            c.steer.Game({r.lt, r.rt, r.left, r.right}, QpcToMs(r.qpc));
            bool ok = SendSteered(wcid, c, c.steer.Out(SteerOptions(c), QpcToMs(now)));
            c.steeredPad = kv.first;
            c.lastRumbleQpc = QpcNow();
            double us = QpcToUs(c.lastRumbleQpc - r.qpc);
            if (rumbleLatencyUs_.size() < 200000) rumbleLatencyUs_.push_back(us);
            if (++rumblesForwarded_ <= 20)
                printf("  %s GAME RUMBLE slot %d -> wcid %u: LT %u RT %u left %u right %u (raw %s) sent %.0f us after "
                       "the callback%s\n",
                       Now().c_str(), s + 1, wcid, r.lt, r.rt, r.left, r.right, Hex(r.raw, r.rawLen).c_str(), us,
                       ok ? "" : (": FAILED " + Err()).c_str());
            else if (rumblesForwarded_ == 21)
                printf("  %s (further game rumble is only counted)\n", Now().c_str());
        }
        // The motors keep going until told otherwise, so some changes are sent
        // without a new command from the game: Smart Rumble's, as a trigger is
        // let go or its settings change, and a stop when rumble is turned off
        // or the controller leaves the pad whose game set it off, as the
        // game's own stop then no longer reaches it.
        for (auto& kv : clients_) {
            Client& c = kv.second;
            if (!c.steeredPad || c.rumbleStep >= 0) continue;
            if (QpcToUs(now - c.lastRumbleQpc) < 10000) continue;
            if (c.slot < 0 || slots_[size_t(c.slot)].pad != c.steeredPad) {
                c.steer.Game({}, QpcToMs(now));
                c.steeredPad = nullptr;
            }
            smartrumble::Motors m;  // all still
            if (SettingsFor(c.addr).rumble) m = c.steer.Out(SteerOptions(c), QpcToMs(now));
            if (m == c.steered) continue;
            SendSteered(kv.first, c, m);
            c.lastRumbleQpc = QpcNow();
        }
    }

    // ---- What the UI reads and does (call on the driver's thread) ----

    void Snapshot(RadioView* r, std::vector<ControllerView>* cs, std::array<SlotView, kSlots>* ss) const {
        r->up = true;
        r->pairing = pairing_;
        r->bridge = bridge_;
        r->padsFreeing = padDevice_ == PadDevice::kFreeing;
        r->padsBlocked = padDevice_ == PadDevice::kBlocked;
        r->deaf = deaf_;
        r->autoAssign = autoAssign_;
        r->addr = addr_;
        r->channel = channels_[current_].index;
        ULONGLONG now = GetTickCount64();
        r->pairingSecondsLeft = pairing_ && pairingEnds_ > now ? int((pairingEnds_ - now) / 1000) : 0;
        r->associations = associations_;
        r->gipSent = gipSent_;
        r->rumblesForwarded = rumblesForwarded_;
        r->gipCounts = gipCounts_;
        r->headphones = headphones_;
        r->headphonesSource = capture_ ? capture_->Describe() : "";
        r->headphonesSwitched = capture_ && capture_->TookOutput();
        r->headphonesSpeakers = capture_ ? capture_->SpeakersPlaying() : "";
        cs->clear();
        for (const auto& kv : clients_) {
            const Client& c = kv.second;
            ControllerView v;
            v.wcid = kv.first;
            v.addr = c.addr;
            v.vid = c.vid;
            v.pid = c.pid;
            memcpy(v.fw, c.fw, sizeof v.fw);
            memcpy(v.hw, c.hw, sizeof v.hw);
            v.identified = c.identified;
            v.status = c.lastStatus;
            v.battery = batteries_.Get(c.addr);
            v.telemetry = c.telemetry;
            v.telemetryOff = c.telemetryOff;
            memcpy(v.input, c.input, sizeof v.input);
            v.guide = c.guide;
            v.haveInput = c.inputs > 0;
            v.inputs = c.inputs;
            v.slot = c.slot;
            v.testRunning = c.rumbleStep >= 0;
            v.connectedAt = c.connectedAt;
            v.serial = c.serial;
            for (const auto& sub : c.subs) {
                if (!sub.second.headset) continue;
                v.headset = true;
                v.headphonesPlaying = sub.second.audio == SubDevice::Audio::kStreaming;
                v.jackSpeaker = sub.second.speaker;
                v.jackSidetone = sub.second.sidetone;
            }
            cs->push_back(v);
        }
        for (int i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[size_t(i)];
            SlotView& v = (*ss)[size_t(i)];
            v.assigned = s.assigned;
            v.reserve = s.reserve;
            v.padActive = s.pad != nullptr;
            v.addr = s.addr;
            v.wcid = s.wcid;
            v.reportsSent = s.reportsSent;
            v.reportsFailed = s.reportsFailed;
            memcpy(v.sent, s.lastReport, sizeof v.sent);
            v.sentAt = s.changedAt;
            v.shown = s.pad && (s.player >= 0 || unnumbered_);
        }
    }

    // Starts a rumble test (short, triggers only, or the motor check) on one controller.
    void StartRumbleTest(uint8_t wcid, RumbleTest test) {
        auto it = clients_.find(wcid);
        if (it == clients_.end() || !it->second.identified || test == RumbleTest::kNone) return;
        Client& c = it->second;
        c.test = test;
        c.rumbleStep = 0;
        c.rumbleAt = GetTickCount64();
        c.windows.clear();
        c.window = -1;
        c.checkStarted = false;
        c.checkWaitStart = 0;
    }

    void PowerOff(uint8_t wcid) {
        auto it = clients_.find(wcid);
        if (it == clients_.end()) return;
        const uint8_t off = kGipPowerOff;
        bool ok = SendGip(wcid, it->second, kGipPower, kGipOptInternal, &off, 1);
        printf("  %s power off -> wcid %u: %s\n", Now().c_str(), wcid, ok ? "sent" : Err().c_str());
    }

    const ControllerSettings& SettingsFor(const Mac& addr) {
        return settings_[addr];  // defaults for a controller seen for the first time
    }

    void SetSettings(const Mac& addr, const ControllerSettings& s) {
        const ControllerSettings old = settings_[addr];
        settings_[addr] = s;
        if (s.headphones != old.headphones || s.headphoneVolume != old.headphoneVolume || s.sidetone != old.sidetone)
            for (auto& kv : clients_) {
                if (kv.second.addr != addr) continue;
                for (auto& sub : kv.second.subs) {
                    SubDevice& j = sub.second;
                    if (!j.headset) continue;
                    if (!s.headphones || !headphones_) StopJackAudio(kv.first, kv.second, sub.first);
                    else if (j.audio == SubDevice::Audio::kOff) StartJackAudio(kv.first, kv.second, sub.first, j.prefIn, j.prefOut);
                    else if (j.audio == SubDevice::Audio::kStreaming) SendJackVolume(kv.first, kv.second, sub.first);
                }
            }
        for (auto& kv : clients_)  // desktop controls turned off: let go of anything held
            if (kv.second.addr == addr) DesktopButtons(kv.second);
        if (s.idleOffMinutes != old.idleOffMinutes)  // the new time counts from now
            for (auto& kv : clients_)
                if (kv.second.addr == addr) {
                    kv.second.activeAt = GetTickCount64();
                    kv.second.idleOff = false;
                }
        if (s.ledBrightness == old.ledBrightness && s.ledFollowsBattery == old.ledFollowsBattery &&
            s.rechargeable == old.rechargeable)
            return;
        for (auto& kv : clients_)  // apply the LED now to a connected controller
            if (kv.second.addr == addr && kv.second.identified)
                SendLed(kv.first, kv.second, BatteryLed(kv.second));
    }

    const std::map<Mac, ControllerSettings>& AllSettings() const { return settings_; }

    void SetAutoAssign(bool on) { autoAssign_ = on; }

    // Assigns a controller to a slot (or clears it). A controller lives in one slot only.
    void AssignSlot(int slot, bool assigned, const Mac& addr) {
        if (slot < 0 || slot >= kSlots) return;
        for (int i = 0; i < kSlots && assigned; ++i)  // take it out of any other slot
            if (i != slot && slots_[size_t(i)].assigned && slots_[size_t(i)].addr == addr) ClearSlot(i);
        ClearSlot(slot);
        Slot& s = slots_[size_t(slot)];
        s.assigned = assigned;
        s.addr = assigned ? addr : Mac{};
        if (!assigned) return;
        if (bridge_ && s.reserve) EnsurePad(slot);
        for (auto& kv : clients_)  // the controller is here already: move it in
            if (kv.second.addr == addr && kv.second.identified && bridge_) {
                if (kv.second.slot >= 0) DetachClient(kv.first, kv.second);
                AttachClient(kv.first, kv.second);
            }
    }

    // Swaps two slots' controllers and assignments. Each slot keeps its own
    // virtual pad, so swapping two filled slots creates and removes nothing:
    // games see no disconnect, and each pad simply gets the other controller's
    // input from now on. (Removing and creating both pads on every swap once
    // left Windows' CreateController hanging.) Moving into an empty slot still
    // removes the old slot's pad, unless it is kept, and creates the new one's.
    void SwapSlots(int a, int b) {
        if (a == b || a < 0 || b < 0 || a >= kSlots || b >= kSlots) return;
        Slot& sa = slots_[size_t(a)];
        Slot& sb = slots_[size_t(b)];
        std::swap(sa.assigned, sb.assigned);
        std::swap(sa.addr, sb.addr);
        std::swap(sa.wcid, sb.wcid);
        for (auto& kv : clients_) {
            if (kv.second.slot == a)
                kv.second.slot = b;
            else if (kv.second.slot == b)
                kv.second.slot = a;
        }
        for (int i : {a, b}) {
            Slot& s = slots_[size_t(i)];
            const bool kept = s.assigned && s.reserve;
            if (s.wcid) {  // a controller feeds it: it needs a pad, sent its latest input now
                EnsurePad(i);
                SendLatest(s);
            } else if (!kept) {
                RemoveSlotPad(i);
            } else if (s.pad) {  // kept for a controller that is away: neutral
                memset(s.lastReport, 0, sizeof s.lastReport);
                SendToPad(s);
            } else if (kept) {
                EnsurePad(i);
            }
        }
        printf("  %s slots %d and %d swapped\n", Now().c_str(), a + 1, b + 1);
    }

    void SetSlotReserve(int slot, bool reserve) {
        if (slot < 0 || slot >= kSlots) return;
        Slot& s = slots_[size_t(slot)];
        s.reserve = reserve;
        if (!bridge_) return;
        if (reserve && s.assigned)
            EnsurePad(slot);
        else if (!reserve && !s.wcid)
            RemoveSlotPad(slot);
    }

    // Removes every pad and creates them again, so that each gets its slot's
    // player number if another controller had that number before. `automatic`:
    // CheckPlayers found a slot on the wrong number; otherwise Rebuild was
    // pressed, which also lets CheckPlayers try again.
    void RebuildPads(bool automatic = false) {
        if (!bridge_ || padDevice_ == PadDevice::kFreeing) return;  // freeing ends with a rebuild
        if (!automatic) {
            padFreeTried_ = false;
            autoRebuilds_ = 0;
            toldTaken_ = toldGaveUp_ = false;
        }
        printf("  %s creating the virtual pads again, in slot order\n", Now().c_str());
        for (int i = 0; i < kSlots; ++i) RemoveSlotPad(i);
        CreateWantedPads();
    }

    // Applied when the driver starts, before any controller connects.
    void LoadSlots(const std::array<Slot, kSlots>& slots) {
        for (int i = 0; i < kSlots; ++i) {
            slots_[size_t(i)].assigned = slots[size_t(i)].assigned;
            slots_[size_t(i)].addr = slots[size_t(i)].addr;
            slots_[size_t(i)].reserve = slots[size_t(i)].reserve;
        }
    }
    void LoadSettings(const std::map<Mac, ControllerSettings>& s) { settings_ = s; }
    // As they are now (with Slots), for a driver that starts again by itself.
    const std::map<Mac, ControllerSettings>& Settings() const { return settings_; }
    bool Headphones(std::wstring* device, bool* copy) const {
        *device = headphonesDevice_;
        *copy = headphonesCopy_;
        return headphones_;
    }
    // Learns from the battery log, and goes on writing it.
    void OpenBatteryLog(const std::wstring& path) { batteries_.Open(path); }
    void OpenTelemetryLog(const std::wstring& path) { telemetryLog_.Open(path); }
    // Keeps a controller's telemetry fresh for the next 3 s. Called again and
    // again while it is on show.
    void WatchTelemetry(const Mac& addr) {
        for (auto& kv : clients_)
            if (kv.second.addr == addr) kv.second.telemetryLiveUntil = GetTickCount64() + 3000;
    }

    // The user says a connected controller's batteries are new, or fully charged.
    void NewBatteries(const Mac& addr) {
        batteries_.New(addr, GetTickCount64());
        printf("  %s BATTERY of %s: new or fully charged, says the user\n", Now().c_str(), MacText(addr.data()).c_str());
        for (auto& kv : clients_)
            if (kv.second.addr == addr) FollowBatteryLed(kv.first, kv.second);
    }
    std::array<Slot, kSlots> Slots() const { return slots_; }

    bool RumblePending() const {
        std::lock_guard<std::mutex> lock(g_rumbleMu);
        return !g_rumble.empty();
    }

    // Pads are being made: the loop comes round often, so that each gets its
    // player number, and the next one its turn, at once.
    bool PadsPending() const {
        bool pending = numbering_ || !placeholders_.empty();
        for (const Slot& s : slots_) pending = pending || s.wantPad;
        return pending;
    }

    // The jack's audio needs the loop to come round every few milliseconds.
    bool AudioPending() const { return AudioActive(); }

    // xone_mt76_init_radio
    bool Init() {
        loopback::RestoreLeftoverOutput();  // a headphones switch a crash left behind
        printf("Radio init (xone's sequence):\n");
        return Step("select queue function", d_.SelectFunction(kFunQSelect, 1)) &&
               Step("radio power on", d_.SetPowerMode(kRadioOn)) &&
               Step("load RF and baseband registers", LoadCr(kRfBbpCr)) &&
               Step("MAC registers", InitRegisters()) && Step("clear key tables", ClearKeys()) &&
               Step("crystal calibration", CalibrateCrystal()) && Step("MAC address", InitAddress()) &&
               Step("idle time", SetIdleTime()) && Step("radio calibration", CalibrateRadio()) &&
               Step("channel choice", InitChannels()) && (Sleep(1000), true) &&  // xone: mandatory delay
               Step("normal traffic routing", SetWowTraffic(kWowToFirmware) && SetWowEnable(false)) &&
               Step("beacon", SetPairing(false)) && Step("channel survey", SurveyChannels());
    }

    // xone_dongle_pairing_handler: beacon flag, LED and a 60 s window (without its channel scan; see Tick).
    bool TogglePairing(bool enable) {
        if (pairing_ == enable) return true;
        if (!SetPairing(enable)) return false;
        Led led = enable ? kLedBlink : (clients_.empty() ? kLedOff : kLedOn);
        if (!d_.SetLed(led)) return false;
        pairing_ = enable;
        ULONGLONG now = GetTickCount64();
        if (enable) pairingEnds_ = now + kPairingMs;
        printf("  %s pairing %s (LED %s)\n", Now().c_str(), enable ? "ON for 60 s" : "off",
               led == kLedBlink ? "blinking" : led == kLedOn ? "on" : "off");
        return true;
    }

    // Pairing timeout. Unlike xone, the radio never changes channel while
    // pairing: xone hops every 2 s while no controller is connected, so that
    // controllers waiting on another channel are found, but the hopping is
    // what scatters them, since each one comes back on the channel it last
    // used. Here the radio starts on the channel a controller last connected
    // on (InitChannels) and stays there.
    void Tick() {
        ULONGLONG now = GetTickCount64();
        const LONGLONG nowQpc = QpcNow();
        for (auto& kv : clients_) {
            RumbleStep(kv.first, kv.second, now);
            IdleCheck(kv.first, kv.second, now);
            DesktopPointer(kv.second, nowQpc);
            batteries_.Load(kv.second.addr, kv.second.rumble, JackPlays(kv.second),
                            SettingsFor(kv.second.addr).rechargeable, now);
            AskTelemetry(kv.first, kv.second, now);
        }
        if (batteries_.WriteFailed() && !batteryLogFailed_) {
            batteryLogFailed_ = true;
            printf("  %s BATTERY: the battery log can't be written, so what is learned now is lost at the end\n",
                   Now().c_str());
        }
        if (jackTest_ || headphones_ || AudioActive()) JackTick();
        if (pairing_ && now >= pairingEnds_) TogglePairing(false);
        if (beaconDue_ && now >= beaconDue_) {  // the move is done: the beacon names the new channel
            beaconDue_ = 0;
            if (!WriteBeacon(pairing_)) printf("  %s beacon for channel %u FAILED: %s\n", Now().c_str(), channels_[current_].index, Err().c_str());
        }
        FollowPadDevice();
        FollowPads();
        StalledCheck(now);
        NonsenseCheck(now);
        HearingCheck(now);
    }

    // True once the chip has passed on nonsense in bulk (NonsenseCheck): no
    // controller can connect until the driver is started again, which resets
    // the chip (StartFirmware).
    bool RadioBroken() const { return radioBroken_; }

    // True once a controller's connection has stalled in a way that only
    // starting the driver again clears (StalledCheck).
    bool RadioStalled() const { return radioStalled_; }
    // Whether StalledCheck may ask for that; without it, it only drops the controller.
    void AllowStallRestart(bool allow) { stallRestart_ = allow; }
    // Whether any controller has sent a GIP packet since the start.
    bool AnySpoke() const { return anySpoke_; }
    bool Pairing() const { return pairing_; }

    // A controller that associated but never sent a GIP packet; one that works
    // announces itself within a second. On 2026-12-27 and 28 this happened
    // twice, each time as a controller associated while pairing was on, with no
    // pairing request seen, and it stayed like that for as long as the driver
    // ran. It worked after the driver was started again, with no replug. xone
    // drops such controllers too.
    //
    // So it is dropped and told so, to associate again. If the chip also has
    // received frames waiting, or it is the second stall in a row, the driver
    // has to start again; not while another controller is connected, which that
    // would cut off. Waiting frames alone are no fault: a chip that let every
    // sender's frames in, as it does for pairing, had some with no stall.
    void StalledCheck(ULONGLONG now) {
        for (const auto& kv : clients_) {
            if (kv.second.spoke || now - kv.second.connectedAt < kStalledMs) continue;
            const uint8_t wcid = kv.first;
            const Mac mac = kv.second.addr;
            const bool held = clients_.size() == 1 && HoldsFrames();  // it takes 100 ms, which others' inputs would feel
            ++stalls_;
            printf("  %s STALLED: %s associated %d s ago and has sent nothing since%s; dropping it so that it can "
                   "connect again\n", Now().c_str(), MacText(mac.data()).c_str(), int(kStalledMs / 1000),
                   held ? ", and received frames are waiting in the chip" : "");
            RemoveClient(wcid);
            Disassociate(mac.data());
            if (clients_.empty() && stallRestart_ && (held || stalls_ >= 2)) radioStalled_ = true;
            return;  // clients_ has changed; any other waits for the next round
        }
    }

    // Whether received frames stay in the chip: its page counts, as StopMac
    // reads them, not empty once in 100 ms.
    bool HoldsFrames() {
        for (int i = 0; i < 20; ++i) {
            uint32_t a = 0, b = 0, c = 0;
            if (!d_.Read(0x0430, &a) || !d_.Read(0x0a30, &b) || !d_.Read(0x0a34, &c)) return false;
            if (!(a & 0x00ff0000) && !b && !c) return false;
            Sleep(5);
        }
        return true;
    }

    // Every 5 s: frames whose sender is a group address, which no real sender
    // has, mean the chip is passing on nonsense. On 2026-12-14, after a stop
    // and start, it delivered over 1,000 frames a second of it, about half with
    // such a sender, and no controller could connect while the driver looked
    // ready. A working radio has none.
    void NonsenseCheck(ULONGLONG now) {
        if (!nonsenseCheckAt_) nonsenseCheckAt_ = now + kNonsenseWindowMs;
        if (now < nonsenseCheckAt_) return;
        if (nonsenseNow_ >= kNonsenseLimit && !radioBroken_) {
            radioBroken_ = true;
            printf("  %s RADIO: the adapter is passing on nonsense (%d impossible frames in %d s), so no controller "
                   "can connect. Starting the driver again resets it.\n",
                   Now().c_str(), nonsenseNow_, int(kNonsenseWindowMs / 1000));
        }
        nonsenseNow_ = 0;
        nonsenseCheckAt_ = now + kNonsenseWindowMs;
    }

    // A radio that receives nothing at all. On 2026-12-14 the chip twice went
    // deaf after the driver stopped: not a frame in 40 s with a controller
    // searching nearby. Only unplugging the adapter helped then; resetting its
    // MCU or loading its firmware again did not. But silence alone proves
    // nothing: on 2026-12-28 a working radio on channel 165 had 160 such gaps in
    // a night. So this only says so, once until a controller has connected, and
    // only while none is.
    void HearingCheck(ULONGLONG now) {
        if (!heardAt_) heardAt_ = now;  // the first check counts from the start
        if (deaf_ || !clients_.empty() || now - heardAt_ < kDeafMs) return;
        deaf_ = true;
        if (toldDeaf_) return;
        toldDeaf_ = true;
        printf("  %s RADIO: nothing received in %d s, which is normal on a quiet channel (said once until a "
               "controller connects)\n", Now().c_str(), int(kDeafMs / 1000));
    }

    void Heard() {
        heardAt_ = GetTickCount64();
        deaf_ = false;
    }

    // Idle power-off (see kKeepAwakeMs): every minute, "full power" keeps the
    // controller's own timer from running out; past its settings' time
    // unused, the driver turns it off.
    void IdleCheck(uint8_t wcid, Client& c, ULONGLONG now) {
        if (!c.identified || c.idleOff) return;
        const unsigned minutes = SettingsFor(c.addr).idleOffMinutes;
        if (minutes && now >= c.activeAt && now - c.activeAt >= minutes * 60000ULL) {
            c.idleOff = true;
            const uint8_t off = kGipPowerOff;
            bool ok = SendGip(wcid, c, kGipPower, kGipOptInternal, &off, 1);
            printf("  %s unused for %u min: power off -> wcid %u: %s\n", Now().c_str(), minutes, wcid,
                   ok ? "sent" : Err().c_str());
            return;
        }
        if (now - c.keptAwakeAt < kKeepAwakeMs) return;
        c.keptAwakeAt = now;
        const uint8_t full = kGipPowerFull;
        bool ok = SendGip(wcid, c, kGipPower, kGipOptInternal, &full, 1);
        if (++c.keptAwake == 1 || !ok)  // the first, then only failures
            printf("  %s -> keep awake (full power, every %d s) -> wcid %u: %s\n", Now().c_str(),
                   int(kKeepAwakeMs / 1000), wcid, ok ? "sent" : Err().c_str());
    }

    // Use, for the idle power-off: the time it counts from starts again.
    void Used(Client& c) {
        c.activeAt = GetTickCount64();
        if (c.idleOff) printf("  %s used again after the idle power off\n", Now().c_str());
        c.idleOff = false;
    }

    // gipui (GameWatch): whether no game is using the controllers. While none
    // is, controllers whose settings allow it work the desktop.
    void SetDesktop(bool on) {
        if (on == desktop_) return;
        desktop_ = on;
        printf("  %s desktop controls %s\n", Now().c_str(),
               on ? "on: no game is using the controllers" : "off: a game is using the controllers");
        for (auto& kv : clients_) DesktopButtons(kv.second);  // lets go of anything held
    }

    bool DesktopActive(const Client& c) { return desktop_ && c.identified && SettingsFor(c.addr).desktop; }

    // Desktop clicks from the latest input: RT or A is the left button, LT or
    // X the right. Windows hears only changes, and every button is let go
    // once desktop controls end for this controller (or with `allowed` false,
    // as it leaves).
    void DesktopButtons(Client& c, bool allowed = true) {
        const uint16_t b = gip::Rd16(c.input), lt = gip::Rd16(c.input + 2), rt = gip::Rd16(c.input + 4);
        c.ltClick = lt >= (c.ltClick ? kClickRelease : kClickPress);
        c.rtClick = rt >= (c.rtClick ? kClickRelease : kClickPress);
        const bool on = allowed && DesktopActive(c);
        const bool left = on && ((b & kGipButtonA) || c.rtClick), right = on && ((b & kGipButtonX) || c.ltClick);
        if (left != c.leftDown) pointer_->Button(false, left);
        if (right != c.rightDown) pointer_->Button(true, right);
        c.leftDown = left;
        c.rightDown = right;
    }

    // Moves the pointer and scrolls for the time since they last went (at
    // most 50 ms, as after a pause the sticks' positions are old news),
    // keeping fractions of a pixel and of a notch for next time. A scroll
    // starts with a notch at once, so a short push always scrolls.
    void DesktopPointer(Client& c, LONGLONG nowQpc) {
        double vx = 0, vy = 0, vs = 0;
        if (DesktopActive(c)) {
            const ControllerSettings& s = SettingsFor(c.addr);
            PointerVelocity(int16_t(gip::Rd16(c.input + 10)), int16_t(gip::Rd16(c.input + 12)), s.pointerSpeed,
                            s.stickInner[1], &vx, &vy);
            vs = ScrollRate(int16_t(gip::Rd16(c.input + 8)), s.stickInner[0]);
        }
        if (!vx && !vy && !vs) {
            c.pointerQpc = 0;
            c.pointerX = c.pointerY = c.scroll = 0;
            c.scrollDir = 0;
            return;
        }
        const double dt = c.pointerQpc ? std::min(QpcToUs(nowQpc - c.pointerQpc) / 1e6, 0.05) : kPointerTickMs / 1000.0;
        c.pointerQpc = nowQpc;
        c.pointerX += vx * dt;
        c.pointerY += vy * dt;
        const int dx = int(c.pointerX), dy = int(c.pointerY);  // whole pixels, towards zero
        c.pointerX -= dx;
        c.pointerY -= dy;
        if (dx || dy) pointer_->Move(dx, dy);
        const int dir = vs > 0 ? 1 : vs < 0 ? -1 : 0;
        if (dir != c.scrollDir) {  // starts, stops or turns round
            c.scrollDir = dir;
            c.scroll = dir;
        } else {
            c.scroll += vs * dt;
        }
        const int notches = int(c.scroll);
        c.scroll -= notches;
        if (notches) pointer_->Wheel(notches);
    }

    // The driver's loop comes round every kPointerTickMs while a pointer moves
    // or the wheel turns.
    bool PointerPending() const {
        for (const auto& kv : clients_)
            if (kv.second.pointerQpc) return true;
        return false;
    }

    // xone_dongle_process_message
    void HandleMessage(const uint8_t* p, size_t n) {
        if (n < 8) return;
        uint32_t info = gip::Rd32(p);
        uint32_t port = (info >> 27) & 0x7, seq = (info >> 16) & 0xF, evt = (info >> 20) & 0xF;
        if (seq == 0x01) return;  // command response
        const uint8_t* body = p + 4;
        size_t len = n - 8;  // minus header and trailer
        if (port == kPortWlan) return HandleWlan(body, len);
        if (port != kPortCpuRx) return;
        switch (evt) {
        case kEvtButton:
            printf("  %s EVENT: pair button pressed%s\n", Now().c_str(), pairing_ ? " (pairing is already on)" : "");
            TogglePairing(true);
            return;
        case kEvtPacketRx:
            return HandleWlan(body, len);
        case kEvtClientLost:
            if (len < 1) return;
            if (!clients_.count(body[0])) {  // e.g. a slot Microsoft's driver used before the warm start
                ++lostEmpty_;
                return;
            }
            printf("  %s EVENT: client lost (wcid %u)\n", Now().c_str(), body[0]);
            RemoveClient(body[0]);
            return;
        default:
            if (++otherEvents_[evt] <= 3)
                printf("  %s EVENT: type 0x%02X %s (%zu bytes): %s\n", Now().c_str(), evt,
                       evt == kEvtChannels ? "CHANNELS" : evt == kEvtCoredump ? "COREDUMP (firmware crash)"
                       : evt == kEvtSwitchDone ? "SWITCH DONE (a timed channel switch)" : "",
                       len, Hex(body, len > 32 ? 32 : len).c_str());
        }
    }

    // GIP power off (mode 0x04) to every controller; they disconnect on their own.
    int PowerOffClients() {
        int sent = 0;
        for (auto& kv : clients_) {
            const uint8_t off = kGipPowerOff;
            bool ok = SendGip(kv.first, kv.second, kGipPower, kGipOptInternal, &off, 1);
            printf("  %s power off -> wcid %u: %s\n", Now().c_str(), kv.first, ok ? "sent" : Err().c_str());
            sent += ok;
        }
        return sent;
    }

    bool HasClients() const { return !clients_.empty(); }

    // The radio stops sending and receiving, and what it has received reaches
    // us, before the USB reads stop: Linux mt76x2u_mac_stop. Without this, with
    // the reads stopped while a controller still sent, the chip's next start
    // received only nonsense, or nothing, and twice nothing short of
    // unplugging it helped (2026-12-14). The USB readers must still be running.
    void StopMac() {
        const ULONGLONG t0 = GetTickCount64();
        auto waitFor = [this](uint32_t reg, uint32_t mask, int ms) {
            uint32_t v = 0;
            for (ULONGLONG end = GetTickCount64() + ULONGLONG(ms);;) {
                if (d_.Read(reg, &v) && !(v & mask)) return true;
                if (GetTickCount64() >= end) return false;
                Sleep(1);
            }
        };
        uint32_t rts = 0, v = 0;
        d_.Read(kTxRtsCfg, &rts);
        d_.Write(kTxRtsCfg, rts & ~0xFFu);  // no more retries of frames to a controller that is gone
        if (d_.Read(kTxopCtrlCfg, &v)) d_.Write(kTxopCtrlCfg, v & ~(1u << 20));
        if (d_.Read(kTxopHldrEt, &v)) d_.Write(kTxopHldrEt, v & ~(1u << 1));
        const bool txDma = waitFor(kUsbU3DmaCfg | kTypeCfg, kUsbDmaTxBusy, 200);
        for (ULONGLONG end = GetTickCount64() + 100; GetTickCount64() < end; Sleep(1)) {  // frames still queued to send
            uint32_t a = 1, b = 1, c = 1;
            if (d_.Read(0x0438, &a) && d_.Read(0x0a30, &b) && d_.Read(0x0a34, &c) && !a && !(b & 0xff) && !(c & 0xff00ff00))
                break;
        }
        if (d_.Read(kMacSysCtrl, &v)) d_.Write(kMacSysCtrl, v & ~(kMacSysEnableRx | kMacSysEnableTx));
        bool macIdle = false;
        for (ULONGLONG end = GetTickCount64() + 100; !macIdle && GetTickCount64() < end;) {
            uint32_t status = 0, ibi = 0;
            macIdle = d_.Read(kMacStatus, &status) && !(status & kMacStatusTx) && d_.Read(kBbpIbiBase + (12 << 2), &ibi) &&
                      !ibi;
            if (!macIdle) Sleep(1);
        }
        if (!macIdle) {  // as Linux does: reset the baseband's receive, then its transmit
            const uint32_t core4 = kBbpCoreBase + (4 << 2);
            for (uint32_t bit : {1u << 1, 1u << 0})
                if (d_.Read(core4, &v)) d_.Write(core4, v | bit) && d_.Write(core4, v & ~bit);
        }
        // The pages of received frames still in the chip: none, ten times in a row.
        // A chip that passes on nonsense never gets there, so 1 s at most.
        bool drained = false;
        for (int quiet = 0; !drained && GetTickCount64() < t0 + 1000;) {
            uint32_t a = 0, b = 0, c = 0;
            const bool empty = d_.Read(0x0430, &a) && d_.Read(0x0a30, &b) && d_.Read(0x0a34, &c) && !(a & 0x00ff0000) &&
                               !b && !c;
            quiet = empty ? quiet + 1 : 0;
            drained = quiet >= 10;
            if (!drained) Sleep(5);
        }
        const bool macRx = waitFor(kMacStatus, kMacStatusRx, 500);
        const bool rxDma = waitFor(kUsbU3DmaCfg | kTypeCfg, kUsbDmaRxBusy, 200);
        d_.Write(kTxRtsCfg, rts);
        const bool clean = txDma && drained && macRx && rxDma;
        printf("  %s radio stopped in %llu ms%s%s%s%s%s%s\n", Now().c_str(), GetTickCount64() - t0,
               clean && macIdle ? "" : ":", txDma ? "" : " transmit DMA still busy;",
               macIdle ? "" : " baseband reset;", drained ? "" : " received frames left in the chip;",
               macRx ? "" : " receiver still busy;", rxDma ? "" : " receive DMA still busy");
    }

    // `stopMac` false is for tests that show what happens without StopMac.
    void Shutdown(bool stopMac = true) {
        capture_.reset();
        if (timerRaised_) {
            timeEndPeriod(1);
            timerRaised_ = false;
        }
        for (auto it = clients_.begin(); it != clients_.end();) RemoveClient((it++)->first);
        for (int i = 0; i < kSlots; ++i) RemoveSlotPad(i);  // reserved pads too
        DropPlaceholders();
        TogglePairing(false);
        d_.SetLed(kLedOff);
        if (stopMac) StopMac();
    }

    // True once if auto-assign changed a slot since the last call (so the UI can save it).
    bool TakeSlotsChanged() {
        bool changed = slotsChanged_;
        slotsChanged_ = false;
        return changed;
    }

    void PrintSummary() const {
        printf("Summary:\n  channel %u\n", channels_[current_].index);
        printf("  clients connected now: %zu; associations accepted: %d, repeated: %d\n", clients_.size(),
               associations_, reassociations_);
        for (const auto& kv : gipCounts_)
            printf("  GIP %-12s (0x%02X) from controllers: %d\n", GipCommandName(kv.first), kv.first, kv.second);
        for (const auto& kv : subCounts_)
            printf("  GIP %-12s (0x%02X) from sub-device %u: %d\n", GipCommandName(kv.first.second), kv.first.second,
                   kv.first.first, kv.second);
        printf("  GIP packets sent to controllers: %d\n", gipSent_);
        if (bridge_) {
            printf("  virtual pads created: %d; game rumble commands forwarded: %d\n", padsCreated_, rumblesForwarded_);
            PrintLatency("input: between a controller's reports while it moves", inputGapsUs_);
            PrintLatency("input: USB read -> virtual pad has it", inputLatencyUs_);
            PrintLatency("  of which SendReport itself", sendReportUs_);
            PrintLatency("rumble: game callback -> sent to the adapter", rumbleLatencyUs_);
        }
        if (auth_ || headphones_)
            printf("  handshakes: %d started, %d finished with the key loaded, %d failed; frames decrypted: %d\n",
                   authStarted_, authOk_, authFailed_, decrypted_);
        if (encrypted_) printf("  encrypted frames not decrypted: %d\n", encrypted_);
        if (slotMismatches_) printf("  data frames whose wcid did not match the sender: %d\n", slotMismatches_);
        printf("  other frames ignored: %d (truncated/loopback: %d, impossible: %d)\n", otherFrames_, truncated_,
               nonsense_);
        if (notConnectedSent_) printf("  controllers told they are not connected: %d times\n", notConnectedSent_);
        if (lostEmpty_) printf("  client-lost reports for slots with no client: %d\n", lostEmpty_);
        if (congestion_)
            printf("  congestion reports from controllers: %d, %d of them over the limit\n", congestion_, congestionOver_);
        if (moveAttempts_)
            printf("  channel moves while running: %d of %d tried, accepted by controllers %d times\n", moves_,
                   moveAttempts_, moveConfirms_);
        for (const auto& kv : otherEvents_) printf("  other events of type 0x%02X: %d\n", kv.first, kv.second);
    }

private:
    static bool Step(const char* what, bool ok) {
        printf("  %-32s %s\n", what, ok ? "ok" : ("FAILED: " + Err()).c_str());
        return ok;
    }

    bool LoadCr(uint32_t mode) {
        uint8_t msg[4] = {uint8_t(mode), 0, 0, 0};
        return d_.SendCommand(kCmdLoadCr, msg, sizeof msg);
    }

    bool Calibrate(uint32_t what, uint32_t val) {
        uint32_t p[2] = {what, val};
        return d_.SendCommand(kCmdCalibrationOp, p, sizeof p);
    }

    bool SendMs(uint32_t cmd, const void* data, size_t n) {
        std::vector<uint8_t> p;
        Put32(&p, cmd);
        PutBytes(&p, static_cast<const uint8_t*>(data), n);
        return d_.SendCommand(kCmdInitGainOp, p);
    }

    bool InitRegisters() {
        static const std::pair<uint32_t, uint32_t> kInit[] = {
            {kMacSysCtrl, kMacSysResetBbp | kMacSysResetCsr},
            {kUsbDmaCfg, 0},
            {kMacSysCtrl, 0},
            {kPwrPinCfg, 0},
            {kLdoCtrl1, 0x6b006464},
            {kWpdmaGloCfg, 0x70},
            {kWmmAifsn, 0x2273},
            {kWmmCwmin, 0x2344},
            {kWmmCwmax, 0x34aa},
            {kFceDmaAddr, 0x041200},  // xone writes this one without the CFG flag
            {kTsoCtrl, 0},
            {kPbfSysCtrl, 0x080c00},
            {kPbfTxMaxPcnt, 0x1fbf1f1f},
            {kFcePseCtrl, 0x01},
            {kMacSysCtrl, kMacSysEnableRx | kMacSysEnableTx},
            {kAutoRspCfg, 0x13},
            {kMaxLenCfg, 0x3e3fff},
            {kAmpduMaxLen20M1S, 0xfffc9855},
            {kAmpduMaxLen20M2S, 0xff},
            {kBkoffSlotCfg, 0x0109},
            {kPwrPinCfg, 0},
            {kEdcaCfgBase + 0, 0x064320},
            {kEdcaCfgBase + 4, 0x0a4700},
            {kEdcaCfgBase + 8, 0x043238},
            {kEdcaCfgBase + 12, 0x03212f},
            {kTxPinCfg, 0x150f0f},
            {kTxSwCfg0, 0x101001},
            {kTxSwCfg1, 0x010000},
            {kTxopCtrlCfg, 0x10583f},
            {kTxTimeoutCfg, 0x0a0f90},
            {kTxRetryCfg, 0x47d01f0f},
            {kCckProtCfg, 0x03f40003},
            {kOfdmProtCfg, 0x03f40003},
            {kMm20ProtCfg, 0x01742004},
            {kGf20ProtCfg, 0x01742004},
            {kGf40ProtCfg, 0x03f42084},
            {kExpAckTime, 0x2c00dc},
            {kTxAlcCfg2, 0x22160a00},
            {kTxAlcCfg3, 0x22160a76},
            {kTxAlcCfg0, 0x3f3f1818},
            {kTxAlcCfg4, 0x0606},
            {kPifsTxCfg, 0x060fff},
            {kRxFiltrCfg, kRxFilterNormal},
            {kLegacyBasicRate, 0x017f},
            {kHtBasicRate, 0x8003},
            {kPnPadMode, 0x02},
            {kTxopHldrEt, 0x02},
            {kTxProtCfg6, 0xe3f42004},
            {kTxProtCfg7, 0xe3f42084},
            {kTxProtCfg8, 0xe3f42104},
            {kDacclkEnDlyCfg, 0},
            {kRfPaModeAdj0, 0xee000000},
            {kRfPaModeAdj1, 0xee000000},
            {kTx0RfGainCorr, 0x0f3c3c3c},
            {kTx1RfGainCorr, 0x0f3c3c3c},
            {kPbfCfg, 0x1efebcf5},
            {kPauseEnableControl1, 0x0a},
            {kRfBypass0, 0x7f000000},
            {kRfSetting0, 0x1a800000},
            {kXifsTimeCfg, 0x33a40e0a},
            {kFceL2Stuff, 0x03ff0223},
            {kTxRtsCfg, 0},
            {kBeaconTimeCfg, 0x0640},
            {kExtCcaCfg, 0xf0e4},
            {kChTimeCfg, 0x015f},
        };
        for (const auto& r : kInit)
            if (!d_.Write(r.first, r.second)) return false;
        return true;
    }

    bool ClearRange(uint32_t start, uint32_t len) {
        static const uint8_t kZero[32] = {};
        while (len) {
            uint32_t n = len < 32 ? len : 32;
            if (!d_.WriteBurst(start, kZero, n)) return false;
            start += n;
            len -= n;
        }
        return true;
    }

    // The WCID and shared key tables hold random data after power-up; a stale
    // pairwise key makes the chip drop the controller's plaintext announce.
    bool ClearKeys() {
        for (uint32_t i = 0; i <= kMaxClients; ++i)
            if (!ClearRange(kWcidAttrBase + i * 4, 4) || !ClearRange(kWcidIvBase + i * 8, 8) ||
                !ClearRange(kWcidKeyBase + i * 32, 32))
                return false;
        return ClearRange(kSkeyBase0, 8 * 4 * 32) && ClearRange(kSkeyBase1, 8 * 4 * 32) &&
               ClearRange(kSkeyModeBase0, 4 * 4) && ClearRange(kSkeyModeBase1, 4 * 4);
    }

    bool CalibrateCrystal() {
        uint8_t trim[4] = {};
        if (!d_.ReadEfuse(kEeXtalTrim2, trim, 4)) return false;
        uint16_t val = uint16_t((trim[3] << 8) | trim[2]);
        int8_t offset = int8_t(val & 0x7F);
        if ((val & 0xff) == 0xff)
            offset = 0;
        else if (val & 0x80)
            offset = int8_t(-offset);
        val >>= 8;
        if (!val || val == 0xff) {
            if (!d_.ReadEfuse(kEeXtalTrim1, trim, 4)) return false;
            val = uint16_t(((trim[3] << 8) | trim[2]) & 0xff);
            if (!val || val == 0xff) val = 0x14;
        }
        val = uint16_t((val & 0x7F) + offset);
        uint32_t ctrl = 0;
        return d_.Read(kXoCtrl5 | kTypeCfg, &ctrl) &&
               d_.Write(kXoCtrl5 | kTypeCfg, (ctrl & ~kXoCtrl5C2Val) | (uint32_t(val) << 8)) &&
               d_.Write(kXoCtrl6 | kTypeCfg, kXoCtrl6C2Ctrl) && d_.Write(kCmbCtrl, 0x0091a7ff);
    }

    bool InitAddress() {
        if (!d_.ReadEfuse(kEeMacAddr, addr_.data(), 6)) return false;
        if (addr_[0] != 0x62) {  // controllers only connect to 62:45:bx:xx:xx:xx
            addr_[0] = 0x62;
            addr_[1] = 0x45;
            addr_[2] = 0xbd;
        }
        printf("  %-32s %s\n", "address", MacText(addr_.data()).c_str());
        return d_.WriteBurst(kMacAddrDw0, addr_.data(), 6) && d_.WriteBurst(kMacBssidDw0, addr_.data(), 6) &&
               SendMs(kMsSetMacAddress, addr_.data(), 6);
    }

    bool SetIdleTime() {
        uint32_t t = 64;  // keeps idle controllers from disconnecting
        return SendMs(kMsSetIdleTime, &t, sizeof t);
    }

    bool CalibrateRadio() {
        return d_.Write(kBbpAgcBase + (8 << 2), 0x18365efa) && d_.Write(kBbpAgcBase + (9 << 2), 0x18365efa) &&
               d_.Write(kMacSysCtrl, 0) && d_.Write(kRfBypass0, 0) && d_.Write(kRfSetting0, 0) &&
               Calibrate(kCalTempSensor, 0) && Calibrate(kCalRxdcoc, 1) && Calibrate(kCalRc, 0) &&
               d_.Write(kMacSysCtrl, kMacSysEnableRx | kMacSysEnableTx);
    }

    // With delayUs, the firmware switches that long after tsfNow (the beacon clock's low 32 bits), as
    // Microsoft's rlmSwitchChannelOperation_FwOffload asks it to; xone leaves bytes 6-15 empty.
    bool SwitchChannel(const Channel& c, uint32_t tsfNow = 0, uint32_t delayUs = 0) {
        uint8_t msg[20] = {};
        msg[0] = c.index;
        msg[4] = 0x01;  // TX and RX stream 1 (le16 0x0101)
        msg[5] = 0x01;
        if (delayUs) {
            msg[7] = 0x02;  // timed switch
            for (int i = 0; i < 4; ++i) msg[8 + i] = uint8_t(tsfNow >> (8 * i));
            for (int i = 0; i < 4; ++i) msg[12 + i] = uint8_t(delayUs >> (8 * i));
        }
        msg[16] = c.bandwidth;
        msg[17] = c.power;
        msg[18] = uint8_t(c.scan ? 1 : 0);
        return d_.SendCommand(kCmdSwitchChannelOp, msg, sizeof msg);
    }

    bool ChannelPower(Channel* c) {
        uint16_t addr = kEeTxPower2G;
        int idx = 4;
        if (c->bandwidth != 0) {
            addr = uint16_t(kEeTxPower5G + c->group * kTxPowerGroupSize5G);
            idx = 5;
        }
        uint8_t entry[8] = {};
        if (!d_.ReadEfuse(addr, entry, sizeof entry)) return false;
        uint8_t target = entry[idx], offset = entry[idx + c->band];
        if (offset & 0x80)
            c->power = uint8_t((offset & 0x40) ? target + (offset & 0x3F) : target - (offset & 0x3F));
        else
            c->power = target;
        return true;
    }

    // The channel's busy share over kBusyDwellMs, in percent: see kChBusy.
    bool MeasureBusy(const Channel& c, double* pct) {
        Channel m = c;
        m.scan = false;
        uint32_t busy = 0, idle = 0;
        if (!SwitchChannel(m)) return false;
        Sleep(20);
        if (!d_.Read(kChBusy, &busy) || !d_.Read(kChIdle, &idle)) return false;  // reading clears them
        Sleep(kBusyDwellMs);
        if (!d_.Read(kChBusy, &busy) || !d_.Read(kChIdle, &idle) || busy + idle == 0) return false;
        *pct = 100.0 * busy / (double(busy) + double(idle));
        return true;
    }

    bool InitChannels() {
        if (!d_.Write(kRxFiltrCfg, kRxFilterPairing)) return false;
        memcpy(channels_, kChannels, sizeof channels_);
        current_ = -1;
        int pow = 0;
        printf("  %-32s", "channel power:");
        for (int i = 0; i < kNumChannels; ++i) {
            if (!ChannelPower(&channels_[i]) || !SwitchChannel(channels_[i])) return false;
            printf(" %u=%u", channels_[i].index, channels_[i].power);
            if (channels_[i].power > pow) {  // the first channel with the highest power
                current_ = i;
                pow = channels_[i].power;
            }
        }
        printf("\n");
        if (current_ < 0) current_ = kNumChannels - 1;
        pick_ = current_;
        savedChannel_ = LoadSavedChannel();
        for (int i = 0; i < kNumChannels; ++i)
            if (savedChannel_ && channels_[i].index == savedChannel_) current_ = i;
        if (!d_.Write(kRxFiltrCfg, kRxFilterNormal)) return false;
        return TuneTo(current_);
    }

    // xone's last steps of xone_mt76_init_channels: settle on channel i and tell the firmware the
    // candidates: 1, that channel, then the other 11.
    bool TuneTo(int i) {
        current_ = i;
        Channel& c = channels_[i];
        c.scan = true;
        if (!SwitchChannel(c) || !d_.SetPowerMode(kRadioOff)) return false;
        Sleep(50);
        if (!d_.SetPowerMode(kRadioOn)) return false;
        c.scan = false;
        if (!SwitchChannel(c)) return false;
        std::vector<uint8_t> p;
        Put32(&p, 1);
        Put32(&p, c.index);
        Put32(&p, uint32_t(kNumChannels - 1));
        for (int k = 0; k < kNumChannels; ++k)
            if (channels_[k].index != c.index) Put32(&p, channels_[k].index);
        return SendMs(kMsSetChanCandidates, p.data(), p.size());
    }

    // Last step of the start: how busy the 5 GHz channels are, and the remembered one if it is a
    // 2.4 GHz one; then stay or move (ChooseChannel). Measured only once the radio is fully up: during
    // InitChannels the readings jumped to 4-20% on channels that read 0.1% just after. Done before the
    // beacon instead, the controller associated every 4.6 s and never sent a GIP packet (2026-12-14).
    bool SurveyChannels() {
        int remembered = -1;
        for (int i = 0; i < kNumChannels; ++i)
            if (savedChannel_ && channels_[i].index == savedChannel_) remembered = i;
        double busy[kNumChannels];
        printf("  %-32s", "channel busy:");
        for (int i = 0; i < kNumChannels; ++i) {
            busy[i] = -1;
            if (channels_[i].bandwidth == 0 && i != remembered) continue;
            if (MeasureBusy(channels_[i], &busy[i]))
                printf(" %u=%.1f%%", channels_[i].index, busy[i]);
            else
                printf(" %u=?", channels_[i].index);
        }
        printf("\n");
        memcpy(surveyBusy_, busy, sizeof surveyBusy_);
        lastMove_ = GetTickCount64();
        const int choice = ChooseChannel(channels_, busy, kNumChannels, remembered);
        const int next = choice >= 0 ? choice : pick_;
        const char* why = choice < 0 ? "the chip's own pick"
                          : choice == remembered ? "where a controller last connected"
                          : remembered < 0 ? "the quietest"
                                           : "the quietest; controllers follow it there in a few seconds";
        printf("  %-32s %u (%s)\n", "chosen channel", channels_[next].index, why);
        if (remembered >= 0 && next != remembered)
            printf("  %-32s %u, where a controller last connected, is %.1f%% busy\n", "", channels_[remembered].index,
                   busy[remembered]);
        if (!TuneTo(next)) return false;  // also when staying: the survey left the radio elsewhere
        // The beacon was written before the survey and named the channel before
        // it: on 2026-12-28 the radio was on 149 and its beacon said 165.
        return WriteBeacon(pairing_);
    }

    bool SetWowTraffic(uint32_t traffic) {
        std::vector<uint8_t> p;
        Put32(&p, kWowTraffic);
        Put8(&p, uint8_t(traffic));
        return d_.SendCommand(kCmdWowFeature, p);
    }

    bool SetWowEnable(bool enable) {
        std::vector<uint8_t> p;
        Put32(&p, kWowEnable);
        Put8(&p, uint8_t(enable ? 1 : 0));
        Put8(&p, channels_[current_].index);
        return d_.SendCommand(kCmdWowFeature, p);
    }

    // The beacon advertises the adapter; its vendor element carries the pairing flag and channel.
    bool WriteBeacon(bool pair) {
        static const uint8_t kBroadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        std::vector<uint8_t> frame;
        PutHeader(&frame, kFcBeacon, kBroadcast, addr_.data(), addr_.data());
        Put32(&frame, 0);  // timestamp (filled in by the chip)
        Put32(&frame, 0);
        Put16(&frame, 100);     // beacon interval
        Put16(&frame, 0xc631);  // capability info, as Microsoft's driver sends it
        const uint8_t ie[20] = {0x00, 0x00, 0xdd, 0x10, 0x00, 0x50, 0xf2, 0x11, 0x01, 0x10, uint8_t(pair ? 1 : 0),
                                0xa5, 0x30, 0x99, channels_[current_].index, 0x00, 0x00, 0x00, 0x00, 0x00};
        PutBytes(&frame, ie, sizeof ie);
        std::vector<uint8_t> b;
        PutTxwi(&b, kTxwiFlagsTs, kTxwiAckNseq, 0, uint16_t(frame.size()));
        PutBytes(&b, frame.data(), frame.size());
        return d_.WriteBurst(kBeaconBase, b.data(), b.size());
    }

    bool SetPairing(bool enable) {
        return d_.Write(kRxFiltrCfg, enable ? kRxFilterPairing : kRxFilterNormal) && WriteBeacon(enable) &&
               d_.Write(kBeaconTimeCfg, kBeaconTimeOn);
    }

    bool SendWlan(const std::vector<uint8_t>& frame) {
        std::vector<uint8_t> p;
        PutTxwi(&p, kTxwiFlagsMpduDensity4, kTxwiAckReq, 0xff, uint16_t(frame.size()));
        PutBytes(&p, frame.data(), frame.size());
        return d_.SendMessage(kTxdWlanFrame, p.data(), p.size());
    }

    // xone_dongle_add_client + xone_mt76_associate_client
    void AddClient(const uint8_t* addr) {
        Mac mac;
        memcpy(mac.data(), addr, 6);
        // A controller that asks again did not get our answer, or started over. xone
        // ignores the repeat; we answer again on the same slot, with a fresh session.
        int wcid = 0;
        for (const auto& kv : clients_)
            if (kv.second.addr == mac) wcid = kv.first;
        bool again = wcid != 0;
        if (again && ++reassociations_ > 20) return;  // do not answer a storm forever
        for (int i = 1; i <= kMaxClients && !wcid; ++i)
            if (!clients_.count(uint8_t(i))) wcid = i;
        if (!wcid) {
            printf("  %s no free client slot for %s\n", Now().c_str(), MacText(addr).c_str());
            return;
        }
        if (again) printf("  %s %s asked to associate again; answering again\n", Now().c_str(), MacText(addr).c_str());
        std::vector<uint8_t> resp;
        PutHeader(&resp, kFcAssocResp, addr, addr_.data(), addr_.data());
        Put16(&resp, 0);       // capability info
        Put16(&resp, 0x0110);  // status code, as Microsoft's driver sends it
        Put16(&resp, 0x0f00);  // association ID
        for (int i = 0; i < 8; ++i) Put8(&resp, 0);
        const uint8_t add[8] = {uint8_t(wcid - 1), 0x00, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00};
        bool ok = d_.WriteBurst(kWcidAddrBase + uint32_t(wcid) * 8, addr, 6) && SendMs(kMsAddClient, add, sizeof add) &&
                  SendWlan(resp) && (pairing_ || d_.SetLed(kLedOn));
        printf("  %s ASSOCIATION from %s -> wcid %d, channel %u: %s\n", Now().c_str(), MacText(addr).c_str(), wcid,
               channels_[current_].index, ok ? "accepted" : ("FAILED: " + Err()).c_str());
        if (!ok) return;
        if (channels_[current_].index != savedChannel_) {  // where it comes back next time
            savedChannel_ = channels_[current_].index;
            printf("  %s channel %u %s\n", Now().c_str(), savedChannel_,
                   SaveChannel(savedChannel_) ? "remembered for the next start" : "could not be saved for the next start");
        }
        if (again) {
            DetachClient(uint8_t(wcid), clients_[uint8_t(wcid)]);  // the fresh session attaches again
            // The fresh session starts unencrypted: a session key left in the
            // chip would make it drop the controller's plaintext packets.
            static const uint8_t kZero[16] = {};
            d_.WriteBurst(kWcidIvBase + uint32_t(wcid) * 8, kZero, 8);
            d_.WriteBurst(kWcidAttrBase + uint32_t(wcid) * 4, kZero, 4);
            d_.WriteBurst(kWcidKeyBase + uint32_t(wcid) * 32, kZero, 16);
        }
        Client c;
        c.addr = mac;
        c.connectedAt = c.activeAt = c.keptAwakeAt = GetTickCount64();
        clients_[uint8_t(wcid)] = c;
        if (!again) ++associations_;
        toldDeaf_ = false;
    }

    // A connected controller reports that it waits too long for the air to clear (kClientContentionDelay):
    // three delays, each followed by its limit. Seen in bursts on a channel shared with Wi-Fi.
    void CongestionReport(const uint8_t* addr, const uint8_t* p) {
        uint16_t delay[3], limit[3];
        bool over = false;
        for (int i = 0; i < 3; ++i) {
            delay[i] = gip::Rd16(p + 4 * i);
            limit[i] = gip::Rd16(p + 4 * i + 2);
            over |= limit[i] && delay[i] >= limit[i];
        }
        ++congestion_;
        if (over) ++congestionOver_;
        printf("  %s CONGESTION reported by %s: contention delays %u/%u %u/%u %u/%u%s\n", Now().c_str(),
               MacText(addr).c_str(), delay[0], limit[0], delay[1], limit[1], delay[2], limit[2],
               over ? ", over the limit" : "");
        if (!over) return;
        const ULONGLONG now = GetTickCount64();
        overReports_.push_back(now);
        while (!overReports_.empty() && now - overReports_.front() >= kCongestionWindowMs) overReports_.pop_front();
        if (!TimeToMove(overReports_, now, lastMove_)) return;
        const int to = ChooseMoveTarget(channels_, surveyBusy_, leftAt_, kNumChannels, current_, now);
        if (to >= 0) MoveChannel(to, std::to_string(overReports_.size()) + " congestion reports in 30 s");
    }

    // The beacon clock (TSF), read low, high, low again in case the low half wrapped in between.
    bool ReadTsf(uint64_t* tsf) {
        uint32_t lo1 = 0, hi1 = 0, lo2 = 0, hi2 = 0;
        if (!d_.Read(kTsfLow, &lo1) || !d_.Read(kTsfHigh, &hi1) || !d_.Read(kTsfLow, &lo2) || !d_.Read(kTsfHigh, &hi2))
            return false;
        *tsf = hi1 == hi2 || lo2 < lo1 ? (uint64_t(hi2) << 32) | lo2 : (uint64_t(hi1) << 32) | lo1;
        return true;
    }

    // Moves the radio with the controllers connected: CHANGE_CHAN_REQ to each, then the firmware's timed
    // switch to the same clock time, kMoveDelayUs ahead. The beacon follows in Tick. A controller that
    // misses it loses the adapter and finds it on the new channel in about 7 s.
    bool MoveChannel(int to, const std::string& why) {
        const ULONGLONG now = GetTickCount64();
        ++moveAttempts_;
        lastMove_ = now;  // a failed attempt waits too
        overReports_.clear();
        const int from = current_;
        uint64_t tsf = 0;
        if (!ReadTsf(&tsf)) {
            printf("  %s MOVE from channel %u to %u (%s) FAILED: the clock could not be read: %s\n", Now().c_str(),
                   channels_[from].index, channels_[to].index, why.c_str(), Err().c_str());
            return false;
        }
        const uint64_t at = tsf + kMoveDelayUs;
        printf("  %s MOVING from channel %u to %u (%s): everyone switches in %u ms\n", Now().c_str(),
               channels_[from].index, channels_[to].index, why.c_str(), kMoveDelayUs / 1000);
        for (auto& kv : clients_)
            if (!SendChangeChannel(kv.first, kv.second, tsf, channels_[to].index, at))
                printf("  %s   telling wcid %u FAILED: %s\n", Now().c_str(), kv.first, Err().c_str());
        uint64_t later = 0;
        Channel c = channels_[to];
        c.scan = false;
        if (!ReadTsf(&later) || at <= later || !SwitchChannel(c, uint32_t(later), uint32_t(at - later))) {
            printf("  %s   switching the radio FAILED: %s\n", Now().c_str(), Err().c_str());
            return false;
        }
        current_ = to;
        leftAt_[from] = now;
        beaconDue_ = now + kMoveDelayUs / 1000 + 100;
        ++moves_;
        return true;
    }

    bool SendChangeChannel(uint8_t wcid, Client& c, uint64_t now, uint8_t channel, uint64_t at) {
        uint8_t body[18] = {};
        for (int i = 0; i < 8; ++i) body[i] = uint8_t(now >> (8 * i));
        body[8] = channel;
        for (int i = 0; i < 8; ++i) body[9 + i] = uint8_t(at >> (8 * i));
        std::vector<uint8_t> p;
        const uint8_t info[8] = {0x00, 0x00, 0x00, uint8_t(wcid - 1), 0x00, 0x00, 0x00, 0x00};
        PutBytes(&p, info, sizeof info);
        PutTxwi(&p, kTxwiFlagsMpduDensity4, kTxwiAckReq, uint8_t(wcid - 1), uint16_t(24 + 2 + sizeof body));
        PutHeader(&p, kFcReserved, c.addr.data(), addr_.data(), addr_.data());
        Put8(&p, kWlanReserved);
        Put8(&p, kClientChangeChanReq);
        PutBytes(&p, body, sizeof body);
        return d_.SendCommand(0, p);
    }

    // CHANGE_CHAN_RESP: the controller accepts the move (status 0) to the channel named. It answers at
    // once, before the switch; the chip's event 0x0F marks the switch itself.
    void MoveConfirmed(const uint8_t* addr, const uint8_t* body, size_t len) {
        const uint8_t status = body[2], channel = body[3];
        const bool ok = status == 0 && channel == channels_[current_].index;
        printf("  %s channel move %s by %s: channel %u, status %u\n", Now().c_str(), ok ? "accepted" : "NOT accepted",
               MacText(addr).c_str(), channel, status);
        (void)len;
        if (!ok) return;
        ++moveConfirms_;
        if (savedChannel_ != channel) {
            savedChannel_ = channel;
            printf("  %s channel %u %s\n", Now().c_str(), channel,
                   SaveChannel(channel) ? "remembered for the next start" : "could not be saved for the next start");
        }
    }

    bool IsClient(const uint8_t* addr) const {
        for (const auto& kv : clients_)
            if (!memcmp(kv.second.addr.data(), addr, 6)) return true;
        return false;
    }

    // Data from a controller that has no slot here: one that was connected
    // when the driver last stopped without turning it off. The chip still
    // acknowledges its frames, so it never notices on its own and never asks
    // to connect again (2026-12-14). A disassociation, with 802.11's reason 7
    // ("class 3 frame received from nonassociated station"), sends it back to
    // associating. Once a second at most for each controller.
    void NotConnected(const uint8_t* addr) {
        ++otherFrames_;
        Mac mac;
        memcpy(mac.data(), addr, 6);
        const ULONGLONG now = GetTickCount64();
        ULONGLONG& last = toldNotConnected_[mac];
        if (last && now - last < 1000) return;
        last = now;
        const bool ok = Disassociate(addr);
        if (++notConnectedSent_ <= 5 || notConnectedSent_ % 30 == 0)
            printf("  %s data from %s, which is not connected: %s (%d so far)\n", Now().c_str(), MacText(addr).c_str(),
                   ok ? "told it so (disassociation)" : ("telling it so FAILED: " + Err()).c_str(), notConnectedSent_);
    }

    // xone_dongle_remove_client + xone_mt76_remove_client
    void RemoveClient(uint8_t wcid) {
        auto it = clients_.find(wcid);
        if (it == clients_.end()) return;
        printf("  %s client %s (wcid %u) removed\n", Now().c_str(), MacText(it->second.addr.data()).c_str(), wcid);
        DesktopButtons(it->second, false);  // any button it holds down on the desktop is let go
        DetachClient(wcid, it->second);
        batteries_.Left(it->second.addr, GetTickCount64());
        clients_.erase(it);
        static const uint8_t kZero[32] = {};
        const uint8_t data[4] = {uint8_t(wcid - 1), 0, 0, 0};
        if (!SendMs(kMsRemoveClient, data, sizeof data) || !d_.WriteBurst(kWcidAddrBase + wcid * 8u, kZero, 6) ||
            !d_.WriteBurst(kWcidIvBase + wcid * 8u, kZero, 8) || !d_.WriteBurst(kWcidAttrBase + wcid * 4u, kZero, 4) ||
            !d_.WriteBurst(kWcidKeyBase + wcid * 32u, kZero, 16))
            printf("  removing it from the chip failed: %s\n", Err().c_str());
        if (clients_.empty() && !pairing_) d_.SetLed(kLedOff);
    }

    // Tells a controller that it is not connected (reason 7: data from a station
    // that is not associated), so that it associates again.
    bool Disassociate(const uint8_t* addr) {
        std::vector<uint8_t> f;
        PutHeader(&f, kFcDisassoc, addr, addr_.data(), addr_.data());
        Put16(&f, 7);
        return SendWlan(f);
    }

    // xone_mt76_pair_client: answer a pairing request, then end pairing.
    void PairClient(const uint8_t* addr) {
        std::vector<uint8_t> f;
        PutHeader(&f, kFcReserved, addr, addr_.data(), addr_.data());
        Put8(&f, kWlanReserved);
        Put8(&f, kClientPairResp);
        const uint8_t data[9] = {0x00, 0x45, 0x55, 0x01, 0x0f, 0x8f, 0xff, 0x87, 0x1f};
        PutBytes(&f, data, sizeof data);
        bool ok = SendWlan(f);
        printf("  %s PAIRING REQUEST from %s: %s\n", Now().c_str(), MacText(addr).c_str(),
               ok ? "answered" : ("FAILED: " + Err()).c_str());
        if (ok) TogglePairing(false);
    }

    // xone_dongle_process_wlan: RXWI, optional 2-byte pad after the header, MPDU length.
    void HandleWlan(const uint8_t* p, size_t n) {
        Heard();
        if (n < kRxwiLen + 2) return;
        uint32_t rxinfo = gip::Rd32(p), ctl = gip::Rd32(p + 4);
        const uint8_t* f = p + kRxwiLen;
        size_t fn = n - kRxwiLen;
        size_t hdrLen = HeaderLength(gip::Rd16(f));
        std::vector<uint8_t> frame;
        if (rxinfo & kRxinfoL2Pad) {
            if (fn < hdrLen + 2) return;
            frame.assign(f, f + hdrLen);
            frame.insert(frame.end(), f + hdrLen + 2, f + fn);
        } else {
            frame.assign(f, f + fn);
        }
        size_t mpduLen = (ctl >> 16) & 0x3FFF;
        if (mpduLen > frame.size()) {  // typically the chip's own beacon coming back
            ++truncated_;
            return;
        }
        frame.resize(mpduLen);
        HandleFrame(frame, hdrLen, uint8_t(ctl & 0xFF), rxinfo);
    }

    // xone_dongle_process_frame
    void HandleFrame(const std::vector<uint8_t>& f, size_t hdrLen, uint8_t wcid, uint32_t rxinfo) {
        if (hdrLen < 24 || f.size() < hdrLen) {
            ++otherFrames_;
            return;
        }
        uint16_t fc = gip::Rd16(f.data());
        const uint8_t* addr1 = f.data() + 4;
        const uint8_t* addr2 = f.data() + 10;
        if (addr2[0] & 0x01) {  // a group address never sends anything: see NonsenseCheck
            ++nonsense_;
            ++nonsenseNow_;
            ++otherFrames_;
            return;
        }
        const uint8_t* body = f.data() + hdrLen;
        size_t bodyLen = f.size() - hdrLen;
        switch (fc & kFcTypeSubtype) {
        case kFcQosData:
            if (!memcmp(addr1, addr_.data(), 6) && !IsClient(addr2)) return NotConnected(addr2);
            return HandleGip(wcid, fc, addr2, body, bodyLen, rxinfo);
        case kFcAssocReq: {
            static const uint8_t kZero[6] = {};
            // Only real unicast senders, and only requests addressed to this adapter.
            if ((addr2[0] & 0x01) || !memcmp(addr2, kZero, 6) || memcmp(addr1, addr_.data(), 6)) {
                ++otherFrames_;
                return;
            }
            return AddClient(addr2);
        }
        case kFcDisassoc:
            for (const auto& kv : clients_)
                if (!memcmp(kv.second.addr.data(), addr2, 6)) {
                    printf("  %s DISASSOCIATION from %s (wcid %u)\n", Now().c_str(), MacText(addr2).c_str(), kv.first);
                    return RemoveClient(kv.first);
                }
            ++otherFrames_;  // not one of ours
            return;
        case kFcReserved:
            if (bodyLen < 2 || body[0] != kWlanReserved) return;
            if (body[1] == kClientPairReq) {
                return PairClient(addr2);
            }
            if (body[1] == kClientEnableEncryption && wcid) return EnableEncryption(wcid);
            if (body[1] == kClientContentionDelay && bodyLen >= kContentionDelayLen) {
                if (IsClient(addr2)) CongestionReport(addr2, body + 2);
                return;
            }
            if (body[1] == kClientChangeChanResp && bodyLen >= 4) {
                if (IsClient(addr2)) MoveConfirmed(addr2, body, bodyLen);
                return;
            }
            printf("  %s client command 0x%02X %s from %s (wcid %u): %s\n", Now().c_str(), body[1],
                   ClientCommandName(body[1]), MacText(addr2).c_str(), wcid,
                   Hex(body, bodyLen > 24 ? 24 : bodyLen).c_str());
            return;
        default:
            ++otherFrames_;
        }
    }

    // -----------------------------------------------------------------------
    // Stage 3: the GIP session with each controller (xone's bus/protocol.c and
    // driver/gamepad.c). No authentication yet.
    // -----------------------------------------------------------------------

    // A GIP packet sent to a controller inside an 802.11 QoS data frame
    // (xone_dongle_prep_packet): 8 bytes of slot info, TXWI, QoS header from
    // the AP, 2 bytes of padding, then the GIP header and payload.
    bool SendGip(uint8_t wcid, Client& c, uint8_t cmd, uint8_t opts, const uint8_t* data, uint32_t len,
                 uint8_t seq = 0) {
        return SendGipAs(wcid, c, c.gipId, c.nextSeq, cmd, opts, data, len, seq);
    }

    // The same, to one of the controller's sub-devices.
    bool SendGipSub(uint8_t wcid, Client& c, uint8_t index, uint8_t cmd, uint8_t opts, const uint8_t* data,
                    uint32_t len, uint8_t seq = 0) {
        return SendGipAs(wcid, c, index, c.subs[index].nextSeq, cmd, opts, data, len, seq);
    }

    // `index` is the expansion index in the header; `nextSeq` is that
    // session's counter, used when `seq` is 0.
    bool SendGipAs(uint8_t wcid, Client& c, uint8_t index, uint8_t& nextSeq, uint8_t cmd, uint8_t opts,
                   const uint8_t* data, uint32_t len, uint8_t seq) {
        if (!seq) {
            seq = nextSeq++;
            if (!nextSeq) nextSeq = 1;  // sequence numbers are never 0
        }
        return SendGipFrame(wcid, c, cmd, uint8_t(opts | index), seq, data, len, 0);
    }

    // One GIP packet in one radio frame. `opts` carries the expansion index.
    // With kGipOptChunk, `chunkOffset` follows the length in the header
    // (gip_encode_header).
    bool SendGipFrame(uint8_t wcid, Client& c, uint8_t cmd, uint8_t opts, uint8_t seq, const uint8_t* data,
                      uint32_t len, uint32_t chunkOffset, uint8_t queue = kQueueData) {
        std::vector<uint8_t> g = {cmd, opts, seq};
        auto putVarint = [&g](uint32_t v) {
            do {
                g.push_back(uint8_t((v & 0x7F) | (v > 0x7F ? 0x80 : 0)));
                v >>= 7;
            } while (v);
        };
        putVarint(len);
        size_t offsetBytes = 0;  // counted as gip_get_actual_header_length counts them
        if (opts & kGipOptChunk)
            for (uint32_t v = chunkOffset; v; v >>= 7) ++offsetBytes;
        if ((g.size() + offsetBytes) % 2) {  // the header length must be even
            g.back() |= 0x80;
            g.push_back(0);
        }
        if (opts & kGipOptChunk) putVarint(chunkOffset);
        if (len) PutBytes(&g, data, len);

        std::vector<uint8_t> p;
        const uint8_t slot[8] = {0x00, 0x00, queue, uint8_t(wcid - 1), 0x00, 0x00, 0x00, 0x00};
        PutBytes(&p, slot, sizeof slot);
        PutTxwi(&p, kTxwiFlagsMpduDensity4, kTxwiAckReq, uint8_t(wcid - 1), uint16_t(kQosHeaderLen + g.size()));
        // Once the controller has switched encryption on, the chip encrypts
        // frames marked protected with the key in its WCID table.
        Put16(&p, kFcQosData | kFcFromDs | (c.encrypted ? kFcProtected : 0));
        Put16(&p, 144);  // duration (µs)
        PutBytes(&p, c.addr.data(), 6);
        PutBytes(&p, addr_.data(), 6);
        PutBytes(&p, addr_.data(), 6);
        Put16(&p, 0);  // sequence control
        Put16(&p, 0);  // QoS control
        Put16(&p, 0);  // padding
        PutBytes(&p, g.data(), g.size());
        ++gipSent_;
        return d_.SendCommand(0, p);
    }

    // gip_send_pkt for a packet longer than kGipMaxPacket: the first chunk
    // carries the total length as its offset and asks for an acknowledgement;
    // each acknowledgement says how much arrived (ContinueChunks).
    bool SendGipChunked(uint8_t wcid, Client& c, uint8_t cmd, uint8_t opts, const uint8_t* data, uint32_t len) {
        uint8_t seq = c.nextSeq++;
        if (!c.nextSeq) c.nextSeq = 1;
        c.outActive = true;
        c.outCmd = cmd;
        c.outOpts = uint8_t(opts | c.gipId | kGipOptChunk);  // later chunks: no ACK or CHUNK_START
        c.outOpts &= uint8_t(~kGipOptAcknowledge);
        c.outSeq = seq;
        c.out.assign(data, data + len);
        return SendGipFrame(wcid, c, cmd, uint8_t(c.outOpts | kGipOptAcknowledge | kGipOptChunkStart), seq, data,
                            kGipMaxPacket, len);
    }

    // gip_send_remaining_chunks and the end of gip_handle_pkt_acknowledge:
    // up to 5 chunks from where the controller got to, the last one asking
    // for an acknowledgement; once all arrived, an empty chunk ends it.
    void ContinueChunks(uint8_t wcid, Client& c, uint32_t received) {
        uint32_t total = uint32_t(c.out.size());
        if (received < total) {
            uint32_t left = total - received;
            for (int i = 0; left && i < 5; ++i) {
                uint32_t n = std::min(left, kGipMaxPacket);
                uint8_t opts = uint8_t(c.outOpts | (left <= kGipMaxPacket ? kGipOptAcknowledge : 0));
                uint32_t offset = total - left;
                SendGipFrame(wcid, c, c.outCmd, opts, c.outSeq, c.out.data() + offset, n, offset);
                left -= n;
            }
            return;
        }
        SendGipFrame(wcid, c, c.outCmd, c.outOpts, c.outSeq, nullptr, 0, total);
        c.outActive = false;
        c.out.clear();
    }

    // gip_handle_pkt_acknowledge: unknown, command, options, length (2),
    // padding (2), remaining (2).
    void HandleAcknowledge(uint8_t wcid, Client& c, const uint8_t* d, uint32_t len) {
        if (len != 9 || !c.outActive || d[1] != c.outCmd) return;
        ContinueChunks(wcid, c, gip::Rd16(d + 3));
    }

    // A GIP authenticate packet, chunked when it is long.
    bool SendAuthenticate(uint8_t wcid, Client& c, const std::vector<uint8_t>& p, bool ack) {
        uint8_t opts = uint8_t(kGipOptInternal | (ack ? kGipOptAcknowledge : 0));
        if (p.size() <= kGipMaxPacket) return SendGip(wcid, c, kGipAuthenticate, opts, p.data(), uint32_t(p.size()));
        return SendGipChunked(wcid, c, kGipAuthenticate, opts, p.data(), uint32_t(p.size()));
    }

    // xone_dongle_set_encryption_key + xone_mt76_set_client_key: the session
    // key, a starting IV and the cipher go into the client's WCID tables.
    void LoadSessionKey(uint8_t wcid, Client& c) {
        const uint8_t iv[8] = {0x01, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00};
        const uint32_t attr = kWcidAttrAesPairwise;
        c.keyLoaded = d_.WriteBurst(kWcidKeyBase + wcid * 32u, c.auth->sessionKey(), gipauth::kSessionKeyLen) &&
                      d_.WriteBurst(kWcidIvBase + wcid * 8u, iv, sizeof iv) &&
                      d_.WriteBurst(kWcidAttrBase + wcid * 4u, &attr, sizeof attr);
        printf("  %s AUTH wcid %u: session key loaded into the chip: %s\n", Now().c_str(), wcid,
               c.keyLoaded ? "ok" : Err().c_str());
        if (c.keyLoaded) ++authOk_;
        TellMicrosoft(wcid, c);
    }

    // Puts a controller on the list of those Microsoft's driver lets in, as
    // that driver does itself for one paired with it. It takes the adapter over
    // when we end, and the controller then connects to it. One that isn't on
    // the list is turned away and forgets its pairing with the adapter, so it
    // doesn't connect to us any more either until it is paired again. Seen on
    // 2026-12-28, with a controller only ever paired with us.
    void TellMicrosoft(uint8_t wcid, const Client& c) {
        const std::string& name = c.auth->microsoftName();
        if (name.empty() || !c.vid) return;
        const char* what = "Microsoft's driver isn't installed";
        LSTATUS s = ERROR_SUCCESS;
        HKEY service = nullptr;
        if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\xboxgip", 0, KEY_READ, &service)) {
            const std::wstring path = L"allowlist\\" + std::wstring(name.begin(), name.end());
            HKEY key = nullptr;
            what = "it was there already";
            if (RegOpenKeyExW(service, path.c_str(), 0, KEY_READ, &key)) {
                const DWORD ids = DWORD(c.vid) << 16 | c.pid;
                s = RegCreateKeyExW(service, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
                if (!s) s = RegSetValueExW(key, L"VID&PID", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&ids), sizeof ids);
                what = "added";
            }
            if (key) RegCloseKey(key);
            RegCloseKey(service);
        }
        if (s) printf("  %s MICROSOFT'S LIST: wcid %u could not be added (error %ld): it will need pairing again after "
                      "Microsoft's driver has had the adapter\n", Now().c_str(), wcid, long(s));
        else printf("  %s MICROSOFT'S LIST of allowed controllers: wcid %u: %s\n", Now().c_str(), wcid, what);
    }

    // xone_dongle_enable_client_encryption: the controller asks to switch
    // encryption on; answer with the same client command, then encrypt.
    void EnableEncryption(uint8_t wcid) {
        auto it = clients_.find(wcid);
        if (it == clients_.end()) return;
        Client& c = it->second;
        const uint8_t data[2] = {0x00, 0x00};
        std::vector<uint8_t> p;
        const uint8_t info[8] = {0x00, 0x00, 0x00, uint8_t(wcid - 1), 0x00, 0x00, 0x00, 0x00};
        PutBytes(&p, info, sizeof info);
        PutTxwi(&p, kTxwiFlagsMpduDensity4, kTxwiAckReq, uint8_t(wcid - 1), uint16_t(24 + 2 + sizeof data));
        PutHeader(&p, kFcReserved, c.addr.data(), addr_.data(), addr_.data());
        Put8(&p, kWlanReserved);
        Put8(&p, kClientEnableEncryption);
        PutBytes(&p, data, sizeof data);
        bool ok = d_.SendCommand(0, p);
        if (ok) c.encrypted = true;
        printf("  %s ENCRYPTION requested by wcid %u (key %s): %s\n", Now().c_str(), wcid,
               c.keyLoaded ? "loaded" : "NOT loaded", ok ? "answered; frames are encrypted from now on" : Err().c_str());
    }

    // gip_acknowledge_pkt. A nonzero `index` acknowledges for that sub-device.
    bool Acknowledge(uint8_t wcid, Client& c, const GipHeader& h, uint32_t remaining, uint8_t index = 0) {
        uint8_t ack[9] = {};
        uint32_t done = h.chunkOffset + h.length;
        ack[1] = h.cmd;
        ack[2] = uint8_t(kGipOptInternal | (index ? index : c.gipId));
        ack[3] = uint8_t(done);
        ack[4] = uint8_t(done >> 8);
        ack[7] = uint8_t(remaining);
        ack[8] = uint8_t(remaining >> 8);
        if (index) return SendGipSub(wcid, c, index, kGipAcknowledge, kGipOptInternal, ack, sizeof ack, h.seq);
        return SendGip(wcid, c, kGipAcknowledge, kGipOptInternal, ack, sizeof ack, h.seq);
    }

    static size_t DecodeVarint(const uint8_t* p, size_t n, uint32_t* v) {
        *v = 0;
        size_t i = 0;
        for (; i < 4 && i < n; ++i) {
            *v |= uint32_t(p[i] & 0x7F) << (7 * i);
            if (!(p[i] & 0x80)) break;
        }
        return i + 1;
    }

    // gip_process_buffer: one frame can carry several GIP packets.
    void HandleGip(uint8_t wcid, uint16_t fc, const uint8_t* addr2, const uint8_t* p, size_t n, uint32_t rxinfo) {
        auto it = clients_.find(wcid);
        if (it == clients_.end() || memcmp(it->second.addr.data(), addr2, 6) != 0) {
            // The chip tagged the frame with a slot that does not match its sender. Find
            // the sender by address, and say so (the first few times).
            auto byAddr = clients_.end();
            for (auto c = clients_.begin(); c != clients_.end(); ++c)
                if (!memcmp(c->second.addr.data(), addr2, 6)) byAddr = c;
            if (byAddr == clients_.end()) {
                ++otherFrames_;
                return;
            }
            if (++slotMismatches_ <= 3)
                printf("  %s data frame from %s carries wcid %u, but that controller has wcid %u; using its slot\n",
                       Now().c_str(), MacText(addr2).c_str(), wcid, byAddr->first);
            wcid = byAddr->first;
            it = byAddr;
        }
        if (fc & kFcProtected) {
            // With the session key in its WCID table the chip decrypts the
            // frame and strips the CCMP header and MIC before we see it.
            bool decrypted = it->second.keyLoaded && (rxinfo & kRxinfoDecrypt) &&
                             !(rxinfo & (kRxinfoIcvErr | kRxinfoMicErr));
            if (!decrypted) {
                if (++encrypted_ <= 3)
                    printf("  %s encrypted data frame from wcid %u (%zu bytes, rxinfo 0x%08X) not decrypted%s\n",
                           Now().c_str(), wcid, n, rxinfo, it->second.keyLoaded ? "" : ": no key loaded");
                return;
            }
            if (++decrypted_ == 1)
                printf("  %s first encrypted frame from wcid %u, decrypted by the chip\n", Now().c_str(), wcid);
        }
        if (n > 3) {
            it->second.spoke = true;
            anySpoke_ = true;
        }
        while (n > 3) {
            GipHeader h;
            h.cmd = p[0];
            h.opts = p[1];
            h.seq = p[2];
            size_t hl = 3 + DecodeVarint(p + 3, n - 3, &h.length);
            if ((h.opts & kGipOptChunk) && hl < n) hl += DecodeVarint(p + hl, n - hl, &h.chunkOffset);
            if (n < hl + h.length) {
                printf("  %s GIP packet longer than its frame: %s\n", Now().c_str(), Hex(p, n > 24 ? 24 : n).c_str());
                return;
            }
            // The expansion index (xone's client ID) says which device sent it:
            // 0 is the controller, others are its sub-devices, such as the jack.
            if (uint8_t index = h.opts & 0x0F) ProcessSub(wcid, it->second, index, h, p + hl);
            else ProcessGip(wcid, it->second, h, p + hl);
            if (!clients_.count(wcid)) return;  // removed while handling
            p += hl + h.length;
            n -= hl + h.length;
        }
    }

    // gip_process_pkt and gip_process_pkt_chunked
    void ProcessGip(uint8_t wcid, Client& c, GipHeader h, const uint8_t* data) {
        ++gipCounts_[h.cmd];
        if (h.opts & kGipOptChunkStart) {
            if (h.chunkOffset > 0xFFFF) return;
            c.chunkActive = true;
            c.chunkCmd = h.cmd;
            c.chunkOpts = uint8_t(h.opts & ~(kGipOptAcknowledge | kGipOptChunkStart));
            c.chunk.assign(h.chunkOffset, 0);
            h.chunkOffset = 0;
        }
        if (h.opts & kGipOptChunk) {
            if (!c.chunkActive) return;  // older controllers send stray completions
            if (h.cmd != c.chunkCmd) {
                printf("  %s GIP chunk for 0x%02X while 0x%02X is in progress; dropped\n", Now().c_str(), h.cmd,
                       c.chunkCmd);
                return;
            }
            uint32_t end = h.chunkOffset + h.length;
            uint32_t total = uint32_t(c.chunk.size());
            if (total < end) {
                printf("  %s GIP chunk past the announced length; dropped\n", Now().c_str());
                return;
            }
            if (h.length) {
                if ((h.opts & kGipOptAcknowledge) || end == total) Acknowledge(wcid, c, h, total - end);
                memcpy(c.chunk.data() + h.chunkOffset, data, h.length);
                return;
            }
            // An empty chunk completes the transfer.
            std::vector<uint8_t> whole;
            whole.swap(c.chunk);
            c.chunkActive = false;
            GipHeader full = h;
            full.opts = c.chunkOpts;
            Dispatch(wcid, c, full, whole.data(), uint32_t(whole.size()));
            return;
        }
        if (h.opts & kGipOptAcknowledge) Acknowledge(wcid, c, h, 0);
        Dispatch(wcid, c, h, data, h.length);
    }

    // gip_dispatch_pkt
    void Dispatch(uint8_t wcid, Client& c, const GipHeader& h, const uint8_t* d, uint32_t len) {
        if (h.opts & kGipOptInternal) {
            switch (h.cmd) {
            case kGipAcknowledge:
                return HandleAcknowledge(wcid, c, d, len);  // only chunked sends wait for one
            case kGipAnnounce:
                if (len >= 28) {  // address, unknown, vendor, product, firmware and hardware versions
                    c.vid = gip::Rd16(d + 8);
                    c.pid = gip::Rd16(d + 10);
                    for (int i = 0; i < 4; ++i) {
                        c.fw[i] = gip::Rd16(d + 12 + 2 * i);
                        c.hw[i] = gip::Rd16(d + 20 + 2 * i);
                    }
                }
                if (++c.announces == 1 && len >= 28)
                    printf("  %s GIP ANNOUNCE from wcid %u: %04X:%04X, firmware %u.%u.%u.%u, hardware %u.%u.%u.%u\n",
                           Now().c_str(), wcid, c.vid, c.pid, c.fw[0], c.fw[1], c.fw[2], c.fw[3], c.hw[0], c.hw[1],
                           c.hw[2], c.hw[3]);
                if (c.announces <= 3)
                    printf("  %s -> identify request (announce #%d)\n", Now().c_str(), c.announces);
                SendGip(wcid, c, kGipIdentify, kGipOptInternal, nullptr, 0);
                return;
            case kGipStatus:
                return HandleStatus(wcid, c, d, len);
            case kGipIdentify:
                return HandleIdentify(wcid, c, d, len);
            case kGipVirtualKey:
                if (len >= 2) {
                    c.guide = d[0] != 0;
                    c.moved.guide = c.moved.guide || c.guide;
                    Used(c);
                    printf("  %s XBOX BUTTON %s (key 0x%02X)\n", Now().c_str(), d[0] ? "down" : "up", d[1]);
                }
                return;
            case kGipExtended:
                return HandleExtended(wcid, c, d, len);
            case kGipAuthenticate:
                if (c.auth) {
                    c.auth->Process(d, len);
                    if (c.auth->state() == gipauth::Handshake::State::kDone && !c.keyLoaded) LoadSessionKey(wcid, c);
                    if (c.auth->state() == gipauth::Handshake::State::kFailed && !c.authFailCounted) {
                        c.authFailCounted = true;
                        ++authFailed_;
                    }
                    return;
                }
                if (++c.authPackets <= 3)
                    printf("  %s GIP AUTHENTICATE from the controller (%u bytes): %s\n", Now().c_str(), len,
                           Hex(d, len > 24 ? 24 : len).c_str());
                return;
            default:
                if (++c.otherPackets <= 5)
                    printf("  %s GIP %s (0x%02X) opts 0x%02X, %u bytes: %s\n", Now().c_str(), GipCommandName(h.cmd),
                           h.cmd, h.opts, len, Hex(d, len > 24 ? 24 : len).c_str());
                return;
            }
        }
        if (h.cmd == kGipInput) return HandleInput(c, d, len);
        if (++c.otherPackets <= 5)
            printf("  %s GIP 0x%02X opts 0x%02X, %u bytes: %s\n", Now().c_str(), h.cmd, h.opts, len,
                   Hex(d, len > 24 ? 24 : len).c_str());
    }

    // A packet from a sub-device, such as the jack. For now this only
    // listens: it acknowledges what asks for it, reassembles chunks, asks an
    // announcing sub-device to identify, and logs everything else raw. The
    // controller's own session is never touched.
    void ProcessSub(uint8_t wcid, Client& c, uint8_t index, GipHeader h, const uint8_t* data) {
        SubDevice& s = c.subs[index];
        ++s.packets;
        ++subCounts_[{index, h.cmd}];
        if (s.packets == 1)
            printf("  %s SUB-DEVICE %u of wcid %u: first packet (index %u is %s)\n", Now().c_str(), index, wcid, index,
                   index == 1 ? "the 3.5 mm jack" : "unknown");
        if (h.cmd == kGipAudioSamples) {
            s.lastAudioIn = GetTickCount64();
            if (h.length >= 2 && !(h.opts & kGipOptChunk)) NoteFlow(s, h.seq, uint16_t(data[0] | data[1] << 8));
        }
        bool show = h.cmd == kGipAudioSamples ? ++s.samplesIn <= 3 : ++s.shown <= 60;
        if (show)
            printf("  %s SUB %u: GIP 0x%02X %s opts 0x%02X seq %u, %u bytes%s: %s\n", Now().c_str(), index, h.cmd,
                   GipCommandName(h.cmd), h.opts, h.seq, h.length,
                   (h.opts & kGipOptChunk) ? (" @" + std::to_string(h.chunkOffset)).c_str() : "",
                   Hex(data, h.length > 32 ? 32 : h.length).c_str());
        if (h.opts & kGipOptChunkStart) {
            if (h.chunkOffset > 0xFFFF) return;
            s.chunkActive = true;
            s.chunkCmd = h.cmd;
            s.chunkOpts = uint8_t(h.opts & ~(kGipOptAcknowledge | kGipOptChunkStart));
            s.chunk.assign(h.chunkOffset, 0);
            h.chunkOffset = 0;
        }
        if (h.opts & kGipOptChunk) {
            if (!s.chunkActive || h.cmd != s.chunkCmd) return;
            uint32_t end = h.chunkOffset + h.length, total = uint32_t(s.chunk.size());
            if (total < end) return;
            if (h.length) {
                if ((h.opts & kGipOptAcknowledge) || end == total) Acknowledge(wcid, c, h, total - end, index);
                memcpy(s.chunk.data() + h.chunkOffset, data, h.length);
                return;
            }
            std::vector<uint8_t> whole;
            whole.swap(s.chunk);
            s.chunkActive = false;
            GipHeader full = h;
            full.opts = s.chunkOpts;
            DispatchSub(wcid, c, index, full, whole.data(), uint32_t(whole.size()));
            return;
        }
        if (h.opts & kGipOptAcknowledge) Acknowledge(wcid, c, h, 0, index);
        DispatchSub(wcid, c, index, h, data, h.length);
    }

    void NoteFlow(SubDevice& s, uint8_t seq, uint16_t flow) {
        s.flow = flow;
        ++s.flowSeen[flow];
        LONGLONG rx = rxQpc_ ? rxQpc_ : QpcNow();
        if (s.micPackets) s.micLost += uint64_t((seq - s.micSeq - 1 + 255) % 255);  // sequence 1-255, 0 skipped
        else s.micFirstQpc = rx;
        s.micSeq = seq;
        s.micLastQpc = rx;
        ++s.micPackets;
    }

    // The controller's clock against the PC's, from its mic packets (one per
    // 8 ms of its own clock), and the flow rates it asked for since the last call.
    std::string FlowReport(SubDevice& s) {
        std::string out;
        char b[96];
        double us = QpcToUs(s.micLastQpc - s.micFirstQpc);
        uint64_t n = s.micPackets + s.micLost;
        if (n > 1 && us > 1e6) {
            double ppm = (double(n - 1) * kGipAudioIntervalMs * 1000.0 / us - 1) * 1e6;
            snprintf(b, sizeof b, "controller's clock %+.0f ppm over %.0f s (%llu packets, %llu lost); ", ppm, us / 1e6,
                     static_cast<unsigned long long>(s.micPackets), static_cast<unsigned long long>(s.micLost));
            out += b;
        }
        out += "asked for";
        int total = 0;
        for (const auto& kv : s.flowSeen) total += kv.second;
        for (const auto& kv : s.flowSeen) {
            snprintf(b, sizeof b, " %u bytes %.0f%%,", kv.first, 100.0 * kv.second / total);
            out += b;
        }
        if (out.back() == ',') out.pop_back();
        s.flowSeen.clear();
        return out;
    }

    void DispatchSub(uint8_t wcid, Client& c, uint8_t index, const GipHeader& h, const uint8_t* d, uint32_t len) {
        SubDevice& s = c.subs[index];
        if (h.cmd == kGipAudioControl && len >= 1) return HandleJackAudioControl(wcid, c, index, d, len);
        if (!(h.opts & kGipOptInternal)) return;  // logged raw already
        if (h.cmd == kGipAnnounce) {
            if (s.identified) {  // announced again, e.g. a headset plugged back in: a fresh session
                printf("  %s SUB %u announced again: starting over\n", Now().c_str(), index);
                uint8_t seq = s.nextSeq;
                s = SubDevice();
                s.nextSeq = seq;
            }
            if (++s.announces == 1 && len >= 28)
                printf("  %s SUB %u ANNOUNCE: %04X:%04X, firmware %u.%u.%u.%u, hardware %u.%u.%u.%u\n", Now().c_str(),
                       index, gip::Rd16(d + 8), gip::Rd16(d + 10), gip::Rd16(d + 12), gip::Rd16(d + 14),
                       gip::Rd16(d + 16), gip::Rd16(d + 18), gip::Rd16(d + 20), gip::Rd16(d + 22), gip::Rd16(d + 24),
                       gip::Rd16(d + 26));
            if (s.announces <= 3) {
                bool ok = SendGipSub(wcid, c, index, kGipIdentify, kGipOptInternal, nullptr, 0);
                printf("  %s -> SUB %u identify request: %s\n", Now().c_str(), index, ok ? "sent" : Err().c_str());
            }
        } else if (h.cmd == kGipIdentify && !s.identified) {
            s.identified = true;
            printf("  %s SUB %u IDENTIFY: %u bytes\n", Now().c_str(), index, len);
            PrintIdentify(d, len);
            for (uint32_t i = 0; i < len; i += 32)
                printf("    %04X: %s\n", i, Hex(d + i, len - i > 32 ? 32 : len - i).c_str());
            IdentifyInfo info = ParseIdentify(d, len);
            bool headset = false;
            for (const auto& cls : info.classes) headset = headset || cls == "Windows.Xbox.Input.Headset";
            if (headset && !info.formats.empty()) {
                s.headset = true;
                s.prefIn = info.formats[0].first;
                s.prefOut = info.formats[0].second;
                if (jackTest_ || (headphones_ && SettingsFor(c.addr).headphones))
                    StartJackAudio(wcid, c, index, s.prefIn, s.prefOut);
            }
        }
    }

    // --- The jack's audio (headphones, --jack-test), after xone's driver/headset.c

    static unsigned FormatRate(uint8_t f) {
        static const unsigned kRates[] = {8000, 12000, 16000, 20000, 24000, 32000, 40000, 48000};
        return f >= 1 && f <= 16 ? kRates[(f - 1) / 2] : 0;
    }
    static unsigned FormatChannels(uint8_t f) { return 2 - (f & 1); }

    // gip_headset_config: idle the jack, then suggest its preferred format.
    void StartJackAudio(uint8_t wcid, Client& c, uint8_t index, uint8_t in, uint8_t out) {
        SubDevice& s = c.subs[index];
        if (s.audio != SubDevice::Audio::kOff || !FormatRate(out)) return;
        const uint8_t sleep = kGipPowerSleep;
        const uint8_t format[3] = {kGipAudioFormat, in, out};
        bool ok = SendGipSub(wcid, c, index, kGipPower, kGipOptInternal, &sleep, 1) &&
                  SendGipSub(wcid, c, index, kGipAudioControl, kGipOptInternal, format, sizeof format);
        s.formatIn = in;
        s.formatOut = out;
        s.audio = SubDevice::Audio::kFormat;
        s.gotVolume = false;
        s.lastAudioIn = 0;
        printf("  %s JACK %u: -> idle, then format: mic %02x (%u Hz, %u ch), headphones %02x (%u Hz, %u ch): %s\n",
               Now().c_str(), index, in, FormatRate(in), FormatChannels(in), out, FormatRate(out),
               FormatChannels(out), ok ? "sent" : Err().c_str());
    }

    // Stops the stream and idles the jack (headphones turned off).
    void StopJackAudio(uint8_t wcid, Client& c, uint8_t index) {
        SubDevice& s = c.subs[index];
        if (s.audio == SubDevice::Audio::kOff) return;
        s.audio = SubDevice::Audio::kOff;
        const uint8_t sleep = kGipPowerSleep;
        SendGipSub(wcid, c, index, kGipPower, kGipOptInternal, &sleep, 1);
        printf("  %s JACK %u: stopped (%llu packets sent)\n", Now().c_str(), index,
               static_cast<unsigned long long>(s.packetsOut));
    }

    // Volume Extended: flags (0x04, as xone sends it), speaker, game/chat 50,
    // mic 100, sidetone. The test uses kJackTestVolume and no sidetone.
    bool SendJackVolume(uint8_t wcid, Client& c, uint8_t index) {
        const ControllerSettings& cs = SettingsFor(c.addr);
        uint8_t speaker = jackTest_ ? kJackTestVolume : std::min<uint8_t>(cs.headphoneVolume, 100);
        uint8_t sidetone = jackTest_ ? 0 : std::min<uint8_t>(cs.sidetone, 100);
        const uint8_t volume[8] = {kGipAudioVolume, kGipAudioUnmuted, speaker, 50, 100, sidetone, 0, 0};
        bool ok = SendGipSub(wcid, c, index, kGipAudioControl, kGipOptInternal, volume, sizeof volume);
        printf("  %s JACK %u: -> volume: speaker %u, game/chat 50, mic 100, sidetone %u: %s\n", Now().c_str(), index,
               speaker, sidetone, ok ? "sent" : Err().c_str());
        return ok;
    }

    // gip_handle_pkt_audio_format and gip_handle_pkt_audio_volume.
    void HandleJackAudioControl(uint8_t wcid, Client& c, uint8_t index, const uint8_t* d, uint32_t len) {
        SubDevice& s = c.subs[index];
        if (d[0] == kGipAudioFormat && len >= 3) {
            if (s.audio != SubDevice::Audio::kFormat) return;
            if (d[1] != s.formatIn || d[2] != s.formatOut) {  // a counter-offer: take it, as xone does
                printf("  %s JACK %u: <- format %02x/%02x instead; suggesting that\n", Now().c_str(), index, d[1], d[2]);
                const uint8_t format[3] = {kGipAudioFormat, d[1], d[2]};
                s.formatIn = d[1];
                s.formatOut = d[2];
                SendGipSub(wcid, c, index, kGipAudioControl, kGipOptInternal, format, sizeof format);
                return;
            }
            printf("  %s JACK %u: <- format accepted; -> start (repeated until the jack answers)\n", Now().c_str(),
                   index);
            s.audio = SubDevice::Audio::kStarting;
            s.startTries = 0;
            s.nextStart = 0;
            return;
        }
        if (d[0] == kGipAudioVolume && len >= 8) {
            // xone: mute, out, chat, in, unknown; the spec: flags, speaker,
            // game/chat, mic, sidetone. Bit 7 of a field: the host may write it.
            printf("  %s JACK %u: <- volume: flags 0x%02X, speaker %u%s, game/chat %u%s, mic %u%s, sidetone %u%s "
                   "(raw %s)\n",
                   Now().c_str(), index, d[1], d[2] & 0x7F, (d[2] & 0x80) ? " (writable)" : "", d[3] & 0x7F,
                   (d[3] & 0x80) ? " (writable)" : "", d[4] & 0x7F, (d[4] & 0x80) ? " (writable)" : "", d[5] & 0x7F,
                   (d[5] & 0x80) ? " (writable)" : "", Hex(d, len).c_str());
            s.gotVolume = true;
            s.speaker = d[2] & 0x7F;
            s.sidetone = d[5] & 0x7F;
            return;
        }
        printf("  %s JACK %u: <- audio control %s\n", Now().c_str(), index, Hex(d, len > 16 ? 16 : len).c_str());
    }

    // gip_headset_start_audio and gip_headset_register: send start every
    // 500 ms until the jack reports its volume or sends audio (at most 6
    // tries), then set the volume and stream. A streaming jack whose mic
    // stream stops for 1.5 s is taken as unplugged; it announces itself
    // again when a headset goes back in.
    void JackTick() {
        ULONGLONG now = GetTickCount64();
        for (auto& kv : clients_) {
            for (auto& sub : kv.second.subs) {
                SubDevice& s = sub.second;
                uint8_t index = sub.first;
                if (s.audio == SubDevice::Audio::kStarting) {
                    if (s.gotVolume || s.samplesIn > 0 || s.startTries >= 6) {
                        SendJackVolume(kv.first, kv.second, index);
                        printf("  %s JACK %u: streaming from now (%s)\n", Now().c_str(), index,
                               s.gotVolume ? "the jack sent its volume" : s.samplesIn ? "the jack sent audio"
                                                                                     : "no answer after 6 starts");
                        s.audio = SubDevice::Audio::kStreaming;
                        s.lastAudioIn = s.lastAudioIn ? s.lastAudioIn : now;
                        s.reader = {};  // from the newest sound
                        s.framesOut = 0;
                    } else if (now >= s.nextStart) {
                        const uint8_t on = kGipPowerOn;
                        SendGipSub(kv.first, kv.second, index, kGipPower, kGipOptInternal, &on, 1);
                        ++s.startTries;
                        s.nextStart = now + 500;
                    }
                }
                if (s.audio == SubDevice::Audio::kStreaming && now > s.lastAudioIn + 1500) {
                    s.audio = SubDevice::Audio::kOff;
                    s.headset = false;
                    printf("  %s JACK %u: nothing from the jack for 1.5 s: headset unplugged? Stopped after %llu "
                           "packets\n",
                           Now().c_str(), index, static_cast<unsigned long long>(s.packetsOut));
                }
            }
        }
        PumpJackAudio();
    }

    bool AudioActive() const {
        for (const auto& kv : clients_)
            for (const auto& sub : kv.second.subs)
                if (sub.second.audio == SubDevice::Audio::kStarting || sub.second.audio == SubDevice::Audio::kStreaming)
                    return true;
        return false;
    }

    // How much sound the next packet to a jack should hold, in bytes: what
    // its last mic packet asked for, which keeps the controller's buffer
    // level (MS-GIPUSB 3.2.5.1.5: up to one sample per channel per ms more or
    // less than its format's 8 ms). Without it the sound falls behind: the
    // controller plays at its own clock, 200 ppm off being 0.7 s an hour.
    static uint32_t PacketBytes(const SubDevice& s) {
        const uint32_t frame = FormatChannels(s.formatOut) * 2;
        const uint32_t nominal = FormatRate(s.formatOut) * kGipAudioIntervalMs / 1000 * frame;
        const uint32_t slack = kGipAudioIntervalMs * frame * 2;  // twice what the spec allows
        if (!s.flow || s.flow < nominal - slack || s.flow > nominal + slack) return nominal;
        return s.flow / frame * frame;
    }

    // One clock for every jack: each 8 ms, every streaming jack gets one GIP
    // 0x60 packet on the adapter's audio queue (gip_send_audio_samples,
    // xone_dongle_prep_packet with queue 2) with as much sound as it asked
    // for, read from the recording at its own pace (soundbuffer.h), or of the
    // test signal. Paced by the performance counter: packets that fall due are
    // sent, and if the loop fell more than 4 behind, the gap is skipped rather
    // than sent in a burst.
    void PumpJackAudio() {
        bool any = false;
        for (const auto& kv : clients_)
            for (const auto& sub : kv.second.subs) any = any || sub.second.audio == SubDevice::Audio::kStreaming;
        if (capture_) {
            capture_->SetPlaying(AudioActive() && !jackTest_);  // also while a jack starts, to be ready for it
            capture_->SetTakeOutput(any && !headphonesRecord_.empty() && !jackTest_);
        }
        if (!any) {
            if (timerRaised_) {
                timeEndPeriod(1);
                timerRaised_ = false;
            }
            audioStart_ = 0;
            return;
        }
        if (!timerRaised_) {  // the default timer ticks every 15.6 ms, too coarse for 8 ms packets
            timeBeginPeriod(1);
            timerRaised_ = true;
        }
        if (!audioStart_) {
            audioStart_ = QpcNow();
            audioBlocks_ = 0;
        }
        uint64_t due = uint64_t(QpcToUs(QpcNow() - audioStart_) / (kGipAudioIntervalMs * 1000.0)) + 1;
        if (due > audioBlocks_ + 4) {
            audioSkips_ += due - audioBlocks_ - 1;
            audioBlocks_ = due - 1;
        }
        int16_t block[1024];
        std::vector<uint8_t> pcm;
        while (audioBlocks_ < due) {
            for (auto& kv : clients_)
                for (auto& sub : kv.second.subs) {
                    SubDevice& s = sub.second;
                    if (s.audio != SubDevice::Audio::kStreaming) continue;
                    const unsigned n = PacketBytes(s) / (FormatChannels(s.formatOut) * 2);
                    const unsigned frames = std::min(n * 48000 / FormatRate(s.formatOut), 512u);
                    if (jackTest_) JackTestSignal(s.framesOut, block, frames);
                    else if (capture_) capture_->Read(s.reader, block, frames);
                    else std::fill(block, block + frames * 2, int16_t(0));
                    s.framesOut += frames;
                    ConvertBlock(block, frames, n, s.formatOut, &pcm);
                    if (!++s.audioSeq) ++s.audioSeq;  // never 0
                    SendGipFrame(kv.first, kv.second, kGipAudioSamples, uint8_t(kGipOptInternal | sub.first),
                                 s.audioSeq, pcm.data(), uint32_t(pcm.size()), 0, kQueueAudio);
                    ++s.packetsOut;
                }
            ++audioBlocks_;
        }
        ULONGLONG now = GetTickCount64();
        if (now >= audioReport_) {
            if (audioReport_)
                printf("  %s HEADPHONES: %llu blocks sent (%.1f s), %llu skipped as late; %u gaps in the recording; volume %s\n",
                       Now().c_str(),
                       static_cast<unsigned long long>(audioBlocks_), audioBlocks_ * 0.008,
                       static_cast<unsigned long long>(audioSkips_), capture_ ? capture_->Gaps() : 0,
                       capture_ ? capture_->VolumeText().c_str() : "-");
            const std::string speakers = audioReport_ && capture_ ? capture_->SpeakersReport() : "";
            if (!speakers.empty()) printf("  %s SPEAKERS: %s\n", Now().c_str(), speakers.c_str());
            for (auto& kv : clients_)
                for (auto& sub : kv.second.subs) {
                    SubDevice& s = sub.second;
                    if (s.audio != SubDevice::Audio::kStreaming || !audioReport_) continue;
                    if (capture_ && !jackTest_)
                        printf("  %s JACK %u: %.1f ms of sound waits (aim %.0f), speed %+.0f ppm, %d holes, %d jumps\n",
                               Now().c_str(), sub.first, s.reader.waitMs, s.reader.targetMs, s.reader.speed * 1e6,
                               s.reader.holes, s.reader.jumps);
                    if (s.micPackets) printf("  %s JACK %u: %s\n", Now().c_str(), sub.first, FlowReport(s).c_str());
                }
            audioReport_ = now + 10000;
        }
    }

    // 48 kHz stereo as the jack's format wants it, `n` frames of it: little-
    // endian 16-bit, resampled linearly and averaged to mono where needed.
    static void ConvertBlock(const int16_t* src, unsigned frames, unsigned n, uint8_t format, std::vector<uint8_t>* out) {
        const unsigned rate = FormatRate(format), channels = FormatChannels(format);
        out->assign(size_t(n) * channels * 2, 0);
        if (!frames) return;
        uint8_t* o = out->data();
        for (unsigned i = 0; i < n; ++i) {
            double pos = double(i) * 48000.0 / rate;
            unsigned a = unsigned(pos);
            unsigned b = std::min(a + 1, frames - 1);
            double t = pos - a;
            double l = src[a * 2] + t * (src[b * 2] - src[a * 2]);
            double r = src[a * 2 + 1] + t * (src[b * 2 + 1] - src[a * 2 + 1]);
            int16_t v[2] = {int16_t(std::lround(l)), int16_t(std::lround(r))};
            if (channels == 1) v[0] = int16_t(std::lround((l + r) / 2));
            for (unsigned ch = 0; ch < channels; ++ch) {
                *o++ = uint8_t(v[ch]);
                *o++ = uint8_t(uint16_t(v[ch]) >> 8);
            }
        }
    }

    // The test signal (--jack-test), 48 kHz stereo, by position from the
    // start of the stream: a 10 s cycle of 1 s silence, 3 s of 440 Hz at
    // -30 dBFS, 1 s silence, 3 s of 440 Hz at -20 dBFS, 2 s silence; three
    // cycles, then silence. Each tone fades in and out over 20 ms.
    static void JackTestSignal(uint64_t first, int16_t* out, unsigned frames) {
        constexpr double kTwoPi = 6.283185307179586;
        constexpr unsigned kRate = 48000;
        for (unsigned f = 0; f < frames; ++f) {
            uint64_t n = first + f;
            double t = double(n) / kRate;
            double amp = 0;
            if (t < 30.0) {
                double c = std::fmod(t, 10.0);
                double start = 0, len = 3.0;
                if (c >= 1.0 && c < 4.0) {
                    amp = 0.0316;  // -30 dBFS
                    start = 1.0;
                } else if (c >= 5.0 && c < 8.0) {
                    amp = 0.1;  // -20 dBFS
                    start = 5.0;
                }
                if (amp > 0) {
                    double in = c - start, fade = std::min({in, len - in, 0.02}) / 0.02;
                    amp *= fade;
                }
            }
            int16_t v = int16_t(amp * 32767.0 * std::sin(kTwoPi * 440.0 * double(n % (uint64_t(kRate) * 10)) / kRate));
            out[f * 2] = out[f * 2 + 1] = v;
        }
    }

    // The parts of an identify reply we use: device classes and audio formats
    // (capture, render pairs, preferred first). Offsets count from after a
    // 16-byte header (xone's gip_pkt_identify).
    struct IdentifyInfo {
        std::vector<std::string> classes;
        std::vector<std::pair<uint8_t, uint8_t>> formats;
    };

    static IdentifyInfo ParseIdentify(const uint8_t* d, uint32_t len) {
        IdentifyInfo r;
        if (len < 32) return r;
        const uint8_t* info = d + 16;
        uint32_t infoLen = len - 16;
        uint16_t off = gip::Rd16(d + 26);  // classes
        if (off && off < infoLen) {
            uint8_t count = info[off++];
            for (uint8_t i = 0; i < count && off + 2u <= infoLen; ++i) {
                uint16_t sl = gip::Rd16(info + off);
                off = uint16_t(off + 2);
                if (!sl || uint32_t(off) + sl > infoLen) break;
                r.classes.emplace_back(reinterpret_cast<const char*>(info + off), sl);
                off = uint16_t(off + sl);
            }
        }
        off = gip::Rd16(d + 20);  // audio formats: count, then pairs
        if (off && off < infoLen) {
            uint8_t count = info[off++];
            for (uint8_t i = 0; i < count && off + 2u <= infoLen; ++i, off = uint16_t(off + 2))
                r.formats.emplace_back(info[off], info[off + 1]);
        }
        return r;
    }

    static void PrintIdentify(const uint8_t* d, uint32_t len) {
        if (len < 32) return;
        IdentifyInfo r = ParseIdentify(d, len);
        for (const auto& cls : r.classes) printf("    class: %s\n", cls.c_str());
        if (gip::Rd16(d + 20)) {
            std::string pairs;
            for (const auto& f : r.formats) {
                char b[16];
                snprintf(b, sizeof b, " %02x/%02x", f.first, f.second);
                pairs += b;
            }
            printf("    audio formats (capture/render):%s\n", pairs.empty() ? " none" : pairs.c_str());
        }
    }

    void HandleStatus(uint8_t wcid, Client& c, const uint8_t* d, uint32_t len) {
        if (len < 1) return;
        if (c.test == RumbleTest::kCheck) {  // every byte, in case the unknown ones carry battery data
            const char* window = c.window >= 0 ? c.windows[size_t(c.window)].label : "outside the check";
            if (c.window >= 0) ++c.windows[size_t(c.window)].status;
            printf("  %s STATUS raw (%s): %s\n", Now().c_str(), window, Hex(d, len > 16 ? 16 : len).c_str());
        }
        uint8_t s = d[0];
        if (!(s & 0x80)) {
            printf("  %s GIP STATUS: controller disconnecting\n", Now().c_str());
            return;
        }
        batteries_.Status(c.addr, s, SettingsFor(c.addr).rechargeable, GetTickCount64());
        if (s == c.lastStatus) {
            FollowBatteryLed(wcid, c);  // it may have learned meanwhile that medium is full
            return;
        }
        if (c.telemetryAt) c.telemetryAt = GetTickCount64();  // to see what else changed with it
        c.lastStatus = s;
        static const char* kType[] = {"none", "AA batteries", "battery kit", "unknown"};
        static const char* kLevel[] = {"critical", "low", "medium", "full"};
        printf("  %s GIP STATUS from wcid %u: battery %s, %s\n", Now().c_str(), wcid, kType[(s >> 2) & 3],
               kLevel[s & 3]);
        const ControllerSettings& set = SettingsFor(c.addr);
        if (c.identified && set.ledFollowsBattery) {
            const uint8_t led = BatteryLed(c);
            bool ok = SendLed(wcid, c, led);
            printf("  %s -> Xbox button light %u, for the battery: %s\n", Now().c_str(), led, ok ? "sent" : Err().c_str());
        }
    }

    // gip_handle_pkt_identify, then what xone's gamepad driver sends on probe:
    // power on, LED on, and a rumble stop (which some controllers need before input).
    void HandleIdentify(uint8_t wcid, Client& c, const uint8_t* d, uint32_t len) {
        if (c.identified) return;
        c.identified = true;
        printf("  %s GIP IDENTIFY from wcid %u: %u bytes\n", Now().c_str(), wcid, len);
        PrintIdentify(d, len);
        const uint8_t on = kGipPowerOn;
        bool ok = SendGip(wcid, c, kGipPower, kGipOptInternal, &on, 1) &&
                  SendLed(wcid, c, BatteryLed(c)) && SendRumble(wcid, c, 0, 0, 0, 0);
        printf("  %s -> power on, guide LED on, rumble stop: %s\n", Now().c_str(), ok ? "sent" : Err().c_str());
        // What else it will tell us: its extended capabilities and its serial
        // number (xone asks for the serial number). Both replies are logged whole.
        const uint8_t caps = kGipExtCapabilities, serial = kGipExtSerialNumber;
        SendGip(wcid, c, kGipExtended, kGipOptInternal, &caps, 1);
        SendGip(wcid, c, kGipExtended, kGipOptInternal, &serial, 1);
        if (auth_ || headphones_) StartAuth(wcid, c);
        c.test = rumbleTest_;
        c.rumbleStep = rumbleTest_ == RumbleTest::kNone ? -1 : 0;
        c.rumbleAt = GetTickCount64() + 2000;
        if (bridge_) AttachClient(wcid, c);
    }

    // --auth: xone's gip_auth_start_handshake, after power on and the LED.
    void StartAuth(uint8_t wcid, Client& c) {
        auto send = [this, wcid](const std::vector<uint8_t>& p, bool ack) {
            auto it = clients_.find(wcid);
            return it != clients_.end() && SendAuthenticate(wcid, it->second, p, ack);
        };
        auto log = [wcid](const std::string& s) { printf("  %s AUTH wcid %u: %s\n", Now().c_str(), wcid, s.c_str()); };
        c.auth = std::make_shared<gipauth::Handshake>(send, log);
        ++authStarted_;
        c.auth->Start();
    }

    // A reply to an extended command: subcommand, status, data.
    void HandleExtended(uint8_t wcid, Client& c, const uint8_t* d, uint32_t len) {
        if (len < 2) return;
        static const char* kStatus[] = {"ok", "not supported", "not ready", "access denied", "failed"};
        const char* status = d[1] < 5 ? kStatus[d[1]] : "?";
        if (d[0] == kGipExtTelemetry) return HandleTelemetry(wcid, c, d[1], status, d + 2, len - 2);
        // Which commands it has: bit n of the data is command n.
        if (d[0] == kGipExtCapabilities && d[1] == 0 && len > 2 && !(d[2] & (1 << kGipExtTelemetry))) c.telemetryOff = true;
        printf("  %s GIP EXTENDED reply from wcid %u: subcommand 0x%02X, %s, %u bytes: %s\n", Now().c_str(), wcid, d[0],
               status, len - 2, Hex(d + 2, len - 2 > 64 ? 64 : len - 2).c_str());
        if (d[0] == kGipExtSerialNumber && d[1] == 0) {
            std::string sn;
            for (uint32_t i = 2; i < len && d[i]; ++i)
                if (d[i] >= 0x20 && d[i] < 0x7F) sn += char(d[i]);
            c.serial = sn;
            printf("    serial number: %s\n", sn.c_str());
        }
    }

    // Asks for its telemetry when that is due. Not while something long is on
    // its way from it, such as the security handshake: there is one buffer.
    void AskTelemetry(uint8_t wcid, Client& c, ULONGLONG now) {
        if (!c.identified || c.telemetryOff) return;
        if (!c.telemetryAt) c.telemetryAt = now + kTelemetryFirstMs;
        const bool due = now >= c.telemetryAt, lost = now >= c.telemetryAskedAt + kTelemetryLostMs;
        const bool live = c.telemetryTold && now < c.telemetryLiveUntil &&
                          (c.telemetryAsked ? lost : now >= c.telemetryAskedAt + kTelemetryLiveMs);
        if (!due && !live) return;
        if (c.chunkActive && !(c.chunkCmd == kGipExtended && lost)) return;  // an answer that broke off blocks nothing
        if (c.auth && c.auth->state() != gipauth::Handshake::State::kDone &&
            c.auth->state() != gipauth::Handshake::State::kFailed)
            return;
        if (!c.telemetryTold && c.telemetryAsked >= 3) {
            c.telemetryOff = true;
            printf("  %s TELEMETRY: wcid %u does not answer, so it is not asked again\n", Now().c_str(), wcid);
            return;
        }
        const uint8_t ask = kGipExtTelemetry;
        SendGip(wcid, c, kGipExtended, kGipOptInternal, &ask, 1);
        ++c.telemetryAsked;
        c.telemetryAskedAt = now;
        if (!due) return;
        c.telemetryKeep = true;
        c.telemetryAt = now + (c.telemetryTold ? kTelemetryMs : kTelemetrySecondMs);
    }

    // Its telemetry: logged whole, and printed when a value is new or changed.
    // While it is watched live, only what changed is logged in between, with
    // what was pressed and moved meanwhile.
    void HandleTelemetry(uint8_t wcid, Client& c, uint8_t result, const char* status, const uint8_t* d, uint32_t len) {
        c.telemetryAsked = 0;
        if (result != 0) {
            if (result != 2) c.telemetryOff = true;  // "not ready" may be ready next time
            printf("  %s TELEMETRY from wcid %u: %s\n", Now().c_str(), wcid, status);
            return;
        }
        telemetry::Records now;
        std::string text;
        if (telemetry::Parse(d, len, &now)) text = telemetry::Text(now);
        else text = "raw " + Hex(d, len);  // not as documented: keep every byte
        const telemetry::Records changed = telemetry::Changed(c.telemetry, now);
        const bool keep = c.telemetryKeep || !c.telemetryTold;
        c.telemetryKeep = false;
        if (keep) telemetryLog_.Write(c.addr, c.lastStatus, c.rumble, text);
        else if (!changed.empty())
            telemetryLog_.Write(c.addr, c.lastStatus, c.rumble, "live " + telemetry::Text(changed) + " | " + c.moved.Text());
        c.moved = telemetry::Moved{};
        if (telemetryLog_.WriteFailed() && !telemetryLogFailed_) {
            telemetryLogFailed_ = true;
            printf("  %s TELEMETRY: its log can't be written\n", Now().c_str());
        }
        if (!c.telemetryTold || (keep && text.compare(0, 4, "raw ") == 0))
            printf("  %s TELEMETRY from wcid %u, %zu values: %s\n", Now().c_str(), wcid, now.size(), text.c_str());
        else if (keep && !changed.empty())
            printf("  %s TELEMETRY from wcid %u, changed: %s\n", Now().c_str(), wcid, telemetry::Text(changed).c_str());
        c.telemetryTold = true;
        c.telemetry = now;
    }

    // The brightness for this controller's guide button LED now.
    uint8_t BatteryLed(const Client& c) {
        return LedBrightness(SettingsFor(c.addr), c.lastStatus, batteries_.Rechargeable(c.addr));
    }
    // Sends it if it has changed while the status byte has not.
    void FollowBatteryLed(uint8_t wcid, Client& c) {
        if (c.identified && SettingsFor(c.addr).ledFollowsBattery && c.led >= 0 && BatteryLed(c) != c.led)
            SendLed(wcid, c, BatteryLed(c));
    }

    // Is its headset jack playing?
    static bool JackPlays(const Client& c) {
        for (const auto& sub : c.subs)
            if (sub.second.audio == SubDevice::Audio::kStreaming) return true;
        return false;
    }

    // Guide button LED: mode on, brightness 0-50.
    bool SendLed(uint8_t wcid, Client& c, uint8_t brightness) {
        c.led = brightness;
        const uint8_t led[3] = {0x00, kGipLedOn, brightness};
        return SendGip(wcid, c, kGipLed, kGipOptInternal, led, sizeof led);
    }

    // ---- Virtual slots (Stage 4) ----

    // Puts a controller into its slot: the one assigned to its address, or with
    // auto-assign the first slot nobody is assigned to.
    void AttachClient(uint8_t wcid, Client& c) {
        int slot = -1;
        for (int i = 0; i < kSlots && slot < 0; ++i)
            if (slots_[size_t(i)].assigned && slots_[size_t(i)].addr == c.addr) slot = i;
        if (slot < 0 && autoAssign_)
            for (int i = 0; i < kSlots && slot < 0; ++i)
                if (!slots_[size_t(i)].assigned) {
                    slot = i;
                    slots_[size_t(i)].assigned = true;
                    slots_[size_t(i)].addr = c.addr;
                    slotsChanged_ = true;
                }
        if (slot < 0) {
            printf("  %s wcid %u has no virtual slot (assign one, or turn auto-assign on)\n", Now().c_str(), wcid);
            return;
        }
        Slot& s = slots_[size_t(slot)];
        if (s.wcid && s.wcid != wcid) {  // someone else feeds it (should not happen: one address per slot)
            auto other = clients_.find(s.wcid);
            if (other != clients_.end()) other->second.slot = -1;
        }
        s.wcid = wcid;
        c.slot = slot;
        EnsurePad(slot);
        printf("  %s wcid %u feeds virtual slot %d\n", Now().c_str(), wcid, slot + 1);
    }

    // Takes a controller out of its slot. The pad goes too, unless the slot is reserved;
    // then it stays connected with a neutral report.
    void DetachClient(uint8_t wcid, Client& c) {
        if (c.slot < 0) return;
        Slot& s = slots_[size_t(c.slot)];
        int slot = c.slot;
        c.slot = -1;
        if (s.wcid != wcid) return;
        s.wcid = 0;
        if (s.reserve && (s.pad || s.wantPad)) {
            memset(s.lastReport, 0, sizeof s.lastReport);
            SendToPad(s);
        } else {
            RemoveSlotPad(slot);
        }
    }

    // Takes whoever feeds a slot out of it, and its assignment with it.
    void ClearSlot(int slot) {
        Slot& s = slots_[size_t(slot)];
        if (s.wcid) {
            auto it = clients_.find(s.wcid);
            if (it != clients_.end()) DetachClient(s.wcid, it->second);
        }
        s.wcid = 0;
        s.assigned = false;
        s.addr = {};
        RemoveSlotPad(slot);
    }

    // A pad for every slot that has a controller, or is kept for one. Each
    // gets a fresh chance at its player number.
    void CreateWantedPads() {
        unnumbered_ = false;
        for (int i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[size_t(i)];
            if (s.wcid || (s.assigned && s.reserve)) EnsurePad(i);
        }
    }

    // Makes sure that every game can see the pads (paddevice.h), each time the
    // first one is made. If Windows refused their device because a program
    // still holds an old one, the pads are removed, gipbind gets the old one
    // freed, and they are made again. It does that once by itself; if that
    // does not help, the log lists who holds what, and Recreate pads tries
    // again. The waiting is done on other threads.
    void FollowPadDevice() {
        if (padTask_.valid()) {
            if (padTask_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            const paddevice::State found = padTask_.get();
            if (padDevice_ == PadDevice::kChecking) {
                PadDeviceChecked(found);
            } else if (padDevice_ == PadDevice::kFreeing) {
                padDevice_ = PadDevice::kIdle;
                CreateWantedPads();
            }
        }
        if (padCheckWanted_ && !padTask_.valid()) {
            padCheckWanted_ = false;
            padDevice_ = PadDevice::kChecking;
            padTask_ = std::async(std::launch::async, paddevice::WaitForStart);
        }
    }

    void PadDeviceChecked(paddevice::State found) {
        padDevice_ = PadDevice::kIdle;
        if (found == paddevice::State::kWorking) {
            if (padFreeTried_)
                printf("  %s VIRTUAL PADS: the old one is gone; every game can see the new ones\n", Now().c_str());
            padFreeTried_ = false;
            return;
        }
        if (padFreeTried_) {
            padDevice_ = PadDevice::kBlocked;
            printf("  %s VIRTUAL PADS: FAILED to free the old one, so only some games see the pads. Programs that "
                   "hold a device that is gone are listed next; close them, then press Recreate pads or start "
                   "this program again:\n",
                   Now().c_str());
            padTask_ = GipbindTask(L"holders");
            return;
        }
        if (found != paddevice::State::kRefused) return;
        printf("  %s VIRTUAL PADS: a program still holds an old virtual pad, which hides the new ones from many "
               "games. Freeing it; the pads come back in a few seconds...\n", Now().c_str());
        for (int i = 0; i < kSlots; ++i) RemoveSlotPad(i);
        DropPlaceholders();
        padCheckWanted_ = false;
        padFreeTried_ = true;
        padDevice_ = PadDevice::kFreeing;
        padTask_ = GipbindTask(L"pads");
    }

    static std::future<paddevice::State> GipbindTask(const wchar_t* command) {
        return std::async(std::launch::async, [command] {
            DWORD code = 0;
            RunGipbind(command, &code);
            return paddevice::State::kNone;
        });
    }

    // Asks for the slot's virtual pad, if it has none. FollowPads makes it.
    void EnsurePad(int slot) {
        Slot& s = slots_[size_t(slot)];
        if (s.pad || !bridge_ || padDevice_ == PadDevice::kFreeing) return;
        if (!AnyPad()) unnumbered_ = false;  // a fresh start: try again
        s.wantPad = true;
    }

    bool AnyPad() const {
        bool any = !placeholders_.empty();
        for (const Slot& s : slots_) any = any || s.pad;
        return any;
    }

    // Makes the pads that are asked for, so that slot N's is XInput player N
    // whichever controller connects first.
    //
    // Windows gives a new pad the lowest free player number, and the pad keeps
    // that number for as long as it exists. So slot 2's pad needs player 1 to
    // be taken when it is made: by slot 1's pad, or, if slot 1 has none, by a
    // placeholder, a pad nobody feeds, which is removed again once slot 2's
    // has its number. Player 1 is then free for slot 1's controller. If that
    // one connects meanwhile, it gets the placeholder as its pad.
    //
    // The pads are made one at a time, each once XInput shows the one before.
    // Looking can block while pads come and go, so that happens on another
    // thread, and this thread never waits for it. If XInput doesn't show a pad
    // (see FollowPadDevice), the rest are made without waiting.
    void FollowPads() {
        const ULONGLONG now = GetTickCount64();
        bool looked = false;
        players::Seen seen;
        unsigned inUse = 0;
        if (playersTask_.valid()) {
            if (playersTask_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                seen = playersTask_.get();
                inUse = seen.inUse;
                looked = true;
            } else if (now - lookedAt_ < kPlayerMs) {
                return;
            } else if (PadsPending() && !unnumbered_) {
                printf("  %s XInput does not answer: making the virtual pads without their player numbers\n",
                       Now().c_str());
                unnumbered_ = true;
            }
        }
        if (!bridge_ || padDevice_ == PadDevice::kFreeing) return;
        int slot = 0;
        while (slot < kSlots && !slots_[size_t(slot)].wantPad) ++slot;
        if (unnumbered_ || padDevice_ == PadDevice::kBlocked) {
            DropPlaceholders();
            for (; slot < kSlots; ++slot)
                if (slots_[size_t(slot)].wantPad) MakeSlotPad(slot);
            WatchPlayers(looked, seen, now);
            return;
        }
        if (!numbering_ && slot == kSlots) {
            DropPlaceholders();
            WatchPlayers(looked, seen, now);
            return;
        }
        if (!looked) {
            lookedAt_ = now;
            playersTask_ = std::async(std::launch::async, players::Look);
            return;
        }
        if (numbering_) {  // has the pad just made shown up?
            playersBefore_ &= inUse;  // another controller may have left meanwhile
            const unsigned fresh = inUse & ~playersBefore_;
            if (fresh) {
                int player = 0;
                while (!(fresh >> player & 1)) ++player;
                SetPlayer(numbering_, player);
                numbering_ = nullptr;
            } else if (now >= settleBy_) {
                printf("  %s XInput does not show the new virtual pad: making the rest without player numbers\n",
                       Now().c_str());
                unnumbered_ = true;
            }
            return;
        }
        leaving_ &= inUse;  // pads just removed still hold their numbers for a moment
        if (leaving_ && now < settleBy_) return;
        leaving_ = 0;
        for (size_t i = 0; i < placeholders_.size(); ++i)
            if (placeholders_[i].player == slot) {
                Slot& s = slots_[size_t(slot)];
                s.pad = placeholders_[i].pad;
                s.player = slot;
                placeholders_.erase(placeholders_.begin() + ptrdiff_t(i));
                SlotPadReady(slot);
                printf("  %s slot %d takes over the placeholder: XInput player %d\n", Now().c_str(), slot + 1, slot + 1);
                return;
            }
        const unsigned lower = (1u << slot) - 1;
        void* made = nullptr;
        if ((inUse & lower) != lower && placeholders_.size() < kSlots - 1) {
            printf("  %s a placeholder takes a lower player number, so that slot %d's pad gets its own...\n",
                   Now().c_str(), slot + 1);
            made = MakePad("the placeholder");
            if (made)
                placeholders_.push_back({made, -1});
            else
                unnumbered_ = true;
        } else {
            made = MakeSlotPad(slot);
        }
        if (made && inUse != players::kAll) {  // with every number taken, it gets none
            numbering_ = made;
            playersBefore_ = inUse;
            settleBy_ = GetTickCount64() + kPlayerMs;
        }
    }

    // Once every pad is made: every second, which XInput player each slot's pad
    // really is, from its input, as the window's "Games see XInput player N"
    // works it out. When a slot is found on another's number, the pads are made
    // again in slot order, as Rebuild does, and the log says what was seen.
    // A safety net: the numbering has never been seen to go wrong. The swapped
    // numbers reported on 2026-12-21 were most likely the window's mistake: it
    // took a stale XInput state for proof (players::kSettleMs).
    void WatchPlayers(bool looked, const players::Seen& seen, ULONGLONG now) {
        if (PadsPending() || !AnyPad()) return;
        if (looked) {
            CheckPlayers(seen, now);
        } else if (now >= checkAt_ && !playersTask_.valid()) {
            lookedAt_ = now;
            playersTask_ = std::async(std::launch::async, players::Look);
        }
    }

    void CheckPlayers(const players::Seen& seen, ULONGLONG now) {
        checkAt_ = now + kCheckMs;
        // Which player each slot's pad is: the only one showing exactly what it
        // was sent, and had been sent for a while when XInput was read. Pads
        // sending the same thing (both at rest, with deadzones) can't be told
        // apart until one moves.
        int as[kSlots];
        bool unknown = false, all = true;
        unsigned ours = 0;
        for (int i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[size_t(i)];
            as[i] = -1;
            if (!s.pad) continue;
            int matches = 0, found = -1;
            const bool steady = s.changedAt + players::kSettleMs <= lookedAt_;
            for (int p = 0; steady && p < int(XUSER_MAX_COUNT); ++p)
                if ((seen.inUse >> p & 1) && players::Same(s.lastReport, seen.pad[p])) {
                    found = p;
                    ++matches;
                }
            if (matches == 1) {
                as[i] = found;
                ours |= 1u << found;
                all = all && found == i;
            } else {
                unknown = true;
            }
        }
        // Acting on a mistake would drop every controller in the middle of a
        // game, so a slot only counts as wrong when it is seen so twice in a row.
        int wrong = -1;
        for (int i = 0; i < kSlots; ++i) {
            if (as[i] >= 0 && as[i] != i && as[i] == checkedAs_[i] && wrong < 0) wrong = i;
            checkedAs_[i] = as[i];
        }
        if (all && !unknown) {  // every pad seen, each on its own number
            autoRebuilds_ = 0;
            toldTaken_ = toldGaveUp_ = false;
            return;
        }
        if (wrong < 0 || padDevice_ != PadDevice::kIdle) return;
        const unsigned own = 1u << wrong;
        if ((seen.inUse & own) && !(ours & own)) {  // its number is held by something that isn't ours
            if (unknown) return;  // or by one of ours that can't be told yet
            if (!toldTaken_)
                printf("  %s PLAYERS: games see slot %d as XInput player %d: player %d belongs to something else, "
                       "so making the pads again would not help\n",
                       Now().c_str(), wrong + 1, as[wrong] + 1, wrong + 1);
            toldTaken_ = true;
            return;
        }
        if (autoRebuilds_ >= kAutoRebuilds) {
            if (!toldGaveUp_)
                printf("  %s PLAYERS: slot %d is still XInput player %d after making the pads again %d times; not "
                       "trying again until they are right or Rebuild is pressed\n",
                       Now().c_str(), wrong + 1, as[wrong] + 1, kAutoRebuilds);
            toldGaveUp_ = true;
            return;
        }
        ++autoRebuilds_;
        ++autoRebuildsTotal_;
        std::string seenText, others;
        for (int i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[size_t(i)];
            if (!s.pad) continue;
            char b[96];
            snprintf(b, sizeof b, "%sslot %d is %s (the driver had %s)", seenText.empty() ? "" : ", ", i + 1,
                     as[i] < 0 ? "not known" : ("player " + std::to_string(as[i] + 1)).c_str(),
                     s.player < 0 ? "no number" : ("player " + std::to_string(s.player + 1)).c_str());
            seenText += b;
        }
        for (int p = 0; p < int(XUSER_MAX_COUNT); ++p)
            if ((seen.inUse >> p & 1) && !(ours >> p & 1)) others += (others.empty() ? "" : ", ") + std::to_string(p + 1);
        printf("  %s PLAYERS: games see %s%s%s. Making the pads again in slot order (%d of %d)\n", Now().c_str(),
               seenText.c_str(), others.empty() ? "" : "; other players in use: ", others.c_str(), autoRebuilds_,
               kAutoRebuilds);
        RebuildPads(true);
        for (int& a : checkedAs_) a = -1;
    }

    // The XInput player a pad turned out to be.
    void SetPlayer(void* pad, int player) {
        for (Placeholder& p : placeholders_)
            if (p.pad == pad) p.player = player;
        for (int i = 0; i < kSlots; ++i) {
            if (slots_[size_t(i)].pad != pad) continue;
            slots_[size_t(i)].player = player;
            printf("  %s slot %d is XInput player %d%s\n", Now().c_str(), i + 1, player + 1,
                   player == i ? "" : ": another controller had its number");
        }
    }

    // Makes the slot's pad. It gets one try for each time it is asked for.
    void* MakeSlotPad(int slot) {
        Slot& s = slots_[size_t(slot)];
        s.wantPad = false;
        s.pad = MakePad(("the virtual pad for slot " + std::to_string(slot + 1)).c_str());
        if (s.pad) SlotPadReady(slot);
        return s.pad;
    }

    void SlotPadReady(int slot) {
        Slot& s = slots_[size_t(slot)];
        s.wantPad = false;
        s.reportsSent = s.reportsFailed = 0;
        ++padsCreated_;
        SendLatest(s);
    }

    // One of Windows' built-in virtual Xbox controllers, connected; null if
    // that failed.
    void* MakePad(const char* what) {
        const bool first = !AnyPad();
        printf("  %s creating %s...\n", Now().c_str(), what);
        void* pad = nullptr;
        const ULONGLONG t0 = GetTickCount64();
        HRESULT hr;
        {
            PadCall call("CreateController");
            hr = synth_.create(0, &pad);
        }
        if (SUCCEEDED(hr)) {
            PadCall call("RegisterReportCallback");
            hr = synth_.registerCallback(pad, 0, OnPadReport, nullptr);
        }
        if (SUCCEEDED(hr)) {
            PadCall call("Connect");
            hr = synth_.connect(pad);
        }
        if (FAILED(hr)) {
            printf("  %s creating %s FAILED: 0x%08lX %s\n", Now().c_str(), what, static_cast<unsigned long>(hr),
                   gip::ErrorText(DWORD(hr)).c_str());
            if (pad) {
                PadCall call("RemoveController");
                synth_.remove(pad);
            }
            return nullptr;
        }
        printf("  %s %s created and connected (%llu ms)\n", Now().c_str(), what, GetTickCount64() - t0);
        if (first) padCheckWanted_ = true;
        return pad;
    }

    // Sends a slot's pad its controller's latest input, if it has both.
    void SendLatest(Slot& s) {
        auto it = clients_.find(s.wcid);
        if (!s.pad || !s.wcid || it == clients_.end()) return;
        memset(s.lastReport, 0, sizeof s.lastReport);
        if (it->second.inputs) {
            memcpy(s.lastReport, it->second.input, sizeof s.lastReport);
            ApplyDeadzones(s.lastReport, SettingsFor(it->second.addr));
        }
        SendToPad(s);
    }

    // Sends a slot's pad its lastReport.
    void SendToPad(Slot& s) {
        if (!s.pad) return;
        HRESULT hr;
        {
            PadCall call("SendReport");
            PadReport r(s.lastReport);
            hr = synth_.send(s.pad, 0, r.bytes, sizeof r.bytes);
        }
        s.changedAt = GetTickCount64();
        if (SUCCEEDED(hr))
            ++s.reportsSent;
        else
            ++s.reportsFailed;
    }

    // Takes the slot's pad away, or the wish for one. While a new pad waits for
    // its number no pad may go, or the new one could take the number that
    // frees, or take one after it was itself removed. So this one becomes a
    // placeholder for that moment, and FollowPads then uses it or drops it.
    void RemoveSlotPad(int slot) {
        Slot& s = slots_[size_t(slot)];
        s.wantPad = false;
        if (!s.pad) return;
        printf("  %s slot %d: %d reports sent, %d failed\n", Now().c_str(), slot + 1, s.reportsSent, s.reportsFailed);
        if (numbering_) {
            memset(s.lastReport, 0, sizeof s.lastReport);
            SendToPad(s);
            placeholders_.push_back({s.pad, s.player});
        } else {
            RemovePad(s.pad, s.player, "the virtual pad for slot " + std::to_string(slot + 1));
        }
        s.pad = nullptr;
        s.player = -1;
        memset(s.lastReport, 0, sizeof s.lastReport);
    }

    void DropPlaceholders() {
        numbering_ = nullptr;
        for (const Placeholder& p : placeholders_) RemovePad(p.pad, p.player, "the placeholder");
        placeholders_.clear();
    }

    void RemovePad(void* pad, int player, const std::string& what) {
        {
            std::lock_guard<std::mutex> lock(g_rumbleMu);
            g_rumble.erase(pad);
        }
        printf("  %s removing %s...\n", Now().c_str(), what.c_str());
        const ULONGLONG t0 = GetTickCount64();
        {
            PadCall call("Disconnect");
            synth_.disconnect(pad);
        }
        {
            PadCall call("RemoveController");
            synth_.remove(pad);
        }
        printf("  %s %s removed in %llu ms\n", Now().c_str(), what.c_str(), GetTickCount64() - t0);
        // The next pad waits until this one's number is free again. If that is
        // not known, it can be any that none of our other pads has.
        unsigned left = 1u << std::max(player, 0);
        if (player < 0) {
            left = players::kAll;
            for (const Slot& s : slots_)
                if (s.player >= 0) left &= ~(1u << s.player);
        }
        leaving_ |= left;
        settleBy_ = GetTickCount64() + kPlayerMs;
    }

    smartrumble::Options SteerOptions(const Client& c) {
        const ControllerSettings& s = SettingsFor(c.addr);
        return {s.smartRumble, s.smartStrength, {s.smartTrigger[0], s.smartTrigger[1]}};
    }

    // Game rumble as Smart Rumble shared it out. The log says when its reason
    // changes, for tuning it.
    bool SendSteered(uint8_t wcid, Client& c, const smartrumble::Motors& m) {
        const bool any = m.lt || m.rt || m.left || m.right;
        if (any && SettingsFor(c.addr).smartRumble && c.steeredWhy != c.steer.Why()) {
            c.steeredWhy = c.steer.Why();
            if (++steerPrints_ <= 200)
                printf("  %s SMART RUMBLE wcid %u: %s -> LT %d RT %d left %d right %d\n", Now().c_str(), wcid,
                       c.steer.Why(), m.lt, m.rt, m.left, m.right);
            else if (steerPrints_ == 201)
                printf("  %s (further Smart Rumble changes are not logged)\n", Now().c_str());
        }
        c.steered = m;
        return SendRumble(wcid, c, uint8_t(m.lt), uint8_t(m.rt), uint8_t(m.left), uint8_t(m.right));
    }

    bool SendRumble(uint8_t wcid, Client& c, uint8_t lt, uint8_t rt, uint8_t left, uint8_t right) {
        c.rumble = (lt + rt + left + right) / 400.0;
        // xone: all four motors, magnitudes 0-100, duration 0xff and repeat 0xeb
        const uint8_t r[9] = {0x00, 0x0F, lt, rt, left, right, 0xff, 0x00, 0xeb};
        return SendGip(wcid, c, kGipRumble, 0, r, sizeof r);
    }

    // A short rumble test once the session is up: each motor in turn.
    void RumbleStep(uint8_t wcid, Client& c, ULONGLONG now) {
        struct Step {
            uint8_t lt, rt, left, right;
            DWORD ms;
            const char* what;
        };
        static const Step kMotors[] = {
            {0, 0, 40, 0, 600, "left motor"},     {0, 0, 0, 0, 400, nullptr}, {0, 0, 0, 40, 600, "right motor"},
            {0, 0, 0, 0, 400, nullptr},           {40, 0, 0, 0, 600, "left trigger"},  {0, 0, 0, 0, 400, nullptr},
            {0, 40, 0, 0, 600, "right trigger"}, {0, 0, 0, 0, 0, nullptr},
        };
        // --trigger-test: only the trigger motors, at full strength and longer.
        static const Step kTriggers[] = {
            {0, 100, 0, 0, 1500, "right trigger"}, {0, 0, 0, 0, 1000, nullptr}, {100, 0, 0, 0, 1500, "left trigger"},
            {0, 0, 0, 0, 1000, nullptr},            {0, 100, 0, 0, 1500, "right trigger"}, {0, 0, 0, 0, 0, nullptr},
        };
        // --motor-check: a quiet baseline, then each motor at full strength for 6 s with
        // quiet pauses between. Every step is a measurement window.
        static const Step kCheck[] = {
            {0, 0, 0, 0, 6000, "baseline (no rumble)"},
            {0, 0, 100, 0, 6000, "left motor 100%"},
            {0, 0, 0, 0, 4000, "pause"},
            {0, 0, 0, 100, 6000, "right motor 100%"},
            {0, 0, 0, 0, 4000, "pause"},
            {100, 0, 0, 0, 6000, "left trigger 100%"},
            {0, 0, 0, 0, 4000, "pause"},
            {0, 100, 0, 0, 6000, "right trigger 100%"},
            {0, 0, 0, 0, 4000, "pause"},
            {0, 0, 0, 0, 0, nullptr},
        };
        const Step* steps = kMotors;
        int count = int(sizeof kMotors / sizeof kMotors[0]);
        if (c.test == RumbleTest::kTriggers) {
            steps = kTriggers;
            count = int(sizeof kTriggers / sizeof kTriggers[0]);
        } else if (c.test == RumbleTest::kCheck) {
            steps = kCheck;
            count = int(sizeof kCheck / sizeof kCheck[0]);
        }
        if (c.rumbleStep < 0 || now < c.rumbleAt) return;
        if (c.test == RumbleTest::kCheck && !c.checkStarted) {
            // Wait until both triggers have been held part-way for 2 s (at most 30 s).
            if (!c.checkWaitStart) {
                c.checkWaitStart = now;
                printf("  %s MOTOR CHECK: waiting for both triggers to be held about half-way...\n", Now().c_str());
            }
            bool ready = c.triggersReadySince && now - c.triggersReadySince >= 2000;
            if (!ready && now - c.checkWaitStart < 30000) return;
            c.checkStarted = true;
            printf("  %s MOTOR CHECK: %s (LT %u, RT %u)\n", Now().c_str(),
                   ready ? "triggers in position, starting" : "triggers not in position after 30 s, starting anyway",
                   c.lastLt, c.lastRt);
        }
        const Step& s = steps[c.rumbleStep];
        bool ok = SendRumble(wcid, c, s.lt, s.rt, s.left, s.right);
        if (c.test == RumbleTest::kCheck) {
            if (c.window >= 0) c.windows[size_t(c.window)].end = now;
            if (s.what) {
                Window w;
                w.label = s.what;
                w.start = now;
                c.windows.push_back(w);
                c.window = int(c.windows.size()) - 1;
                printf("  %s MOTOR CHECK: %s for %lu s%s\n", Now().c_str(), s.what, s.ms / 1000,
                       ok ? "" : (" (send FAILED: " + Err() + ")").c_str());
            } else {
                c.window = -1;
            }
        } else if (s.what || !ok) {
            printf("  %s RUMBLE %s %u%%: %s\n", Now().c_str(), s.what ? s.what : "stop",
                   unsigned(s.lt | s.rt | s.left | s.right), ok ? "sent" : Err().c_str());
        }
        c.rumbleAt = now + s.ms;
        if (++c.rumbleStep == count) {
            c.rumbleStep = -1;
            printf("  %s rumble test done\n", Now().c_str());
            if (c.test == RumbleTest::kCheck) PrintMotorCheck(wcid, c);
        }
    }

    // Per window: input reports, how far each reading moved, and for the triggers how
    // often the reading reversed direction (per second). "pinned" marks a trigger that
    // touched 0 or 1023 in that window, where vibration cannot show.
    static void PrintMotorCheck(uint8_t wcid, const Client& c) {
        printf("  Motor check for wcid %u (ranges are max-min; rev/s = direction reversals per second)\n", wcid);
        printf("    %-22s %4s %7s %6s %6s %8s %8s %6s %6s %6s %6s %6s\n", "window", "s", "reports", "LT", "LT", "RT",
               "RT", "LX", "LY", "RX", "RY", "status");
        printf("    %-22s %4s %7s %6s %6s %8s %8s %6s %6s %6s %6s %6s\n", "", "", "", "range", "rev/s", "range",
               "rev/s", "range", "range", "range", "range", "");
        for (const Window& w : c.windows) {
            double secs = double(w.end - w.start) / 1000.0;
            char r[6][16], rev[2][16];
            for (int i = 0; i < 6; ++i) {
                if (!w.reports)
                    snprintf(r[i], sizeof r[i], "-");
                else if (i < 2 && w.pinned[i])
                    snprintf(r[i], sizeof r[i], "pinned");
                else
                    snprintf(r[i], sizeof r[i], "%d", int(w.max[i] - w.min[i]));
            }
            for (int i = 0; i < 2; ++i) {
                if (!w.reports || w.pinned[i] || secs <= 0)
                    snprintf(rev[i], sizeof rev[i], "-");
                else
                    snprintf(rev[i], sizeof rev[i], "%.1f", w.reversals[i] / secs);
            }
            printf("    %-22s %4.1f %7d %6s %6s %8s %8s %6s %6s %6s %6s %6d\n", w.label, secs, w.reports, r[0], rev[0],
                   r[1], rev[1], r[2], r[3], r[4], r[5], w.status);
        }
        // Verdict per motor window: a running motor makes a held trigger reading flip
        // direction many times a second. A trigger at 0 or 1023 cannot show it.
        printf("  Verdict (reversals per second: %.1f or more = vibration, under %.1f = none):\n", kVibrationSeen,
               kVibrationQuiet);
        for (const Window& w : c.windows) {
            if (!strstr(w.label, "100%")) continue;
            double secs = double(w.end - w.start) / 1000.0;
            double rate[2] = {-1, -1};  // -1: pinned or no reports
            for (int i = 0; i < 2; ++i)
                if (w.reports && !w.pinned[i] && secs > 0) rate[i] = w.reversals[i] / secs;
            const char* verdict;
            if (rate[0] >= kVibrationSeen || rate[1] >= kVibrationSeen)
                verdict = "VIBRATION SEEN";
            else if (rate[0] >= 0 && rate[1] >= 0 && rate[0] < kVibrationQuiet && rate[1] < kVibrationQuiet)
                verdict = "NO VIBRATION SEEN (motor dead or very weak?)";
            else if (rate[0] < 0 && rate[1] < 0)
                verdict = "can't tell: no trigger was held part-way";
            else
                verdict = "can't tell: weak signal, or one trigger at its end";
            printf("    %-22s %s\n", w.label, verdict);
        }
    }

    // xone's gip_gamepad_op_input: buttons, triggers (0-1023), sticks (signed 16-bit).
    void HandleInput(Client& c, const uint8_t* d, uint32_t len) {
        ++c.inputs;
        if (len < 14) return;
        // How often the controller reports while something moves.
        if (c.lastInputQpc && QpcToUs(rxQpc_ - c.lastInputQpc) < 50000 && inputGapsUs_.size() < 200000)
            inputGapsUs_.push_back(QpcToUs(rxQpc_ - c.lastInputQpc));
        c.lastInputQpc = rxQpc_;
        memcpy(c.input, d, sizeof c.input);
        DesktopButtons(c);
        Slot* s = c.slot >= 0 ? &slots_[size_t(c.slot)] : nullptr;
        if (s && s->pad) {  // Stage 4: the report goes to the slot's virtual pad, with the controller's deadzones
            LONGLONG before = QpcNow();
            uint8_t was[sizeof s->lastReport];
            memcpy(was, s->lastReport, sizeof was);
            memcpy(s->lastReport, d, sizeof s->lastReport);
            ApplyDeadzones(s->lastReport, SettingsFor(c.addr));
            c.steer.Triggers(gip::Rd16(s->lastReport + 2), gip::Rd16(s->lastReport + 4), QpcToMs(rxQpc_));
            HRESULT hr;
            {
                PadCall call("SendReport");
                PadReport r(s->lastReport);
                hr = synth_.send(s->pad, 0, r.bytes, sizeof r.bytes);
            }
            if (memcmp(was, s->lastReport, sizeof was) != 0) s->changedAt = GetTickCount64();
            LONGLONG after = QpcNow();
            if (SUCCEEDED(hr)) {
                ++s->reportsSent;
                if (inputLatencyUs_.size() < 200000) {
                    inputLatencyUs_.push_back(QpcToUs(after - rxQpc_));
                    sendReportUs_.push_back(QpcToUs(after - before));
                }
            } else if (++s->reportsFailed <= 3) {
                printf("  %s SendReport failed: 0x%08lX\n", Now().c_str(), static_cast<unsigned long>(hr));
            }
        }
        if (c.inputs == 1)
            printf("  %s first INPUT packet (%u bytes): %s\n", Now().c_str(), len, Hex(d, len > 32 ? 32 : len).c_str());
        uint16_t b = gip::Rd16(d), lt = gip::Rd16(d + 2), rt = gip::Rd16(d + 4);
        int16_t v[4];
        for (int i = 0; i < 4; ++i) v[i] = int16_t(gip::Rd16(d + 6 + 2 * i));
        c.moved.Input(b, lt, rt, v);
        // idle power-off: does this count as use?
        bool used = b != c.activeButtons || abs(int(lt) - int(c.activeLt)) >= kIdleTriggerMove ||
                    abs(int(rt) - int(c.activeRt)) >= kIdleTriggerMove;
        for (int i = 0; i < 4; ++i) used = used || abs(int(v[i]) - int(c.activeSticks[i])) >= kIdleStickMove;
        if (used) {
            Used(c);
            c.activeButtons = b;
            c.activeLt = lt;
            c.activeRt = rt;
            memcpy(c.activeSticks, v, sizeof c.activeSticks);
        }
        // motor check: are both triggers part-way in?
        c.lastLt = lt;
        c.lastRt = rt;
        bool mid = lt >= kTriggerMid0 && lt <= kTriggerMid1 && rt >= kTriggerMid0 && rt <= kTriggerMid1;
        if (!mid)
            c.triggersReadySince = 0;
        else if (!c.triggersReadySince)
            c.triggersReadySince = GetTickCount64();
        if (c.window >= 0) {  // motor check: track every reading in the current window
            Window& w = c.windows[size_t(c.window)];
            const int32_t vals[6] = {lt, rt, v[0], v[1], v[2], v[3]};
            for (int i = 0; i < 6; ++i) {
                if (!w.reports || vals[i] < w.min[i]) w.min[i] = vals[i];
                if (!w.reports || vals[i] > w.max[i]) w.max[i] = vals[i];
            }
            for (int i = 0; i < 2; ++i) {
                if (vals[i] <= 0 || vals[i] >= 1023) w.pinned[i] = true;
                if (w.reports) {
                    int32_t delta = vals[i] - w.last[i];
                    int sign = delta > 0 ? 1 : delta < 0 ? -1 : 0;
                    if (sign) {
                        if (w.lastSign[i] && sign != w.lastSign[i]) ++w.reversals[i];
                        w.lastSign[i] = sign;
                    }
                }
                w.last[i] = vals[i];
            }
            ++w.reports;
        }
        bool changed = !c.haveInput || b != c.buttons || abs(int(lt) - int(c.lt)) >= 100 ||
                       abs(int(rt) - int(c.rt)) >= 100;
        for (int i = 0; i < 4; ++i) changed = changed || abs(int(v[i]) - int(c.sticks[i])) >= 6000;
        if (!changed) return;
        c.haveInput = true;
        c.buttons = b;
        c.lt = lt;
        c.rt = rt;
        for (int i = 0; i < 4; ++i) c.sticks[i] = v[i];
        static const char* kNames[16] = {nullptr, nullptr, "Menu", "View", "A",  "B",  "X",  "Y",
                                         "Up",    "Down",  "Left", "Right", "LB", "RB", "LS", "RS"};
        std::string names;
        for (int i = 0; i < 16; ++i)
            if ((b & (1u << i)) && kNames[i]) names += std::string(names.empty() ? "" : " ") + kNames[i];
        if (++c.inputPrints <= 200)
            printf("  %s INPUT [%s] LT %4u RT %4u  L(%6d,%6d) R(%6d,%6d)\n", Now().c_str(), names.c_str(), lt, rt,
                   v[0], v[1], v[2], v[3]);
        else if (c.inputPrints == 201)
            printf("  %s (further input changes are only counted)\n", Now().c_str());
    }

    Dongle& d_;
    Mac addr_ = {};
    Channel channels_[kNumChannels] = {};
    int current_ = 0;
    bool pairing_ = false;
    RumbleTest rumbleTest_ = RumbleTest::kShort;
    bool auth_ = false, jackTest_ = false;
    // headphones: the recording, and the one 8 ms clock every jack is fed by
    bool headphones_ = false;
    std::wstring headphonesDevice_;  // as SetHeadphones was last asked, with headphonesCopy_
    bool headphonesCopy_ = false;
    std::wstring headphonesRecord_;  // the controllers' own output; empty: copy the default output
    bool headphonesAutomatic_ = false;  // it was picked automatically
    std::unique_ptr<loopback::Capture> capture_;
    LONGLONG audioStart_ = 0;
    uint64_t audioBlocks_ = 0, audioSkips_ = 0;
    bool timerRaised_ = false;
    ULONGLONG audioReport_ = 0;
    int authStarted_ = 0, authOk_ = 0, authFailed_ = 0, decrypted_ = 0;
    // Stage 4
    bool bridge_ = false, synthLoaded_ = false, autoAssign_ = true, slotsChanged_ = false;
    Synthetic synth_;
    enum class PadDevice { kIdle, kChecking, kFreeing, kBlocked } padDevice_ = PadDevice::kIdle;
    bool padCheckWanted_ = false, padFreeTried_ = false;
    std::future<paddevice::State> padTask_;
    std::array<Slot, kSlots> slots_ = {};
    // FollowPads: each pad's XInput player number
    static constexpr ULONGLONG kPlayerMs = 3000;  // the longest wait for XInput to show a change
    struct Placeholder {
        void* pad;
        int player;  // -1 while not known
    };
    std::vector<Placeholder> placeholders_;
    void* numbering_ = nullptr;   // the pad just made, until XInput shows it
    unsigned playersBefore_ = 0;  // the players in use just before it was made, as bits
    unsigned leaving_ = 0;        // the players whose pads were just removed
    // CheckPlayers: when it looks next, the player each slot was seen as last
    // time (-1: not known), and the rebuilds it did since the pads were last
    // all right.
    static constexpr ULONGLONG kCheckMs = 1000;
    static constexpr int kAutoRebuilds = 2;
    ULONGLONG checkAt_ = 0;
    int checkedAs_[kSlots] = {-1, -1, -1, -1};
    int autoRebuilds_ = 0, autoRebuildsTotal_ = 0;
    bool toldTaken_ = false, toldGaveUp_ = false;
    ULONGLONG settleBy_ = 0, lookedAt_ = 0;
    bool unnumbered_ = false;     // XInput doesn't show our pads: don't wait for it
    std::future<players::Seen> playersTask_;
    std::map<Mac, ControllerSettings> settings_;  // by radio address
    battery::Book batteries_;
    bool batteryLogFailed_ = false;
    telemetry::Log telemetryLog_;
    bool telemetryLogFailed_ = false;
    // desktop controls: on while gipui sees no game using the controllers
    bool desktop_ = false;
    std::unique_ptr<PointerOutput> pointer_ = std::make_unique<SendInputPointer>();
    LONGLONG rxQpc_ = 0;
    std::vector<double> inputGapsUs_, inputLatencyUs_, sendReportUs_, rumbleLatencyUs_;
    int rumblesForwarded_ = 0, padsCreated_ = 0, steerPrints_ = 0;
    ULONGLONG pairingEnds_ = 0;
    int savedChannel_ = 0;  // radio-channel.txt as read at start or last written
    int pick_ = 0;          // xone's choice: the first channel with the highest power
    std::map<uint8_t, Client> clients_;  // by wcid
    std::map<uint8_t, int> gipCounts_;
    std::map<std::pair<uint8_t, uint8_t>, int> subCounts_;  // (expansion index, command) -> packets
    std::map<uint32_t, int> otherEvents_;
    int associations_ = 0, encrypted_ = 0, otherFrames_ = 0, truncated_ = 0, lostEmpty_ = 0;
    int congestion_ = 0, congestionOver_ = 0;  // see CongestionReport
    std::deque<ULONGLONG> overReports_;         // over-limit congestion reports in the last kCongestionWindowMs
    double surveyBusy_[kNumChannels] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};  // SurveyChannels
    ULONGLONG leftAt_[kNumChannels] = {};       // when MoveChannel left each channel
    ULONGLONG lastMove_ = 0, beaconDue_ = 0;
    int moveAttempts_ = 0, moves_ = 0, moveConfirms_ = 0;
    // NonsenseCheck: frames from a group address, in all and in this window
    static constexpr ULONGLONG kNonsenseWindowMs = 5000;
    static constexpr int kNonsenseLimit = 100;
    int nonsense_ = 0, nonsenseNow_ = 0;
    // HearingCheck
    static constexpr ULONGLONG kDeafMs = 30000;
    ULONGLONG heardAt_ = 0;
    bool deaf_ = false, toldDeaf_ = false;
    // StalledCheck
    static constexpr ULONGLONG kStalledMs = 6000;
    bool radioStalled_ = false, stallRestart_ = true, anySpoke_ = false;
    int stalls_ = 0;
    std::map<Mac, ULONGLONG> toldNotConnected_;  // NotConnected: when each was last told
    int notConnectedSent_ = 0;
    ULONGLONG nonsenseCheckAt_ = 0;
    bool radioBroken_ = false;
    int gipSent_ = 0, slotMismatches_ = 0, reassociations_ = 0;
};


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

}  // namespace
