# gipdongle

gipdongle talks to the Xbox Wireless Adapter's chip (045E:02E6, MediaTek MT7612U) over WinUSB. It covers Stages 1 and 2 of [our own adapter driver](../../docs/dongle-driver-plan.md):
- **Stage 1:** it reads the chip's identity, starts Microsoft's firmware, drives the adapter's LED and logs the events the chip sends.
- **Stage 2:** it brings the radio up, turns pairing on, accepts controllers that connect, and logs the GIP packets they send.

The code is ported from [xone](https://github.com/dlundqvist/xone) (GPL-2.0):
- **From `transport/mt76.c`:** register access, EFUSE reads, MCU command framing, the firmware upload and the radio init.
- **From `transport/dongle.c`:** event, frame and client handling.

## Usage

The adapter must be on WinUSB first. While it is, Windows sees no controllers.

```bat
build\gipbind.exe winusb                  rem elevated: put the adapter on WinUSB
build\gipdongle.exe info                  rem chip ID, MAC address, firmware state (read-only)
build\gipdongle.exe demo --seconds 15     rem start firmware, LED sequence, then log events for 15 s
build\gipdongle.exe radio --seconds 120   rem start firmware and radio, pair, log controllers for 120 s
build\gipbind.exe microsoft               rem elevated: back to Microsoft's driver
```

The gipdongle commands need no administrator rights of their own; only the driver switch does.

## Starting the firmware (`demo` and `radio`)

1. **Firmware file.** gipdongle loads `FW_ACC_00U.bin` from the local driver store (`mt7612us.inf_amd64_*`) and checks its SHA-256 against the image xone expects. The firmware is never copied into this repo.
2. **Start it.** The register `FCE_DMA_ADDR` says whether firmware is already in the chip's RAM:
   - **Warm** (Microsoft's driver ran it before the switch): restart it with a reset only.
   - **Cold** (after a replug): set up DMA, upload ILM and DLM in chunks over bulk OUT `0x04`, apply the RF patch, and load the vector table. xone expects the chip to drop off USB and come back at this point; gipdongle handles that, but on this adapter it was not needed.

## What `demo` does

1. **Radio on.** It sends the first two steps of xone's radio init (select queue function, radio power on). xone sends LED commands only after them.
2. **LED.** It sends OFF and ON five times, 3 s each, then BLINK for 10 s, then ON. After each command it reads back the LED registers as evidence.
3. **Events.** A thread reads bulk IN `0x85` and prints every message.

## What `radio` does

1. **Radio init**, in xone's order:
   - load the RF and baseband registers, and set 65 MAC registers;
   - clear the WCID and shared key tables (they hold random data after power-up, and a stale key makes the chip drop a controller's unencrypted packets);
   - calibrate the crystal from EFUSE;
   - set the MAC address and BSSID, and the idle time that keeps quiet controllers connected;
   - calibrate the radio;
   - try 12 channels (2.4 GHz 1/6/11, 5 GHz 36–48 and 149–165), and pick the first one with the highest transmit power from EFUSE;
   - restore normal traffic routing, and start the beacon.
2. **Pairing on for 60 s.** The beacon's pairing flag is set and the LED blinks. While no controller is connected, the radio moves to the next channel every 2 s, as xone does.
3. **Two reader threads.** One reads chip events on bulk IN `0x85`, and one reads received 802.11 frames on bulk IN `0x84`. The main thread handles both and does all the sending:
   - **Pair button** (event `0x04`): turn pairing on.
   - **Association request** addressed to this adapter: give the controller a client slot (WCID), register it with Microsoft's firmware, and answer.
   - **Pairing request** (a Microsoft-specific management frame): answer it, then end pairing.
   - **Client lost** (event `0x0e`) or **disassociation:** free the slot.
   - **QoS data from a client:** a GIP packet. gipdongle decodes the announce, and prints the first three packets of every other type.
4. **At the end** it releases every client, ends pairing, turns the LED off and prints a summary.

gipdongle does not answer GIP packets yet; that is Stage 3.

## Results (Windows 10 19045, 2026-12-06)

### Stage 1

| Check | Result |
|---|---|
| Identity | ASIC version `0x76320044`, chip ID `0x7612`, MAC address read from EFUSE |
| Firmware image | 70,008 bytes; ILM 60,856, DLM 9,120; build `201509162123`; hash matches xone's |
| Cold start (after a replug) | Uploaded in 157 ms. The chip started the firmware without re-enumerating. |
| Warm start (right after Microsoft's driver) | Reset only; firmware restarted |
| LED | The adapter visibly turned off and on in step with the commands |
| LED registers | Only `0x78C` changes: OFF `00FFFFFF`, ON `00000000`, BLINK `3232FFFF`. Once, the ON after BLINK still read `3232FFFF` 150 ms later. |
| Events | None. The chip reports events only once the radio is up (see Stage 2). |

### Stage 2 (`radio`, controller already paired to this adapter)

| Check | Result |
|---|---|
| Radio init | Every step succeeded |
| Channel power | 2.4 GHz 32–33; 5 GHz 36–48: 39–41; 149–165: 35–36. Channel 36 was chosen. |
| Association | The controller connected 6.5 s after the radio came up, with no re-pairing. The pairing scan had moved the radio to channel 48 by then. |
| GIP announce | 045E:02DD, firmware 2.3.2385.0, hardware 2.1.1.1, the same model and firmware Microsoft's stack reports |
| Announce repeats | About every 510 ms for the whole run (222 times), because nothing answers it yet |
| Pair button | Reported as event `0x04` |
| Leftover state | Right after the warm start, the firmware reported "client lost" for slot 1 about every 300 ms until our controller took that slot. Microsoft's driver had probably used that slot. |
| After the run | The controller had not reconnected to Microsoft's driver 35 s later. In earlier runs, one press of its Xbox button brought it back. |
