# gipvpad

gipvpad is a prototype for Windows' built-in virtual Xbox controller, `xboxgipsynthetic.dll`.

That DLL ships with Windows 10 since version 2004, and Windows' own gamepad-injection API (`InputInjector`) is built on it. A controller made this way runs through Microsoft's GIP driver stack, so games see an ordinary Xbox controller. No third-party driver is involved, and no ViGEm.

gipvpad creates one virtual controller, connects it, and drives it with a fixed pattern so other programs can check what they see.

## Build and run

```bat
tools\build.bat
build\gipvpad.exe [--seconds N] [--cycles N] [--callbacks] [--forward-rumble <slot>]
```

- **`--callbacks`** registers a probe for both report-callback kinds. It logs every argument, and the bytes behind any argument that points at readable memory.
- **`--forward-rumble <slot>`** passes rumble that games send to the virtual pad on to a real controller in that XInput slot.
  - It converts each motor's 0–100 value back to XInput's 0–65535 scale.
  - Trigger motors are logged but not forwarded, because XInput has none.
  - When it finishes, it sends "stop" to the real controller.

**Admin is required.** Unelevated, `CreateController` fails with `0x80070005` (access denied). For the real tool, the SYSTEM helper service is the natural host for these controllers.

**The pattern** repeats on a 4-second cycle:
- A is held for the first 2 seconds, then B.
- The left trigger ramps up while the right ramps down.
- The left stick circles at radius 20000.
- The right stick stays at exactly (+10000, −10000), so a reader can check exact values.

`--cycles` repeats the whole create → drive → remove lifetime.

## The API

The DLL is undocumented. The signatures below come from [GipSyntheticEx](https://github.com/InvoxiPlayGames/GipSyntheticEx) (MIT) and from reading the DLL's disassembly on Windows 10 19045.

| Export | Use |
|---|---|
| `CreateController(ULONG type, void** pad)` | `type` must be 0; anything else returns `E_INVALIDARG` |
| `Connect(void* pad)` | The controller appears to XInput |
| `GetDeviceId(void* pad, UINT64* id)` | Returns a new ID per controller, e.g. `0000B0018324CE20` |
| `SendReport(void* pad, ULONG type, void* buf, ULONG size)` | Type 0 is the 14-byte GIP gamepad report (buttons, LT, RT 0–1023, LX, LY, RX, RY). Type 1 needs at least 4 bytes (purpose unknown). Size limit 0x800. Fails with `ERROR_NOT_CONNECTED` before `Connect`. |
| `Disconnect(void* pad)`, `RemoveController(void* pad)` | Tear down |
| `RegisterReportCallback(pad, kind, callback, context)` | `kind` is 0 or −1, and can be registered before `Connect`. The callback is `callback(pad, kind, const BYTE* buf, ULONG size)`; the context does not appear among those four arguments. |
| `AddAudioHeadset`, `RemoveAudioHeadset`, `SendAudio` | Not used yet. What the disassembly shows: [audio-jack.md](../../docs/audio-jack.md#getting-sound-in-and-out-of-windows) |
| `SetTargetProcess`, `UnregisterReportCallback` | Not used yet |

**Two rules the DLL imposes:**
- **COM:** the caller must initialize COM first. Without it, `CreateController` fails with `CO_E_NOTINITIALIZED`.
- **Never shut COM down:** calling `CoUninitialize` after `RemoveController` crashed the process with an access violation. The DLL still holds COM objects at that point; leave the cleanup to process exit.

## Results (Windows 10 19045, 2026-12-05)

**Seen by other programs.** A separate, unelevated process read the virtual controller through plain XInput:
- A and B alternated every 2 s.
- The left stick circled.
- The right stick read exactly (10000, −10000).
- The triggers were scaled to XInput's 0–255.
- No `SetTargetProcess` call was needed for this.

**Reliable.** 808 reports were sent in 25 s with none failing (one every 16 ms).

**Create and remove repeat cleanly.** Two cycles in one process both worked. The controller disappeared between cycles and came back, with a new device ID each time.

**Slots.**
- It took slot 0 when nothing else was connected.
- It took slot 1 while the real controller sat in slot 0, so real and virtual pads coexist and a new one takes the first free slot.
- In one earlier run it took slot 2 while the real controller was off. Why is unknown.

**Not visible on the GIP interface.** `\\.\XboxGIP` discovery (`gippower list`, `gipctl list`) did not list the virtual controller, although XInput did.

**Rumble reaches us.** A separate, unelevated process found the virtual pad in XInput and called `XInputSetState`, as a game would. Each call reached the kind-0 callback about 1 ms later:

| `XInputSetState` (left, right) | Kind-0 buffer (12 bytes) |
|---|---|
| 0xFFFF, 0 | `0f 00 00 64 00 00 f6 09 00 00 eb 00` |
| 0, 0xFFFF | `0f 00 00 00 64 00 f6 09 00 00 eb 00` |
| 0x8000, 0x4000 | `0f 00 00 32 19 00 f6 09 00 00 eb 00` |
| 0, 0 | `0f 00 00 00 00 00 f6 09 00 00 eb 00` |

**How the rumble bytes read:**
- **Byte 0:** motor mask, `0x0F` for all four motors.
- **Bytes 1–2:** left and right trigger motors.
- **Bytes 3–4:** left and right motor strength, scaled 0–100. XInput's 0xFFFF arrives as 100 (`0x64`).
- **Bytes 5–11:** constant in every call; meaning unknown.

This matches xone's GIP rumble payload with its leading byte dropped. The real controller's rumble command can therefore be built directly from these bytes.

**Forwarding to the real controller.** `--forward-rumble 0` was run with the real controller in slot 0 and the virtual pad in slot 1.
- **The sender:** a separate, unelevated program rumbled *only the virtual pad*: three long heavy buzzes, then three short light ones.
- **The result:** every command was forwarded to the real controller about 1 ms after it was sent, with the same on/off timing (700 ms and 180 ms).
- **Real buzz:** on a second run (18:26) you felt the forwarded pattern in your hand. The whole path is confirmed on real hardware: game → virtual pad → our callback → real controller.

**Other callbacks.**
- Kind 0 also fired three times around connect, all motors at zero.
- Kind −1 fired with 8 bytes at connect (`00…`) and at disconnect (`00 00 00 00 01 00 00 00`). It looks like a state notification; its meaning is unknown.

## Still open

- **Other APIs:** whether Windows.Gaming.Input and GameInput see the controller. Only XInput was checked. Trigger rumble (bytes 1–2) only comes through those APIs, since XInput has no trigger motors.
- **Rumble bytes 5–11** (duration, delay, repeat?), and what kind −1 means.
- **Games:** whether any game or anti-cheat treats synthetic controllers differently. The driver marks them with `SyntheticDeviceFlags`.
