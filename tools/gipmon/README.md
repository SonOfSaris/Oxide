# gipmon

A read-only monitor for the `\\.\XboxGIP` interface that Windows' Xbox controller driver (`xboxgip.sys`) exposes.

gipmon logs and decodes every GIP message the driver passes to it:
- device announce (firmware and hardware version)
- device descriptor
- battery status
- input reports
- focus changes

It never writes to the interface and needs no admin rights or driver changes.

## Build

You need Visual Studio 2019 or later with "Desktop development with C++". Then run:

```bat
tools\build.bat
```

This produces `build\gipmon.exe`, along with the other tools.

## Run

```bat
build\gipmon.exe [--log-dir <folder>] [--exit-after <seconds>]
```

- **Top panel:** each controller's ID, VID:PID, firmware, battery, buttons, triggers and sticks, with live gauges.
- **List:** every message as it arrives. Input reports are hidden from the list unless you tick "Show input reports in list"; they are always written to the log.
- **Log file:** `logs\gip-YYYYMMDD-HHMMSS.log` next to the exe. It holds the full record of every message, including complete payload hex.

**Input reports only arrive while the gipmon window has focus.** The driver tells gipmon when focus changes (message `0xE0`).

## How it works

1. Opens `\\.\XboxGIP`.
2. Sends IOCTL `0x40001CD0` (re-enumerate). The driver then replays each connected controller's announce, descriptor and status to this handle.
3. Reads messages in a loop. Each message is a 20-byte header (device ID, command, options, sequence, length) followed by the payload.

The IOCTL must be sent **before** the first read. With a read already pending, the replay never arrives.

If no controller is connected, opening the interface fails. gipmon retries every second.

## Sources

- [TheNathannator's XboxGIP notes](https://gist.github.com/TheNathannator/bcebc77e653f71e77634144940871596)
- [xbledctl](https://github.com/Leclowndu93150/xbledctl)
- [xone](https://github.com/dlundqvist/xone) for command IDs and the descriptor layout
- [SDL's GIP driver](https://github.com/libsdl-org/SDL/blob/main/src/joystick/hidapi/SDL_hidapi_gip.c) for interface GUID names
