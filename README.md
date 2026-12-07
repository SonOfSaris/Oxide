# XboxControllerCustom

Low-level control of Xbox One controllers and the Xbox Wireless Adapter on Windows: visibility into the protocol, remote power-off, and Windows' built-in virtual controllers. The goal is an own user-mode driver for the adapter, so that slots, macros and power are under our control without hiding devices.

## Documents

- [docs/feasibility.md](docs/feasibility.md): research, and everything confirmed on real hardware
- [docs/dongle-driver-plan.md](docs/dongle-driver-plan.md): the staged plan for our own adapter driver

## Tools

All tools build with `tools\build.bat` (Visual Studio 2019+ with C++) into `build\`.

| Tool | What it does |
|---|---|
| [gipmon](tools/gipmon/README.md) | Read-only monitor for Windows' `\\.\XboxGIP` interface |
| [gippower](tools/gippower/README.md) | Tries every known way to turn a controller off |
| [gipsvc / gipctl](tools/gipsvc/README.md) | Helper service and client: power-off without UAC, off-on-sleep policy |
| [gipvpad](tools/gipvpad/README.md) | Prototype for Windows' built-in virtual Xbox controller, with rumble forwarding |
| [gipbind](tools/gipbind/README.md) | Switches the adapter between Microsoft's driver and WinUSB, headlessly, and repairs a stuck adapter without a reboot |
| [gipdongle](tools/gipdongle/README.md) | Runs the adapter from our own code over WinUSB: firmware, radio and pairing, then each controller's session with input, rumble and power off (Stages 1–3) |

## License

GPL-2.0; see [LICENSE](LICENSE). The project ports code from [xone](https://github.com/dlundqvist/xone), which is also GPL-2.0.

**Not included:** the adapter firmware (`FW_ACC_00U.bin`). It belongs to Microsoft, and the tools load it from the local Windows driver store at runtime.
