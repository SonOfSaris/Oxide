# gipcheck

gipcheck shows what games see. It watches the Xbox controllers that two of Windows' APIs report:
- **XInput**;
- **Windows.Gaming.Input (WGI).**

It logs every input change from both, and it can send rumble through both, the way a game does.

**It needs no administrator rights,** like a game. It was written to check the virtual pads of [our adapter driver](../gipdongle/README.md) (Stage 4), and works for real controllers too.

## Usage

```bat
build\gipcheck.exe [--seconds N] [--rumble]
```

**What it prints:**
- **When a controller appears or leaves:** a line for each XInput player and for the number of WGI gamepads.
- **On input:** a line when a button changes, a trigger moves by 100 or more (of 1000), or a stick by 200 or more (of 1000). After 150 changes per controller it only counts them.
- **At the end:** a summary.

**`--rumble`:** 5 s after the first controller appears, gipcheck sends rumble two ways:
- **XInput:** the left and right motors of every player in use.
- **WGI:** the left, right, left trigger and right trigger motors of every gamepad. XInput has no trigger motors.
