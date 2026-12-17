# Custom firmware for the Xbox One controller and Wireless Adapter: feasibility

Researched 2026-12-05. Claims marked **(unverified)** came from a single weak source or could not be confirmed.

## Summary

- **Controller firmware: not practical.**
  - Nobody has published a dump, patch or replacement for any Microsoft-made Xbox controller's firmware.
  - The radio is a custom Microsoft chip.
  - Update images for newer models end in what looks like an RSA signature block.
  - Getting past flash protection would likely erase the keys the controller needs to authenticate.
  - Treat this as out of scope.
- **Dongle firmware: technically easy, but you don't need it.**
  - The adapter has no flash. Windows uploads a 70 KB image to it on every plug-in, and nothing signs that image.
  - So you could patch it and couldn't brick the adapter by doing so.
  - But that firmware is only a thin radio layer. Pairing, slot assignment, encryption keys and power-off are all decided by the **driver on the PC**.
- **What you want is a custom host driver that takes over the dongle.**
  - That gives you macros, slot ordering, power and sleep control, and full packet visibility.
  - The open-source Linux driver [xone](https://github.com/dlundqvist/xone) already does all of this, and it supports your exact adapter (your firmware's hash matches xone's expected hash).
  - Every goal on the list can be reached from the PC side.

## Your hardware (checked on this PC)

| | Adapter | Controller |
|---|---|---|
| USB ID | `045E:02E6` | `045E:02DD` |
| Model | 1713, the original large "Xbox Wireless Adapter for Windows" | 1697, the 2015 Xbox One pad with a 3.5 mm jack and no Bluetooth |
| Silicon | MediaTek MT76x2U family. Exact part is MT7612U or MT7600U **(unverified)** | NXP Kinetis KL26 MCU **(unverified, one forum post)**, a custom Microsoft Wi-Fi-style radio (2.4 and 5 GHz, FCC ID C3K1697), and a DA7212 audio codec |
| Driver | `mt7612US.sys` 21.50.45.656 (2015-12-08), Xbox build branch `th2_xbox_rel_1602` | `xinputhid` over `xboxgip.sys` |
| Firmware | `FW_ACC_00U.bin`, 70,008 bytes, built 2015-09-16, SHA-256 `080ce409…3a223` (the hash xone expects for 02E6) | Not on Microsoft's current firmware CDN index |

Windows also treats the adapter as a network card ("Ethernet 2"). Its only protocol binding is "Xbox Game Input Protocol Driver" (`ms_xboxgip`).

Steam's "Xbox Controller Enhanced Features" driver package (`steamxboxndi.inf`) is staged on this PC.
- It is an NDIS lightweight filter on media type `xboxwirelessinput`. That means it sits between the adapter driver and `xboxgip.sys` and can modify packets.
- It is not currently bound.

## How the stack fits together

```
Controller ──(802.11-style radio, AES-CCMP encrypted, GIP packets inside)──► Adapter (MT76 MAC firmware, RAM only)
                                                                              │ USB bulk endpoints
                                                         mt7612US.sys  (NDIS miniport, "Ethernet 2")
                                                              │   ◄── a filter driver can sit here (what Steam does)
                                                         xboxgip.sys   (NDIS protocol driver, GIP stack, \\.\XboxGIP)
                                                              │
                                                child USB device 045E:02DD ─► xinputhid ─► XInput / Windows.Gaming.Input / GameInput
```

**GIP (Gaming Input Protocol)** is the message protocol the controller speaks.
- Microsoft published the USB form of it in Sept 2024 as [MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/e7c90904-5e21-426e-b9ad-d82adeee0dbc).
- The wireless layer between the adapter and the PC is not documented by Microsoft. xow and xone reverse-engineered it.

## Part 1: Controller firmware

- **No prior work.**
  - The well-known "Xbox controller SWD dump" write-up ([wrongbaud](https://wrongbaud.github.io/posts/stm-xbox-jtag/)) is about a third-party PDP wired controller.
  - No SWD pinout, flash dump or readout-protection status has been published for any Microsoft model.
- **Updates.** Firmware updates go through GIP command `0x0C` ("UFU").
  - [xboxctl](https://github.com/bb441db/xboxctl) reverse-engineered that update protocol.
  - xboxctl lists the 1697 (codename LANG) as untested.
  - Microsoft's firmware CDN no longer carries 1697 images.
- **Image format (newer controllers).** Images for the Series pad (1914) have:
  - signed parts that end in a 0x180-byte block, probably RSA-3072;
  - one encrypted or compressed part;
  - a bootloader that updates never rewrite.
- **The radio is a separate custom Microsoft chip.**
  - It is X872519 on the 1537. Newer models use the X905893.
  - Even with the MCU fully under your control, the radio's own firmware stays a black box.
- **Risk.** If the KL26 has flash security set, the only way in is a mass erase. That would wipe Microsoft's firmware and probably the identity keys used for authentication, which would leave you with a dead controller.

**If you want controller-side features anyway, use a mod board instead.**
- These boards solder onto button lines, trigger Hall-sensor lines and stick lines, and leave the stock firmware alone.
- Examples are commercial rapid-fire chips (7 Watts has wiring diagrams for the 3.5 mm jack revision) and the open-source [ROTA](https://github.com/justcallmekoko/ROTA) ESP32 board.
- The advantage is that macros then work on any host, including a console.

## Part 2: Adapter firmware

- **No flash memory.**
  - The driver DMAs the image into RAM (ILM at `0x080000`, DLM at `0x110800`) on every cold plug.
  - The only persistent storage is EFUSE, which holds the MAC address and radio calibration.
  - EFUSE is one-time programmable. **Never write to it.**
- **Nothing visible verifies the image.**
  - The file is exactly a 32-byte header plus the code section (ILM) plus the data section (DLM), with no room for a signature or CRC.
  - The same chip family also runs MediaTek's generic Wi-Fi firmware under Linux `mt76x2u`.
- **Reverse-engineering tools exist.**
  - The microcontroller is most likely an Andes NDS32 core (unverified). Mainline Ghidra ships an NDS32 processor module.
  - [Nullcon 2025](https://nullcon.net/talk/unlock-hidden-superpowers-in-mediatek-wi-fi-chips/) covered patching MediaTek NDS32 Wi-Fi firmware.
  - Nobody has published a disassembly of `FW_ACC_00U.bin`.
- **What patching would buy you:** only radio-level things, such as channel behavior, transmit power, or sniffing other controllers.
  - None of your goals need it.

## Part 3: What runs where (from xone and xow source)

| Function | Where it runs |
|---|---|
| Firmware upload, radio init, calibration | Host |
| Channel selection | Host evaluates 12 channels and picks one. The Windows driver also changes channel under interference; xone doesn't. |
| Pairing mode, beacon contents | Host rewrites the beacon with the Microsoft vendor element and answers pairing requests |
| **Slot assignment** (WCID 1–16) | **Host.** It takes the first free slot today; a custom driver can use any policy. |
| Authentication and session key | Host does the ECDH handshake and key derivation, then loads the key into the chip's AES table |
| Encryption of radio traffic | Dongle hardware |
| Building and parsing GIP frames | Host |
| **Power off a controller** | **Host** sends GIP command `0x05` with OFF (value 4) |
| Detecting a lost controller | Dongle raises "client lost". Host frees the slot. |
| ACKs, retries, beacon timing | Dongle firmware |

The official limit is 8 controllers per adapter (4 with chat headsets, 2 with stereo headsets). xone allocates 16 slots, but whether more than 8 work is unverified.

## Part 4: Your goals, mapped to routes

| Goal | With Windows' stock drivers | With your own driver that takes over the dongle |
|---|---|---|
| Macros | Steam Input or reWASD. Doing it yourself needs a virtual controller plus HidHide to hide the real one. | Intercept input and emit a virtual controller |
| Rearrange slots | XInput documents the slot as "not modifiable". Steam Input can reorder, but only in Steam games. | You choose the order |
| Power off a controller | **Works on this PC** through the undocumented `\\.\XboxGIP_Admin` IOCTL ([gippower](../tools/gippower/README.md), after [xbpoweroff](https://github.com/Leclowndu93150/xbpoweroff)). Needs administrator rights; the installed [helper service](../tools/gipsvc/README.md) does it on request with no UAC prompt (`gipctl off`). | GIP `0x05` OFF. xone already has this. |
| Sleep and idle policy | Off-on-PC-sleep is built into the [helper service](../tools/gipsvc/README.md). The same IOCTL's idle-disconnect sub-commands are **unverified**. | Your own policy, such as turning controllers off on PC sleep or after N minutes |
| Guide LED brightness | Writing GIP `0x0A` to `\\.\XboxGIP` works without admin ([xbledctl](https://github.com/Leclowndu93150/xbledctl)) | GIP `0x0A` |
| Battery and firmware version | `XInputGetBatteryInformation`; `GipGameControllerProvider.FirmwareVersionInfo` | Status `0x03` and announce `0x02` packets |
| Raw packet view | Read `\\.\XboxGIP` ([format notes](https://gist.github.com/TheNathannator/bcebc77e653f71e77634144940871596)); GameInput v3+ raw reports | Everything, including radio events and pairing |

## Part 5: Ways to build it

| Option | What it is | Effort | Main costs |
|---|---|---|---|
| **A. Stock stack plus tools** | Read `\\.\XboxGIP`, use the LED and power-off tricks, use Steam Input for macros | Low | No real slot control. Macros only inside Steam or reWASD. |
| **B. User-mode adapter driver (recommended)** | Put WinUSB on the adapter and port xone's adapter, radio and auth logic to Windows user mode. Expose controllers as virtual pads. | Medium–high | Microsoft's driver is replaced for that adapter. Windows Update may put it back. The virtual pad backend is a weak spot (below). |
| C. Kernel filter driver | An NDIS filter between `mt7612US` and `xboxgip`, as Steam does. It modifies GIP in flight, so games still see the real controller. | High | Kernel crashes. Needs test-signing mode, which many anti-cheat games refuse to run under, or paid driver signing. |
| D. Linux bridge box | A Raspberry Pi running xone that presents controllers to the PC over USB gadget mode | Medium | Extra hardware and latency. No precedent found. |
| E. Patch adapter firmware | NDS32 reverse engineering | High | Doesn't serve any of your goals |
| F. Controller mod board | Soldered board inside the controller | Medium (hardware) | Per-controller work. Fixed functions. |

**Existing Windows experiments for option B.** All are small and from 2026; treat them as references, not dependencies.

| Project | Approach | Adapter support |
|---|---|---|
| [sheilagithub/xow-win](https://github.com/sheilagithub/xow-win) | WinUSB + libusb + ViGEm | 02E6 |
| [DChau10/xwa-arm64](https://github.com/DChau10/xwa-arm64) | xow-derived, ViGEm | 02FE (02E6 untested) |
| [zfleeman/xbox-nano-wireless-adapter-fix](https://github.com/zfleeman/xbox-nano-wireless-adapter-fix) | Python port of xone | 02FE |
| [Ktoto59/xone-windows-wireless](https://github.com/Ktoto59/xone-windows-wireless) | Feeds controllers back to Windows' own GIP driver through usbip-win2, so they look native. Windows 11 only. | — |

## Recommended path

1. **Explore with no driver changes.**
   - Build a small tool that opens `\\.\XboxGIP` and logs raw packets: input, battery status, announce/firmware version.
   - Also try LED brightness.
   - This teaches the protocol on your real hardware with no risk.
   - **Done:** see [tools/gipmon](../tools/gipmon/README.md) and "Confirmed on this PC" below. LED brightness is still to try.
2. **Test power-off on the stock stack.**
   - Try the `XboxGIP_Admin` power-off and idle-disconnect commands on your adapter on Windows 10.
   - If they work, option A already covers power management.
   - **Done for power-off:** it works as administrator; see "Confirmed on this PC" below. Idle-disconnect is still untested.
3. **Prototype option B.** The detailed staged plan is now in [dongle-driver-plan.md](dongle-driver-plan.md).
   - Run one of the existing ports, or write a minimal WinUSB driver: firmware upload → pairing → one controller → input logged.
   - Base it on xone rather than xow. Only xone has the wireless authentication code that newer controller firmware needs.
4. **Build the features** on that driver: a slot manager, a macro engine, power and sleep policy, and a tray UI.

## Risks and caveats

- **Virtual controller backend.**
  - ViGEmBus was retired in Nov 2023. Its signed installer still works, but there is no open-source successor; nefarius's "VirtualPad" is commercial and partner-only.
  - An emulated Xbox 360 pad loses Xbox One features like trigger rumble.
  - The usbip route (Ktoto59) avoids this but is very experimental.
  - **Resolved:** Windows' built-in virtual controller (`xboxgipsynthetic.dll`) works on this PC. See the section on it below.
- **Reverting.** Switching the adapter to WinUSB disables Microsoft's stack for it. To undo it, reinstall the original driver in Device Manager. Keep a note of `oem41.inf`.
- **Channel handling.** xone never changes channel once controllers are connected. A port may handle Wi-Fi interference worse than Microsoft's driver.
- **Licensing.** xone's code is **GPL-2.0-or-later**. Porting it keeps this project under the GPL: it is GPL-3.0-only, which xone's "or later" allows.
  - The adapter firmware is Microsoft's. Load it from the local driver store and never redistribute it.
- **Online games.** Macros and turbo functions may break the terms of service of competitive online games.

## Confirmed on this PC with gipmon (2026-12-05)

Step 1 of the recommended path is done: [tools/gipmon](../tools/gipmon/README.md) reads `\\.\XboxGIP` on Windows 10 19045 with the 1713 adapter and 1697 controller, with no admin rights.

**Startup replay**
- The re-enumerate IOCTL (`0x40001CD0`) replays the announce, descriptor and status messages.
- The IOCTL has to come before the first read. With a read already pending, nothing is replayed.

**Device ID**
- The 64-bit device ID is the controller's radio address, little-endian: `00001C48718AED7E` is address `7e:ed:8a:71:48:1c`.
- It is the same ID that appears in the controller's Windows PnP instance path.

**Controller identity**
- Firmware is **2.3.2385.0**, hardware 2.1.1.1.
- The descriptor lists supported firmware protocol versions 1.0 through 2.3.
- Battery: High, AA batteries (status byte `0x86`).

**Descriptor layout on `\\.\XboxGIP`**
- The block offsets are relative to payload+20 (VID/PID plus 16 unknown bytes).
- Interfaces: `IController`, `IGamepad`, `NavigationController`. There is no audio format, even though the 1697 has a 3.5 mm jack. Audio presumably goes another way (unverified).
- Device-defined commands: `0x20` input (max 14 bytes) and `0x09` rumble (max 60 bytes).
- Their direction bits are `0x10` = from device and `0x08` = to device. TheNathannator's notes have these the other way round.

**Focus messages**
- The driver sends `0xE0` focus messages tagged with the controller's ID: 1 when gipmon's window gains focus, 0 when it loses it.

**Not yet verified:** input report decoding against real button presses. It needs someone to use the controller while the gipmon window has focus.

**Power-off** was tested with [tools/gippower](../tools/gippower/README.md).

| Method | Needs admin? | Result |
|---|---|---|
| GIP POWER packet (`0x05`, mode off) written to `\\.\XboxGIP` | No | Refused, error 87. Only the LED command gets through. |
| Control IOCTL `0x40001C4C` on `\\.\XboxGIP` | No | Refused, error 5 (access denied) |
| `XInputPowerOffController` (`xinput1_4.dll` ordinal 103) | No | Refused, error 1167 ("not connected") although the pad sits in XInput slot 0. It only covers Xbox 360 wireless pads. |
| Control IOCTL `0x40001C4C`, sub-command `0x02`, on `\\.\XboxGIP_Admin` | Yes | **Works.** The controller turned off within 5 s and left Windows' device list. |

- **Administrator is enough on this machine; SYSTEM isn't needed.** xbpoweroff needed SYSTEM on Windows 11 24H2.
- **What this means for the real tool:** it needs a small privileged helper, for example a service installed once, that the normal app asks to power controllers off. Then nobody has to approve a UAC prompt each time.

**The helper is built and installed.** [gipsvc and gipctl](../tools/gipsvc/README.md):
- The service `XboxGipHelper` runs from Program Files and starts automatically. It answers `status`, `list` and `off` on a local named pipe.
- `gipctl off`, run as a normal user, turned the controller off. It was gone from the driver after 406 ms.
- **Which account it needs:**
  - LocalService can use neither interface.
  - Even LocalSystem is refused (error 5) on `\\.\XboxGIP`'s control IOCTL, which contradicts xbpoweroff's reverse-engineering notes.
  - So the service runs as LocalSystem and goes through `\\.\XboxGIP_Admin`.
- **Sleep policy:**
  - The helper turns every controller off when Windows announces sleep (`PBT_APMSUSPEND`). It is on by default and switched with `gipctl policy sleep on|off`.
  - It has not yet been verified with a real sleep.

## Windows' built-in virtual Xbox controller (confirmed 2026-12-05)

This changes the plan for virtual controllers.

**What it is.**
- Windows 10 (2004 and later) ships `xboxgipsynthetic.dll`, and `xboxgipsynthetic.inf` defines an "Xbox Virtual Game Controller" device (`SWD\XBOXGIP_SYNTHETIC`).
- That device sits on Microsoft's own `xboxgip` driver. Windows' public gamepad-injection API (`InputInjector`) is built on it.
- Windows 11 additionally ships `XboxSyntheticDeviceExt.inf`, which maps third-party pads (DualSense, 8BitDo, ROG Ally…) onto a synthetic Xbox controller.

**What the prototype showed** ([tools/gipvpad](../tools/gipvpad/README.md)):
- Creating a controller needs admin (or our SYSTEM helper).
- Once created, an unelevated, unrelated process saw it as a normal XInput controller with exactly the values sent.
- 0 of 808 reports failed.
- Create and remove repeat cleanly.

**Why this matters.** Virtual controllers no longer need ViGEmBus, its retired third-party kernel driver, or emulating an Xbox 360 pad.

**The target architecture becomes:**
1. WinUSB, Microsoft's own inbox driver, on the adapter. Microsoft's Xbox stack no longer sees the real controllers, so there is **nothing to hide**.
2. A user-mode adapter driver ported from xone: radio, pairing, input, rumble, battery, power.
3. One built-in virtual Xbox controller per real controller, created in whatever order we choose (slots). Our code writes every report (macros, remapping).

No third-party kernel driver is involved, and there is no test-signing mode.

**Rumble works.** Game rumble comes back through `RegisterReportCallback`: the callback is `(pad, kind, buffer, size)`, and kind 0 delivers a 12-byte GIP-style rumble payload. `XInputSetState` from another process arrived about 1 ms later, with motor strength scaled 0–100.

**Rumble reaches the real controller.**
- `gipvpad --forward-rumble` sent rumble meant for the virtual pad on to the real 1697 controller, through XInput, about 1 ms after the game-style sender issued each command. You felt the forwarded pattern.
- Plain `XInputSetState` on the real controller buzzes it with no admin, and you felt that directly.
- In the finished driver, forwarding will go straight over the radio as a GIP rumble command instead.

**Slots.** Real and virtual pads coexist; a new virtual pad takes the first free XInput slot.

**Still open:** whether Windows.Gaming.Input and GameInput see the virtual controller (and send trigger rumble).

## Open questions

- Exact adapter chip (MT7612U or MT7600U) and the 1697's MCU. Could be settled by opening the hardware or reading FCC internal photos.
- What the `XboxGIP_Admin` idle-disconnect sub-commands (`0x03`/`0x04`) actually do. Power-off (`0x02`) is confirmed.
- Whether HidHide hides controllers from Windows.Gaming.Input and GameInput, not just XInput.
- Whether more than 8 controllers work on one adapter.
- Whether the adapter's ROM does any hidden image check. Nothing visible suggests one.

## Sources

**Specs and APIs**
- [MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/e7c90904-5e21-426e-b9ad-d82adeee0dbc)
- [XInput getting started](https://learn.microsoft.com/en-us/windows/win32/xinput/getting-started-with-xinput)
- [GipGameControllerProvider](https://learn.microsoft.com/en-us/uwp/api/windows.gaming.input.custom.gipgamecontrollerprovider)
- [LegacyGipGameControllerProvider](https://learn.microsoft.com/en-us/uwp/api/windows.gaming.input.preview.legacygipgamecontrollerprovider)
- [GameInput raw reports](https://devdocs.xbox.com/reference/input/gameinput/structs/gameinputrawdevicereportinfo)

**Drivers**
- [xone (dlundqvist fork)](https://github.com/dlundqvist/xone) and its [firmware script](https://github.com/dlundqvist/xone/blob/master/install/firmware.sh)
- [xow](https://github.com/medusalix/xow)
- [SDL3 GIP driver](https://github.com/libsdl-org/SDL/blob/main/src/joystick/hidapi/SDL_hidapi_gip.c)
- [`\\.\XboxGIP` notes](https://gist.github.com/TheNathannator/bcebc77e653f71e77634144940871596)

**Windows tools**
- [xbledctl](https://github.com/Leclowndu93150/xbledctl)
- [xbpoweroff](https://github.com/Leclowndu93150/xbpoweroff)
- [Habr write-up on GIP power-off](https://habr.com/en/articles/1018726)
- [ViGEm end of life](https://docs.nefarius.at/projects/ViGEm/End-of-Life/)
- [HidHide](https://github.com/nefarius/HidHide)
- [Steam Xbox driver notes](https://store.steampowered.com/oldnews/80622)

**Hardware**
- [TechInsights Xbox One teardown](https://www.techinsights.com/blog/xbox-one-teardown)
- [iFixit 1697 teardown](https://ts.ifixit.com/Guide/Xbox+One+Wireless+Controller+1697+Teardown/47065)
- [FCC C3K1697](https://fccid.io/C3K1697)
- [FCC C3K1713](https://fccid.io/C3K1713)
- [xboxctl update protocol](https://bb441db.github.io/xboxctl/protocol/)
- [wrongbaud PDP SWD write-up](https://wrongbaud.github.io/posts/stm-xbox-jtag/)
- [ROTA](https://github.com/justcallmekoko/ROTA)

**Adapter firmware**
- [Kaitai Andes firmware format](https://formats.kaitai.io/andes_firmware/)
- [ghidra-AndeStar](https://github.com/shuffle2/ghidra-AndeStar)
- [Nullcon 2025 MediaTek talk](https://nullcon.net/talk/unlock-hidden-superpowers-in-mediatek-wi-fi-chips/)
