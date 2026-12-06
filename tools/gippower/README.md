# gippower

An experimental tool that tries the known ways to turn an Xbox controller off from Windows. After each attempt it watches XInput to see whether the controller actually disconnected.

For everyday power-off without a UAC prompt, use the helper service instead: [gipsvc and gipctl](../gipsvc/README.md).

## Build

```bat
tools\build.bat
```

This produces `build\gippower.exe`.

## Usage

```bat
build\gippower.exe list
build\gippower.exe off <method> [--device <id>] [--slot <n>]
build\gippower.exe idle <on|off> [--device <id>]
```

- `list` shows each controller's 64-bit device ID, VID:PID and firmware, plus the XInput slots in use.
- `--device` and `--slot` default to the only connected controller.

## Methods

| Method | What it does | Privilege |
|---|---|---|
| `gip-write` | `WriteFile` of a GIP POWER packet (cmd `0x05`, mode `0x04` off) to `\\.\XboxGIP` | none |
| `gip-ioctl` | IOCTL `0x40001C4C`, sub-command `0x02` (turn off), on `\\.\XboxGIP` | none |
| `xinput` | `XInputPowerOffController`, which is `xinput1_4.dll` ordinal 103 | none |
| `admin` | IOCTL `0x40001C4C`, sub-command `0x02`, on `\\.\XboxGIP_Admin` | elevated terminal |

**How `admin` runs:**
1. It first tries to open the admin interface as administrator.
2. If that is refused, it registers itself as a temporary LocalSystem service named `gippower_tmp`, runs once as SYSTEM, then deletes the service.
3. The service's result comes back through a file in your `%TEMP%` folder.

**`idle on|off`** sends admin sub-commands `0x03` and `0x04` ("enable/disable idle disconnect", names from xbpoweroff's reversing). It is experimental. The effect only shows over the controller's idle timeout, about 15 minutes.

**Commands deliberately left out:** sub-commands reset (`0x05`) and the firmware-update modes (`0x64`/`0x65`). They are not exposed.

## Results on the 1713 adapter + 1697 controller, Windows 10 19045

| Method | Result |
|---|---|
| `gip-write` | Refused: error 87. The driver only lets the LED command through `WriteFile`. |
| `gip-ioctl` | Refused: error 5. A SYSTEM caller is refused as well (see gipsvc). |
| `xinput` | Refused: error 1167 ("not connected") even though the controller is in slot 0. Ordinal 103 only covers Xbox 360 wireless pads. |
| `admin` | **Works.** `\\.\XboxGIP_Admin` opened as administrator, so no SYSTEM service was needed. The controller disconnected within 5 s and left Windows' device list. Press the Xbox button to turn it back on. |

On Windows 10 an elevated administrator can open `\\.\XboxGIP_Admin` directly. xbpoweroff's author needed SYSTEM on Windows 11 24H2, so newer builds may be stricter. That is why the service fallback stays.

## Sources

- [xbpoweroff](https://github.com/Leclowndu93150/xbpoweroff) (MIT): the admin interface, IOCTL code and sub-commands
- [Habr write-up](https://habr.com/en/articles/1018726)
