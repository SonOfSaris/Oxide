# Plan: our own driver for the Xbox Wireless Adapter

Written 2026-12-05. This plan builds on [feasibility.md](feasibility.md) and the tested prototypes in `tools/`.

## Goal

Run the Xbox Wireless Adapter (045E:02E6) from our own user-mode code instead of Microsoft's `mt7612US.sys` driver.

Games then see one built-in Windows virtual Xbox controller per real controller (`xboxgipsynthetic.dll`, proven in [gipvpad](../tools/gipvpad/README.md)). Our code sits between them:
- **Slot order:** we create the virtual pads in whatever order we choose.
- **Macros and remapping:** we write every report.
- **Rumble:** passed through to the real controller.
- **Power and pairing:** handled directly over the radio.
- **Visibility:** every packet goes through our code.

Windows never sees the real controllers, so nothing needs hiding. No third-party kernel driver is used; WinUSB is Microsoft's own inbox driver.

```
controller ))) radio ))) adapter ──USB──► WinUSB (Microsoft, inbox)
                                              │
                         our code: firmware upload, radio, pairing, GIP, auth
                                              │
                         xboxgipsynthetic.dll virtual pads ──► XInput / WGI / GameInput ──► games
                                              ▲ rumble callback ─┘ (sent back over the radio)
```

## What we are porting

The reference is [xone](https://github.com/dlundqvist/xone), the Linux kernel driver. Your adapter's firmware hash matches the one xone expects for 02E6.

| xone part | Lines (C) | What it does | Our version |
|---|---|---|---|
| `transport/mt76.c`, `.h` | ~1,500 | Firmware upload (ILM/DLM over vendor control and bulk transfers), registers, EFUSE, calibration, channel choice, beacon, client association, keys, LED | WinUSB control and bulk transfers |
| `transport/dongle.c` | ~1,600 | USB I/O, event and frame parsing, pairing (60 s window, 2 s channel hops), client slots, power-off | Threads plus overlapped WinUSB reads instead of URBs |
| `bus/protocol.c` (subset) | ~800 of 1,700 | GIP framing, chunking, announce, identify, status, input, rumble, LED, power | Reuse our `common/gip.h` knowledge |
| `auth/auth.c` | ~650 | Controller authentication, in two variants: RSA (v1) and ECDH (v2) | Windows CNG (bcrypt): RSA, ECDH P-256, SHA-256, HMAC. No OpenSSL. |

**USB facts from xone:**
- Bulk OUT endpoint `0x04` carries commands and frames.
- Bulk IN `0x05` carries MCU events (buffer `0x654`), and bulk IN `0x04` carries Wi-Fi frames (buffer `0x8400`).
- Firmware comes from `FW_ACC_00U.bin` in the local driver store. It is loaded at runtime and never redistributed.

**Windows ports worth reading:** [xow-win](https://github.com/sheilagithub/xow-win) (02E6) and [xwa-arm64](https://github.com/DChau10/xwa-arm64). Both are GPL-2.0 ports of xow, with WinUSB I/O but no authentication and no virtual pads of the kind we use. They are useful for WinUSB patterns, not as a base.

## Decisions to make before Stage 1

1. **License.**
   - Porting xone's code puts this project under the GPL (GPL-3.0-only since 2026-12-17; xone's "or later" allows that). That is fine for personal use; it matters only if you distribute it.
   - The alternative is a clean-room version from the MS-GIPUSB spec plus our own captures. That is much slower, and the radio layer has no public spec.
   - **Recommendation:** accept the GPL.
2. **Version control.**
   - The folder is not a git repository yet.
   - The port is large enough to need history and the ability to roll back.
   - **Recommendation:** `git init` before Stage 1.
3. **Test downtime.**
   - From Stage 1 until Stage 4 works, your controller only works while our tool is running.
   - Switching back to Microsoft's driver takes about a minute at any time (Stage 0).

## Stages

Each stage ends with something you can see, feel or measure. Each stage can be undone.

### Stage 0: Safety net (no code)

**Before:**
- Driver `mt7612US`, INF `oem41.inf` (section `MTWLAN.ndi.NT`), matched on `USB\VID_045E&PID_02E6`.
- Port `Port_#0001.Hub_#0005`, behind the ASMedia hub.

**Switch to WinUSB (inbox, no certificate, no Zadig):**
1. In Device Manager, open "Xbox Wireless Adapter for Windows" (also listed as "XBOX ACC").
2. Choose Update driver → Browse my computer → Let me pick.
3. Pick "Universal Serial Bus devices" → **WinUsb Device**.

**Switch back, either way:**
- The same steps, picking **Xbox Wireless Adapter for Windows**.
- Or, elevated, run `pnputil /remove-device "USB\VID_045E&PID_02E6\330387"` and then `pnputil /scan-devices`. Windows picks the matching Microsoft driver again.

**Done when:** the adapter has been switched to WinUSB and back, and the controller works normally again.

**Status: done (2026-12-05), and headless.** [gipbind](../tools/gipbind/README.md) switches both ways with no Device Manager and no replug, needing only one elevated run. After switching back, the controller reconnected by itself.
- **The removal route is a trap.** Its first version restored the driver by removing the device and rescanning, which stranded the adapter until a physical replug.
- **The working route** reinstalls Microsoft's driver node in place.

### Stage 1: Talk to the chip (`tools/gipdongle`, elevated console tool)

- Open the adapter through WinUSB, using the USB device interface `{A5DCBF10-6530-11D2-901F-00C04FB951ED}`.
- Read the chip ID and EFUSE (MAC address, calibration). This is read-only and proves register access.
- Upload the firmware, on both paths:
  - **Cold** (after a replug): the chip briefly disconnects from USB as part of its firmware startup. xone warns not to reset the device first.
  - **Warm** (Microsoft's driver left firmware running): reset only.

**Done when:** firmware is running, the MAC address is read, and **our code blinks the adapter's LED**.

**Status: done (2026-12-06).** [gipdongle](../tools/gipdongle/README.md) does all three:
- **Identity:** chip ID `0x7612` and the MAC address, read from EFUSE.
- **Firmware, both paths:**
  - **Cold:** the upload took 157 ms, and the chip started the firmware without dropping off USB.
  - **Warm:** a reset was enough.
- **LED:** the adapter visibly turned off and on in step with our commands. Register `0x78C` holds the LED mode.
- **Events:** the chip sent none in Stage 1. They started once Stage 2 brought the radio up.

### Stage 2: Radio up, controller associates

- Run xone's radio init: register setup, key-table clear, crystal and radio calibration, channel evaluation, beacon.
- Handle events:
  - The adapter's **pair button** (event `0x04`).
  - Client association.
  - Client lost (`0x0e`).
- Your controller is already paired to this adapter's radio address, so it should reconnect without re-pairing. This needs verifying.

**Done when:** turning the controller on makes it associate. We then receive its GIP announce: 045E:02DD, firmware 2.3.2385.0, the same data gipmon showed.

**Status: done (2026-12-06).** `gipdongle radio` ran xone's full radio init on the first try:
- **No re-pairing needed:** the controller connected 6.5 s after the radio came up.
- **The announce matched:** 045E:02DD, firmware 2.3.2385.0, hardware 2.1.1.1.
- **The pair button is reported** (event `0x04`) now that the radio runs.
- **For Stage 3:** the controller repeats its announce about every 510 ms until the host answers. That answer is the first thing to build.
- **Getting back:** after the run, the controller had not returned to Microsoft's driver 35 s later. In earlier runs, one press of its Xbox button brought it back.

### Stage 3: GIP session

- Handle announce, identify, status (battery) and input.
- **Authentication:** first try without it. xow never authenticated, and your controller runs old firmware. If input does not flow, port xone's RSA/ECDH handshake using CNG, and load the session key into the chip's AES table.
- **Send directly over the radio:** rumble (`0x09`), guide LED (`0x0A`) and power-off (`0x05`).

**Done when:**
- Button presses are logged.
- **Rumble sent over the radio buzzes the controller.**
- Power-off works with no admin trick.

**Status: done (2026-12-06), without authentication.** `gipdongle radio` runs the session as xone does: identify request, chunked identify, power on, LED, rumble stop.
- **Input:** both controllers sent input with no handshake. One is the original model (045E:02DD, firmware 2.3); the other is an Xbox One S (045E:02EA, firmware 4.8). Every button, the D-pad, the sticks and the triggers decode as xone describes.
- **Rumble over the radio** buzzed all four motors of the One S controller. The original controller's right trigger motor stayed silent even at full strength, so it is most likely broken.
- **Power off over the radio** works. The controller reports "disconnecting" within about 15 ms and is gone half a second later.
- **Not ported:** authentication, audio, and the Elite paddles.
- **Dead rumble motors can be detected** from the input alone: `gipdongle radio --motor-check`, with the triggers held part-way. The controllers report no battery voltage or current.
- **Recovery:** a session gone wrong can leave the chip in a state Microsoft's driver cannot start from (problem code 10). `gipbind microsoft` now resets the chip first.
- **For Stage 4:** the input report maps directly onto the virtual pad's report.

### Stage 4: Bridge to Windows' virtual controller

- Create one virtual pad per connected controller and remove it on disconnect.
- Translate each GIP input report into `SendReport` (the 14 bytes map almost directly).
- Translate the virtual pad's rumble callback into a GIP rumble command to the matching controller.

**Done when:**
- An XInput and Windows.Gaming.Input test program sees a normal controller.
- Rumble round-trips.
- We measure end-to-end added latency (target: under 2 ms).

**Status: working (2026-12-07); rumble and latency still to check.** `gipdongle bridge` and [gipui](../tools/gipui/README.md) run the bridge.
- **Virtual slots:** four slots, each one of Windows' virtual controllers.
  - Controllers are assigned to slots by radio address, by drag and drop in gipui or automatically to the first free slot.
  - A slot can keep its pad while its controller is off, so games keep its player number.
  - Pads can be re-created in slot order, so XInput's player numbers follow the slots.
- **Input:** each GIP input report goes to `SendReport` after the controller's deadzones, with the triggers scaled from 0–1023 to the pad's 0–65535.
- **Rumble:** game rumble comes back through the pad's callback and goes over the radio, at most every 10 ms per controller.
- **Played:** a two-player session in a game worked throughout, including random disconnects and reconnects. gipui matched each slot to its XInput player from the live state.
- **Found:** removing and creating virtual pads quickly (about 20 of each in ten seconds) once left Windows' `CreateController` hanging for good. Swapping slots now keeps both pads, and gipui names a hung call and exits without waiting for it.
- **Still open:**
  - the rumble round trip from a game;
  - a recorded latency figure (the driver prints one when it stops);
  - a Windows.Gaming.Input check with `gipcheck`.

### Stage 5: Move it into the helper service

- `gipsvc` (already SYSTEM) owns the adapter and the virtual pads, and starts at boot.
- `gipctl` gains: `pair`, `list` (from the radio), `off`, and slot order.
- Handle adapter unplug and replug, and PC sleep and resume. The sleep policy then turns controllers off over the radio.

**Done when:** after a reboot, turning the controller on just works in games, with no tool running by hand.

### Stage 6: Hardening

- **Several controllers:** the official limit is 8.
- **Channel interference:** Microsoft's driver re-evaluates channels while controllers are connected; xone does not.
- **Recovery:** firmware crash events (`0x0d`), and a log file.

## Features this unlocks (after Stage 4–5)

**Slot manager.** Choose which controller is player 1–4, then re-create the virtual pads in that order.

**Remapping and macros.** These are rules applied between the GIP input report and `SendReport`, for example:
- turbo
- swapped buttons
- recorded sequences
- per-game profiles via the foreground process

**Power policy over the radio:**
- off on sleep
- off after N idle minutes
- low-battery warnings

**Raw packet logging for any controller,** with no focus requirement.

## Risks

| Risk | Mitigation |
|---|---|
| Firmware load quirks: cold vs warm start, USB re-enumeration during startup | Follow xone's documented sequence; retry the way xone does; Stage 0 revert always available |
| Controller needs authentication | Port xone's auth with CNG (Stage 3) |
| Weaker interference handling than Microsoft's driver | Start with xone's channel evaluation; add re-evaluation in Stage 6 |
| Windows Update rebinds `mt7612US` | That simply restores the normal state; re-select WinUSB |
| Virtual pads need admin | Host them in the SYSTEM helper service (Stage 5) |
| Games treating synthetic pads differently | Test real games in Stage 4. Fallback: keep Microsoft's stack and use the virtual-pad approach without owning the adapter. |
