// SPDX-License-Identifier: GPL-3.0-only
//
// gipdongle: Stage 1 of our own driver for the Xbox Wireless Adapter
// (045E:02E6, MediaTek MT76x2U). Talks to the adapter's chip through WinUSB
// (run `gipbind winusb` first): reads the chip ID and MAC address from EFUSE,
// starts Microsoft's firmware (warm reset, or a full upload after a cold
// start), drives the adapter's LED, and logs events the chip sends. Stage 2:
// brings the radio up the way xone does (registers, key tables, calibration,
// channel choice, beacon), turns pairing on and accepts controllers that
// associate. Stage 3: runs each controller's GIP session (identify, power on,
// LED, input, rumble, power off) over the radio, without authentication.
//
// Register access, EFUSE reads, MCU command framing, the firmware upload and
// the radio init are ported from xone's transport/mt76.c; event, frame and
// client handling from transport/dongle.c; the GIP session from
// bus/protocol.c and driver/gamepad.c:
//   Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
//   https://github.com/dlundqvist/xone (GPL-2.0-or-later)
//   Modified for this project, starting 2026-12-06; see the git history.
//
//   gipdongle info                  chip ID, MAC, firmware state (read-only)
//   gipdongle reset                 reset the chip's MCU (Linux mt76's vendor reset)
//   gipdongle demo [--seconds N]    start firmware, LED sequence, log events
//   gipdongle radio [--seconds N] [--trigger-test | --motor-check] [--auth]
//                                   start firmware and radio, pair, run each
//                                   controller's GIP session, log input, rumble test
//   gipdongle radio --jack-test     also start the headset jack's audio and play a quiet tone
//   gipdongle radio --headphones [--device NAME] [--copy]
//                                   what Windows plays goes to every controller's headset
//                                   jack (bridge too): Windows' output switches to a device
//                                   that plays nowhere (picked automatically, or NAME) while
//                                   a controller plays; with --copy the speakers play along
//   gipdongle authtest              check the handshake's crypto (no adapter needed)
// The security handshake (--auth) is ported from xone's auth/auth.c and
// auth/crypto.c (Copyright (C) 2023 Severin von Wnuck-Lipinski); see auth.h.
// See tools/gipdongle/README.md.

#include "driver.h"

#include <timeapi.h>

#pragma comment(lib, "winmm.lib")

namespace {

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

int CmdInfo() {
    Dongle d;
    if (!d.Open()) return 1;
    d.PrintPipes();
    return PrintIdentity(d) ? 0 : 1;
}

// Resets the chip's MCU, so the next driver finds it without running firmware.
int CmdReset() {
    Dongle d;
    if (!d.Open()) return 1;
    uint32_t before = 0, after = 0;
    d.Read(kFceDmaAddr | kTypeCfg, &before);
    printf("Firmware state before: FCE_DMA_ADDR=0x%08X\n", before);
    if (!d.ResetMcu()) {
        printf("MCU reset request failed: %s\n", Err().c_str());
        return 1;
    }
    printf("MCU reset sent.\n");
    Sleep(50);
    for (int i = 0; i < 20 && !d.Read(kFceDmaAddr | kTypeCfg, &after); ++i) Sleep(50);
    printf("Firmware state after:  FCE_DMA_ADDR=0x%08X (%s)\n", after, after ? "firmware still in RAM" : "no firmware");
    return 0;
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

void PrintOutputDevices(const std::vector<loopback::OutputDevice>& all) {
    printf("The output devices:\n");
    for (const auto& o : all) printf("  %s%s\n", o.name.c_str(), o.isDefault ? "  (Windows' default)" : "");
}

// The output device whose name contains `part` (any case), or empty with a
// message and the list of devices.
std::wstring FindOutputDevice(const std::wstring& part, std::string* name) {
    auto lower = [](std::string v) {
        for (auto& ch : v) ch = char(tolower(static_cast<unsigned char>(ch)));
        return v;
    };
    const std::string want = lower(loopback::Utf8(part.c_str()));
    std::vector<loopback::OutputDevice> all = loopback::ListOutputDevices(), hits;
    for (const auto& o : all) {
        const std::string n = lower(o.name);
        if (n == want) {  // an exact name wins
            hits = {o};
            break;
        }
        if (!want.empty() && n.find(want) != std::string::npos) hits.push_back(o);
    }
    if (hits.size() == 1) {
        *name = hits[0].name;
        return hits[0].id;
    }
    printf("%s output device has \"%s\" in its name. ", hits.empty() ? "No" : "More than one", want.c_str());
    PrintOutputDevices(all);
    return {};
}

// Stage 2: firmware, xone's radio init, pairing on for 60 s, then accept
// controllers and log what they send.
int CmdRadio(int seconds, RumbleTest test, bool bridge, bool auth, bool jackTest, bool headphones, bool copy,
             const std::wstring& devicePart) {
    std::wstring device;  // empty without --device: picked automatically, by the driver as in gipui
    std::string deviceName;
    if (headphones) {
        if (devicePart.empty()) {
            std::string why;
            const std::vector<loopback::OutputDevice> all = loopback::ListOutputDevices();
            const loopback::OutputDevice o = loopback::AutomaticOutput(all, &why);
            if (o.id.empty() && !copy) {
                printf("No output device found that plays nowhere (%s). Pick the controllers' own output with\n"
                       "--device NAME, or use --copy. ", why.c_str());
                PrintOutputDevices(all);
                return 2;
            }
            if (!o.id.empty()) deviceName = o.name + ", picked automatically";
        } else if ((device = FindOutputDevice(devicePart, &deviceName)).empty()) {
            return 2;
        }
    }

    std::vector<uint8_t> fw;
    if (!LoadFirmwareFile(&fw)) return 1;

    Dongle d;
    if (!d.Open()) return 1;
    if (!PrintIdentity(d)) return 1;
    if (!StartFirmware(d, fw)) return 1;

    if (bridge) {
        // xboxgipsynthetic.dll uses COM. COM is deliberately never uninitialized:
        // the DLL keeps COM objects alive after RemoveController (see gipvpad).
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(co)) {
            printf("CoInitializeEx failed: 0x%08lX\n", static_cast<unsigned long>(co));
            return 1;
        }
        if (!gip::IsElevated()) printf("Note: creating virtual pads needs administrator rights.\n");
    }

    d.FlushInPipes();
    Inbox inbox;
    g_inbox = &inbox;
    std::atomic<bool> stop{false};
    std::thread events(PipeReader, d.usb(), kEpInEvents, kEventBufLen, &stop, &inbox);
    std::thread frames(PipeReader, d.usb(), kEpInWlan, kWlanBufLen, &stop, &inbox);

    Radio radio(d);
    radio.SetRumbleTest(test);
    radio.SetAuth(auth);
    radio.OpenBatteryLog(BatteryLogFile());
    radio.OpenTelemetryLog(TelemetryLogFile());
    radio.SetJackTest(jackTest);
    if (headphones) radio.SetHeadphones(true, device, copy);
    if (jackTest) timeBeginPeriod(1);  // audio goes out every 8 ms; the default timer ticks every 15.6 ms
    int rc = 0;
    if ((!bridge || radio.EnableBridge()) && radio.Init() && radio.TogglePairing(true)) {
        printf("Radio up%s. Listening for %d s: turn the controller on; the adapter's pair button\n"
               "starts another 60 s of pairing.\n",
               bridge ? ", bridging controllers to virtual pads" : "", seconds);
        if (auth || jackTest || headphones)
            printf("Each controller is authenticated (security handshake) after it identifies.\n");
        if (headphones) {
            printf("Headphones: what Windows plays goes to each controller's headset jack, at the recorded\n"
                   "device's Windows volume (the jack's own volume is %u).\n",
                   unsigned(ControllerSettings().headphoneVolume));
            if (deviceName.empty())
                printf("Copying Windows' default output; it keeps playing there too.\n");
            else
                printf("While a controller plays, Windows' output is %s; it switches back after.%s\n",
                       deviceName.c_str(), copy ? "\nThe speakers play along." : "");
        }
        if (jackTest)
            printf("Headset jack test: once the jack appears, its audio starts and a quiet 440 Hz tone plays\n"
                   "(3 s at -30 dB, 3 s at -20 dB, three times; speaker volume %u). Keep the headset off your ears.\n",
                   unsigned(kJackTestVolume));
        ULONGLONG end = GetTickCount64() + ULONGLONG(seconds) * 1000;
        RaisedThread raised;  // inputs and sound ahead of a busy game
        Message m;
        auto handle = [&radio, &m] {
            radio.SetRxTime(m.rxQpc);
            radio.HandleMessage(m.data.data(), m.data.size());
        };
        while (GetTickCount64() < end) {
            // Short waits while game rumble is held back by the 10 ms spacing.
            if (inbox.Pop(&m, radio.AudioPending() ? 1 : radio.RumblePending() ? 2 : radio.PadsPending() ? 5 : 100))
                handle();
            radio.PumpRumble();
            radio.Tick();
        }
        // Turn controllers off over the radio and give them 5 s to leave (as xone does).
        if (radio.PowerOffClients()) {
            end = GetTickCount64() + 5000;
            while (radio.HasClients() && GetTickCount64() < end)
                if (inbox.Pop(&m, 100)) handle();
            printf("  %s %s\n", Now().c_str(),
                   radio.HasClients() ? "a controller was still connected after 5 s" : "all controllers left");
        }
        radio.Shutdown();
        radio.PrintSummary();
    } else {
        printf("Radio init failed.\n");
        rc = 1;
    }
    stop = true;
    events.join();
    frames.join();
    g_inbox = nullptr;
    if (jackTest) timeEndPeriod(1);
    return rc;
}

// The handshake's crypto on its own: PRF, RSA and ECDH through Windows CNG.
int CmdAuthTest() {
    printf("Security handshake self-test (Windows CNG):\n");
    bool ok = gipauth::SelfTest();
    printf(ok ? "All checks passed.\n" : "Some checks FAILED.\n");
    return ok ? 0 : 1;
}

void Usage() {
    printf(
        "gipdongle: run the Xbox Wireless Adapter from our own code over WinUSB (Stages 1-4)\n\n"
        "  gipdongle info                  chip ID, MAC, firmware state (read-only)\n"
        "  gipdongle reset                 reset the chip's MCU (Linux mt76's vendor reset)\n"
        "  gipdongle demo [--seconds N]    start firmware, LED sequence, log events (default 10 s)\n"
        "  gipdongle radio [--seconds N] [--trigger-test | --motor-check]\n"
        "                                  start firmware and radio, pair, run each controller's GIP\n"
        "                                  session: log input, rumble test, power off at the end\n"
        "                                  (default 120 s). --trigger-test: only the triggers, at full\n"
        "                                  strength. --motor-check: each motor at full strength for\n"
        "                                  6 s against quiet windows, measuring input and status.\n"
        "  gipdongle bridge [--seconds N]  like radio, and every controller gets one of Windows' built-in\n"
        "                                  virtual Xbox controllers: input goes to it, game rumble comes\n"
        "                                  back over the radio (needs admin; default 120 s)\n"
        "  --auth (radio, bridge)          authenticate each controller (security handshake, as xone\n"
        "                                  does), then encrypt the link; needed for the headset jack\n"
        "  --jack-test (radio)             also start the headset jack's audio and play a quiet test tone\n"
        "  --headphones (radio, bridge)    what Windows plays goes to every controller's headset jack\n"
        "                                  (implies --auth), at the recorded device's Windows volume.\n"
        "                                  Windows' output switches to the controllers' own output, one\n"
        "                                  that plays nowhere, while a controller plays, and back after.\n"
        "                                  It is picked automatically (Steam's virtual output or\n"
        "                                  Voicemeeter VAIO3 Input), or:\n"
        "    --device NAME                 the controllers' own output; NAME: part of its name\n"
        "    --copy                        the speakers play along\n"
        "  gipdongle authtest              check the handshake's crypto (no adapter needed)\n\n"
        "The adapter must be on WinUSB first: 'gipbind winusb' (elevated). 'gipbind microsoft'\n"
        "restores Microsoft's driver.\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    KeepProcessResponsive();
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        Usage();
        return 2;
    }
    std::wstring cmd = argv[1];
    if (cmd == L"info" && argc == 2) return CmdInfo();
    if (cmd == L"reset" && argc == 2) return CmdReset();
    if (cmd == L"authtest" && argc == 2) return CmdAuthTest();
    if (cmd == L"demo" || cmd == L"radio" || cmd == L"bridge") {
        int seconds = cmd == L"demo" ? 10 : 120;
        RumbleTest test = cmd == L"bridge" ? RumbleTest::kNone : RumbleTest::kShort;
        bool auth = false, jackTest = false, headphones = false, copy = false;
        std::wstring device;
        for (int i = 2; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a == L"--seconds" && i + 1 < argc) {
                seconds = _wtoi(argv[++i]);
            } else if (a == L"--trigger-test" && cmd == L"radio") {
                test = RumbleTest::kTriggers;
            } else if (a == L"--motor-check" && cmd == L"radio") {
                test = RumbleTest::kCheck;
            } else if (a == L"--auth" && cmd != L"demo") {
                auth = true;
            } else if (a == L"--jack-test" && cmd == L"radio") {
                jackTest = true;
            } else if (a == L"--headphones" && cmd != L"demo") {
                headphones = true;
            } else if (a == L"--copy" && cmd != L"demo") {
                copy = true;
            } else if (a == L"--device" && cmd != L"demo" && i + 1 < argc) {
                device = argv[++i];
            } else {
                Usage();
                return 2;
            }
        }
        if (cmd == L"demo") return CmdDemo(seconds);
        return CmdRadio(seconds, test, cmd == L"bridge", auth, jackTest, headphones, copy, device);
    }
    Usage();
    return 2;
}
