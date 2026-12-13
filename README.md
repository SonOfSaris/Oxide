# XboxControllerCustom

Low-level control of Xbox One controllers and the Xbox Wireless Adapter on Windows: visibility into the protocol, remote power-off, and Windows' built-in virtual controllers. The goal is an own user-mode driver for the adapter, so that slots, macros and power are under our control without hiding devices.

## Documents

- [docs/feasibility.md](docs/feasibility.md): research, and everything confirmed on real hardware
- [docs/dongle-driver-plan.md](docs/dongle-driver-plan.md): the staged plan for our own adapter driver
- [docs/audio-jack.md](docs/audio-jack.md): what a host can do with the controller's 3.5 mm jack, and what is in the way
- [docs/wavebird.md](docs/wavebird.md): whether GameCube WaveBird controllers could work, and through what

## Tools

All tools build with `tools\build.bat` (Visual Studio 2019+ with C++) into `build\`.

| Tool | What it does |
|---|---|
| [gipmon](tools/gipmon/README.md) | Read-only monitor for Windows' `\\.\XboxGIP` interface |
| [gippower](tools/gippower/README.md) | Tries every known way to turn a controller off |
| [gipsvc / gipctl](tools/gipsvc/README.md) | Helper service and client: power-off without UAC, off-on-sleep policy |
| [gipvpad](tools/gipvpad/README.md) | Prototype for Windows' built-in virtual Xbox controller, with rumble forwarding |
| [gipbind](tools/gipbind/README.md) | Switches the adapter between Microsoft's driver and WinUSB, headlessly, and repairs a stuck adapter without a reboot |
| [gipdongle](tools/gipdongle/README.md) | Runs the adapter from our own code over WinUSB: firmware, radio and pairing, each controller's session with input, rumble and power off, and the bridge to Windows' virtual controllers (Stages 1–4) |
| [gipui](tools/gipui/README.md) | Oxide, the app: a window for our adapter driver, with live controller drawings, virtual slots you drag controllers into, and per-controller names, colours and deadzones |
| [gipcheck](tools/gipcheck/README.md) | Shows what games see: logs XInput and Windows.Gaming.Input input, and sends rumble the way a game does |

## License

GPL-2.0; see [LICENSE](LICENSE). The project ports code from [xone](https://github.com/dlundqvist/xone), which is also GPL-2.0.

gipui draws its window with [Dear ImGui](https://github.com/ocornut/imgui) (MIT), vendored in [third_party](third_party/README.md) with its license.

**Not included:** the adapter firmware (`FW_ACC_00U.bin`). It belongs to Microsoft, and the tools load it from the local Windows driver store at runtime.
