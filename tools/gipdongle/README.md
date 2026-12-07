# gipdongle

gipdongle talks to the Xbox Wireless Adapter's chip (045E:02E6, MediaTek MT7612U) over WinUSB. It is Stage 1 of [our own adapter driver](../../docs/dongle-driver-plan.md):
- it reads the chip's identity,
- it starts Microsoft's firmware,
- it drives the adapter's LED,
- it logs the events the chip sends.

Register access, EFUSE reads, MCU command framing and the firmware upload are ported from [xone](https://github.com/dlundqvist/xone)'s `transport/mt76.c` (GPL-2.0).

## Usage

The adapter must be on WinUSB first. While it is, Windows sees no controllers.

```bat
build\gipbind.exe winusb                 rem elevated: put the adapter on WinUSB
build\gipdongle.exe info                 rem chip ID, MAC address, firmware state (read-only)
build\gipdongle.exe demo --seconds 15    rem start firmware, LED sequence, then log events for 15 s
build\gipbind.exe microsoft              rem elevated: back to Microsoft's driver
```

`info` and `demo` need no administrator rights of their own; only the driver switch does.

## What `demo` does

1. **Firmware.** It loads `FW_ACC_00U.bin` from the local driver store (`mt7612us.inf_amd64_*`) and checks its SHA-256 against the image xone expects. The firmware is never copied into this repo.
2. **Start it.** The register `FCE_DMA_ADDR` says whether firmware is already in the chip's RAM:
   - **Warm** (Microsoft's driver ran it before the switch): restart it with a reset only.
   - **Cold** (after a replug): set up DMA, upload ILM and DLM in chunks over bulk OUT `0x08`, apply the RF patch, and load the vector table. xone expects the chip to drop off USB and come back at this point; gipdongle handles that, but on this adapter it was not needed.
3. **Radio on.** It sends the first two steps of xone's radio init (select queue function, radio power on). xone sends LED commands only after them.
4. **LED.** It sends OFF and ON five times, 3 s each, then BLINK for 10 s, then ON. After each command it reads back the LED registers as evidence.
5. **Events.** A thread reads bulk IN `0x85` and prints every message, naming the known event types (pair button `0x04`, client lost `0x0e`, and others).

## Results (Windows 10 19045, 2026-12-06)

| Check | Result |
|---|---|
| Identity | ASIC version `0x76320044`, chip ID `0x7612`, MAC address read from EFUSE |
| Firmware image | 70,008 bytes; ILM 60,856, DLM 9,120; build `201509162123`; hash matches xone's |
| Cold start (after a replug) | Uploaded in 157 ms. The chip started the firmware without re-enumerating. |
| Warm start (right after Microsoft's driver) | Reset only; firmware restarted |
| LED | The adapter visibly turned off and on in step with the commands |
| LED registers | Only `0x78C` changes: OFF `00FFFFFF`, ON `00000000`, BLINK `3232FFFF`. Once, the ON after BLINK still read `3232FFFF` 150 ms later. |
| Events | None in any run. In one run the pair button was pressed twice, possibly after the 15 s logging window had closed. |

**Events are Stage 2.** The chip may only report events, the pair button included, after the rest of xone's radio init (calibration, channel setup, beacon).
