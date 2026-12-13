# WaveBird controllers: feasibility

Researched 2026-12-12. The question: can the Xbox Wireless Adapter (045E:02E6, MediaTek MT7612U) receive Nintendo's GameCube WaveBird controllers, and if not, how else could they reach Windows through gipui?

## Short answer

- **Through the Xbox adapter: no.** Both use the 2.4 GHz band, but the WaveBird isn't Wi-Fi, and the adapter's chip only hands over Wi-Fi frames. No way to get raw radio samples out of it was found.
- **Into Windows and games: yes,** with a small receiver made for the WaveBird. Two routes look good:
  - **A receiver plus Nintendo's GameCube USB adapter** (057E:0337). gipui reads that adapter over WinUSB and feeds a virtual Xbox pad. The protocol is known, and no firmware is needed.
  - **A $16 radio board as our own USB receiver,** with the open-source `libwavebird` on it. One USB stick, no Nintendo parts, but firmware to write.

## The WaveBird's signal

It has been reverse engineered twice: by [Sam Edwards (CFSworks)](https://github.com/CFSworks/wavebird-reversing) with a software radio, and by [James Smith (loopj)](https://github.com/loopj/libwavebird), who built working receivers.

| | WaveBird | Source |
|---|---|---|
| Band | 2404.8 to 2479.2 MHz, 16 channels on a wheel | [CFSworks, chapter 7][cfs7] |
| Modulation | Two-level FSK, about ±500 kHz (loopj's receiver is set to 580 kHz) | [CFSworks][cfs7], [loopj's radio settings][radioconf] |
| Spreading | Each bit becomes 14 chips at 1.344 million chips/s (CFSworks), or 15 (loopj, whose receiver only worked with 15) | [CFSworks][cfs7], [WavePhoenix worklog][worklog] |
| Data rate | 96 kbit/s | [CFSworks, chapter 5][cfs5], [loopj's radio settings][radioconf] |
| Messages | 250 a second while in use, 200 bits each, about 2.1 ms of every 4 | [CFSworks][cfs7] |
| Contents | 12 buttons and 6 axes, error correction, CRC; a 10-bit controller ID | [CFSworks][cfs7], [libwavebird][libwavebird] |

**It is one-way.** The controller transmits whether or not a receiver is there ([CFSworks][cfs7]). Nothing in either project's description is encrypted. So a receiver only has to listen.

## Why the Xbox adapter can't receive it

**The frames gipdongle ignores are not it.** Its summary counts "other frames ignored": 236 in 6 s on channel 44 on 2026-12-12. Those are Wi-Fi frames from other networks, which the chip has already decoded. A WaveBird never gets that far.

**The chip decodes only Wi-Fi.** The oldest Wi-Fi rates also use spread spectrum, but at 11 million chips/s and by shifting phase, not frequency. The WaveBird sends about an eighth as many chips, and shifts frequency. To the chip it is noise.

**Raw samples would be needed, and there seems to be no way to get them:**

- **Newer MediaTek chips can do it.** [Mtk79ICAP](https://github.com/MtkWifiRev/Mtk79ICAP) streams raw samples from the MT7921, with patched firmware. Neither it nor its sister projects mention the MT7612. One of those developers says porting to other chips has had ["no luck so far"](https://forum.openwrt.org/t/csi-extraction-for-mediatek-based-wi-fi-chipsets/244703).
- **This chip's ancestors could, in short bursts.** Ralink's RT3052 and RT5350 datasheets describe a register, `CAP_CTRL` at 0x0440, that saves samples from the radio's converter into packet memory ([RT3052](https://www.insidegadgets.com/wp-content/uploads/2014/12/RT3052.pdf), [RT5350](https://cdn.sparkfun.com/datasheets/Wireless/WiFi/RT5350.pdf)).
- **Ours doesn't have it there.** Read on our adapter on 2026-12-12, 0x0440 holds `0x04030402`. The datasheets' initial value is `0x01400000`. It is the same before and after our radio setup, so it is something else on this chip.
- **No trace elsewhere.** The register lists of [Linux's mt76 driver](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/mediatek/mt76/mt76x02_regs.h) and of the [vendor driver](https://github.com/apxii/mt7612u/tree/hacks2/include) (its packet buffer and baseband headers) name no capture feature. Nor do the text strings in Microsoft's driver and firmware.

**Signal strength is not enough.** The chip can report how strong a signal is. But FSK keeps its strength constant, so that says only that something is transmitting. It would also be too slow: one register read takes about 0.033 ms here, or 30,000 a second, against 1.3 million chips.

**It would cost the Xbox controllers anyway.** The radio is on one channel at a time, 44 (5 GHz) here. Listening at 2.4 GHz would mean leaving it, or a second adapter.

**What this can't rule out:** an undocumented capture feature at an address nobody has published. Finding one would mean taking the chip's firmware and baseband apart with no sign that it's there. Even then it would likely catch short snapshots, not 250 messages a second.

## Routes that would work

### A. WaveBird receiver and GameCube USB adapter

WaveBird → receiver → Nintendo's adapter → gipui → virtual Xbox pad.

- **Receiver:** the original, or a [WavePhoenix](https://github.com/loopj/wavephoenix), an open-source replacement. It was [$25 at Laser Bear](https://www.laserbear.net/products/wavephoenix-replacement-wavebird-gamecube-receiver) on 2026-12-12.
- **Adapter:** Nintendo says it supports WaveBird controllers ([support page](https://en-americas-support.nintendo.com/app/answers/detail/a_id/13277/)). It has four ports. This PC has no record of one being plugged in.
- **Protocol,** from [Dolphin's source](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/InputCommon/GCAdapter.cpp):
  - Send `0x13` once, then read 37-byte reports: a type byte `0x21`, then 9 bytes per port.
  - Each port has a status byte (bit 4 is wired, bit 5 is wireless), two bytes of buttons, two sticks and two triggers.
  - Rumble is `0x11` and one byte per port. Dolphin sends none to wireless controllers.
- **Driver:** it needs WinUSB. [libwdi](https://github.com/pbatard/libwdi) is the library inside Zadig that installs it; it doesn't read controllers itself. gipbind already puts the Xbox adapter on Windows' own WinUSB driver without Zadig, and the same method should work here **(not tried)**.
- **In gipui:**
  - a reader for the adapter;
  - slots that accept a controller without a radio address, since they are keyed by that now;
  - a button mapping.
- **Wired GameCube controllers** would work too, with rumble.
- **Dolphin:** WinUSB lets one program open the adapter at a time, so Dolphin couldn't read it directly while gipui does. It could still use the virtual pad.

### B. Our own USB receiver

WaveBird → radio board → USB serial port → gipui → virtual Xbox pad.

- **Board:** Silicon Labs' [BG22 Explorer Kit](https://www.silabs.com/development-tools/wireless/bluetooth/bg22-explorer-kit), $16 list price. It has an EFR32BG22 radio, USB, a built-in programmer and a virtual serial port.
- **Firmware:** [libwavebird](https://github.com/loopj/libwavebird) (MIT licence) receives, corrects and decodes the messages. It recommends the EFR32BG22. Ours would pass each message to the serial port.
- **Unknown:** whether its radio settings work on this board unchanged.
- **One board per controller.** Each board listens on one channel.

### Compared

| | A. Receiver and adapter | B. Radio board |
|---|---|---|
| To buy | Receiver (about $25) and an adapter (price not checked) | $16 board |
| Firmware to write | None | A small one, with Silicon Labs' tools |
| Work in gipui | USB reader, slots, mapping | Serial reader, slots, mapping |
| Controllers | Four | One per board |
| Wired GameCube controllers | Yes | No |
| Main risk | Low: every piece is used by others already | Radio settings on this board |

## Recommendation

**Route A,** if an adapter is at hand or cheap. It has the least risk, and wired controllers come with it. The slot and mapping work is the same for both, so route B can follow without redoing it.

**For GameCube games in Dolphin only,** nothing has to be built: Dolphin reads the adapter itself once it is on WinUSB ([Dolphin's guide](https://dolphin-emu.org/docs/guides/how-use-official-gc-controller-adapter-wii-u/)).

**Not checked:** the delay of either route, and third-party copies of the adapter.

[cfs5]: https://github.com/CFSworks/wavebird-reversing/tree/master/05_line_coding_and_framing
[cfs7]: https://github.com/CFSworks/wavebird-reversing/tree/master/07_specifications_and_farewells
[radioconf]: https://github.com/loopj/libwavebird/blob/main/config/rail/efr32xg22.radioconf
[worklog]: https://github.com/loopj/wavephoenix/blob/main/WORKLOG.md
[libwavebird]: https://github.com/loopj/libwavebird
