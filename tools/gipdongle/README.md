# gipdongle

gipdongle talks to the Xbox Wireless Adapter's chip (045E:02E6, MediaTek MT7612U) over WinUSB. It covers Stages 1 to 4 of [our own adapter driver](../../docs/dongle-driver-plan.md):
- **Stage 1:** it reads the chip's identity, starts Microsoft's firmware, drives the adapter's LED and logs the events the chip sends.
- **Stage 2:** it brings the radio up, turns pairing on and accepts controllers that connect.
- **Stage 3:** it runs each controller's GIP session over the radio: identification, power on, input, rumble and power off.
- **Stage 4:** it bridges each controller to one of Windows' built-in virtual Xbox controllers, so games see it.

**Where the code is:**
- **`driver.h`:** the driver itself.
- **`gipdongle.cpp`:** the command line.
- **[gipui](../gipui/README.md):** a window that runs the same driver.

The code is ported from [xone](https://github.com/dlundqvist/xone) (GPL-2.0-or-later):
- **From `transport/mt76.c`:** register access, EFUSE reads, MCU command framing, the firmware upload and the radio init.
- **From `transport/dongle.c`:** event, frame and client handling, and how GIP packets travel over the radio.
- **From `bus/protocol.c` and `driver/gamepad.c`:** the GIP session.

## Usage

The adapter must be on WinUSB first. While it is, Windows sees no controllers.

```bat
build\gipbind.exe winusb                  rem elevated: put the adapter on WinUSB
build\gipdongle.exe info                  rem chip ID, MAC address, firmware state (read-only)
build\gipdongle.exe demo --seconds 15     rem start firmware, LED sequence, then log events for 15 s
build\gipdongle.exe radio --seconds 120   rem start firmware and radio, run controller sessions for 120 s
build\gipdongle.exe bridge --seconds 120  rem elevated: the same, with a virtual pad per controller
build\gipbind.exe microsoft               rem elevated: back to Microsoft's driver
```

**`--auth`** (`radio` or `bridge`) authenticates each controller after it identifies, then encrypts the link, as xone does. The controller's headset jack only appears this way. See [Authentication](#authentication---auth). `gipdongle authtest` checks the handshake's crypto without an adapter.

**`radio --jack-test`** also starts the headset jack's audio and plays a quiet test tone ([The headset jack's audio](#the-headset-jacks-audio---jack-test)). It implies `--auth`. Keep the headset off your ears until you know the level.

**`--headphones`** (`radio` or `bridge`) sends what Windows plays to every controller's headset jack ([Headphones](#headphones---headphones)). It implies `--auth`. While a controller plays, Windows' output switches to the controllers' own output, a device that plays nowhere, and back afterwards. That device is picked automatically: Steam's virtual output, or *Voicemeeter VAIO3 Input*. If none fits, gipdongle lists the devices and stops.
- **`--device NAME`:** pick the device yourself. `NAME` is part of the device's name, for example `VAIO3`.
- **`--copy`:** the speakers play along.

Two options replace the short rumble test:
- **`radio --trigger-test`:** the triggers only, at full strength: right trigger, left trigger, right trigger, 1.5 s each.
- **`radio --motor-check`:** finds dead rumble motors (see [Checking the rumble motors](#checking-the-rumble-motors)).

`gipdongle reset` resets the chip's MCU, the "vendor reset" Linux mt76 sends before every firmware upload. `gipbind microsoft` does the same on its own before it hands the adapter back to Microsoft's driver.

The other gipdongle commands need no administrator rights of their own; only the driver switch does. `bridge` needs them to create virtual pads.

## Starting the firmware (`demo` and `radio`)

1. **Firmware file.** gipdongle loads `FW_ACC_00U.bin` from the local driver store (`mt7612us.inf_amd64_*`) and checks its SHA-256 against the image xone expects. The firmware is never copied into this repo.
2. **Start it.** The register `FCE_DMA_ADDR` says whether firmware is already in the chip's RAM:
   - **Warm** (Microsoft's driver ran it before the switch, or an earlier run of this driver did): reset the MCU, as Linux mt76 does before every firmware start, then restart the firmware.
     - **Why the MCU reset:** without it, a restart once left the chip passing on nonsense. Over 1,000 frames a second arrived from impossible senders, and no controller could connect, while the driver looked ready (14 December 2026).
     - **The check:** with the committed build, a 20 s run then received 24,412 junk frames and no controller. The same run with the MCU reset first received 621 ordinary frames, none impossible, and the waiting controller connected 0.1 s after the radio came on.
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
   - try 12 channels (2.4 GHz 1/6/11, 5 GHz 36–48 and 149–165), as xone does, and settle on the channel where a controller last connected, or else xone's pick, the first one with the highest transmit power from EFUSE;
   - restore normal traffic routing;
   - measure how busy each 5 GHz channel is, and move to a quieter one if the channel is busy (see [Channels](#channels));
   - start the beacon.
2. **Pairing on for 60 s.** The beacon's pairing flag is set and the LED blinks. The radio stays on its channel; xone also hops channels while pairing, and this driver doesn't (see [Channels](#channels)). gipui does not pair at start; Pair or the adapter's button does.
3. **Two reader threads.** One reads chip events on bulk IN `0x85`, and one reads received 802.11 frames on bulk IN `0x84`. The main thread handles both and does all the sending:
   - **Pair button** (event `0x04`): turn pairing on.
   - **Association request** addressed to this adapter: give the controller a client slot (WCID), register it with Microsoft's firmware, and answer. xone ignores a repeat request from a controller that already has a slot. gipdongle answers it again, logs it, and starts a fresh session. It also logs a data frame whose slot does not match its sender, then handles it by sender address. Both were added after one run in which a controller connected but never sent a GIP packet; neither has happened since.
   - **Pairing request** (a Microsoft-specific management frame): answer it, then end pairing.
   - **Client lost** (event `0x0e`) or **disassociation:** free the slot. A disassociation counts only if it comes from that controller's address.
   - **Congestion report** (client command `0x0E`) from a connected controller: logged as `CONGESTION reported by` and counted in the summary. Three over their limits within 30 s move the radio to another channel (see [Channels](#channels)).
   - **Channel move answer** (client command `0x04`): logged as `channel move accepted by`; the new channel is saved for the next start.
   - **Nonsense:** a frame from a group address can't be real, since no real sender has one, so it is dropped and counted. If 100 or more arrive in 5 s, the log says `RADIO: the adapter is passing on nonsense`, and gipui starts the driver again, which resets the chip. A working radio has none. The summary's `impossible:` count is how many arrived in all.
   - **QoS data from a client:** one or more GIP packets, handled as the next section describes.
   - **Data from a controller with no slot:** it was connected when the driver last stopped without turning it off. The chip still acknowledges its frames, so it would never notice by itself. It is told it is not connected (a disassociation with 802.11's reason 7, at most once a second), so it associates again.
   - **Stalled connection:** a controller that has associated but sent no GIP packet for 6 s is dropped and told so (a disassociation), so that it associates again; the log says `STALLED`. One that works announces itself within a second.
     - **If received frames are also waiting in the chip** (its page counts, `0x0430`, `0x0a30` and `0x0a34`, not empty once in 100 ms), or on the second stall of a run, gipui starts the driver again, which resets the chip, and turns pairing back on if it was on. Not while another controller is connected. After three such starts in a row without any controller getting through, it only drops the controller.
     - **Why:** on 27 and 28 December 2026 a controller associated twice while pairing was on, with no pairing request seen, and then sent nothing for as long as the driver ran. After a new start the controller paired and worked, with no replug. The cause is not known. Both times the chip still had received frames in it when the driver stopped, but that alone is no sign of a fault: a test that let every sender's frames in, as pairing does, ended the same way without a stall.
   - **Silence:** if nothing at all arrives for 30 s while no controller is connected, the log says so, once until a controller connects. On its own it means little: on 28 December 2026 the radio on channel 165 had about 160 such silences in a night, while a Wi-Fi card beside it heard its beacon at -51 dBm. The chip did go deaf twice on 14 December 2026, and then only unplugging the adapter helped; that has not been seen since.
4. **At the end** it sends every controller GIP power off and waits up to 5 s for them to leave. It then releases the clients, ends pairing, turns the LED off, stops the radio and prints a summary.
   - **Stopping the radio** follows Linux `mt76x2u_mac_stop`, while the USB reads still run. Frames waiting to be sent go out without retries, sending and receiving stop, the baseband is reset if it stays busy, and what the chip has received reaches the driver. It takes about 140 ms.
   - **Why:** the driver used to stop its reads while the radio still received. Four starts after such a stop on 14 December 2026 received nonsense or nothing at all. A test program then stopped and started the radio 28 times without this step and never reproduced it, while Oxide had in both of the stops and starts tried in it. So this step follows Linux as a precaution; it is not a proven fix.

### Channels

**A quiet channel, remembered.** The radio picks its channel at start, and while running moves only when controllers report congestion (see [Moving while running](#moving-while-running)). The channel where a controller last connects is saved in `%ProgramData%\XboxControllerCustom\radio-channel.txt`, shared by gipui and gipdongle. At start the driver measures how busy each 5 GHz channel is, then:
- **stays on the saved channel**, since controllers come back there fastest, unless another 5 GHz channel is at least 1 percentage point quieter: then it moves there, and the controllers follow;
- **without a saved channel**, takes the quietest 5 GHz channel;
- **never picks 2.4 GHz** (1, 6, 11): Wi-Fi and Bluetooth crowd it, 15–31% busy here.

The log shows the measurement and the choice:
```
  channel busy:                    36=1.0% 40=1.4% 44=0.9% 48=0.1% 149=0.8% 153=0.0% 157=0.0% 161=0.1% 165=0.0%
  chosen channel                   153 (the quietest; controllers follow it there in a few seconds)
                                   36, where a controller last connected, is 1.0% busy
```

**Measuring.**
- **What:** the MAC's channel timers, CH_BUSY (`0x1134`) and CH_IDLE (`0x1130`), in microseconds and cleared when read. With xone's CH_TIME_CFG (`0x015f`) they count carrier sense, NAV and every frame sent or received as busy.
- **How long:** 250 ms per channel, about 2.5 s per start.
- **When:** last in the start, after the beacon is on.
  - **Measured inside the channel set-up** instead, the same channels read 4–21% on one start and 0.1% right after.
  - **Measured just before the beacon,** the controller associated every 4.6 s and never sent a GIP packet.
- **A controller that is already searching** may find the adapter in the moment before the survey, lose it while the radio measures, and associate again. It connects about 2.5 s later than it would have.
- **A searching controller also raises every channel's reading,** by about 2–4 points, so small differences say little. In one start, every channel read 2.4–4.1% while it searched.

**Why: dropouts on a shared channel.** On 2026-12-14 the controller dropped out twice in 2.5 hours of play on channel 44: the chip reported it lost, and it was back about 4 s later. It also sent about 180 congestion reports (below). Measured at the adapter:
- **Busy share,** 2 s per channel: 44 2–15%, from Wi-Fi nearby; 36 and 40 1–5%; 153, 157 and 165 0.0–0.2%.
- **The controller lying still,** 2 minutes per channel, alternating: on 44, 6 and then 1 congestion reports; on 157, none either time.
- **A controller finds an adapter on a new channel with pairing off.** Each time the test moved the radio, the controller was back on the new channel in 7 s. During a sweep it also associated on 161 and on 11 by itself.
- **Not yet known:** whether the dropouts stop on a quiet channel. Two in 2.5 hours is too rare to show in a short test; the log's `client lost` lines and the summary's congestion count will tell.

**Congestion reports.** A connected controller sends client command `0x0E` with three contention delays, each followed by its limit, all little-endian 16-bit: `70 0e` *d1* `5e 01` *d2* `90 01` *d3* `e8 03 00 00 00 00`, limits 350, 400 and 1000. In every one seen so far, at least one delay is at or over its limit.
- **Microsoft's driver** (`mt7612US.sys`) names its functions in its debug strings, which is how this was read:
  - `cmmParserXboxMgmtRspFrame_Normal` takes 16 bytes for `0x0e`;
  - `cmmFillDrgnRspStatistics` stores the six values. When a delay reaches its limit, it calls `cmCheckContDelayForChnlChange`;
  - that keeps a moving average of how often this happens. Above a threshold, and not too soon after the last change, it picks a new channel (`cmSelectChannelFromFutureList`) and moves the controllers there (`cmStartChnlChange`).
- **This driver** logs and counts them, and moves channel when they pile up (below).

#### Moving while running

Controllers stay connected through a move: they are told the new channel and a moment to switch, and the adapter switches at the same moment.

**When.** Three over-limit congestion reports within 30 s, from any controller, and at least 30 s since the last move or the start.
- **Microsoft's own rule** (`cmCheckContDelayForChnlChange`) wouldn't fire here:
  - each over-limit report scores min(1, 64 ms ÷ the time since the last one);
  - it moves once the moving average (the first 32 reports averaged, then weighted 31/32 to the old) passes 0.5, at least 10 s apart.
- **That needs reports about every 64 ms.** This controller has never sent them faster than about every 100 ms, and only in short bursts. Microsoft's driver may ask for more (`Stat-Frame-Cont Req`); this one doesn't.

**Where.** A 5 GHz channel other than the current one, preferring, in order:
1. one in a block (36–48, 149–161, 165) that no channel was left from for congestion in the last 10 minutes;
2. one outside the current channel's block, since one Wi-Fi network can span a block;
3. the quietest at the start survey.

**How,** from Microsoft's `cmStartChnlChange`:
- **To each controller,** client command `0x03` (CHANGE_CHAN_REQ), 18 bytes after `70 03`:
  - the beacon clock now (TSF, 64-bit microseconds, registers `0x111c` and `0x1120`);
  - the new channel;
  - the clock time to switch at, 200 ms ahead;
  - `00`.
- **The controller answers** at once with client command `0x04` (CHANGE_CHAN_RESP): `70 04`, status (0), the channel, and the switch time's low 32 bits.
- **The adapter** gets the firmware's usual channel switch command with Microsoft's timed-switch fields, which xone leaves empty: byte 7 = `0x02`, bytes 8–11 the clock now (low 32 bits), bytes 12–15 the delay in microseconds. The chip reports event `0x0F` at the switch.
- **The beacon** names the new channel 300 ms after the request.

**In the log:** `MOVING from channel 44 to 153 (3 congestion reports in 30 s)`, then `channel move accepted by …`. The summary counts the moves.

**Checked on 2026-12-14** with the 1697 lying still, 6 moves:
- 3 sent by a test program, and 3 through the driver's own code, two of them set off by fake congestion reports;
- every one was accepted within 12 ms, with no client lost and no reconnection, and the controller's input carried on on the new channel;
- a move without telling it costs about 7 s.

**Not yet seen:** a move set off by real congestion in play, several controllers at once, and the headset jack's audio during a move.

**Why not xone's hopping.** While pairing with no controller connected, xone moves to the next channel every 2 s, so that controllers waiting on another channel are found. But a controller comes back to the adapter on the channel where it last connected, so the hopping leaves controllers on different channels from one start to the next. On 2026-12-10:
- **The cause:** an earlier pairing scan had left the controller on channel 40. The radio's own pick is channel 36 at every start (36 and 40 tie on EFUSE power, and the first wins).
- **Oxide** started on 36 without pairing, and no controller connected for 2 minutes. It may have been switched on late.
- **A gipdongle run** with pairing on hopped to 40, and the controller connected 1 s later. With pairing then off, it reconnected on 40 in 4 s.
- **Remembered channel set to 44,** where the controller had never been: the radio started on 44, and the controller connected there 18 s after it was switched on, without its pair button, while pairing was on. So controllers do search other channels.
- **Oxide** then started on 44, with pairing off, and the controller connected and stayed through a play session.
- **Since tested:** a controller does find an adapter on a new channel with pairing off, in about 7 s (see above).

**Other adapters.** The radio answers an association request only if it is addressed to this adapter's address, so a controller paired to another adapter or a console is never taken. While pairing is off, the beacon's pairing flag is off too, and controllers in their own pairing mode pass it by. Other adapters in range are not looked for: the channel choice counts their traffic like any other.

## The GIP session (Stage 3)

GIP packets travel inside 802.11 QoS data frames. Toward a controller, gipdongle wraps each one the way xone does: 8 bytes of slot information, the chip's transmit descriptor, a QoS header from the adapter, 2 bytes of padding, then the GIP header and payload. GIP headers are command, options, sequence number and a variable-length size, padded to an even length.

**What the session does**, following xone's `bus/protocol.c` and its gamepad driver:
1. **Announce:** the controller announces itself, and gipdongle asks it to identify.
2. **Identify:** the reply is long, so it arrives in chunks. gipdongle acknowledges them as xone does, reassembles them and prints the device classes.
3. **Start:** gipdongle then sends what xone's gamepad driver sends: power on, guide LED on, and a rumble stop (which some controllers need before they send input).
4. **Authentication only with `--auth`:** xone also starts its authentication handshake at this point. Without `--auth` gipdongle skips it, and both controllers tested sent input without it. The controller's headset jack does need it: see [Authentication](#authentication---auth).
5. **While connected:**
   - It acknowledges any packet that asks for it.
   - It prints input whenever a button changes, a trigger moves by 100 or more (of 1023), or a stick by 6000 or more.
   - It prints Xbox button presses, battery status, and any other packet types.
6. **Rumble test:** 2 s after the start, it runs the left motor, the right motor, the left trigger and the right trigger, 0.6 s each at 40%.

### Sub-devices (the headset jack)

The low bits of a GIP header's options byte are the expansion index: 0 is the controller, and others are devices behind it. Index 1 is the 3.5 mm headset jack ([audio-jack.md](../../docs/audio-jack.md)).

- **Kept apart from the controller.** A packet with a nonzero index gets its own session state: sequence numbers, chunk reassembly and acknowledgements. Before this, such a packet would have changed the index gipdongle sends to the controller with.
- **Listen only, for now.** gipdongle logs a sub-device's packets raw, as `SUB n` lines. It asks an announcing sub-device to identify, and prints the device classes and audio formats it reports. The summary counts packets per sub-device.
- **Without `--auth` (2026-12-08):** the jack sent nothing. A 1697 controller was on the radio for 2 minutes while a headset was plugged in, unplugged and plugged in again, and no packet came from any sub-device. That matches the spec: sub-devices appear only after the security handshake.
- **With `--auth`:** the jack appears as sub-device **3**, not 1 as the spec's example suggests. Its details are under [Authentication](#authentication---auth).

## Authentication (`--auth`)

[`auth.h`](auth.h) ports xone's `auth/auth.c` and `auth/crypto.c` to Windows CNG (bcrypt). The handshake is shaped like TLS 1.2 and comes in two versions:
- **v1:** the controller's certificate carries an RSA-2048 key. The host sends a random 48-byte premaster secret encrypted to it (PKCS#1 v1.5).
- **v2:** an ECDH P-256 key exchange instead.

The host always starts with v1; a v2 controller answers with v2 command codes, and the host starts over in v2.

**How it runs:**
1. **Hellos:** host hello, then client hello. Both carry 32 random bytes.
2. **Certificate:** the controller sends it. xone finds the RSA key by its DER header rather than parsing X.509, since Microsoft's certificates break RFC 5280.
3. **Key exchange:** host secret (v1), or both public keys (v2). The master secret comes from the TLS 1.2 PRF (HMAC-SHA256).
4. **Finished:** both sides send a PRF over the SHA-256 transcript of the handshake; gipdongle checks the controller's.
5. **Key:** the session key is 16 bytes from the PRF. gipdongle sends "complete" and writes the key, a starting IV and AES-CCMP into the controller's WCID tables in the chip.
6. **Encryption on:** the controller then sends client command `0x10`. gipdongle answers it and from then on marks its frames protected, and the chip encrypts them. The chip also decrypts the controller's frames and strips the CCMP header; gipdongle accepts a protected frame only when the chip flags it decrypted with no ICV or MIC error.

**Microsoft's list of allowed controllers.** After the handshake, gipdongle puts the controller on the list that Microsoft's driver keeps, unless it is there already.
- **Why:** when the adapter goes back to Microsoft's driver, a controller that is on connects to that driver. If it isn't on the list, it is turned away and forgets its pairing with the adapter. It then ignores gipdongle too, on every channel, until it is paired again. This was brought about on purpose on 2026-12-28 with a controller that had only ever been paired through gipdongle.
- **Where:** `HKLM\SYSTEM\CurrentControlSet\Services\xboxgip\allowlist`, one key for each controller, with its vendor and product IDs in `VID&PID`. Microsoft's driver writes the same entry for a controller paired with it.
- **The key's name** is a GUID: the first 16 bytes of a SHA-256 over the text `{6d49990a-6713-46e6-bacf-c1a3527fd839}`, a zero byte and the controller's certificate. Of a v2 certificate, the first 256 bytes count; of a v1 certificate, all of it. This was read from `xboxgip.sys` and `devauthe.sys` 10.0.19041.5794.
- **It needs the handshake,** so without `--auth` gipdongle can't do it. Oxide always runs the handshake.
- **Result (2026-12-28):** with the entry added, the same controller connected to Microsoft's driver 11 s after Oxide closed. When Oxide was opened again, it reconnected without pairing.

**Sending long packets.** The host secret (274 bytes) and the v2 public key (82 bytes) are longer than one GIP packet (58 bytes). gipdongle now sends them in chunks as xone does. The first chunk carries the total length and asks for an acknowledgement; each acknowledgement says how much arrived; the rest follows, five chunks at most at a time; an empty chunk ends it.

**A controller that reconnects** on the same slot gets its old key cleared from the chip first. A key left there would make the chip drop the fresh session's unencrypted packets.

**Results (Windows 10 19045, 2026-12-08):**
- **`authtest`:**
  - The PRF matches an independent Python implementation of TLS 1.2's PRF byte for byte, on the standard SHA-256 test vector.
  - RSA key import and encryption round-trip.
  - ECDH: both sides agree, and the raw secret's byte order is right.
- **The 1697 controller** (045E:02DD, firmware 2.3.2385.0) uses **v1**.
  - Its certificate is 815 bytes, with the RSA key at offset 212.
  - The whole handshake took 1.5 s, and its finished message matched.
- **The encrypted link worked:** 967 frames from the controller were decrypted by the chip, with none rejected. Input, status and the final power off all worked encrypted.
- **The jack appeared** 47 s after encryption started, as sub-device 3. Whether unplugging and replugging the headset triggered it is not known.
  - It announced itself as 045E:02E4 (firmware 2.3.2385.0) and answered the identify request.
  - Class: `Windows.Xbox.Input.Headset`.
  - Audio formats, capture/render: `09/10` (24 kHz mono mic, 48 kHz stereo headphones) and `09/09` (24 kHz mono both ways).
- **The controller also sent client command `0x0E` nine times,** with 16 bytes that vary. These turned out to be congestion reports (see [Channels](#channels)); xone ignores them.
- **One run before this failed to connect** for an unrelated reason. The chip delivered two 33,784-byte buffers that parse as nothing, and no association request came through. `gipdongle reset` and a fresh run fixed it. Every start now does that reset (see [Starting the firmware](#starting-the-firmware-demo-and-radio)).

## The headset jack's audio (`--jack-test`)

After xone's `driver/headset.c`. Once the jack's identify reply names the class `Windows.Xbox.Input.Headset`:
1. **Idle and format:** gipdongle sends the jack power `0x01` (idle), then Audio Control Format with the first pair it listed.
2. **Format reply:** the jack echoes the pair, or offers another, which gipdongle accepts.
3. **Start:** gipdongle sends power `0x00` (start) every 500 ms, at most 6 times, until the jack reports its volume or sends audio.
4. **Volume:** it sets speaker 30 (`kJackTestVolume`, low on purpose), game/chat 50, mic 100, sidetone 0.
5. **Stream:** from then on, one GIP `0x60` packet every 8 ms on the adapter's audio queue (2), with 8 ms of sound. Each packet has its own sequence number, separate from the session's.

**The test signal** is 440 Hz in a 10 s cycle, three times, then silence:
- 1 s silence
- 3 s at -30 dBFS
- 1 s silence
- 3 s at -20 dBFS
- 2 s silence

Each tone fades in and out over 20 ms.

**Timing:** the main loop wakes every millisecond while audio runs (`timeBeginPeriod(1)`). Packets are paced by the performance counter. If the loop falls more than 4 packets behind, the gap is skipped rather than sent in a burst.

**Results (Windows 10 19045, 2026-12-08), 1697 controller, wired headphones without a mic:**
- **It plays.** The beeps were heard through an earcup held near the ear.
- **The start-up took about 30 ms**, from format to streaming:
  - the jack accepted `09/10` (24 kHz mono mic, 48 kHz stereo headphones) at once
  - its volume message came straight after the first start
- **The jack's own volume settings,** all four fields writable (bit 7 set):

  | Field | The jack's value | After ours |
  |---|---|---|
  | Flags | `0x84` | `0x84` |
  | Speaker | 90 | 30 |
  | Game/chat | 90 | 50 |
  | Mic | 100 | 100 |
  | Sidetone | 62 | 0 |

  `0x04` is the spec's headset-detected flag.
- **The mic stream:** the jack streams its mic back at the same 125 packets a second, even with no mic attached. Each packet starts with a flow rate of `0x0600` (1,536, the bytes per packet it asks for).
- **Steady:** 16,875 packets over 135 s, exactly one every 8 ms, with none skipped as late. 17,298 encrypted frames came back from the controller, all decrypted.

## Headphones (`--headphones`)

What Windows plays goes to every controller with headphones in its jack. gipui has the same switch in its top bar. Each jack starts as in [`--jack-test`](#the-headset-jacks-audio---jack-test), with the volume from the controller's settings: 100, the most, unless gipui changed it. Then it gets Windows' sound instead of the test tone.

**Where the sound comes from: the controllers' own output device.**
- **Recording:** gipdongle records the device by WASAPI loopback ([`loopback.h`](loopback.h)). This needs no administrator rights. Loopback copies a device's sound; it does not take it away from the device.
- **A device that plays nowhere.** With Voicemeeter Banana, *Voicemeeter VAIO3 Input* is one: Banana has no strip for it. A quiet tone played to it showed on none of Banana's meters, inputs or buses. *Voicemeeter Input* and *AUX Input* are Banana strips 4 and 5 and go to A1 and B1, and B1 can carry a microphone too.
- **Picked automatically** unless the user picks one (`loopback::AutomaticOutput`). The first of these that fits, quickest first ([Delay](#delay)):
  1. *Speakers (Steam Streaming Speakers)*, if enabled. Only Steam Remote Play listens to it.
  2. *Speakers (Steam Streaming Microphone)*, while the virtual microphone of that name is disabled. If it is enabled, an app could be recording it, so it doesn't count.
  3. *Voicemeeter VAIO3 Input*, which standard Voicemeeter and Banana have no strip for. With Voicemeeter closed, nothing plays it either. Voicemeeter Potato does give it a strip, so it doesn't count while Potato runs (`voicemeeter8.exe` or `voicemeeter8x64.exe`).

  If nothing fits, gipui records Windows' own output, which keeps playing, and asks for a device. gipdongle lists the devices and stops, or does the same with `--copy`.
- **The switch:** while any controller plays, that device is Windows' default output for the console and multimedia roles. The communications role is left alone. Apps that follow the default move their sound there, so only the headsets have it. When the last headset stops, the previous default comes back, unless the user picked another device meanwhile.
- **How it switches:** through `IPolicyConfig`, Windows' own undocumented interface for the default device. Sound settings uses it, and so do EarTrumpet and SoundSwitch. It is the same from Windows 7 to 11.
- **After a crash:** a marker file, `%ProgramData%\XboxControllerCustom\headphones-output.txt`, holds the switch while it lasts. The next radio start puts the old default back.
- **What doesn't move:** an app that picked a particular output device, as some games do at launch, keeps playing there.

**Volume.**
- **Devices with hardware volume** (the FiiO USB DAC, Voicemeeter's inputs) are recorded before their volume and mute: the recorded level stayed at -37.8 dBFS whether the volume was 48% or 100%. There gipdongle applies the volume and mute itself. It reads them every 50 ms and eases a change in over about 5 ms, so there is no click.
- **Devices without it** (Steam's) are recorded after their volume: 30% gave -48.2 dBFS and 100% gave -30.0. There gipdongle applies no volume of its own.
- **The mute is always applied here** ([`mutegate.h`](mutegate.h)), on every device. Until 2027-01-01 gipdongle left it to Windows on devices without hardware mute, and muting made the headsets much louder instead. The mute is read for every packet of sound, and nothing recorded while muted is let through.
- **The level moves with the headsets.** `%ProgramData%\XboxControllerCustom\headphones-level.txt` keeps the device and volume they last played at. When they play through another device, its volume is set to that level, so a change of device never makes them louder. With nothing saved yet, VAIO3's volume is used, or else -18 dB (30%).
- While the switch holds, Windows' volume keys set the headsets' volume. The jack's own speaker volume is the ceiling.
- The jack's scale is steep. At 30 the headset was very quiet even with VAIO3 at -7.7 dB; at 100, VAIO3 at 20% to 30% (-24.4 to -18.2 dB) matched the speakers. Windows' volume at 100% is about 20 dB above that, so keep it low.

**`--copy`** has the speakers play along: gipdongle plays the recording on the output that was Windows' default before the switch (`SpeakerPlayer` in [`loopback.h`](loopback.h)).
- **Turning it on or off** starts or stops only that, so the headsets never notice. Until 2026-12-12 Copy recorded the speakers instead, and every change moved Windows' output, and with it every app's sound, to another device: the headsets went quiet for a moment.
- **The speakers' level** is what it would be without the switch: the recorded device's volume is taken out again, and the speakers' own applies. Windows' volume keys move both by the same number of dB. A change to the speakers' own volume is kept as their new distance from the headsets'.
- **The cost:** the speakers are about 35 ms later than when apps play to them directly (worked out from the waits below). And as without Copy, Windows' output switches when the first headset starts and when the last one stops.

### Delay

The sound used to reach the headset 0.25 to 0.4 s after the speakers would have played it (the user's estimate). Three clocks are involved: Windows', the PC's and the controller's. Wherever two of them meet, sound waits, and any difference between them adds up.

**On the PC,** from an app handing Windows its sound to the driver having it ready to send (2026-12-11, 48 pulses each, about 22 ms of it the test app's own buffer):

| Recorder | Device | Median | Range |
|---|---|---|---|
| Before | VAIO3 | 211 ms | 207–215 |
| Now | VAIO3 | 176 ms | 169–182 |
| Now | Steam Streaming Microphone | **44 ms** | 38–50 |

- **The device matters most.** VAIO3's driver buffers over 100 ms of its own. A low-latency stream (`IAudioClient3`, 128 samples) held open on it brought that down by 55 ms in some runs and not at all in others, so gipdongle doesn't use one.
- **Our buffer** ([`soundbuffer.h`](soundbuffer.h)) averages 20 ms instead of 40 to 120. Each jack reads the recording at its own pace, through a resampler that changes speed by at most 0.5% to keep the wait steady. If it runs dry, that jack keeps 4 ms more from then on, up to 60. Wherever the sound breaks off or jumps ahead, it fades over 2 ms from the last sample played. Before 2026-12-12 it didn't always: in simulation, every switch to another recorded device (as when Copy is turned on or off) made a click, and so did every jump after the radio loop stalled for 90 ms or more.
- **The speakers,** with `--copy`, read the recording like another jack: about 20 ms waits there, and 12 ms more in Windows' queue.
- **Recording runs only while a jack plays.** An open sound stream would keep the PC awake. Meanwhile a silent stream of ours keeps the device running, so pauses in the sound don't empty the buffer.

**In the controller.** Each packet from the jack starts with how many bytes of sound the controller wants per packet, which goes up and down with how full its buffer is (MS-GIPUSB 3.2.5.1.5). gipdongle used to ignore it, as xone does, and always sent 1,536. Now each packet is the size that jack last asked for. Without that, a controller whose clock runs 200 ppm slow would be 0.7 s behind after an hour, by simulation.

**Checked so far:** the PC side by the measurements above, and an hour of play by simulation, with both clocks up to 200 ppm off. The wait stayed at 20 ms with no holes, and the resampler's distortion was 79 to 99 dB below the tone.

**Heard through a headset** on 2026-12-12, with Copy on (as it was then: recording the speakers), so that the speakers and the headset played the same sound at once. With one ear in the headset, the user could not tell that there were two sources. The headset-only mode, which records Steam's device, worked too, but that session's log has only about 5 s of it.
- **Steady:** over 18.5 minutes the log has 138,749 packets, none late, and no holes or jumps. 19 to 24 ms of sound waited.
- **The controller's clock** (model 1697) runs about 50 ppm fast: it asked for 1,536 bytes 98% of the time and 1,540 the rest.
- **One crackle:** the user heard a very short one while switching windows, and could not make it happen again. The log has four switches of the recorded device, which still clicked in that build, so that is the likeliest cause. A packet lost on the air is the other candidate.

**Copy on and off** was checked on 2026-12-12 with a -60 dBFS tone between silent devices. Recording Steam's device, the jack's sound stayed within 0.01 dB through seven changes, in all 14 runs, with no click on the speakers' side. Recording VAIO3, some runs had 12 to 70 ms of silence, also with nothing being changed: VAIO3 itself drops out now and then. On the FiiO DAC the copy ran 40 s without a hole. The user then tried it with a headset: no more pause.

**Not checked yet:** a long session in headset-only mode, and how much the controller itself buffers.

While a headset plays, the log has a report every 10 s:
- `HEADPHONES`: packets sent, packets skipped as late, how often Windows reported sound missing from the recording, and the volume.
- `SPEAKERS`, with `--copy`: the sound waiting for them, what Windows has queued, and any holes.
- `JACK n`: the sound waiting, the speed change and any holes; then the controller's clock against the PC's, and the packet sizes it asked for.

**Unplugging.** A jack that sends nothing for 1.5 s is taken as unplugged, and its stream stops. When the last one stops, the default output goes back. Plugging the headset in again makes the jack announce itself again, and it starts over.

**Why not mute the speakers instead?** The first version recorded the speakers themselves and muted them while the controllers played. Loopback still hears a muted device. But any volume key unmutes as it changes the volume. Re-muting within 50 ms still let a little sound out each time: one run needed 50 re-mutes.

**Why not a sound device of our own?** A virtual sound device on Windows is a kernel driver, and 64-bit Windows loads only drivers Microsoft has signed. Scream, the open-source one, is cross-signed with a certificate that expired on 2023-07-06 and carries no timestamp. Windows 10 refused to install it ("considered unsigned, and Code Integrity is enforced"). So we use a device that already exists.

**Tested** on 2026-12-09, before the changes under [Delay](#delay), with the 1697 controller and VAIO3 ([test 5](../../docs/audio-jack.md#test-5-windows-sound-2026-12-08-and-2026-12-09)):
- The speakers stayed silent while the headset played.
- The volume keys set the headset's level. With the jack at 100, VAIO3 at 20% to 30% was just right.
- Unplugging the headset gave the speakers Windows' output back within 20 ms of the jack being taken as unplugged. Plugging it in again took it back.
- 26,271 blocks went out over 210 s, none late, with no underflows or overflows.

## The bridge (Stage 4)

**Virtual pads.** The pads are Windows' built-in virtual Xbox controllers, from `xboxgipsynthetic.dll`; see [gipvpad](../gipvpad/README.md) for the API.

**Virtual slots.** The driver has four of them. Each slot holds:
- one pad;
- the radio address of the controller assigned to it.

**How a controller gets a slot.** Once it has identified, it feeds the slot assigned to its address. With auto-assign on, a new controller takes the first unassigned slot instead.
- **Creating pads:** a slot's pad is created when its controller arrives.
- **Removing pads:** a slot's pad is removed when its controller leaves, unless the slot is kept. A kept slot holds its pad with a neutral report, so games keep its player number.

**Slot 1 is XInput player 1, slot 2 is player 2, and so on,** whichever controller connects first (`FollowPads`).
- **How Windows numbers pads:** a new pad gets the lowest free player number, and keeps it for as long as it exists.
- **What went wrong before:** a pad was made as soon as its controller arrived. If slot 2's controller came first, its pad became player 1, and slot 1's then became player 2.
- **Placeholders:** before slot 2's pad is made, player 1 has to be taken. If slot 1 has no pad, the driver makes a placeholder, a pad nobody feeds, and removes it as soon as slot 2's pad has its number. If slot 1's controller connects meanwhile, it gets the placeholder as its pad.
- **One at a time:** each pad is made once XInput shows the one before, and no pad is removed while a new one waits for its number. XInput can block while pads come and go, so it is read on another thread.
- **A slot 2 controller on its own is player 2,** with no player 1. A game that only listens to player 1 won't hear it; move it to slot 1.
- **Another controller** (one on a cable, say) keeps the number it has. The slots then take the next free ones, and the log says so. `RebuildPads` makes them all again once it is gone.
- **If XInput doesn't show a pad within 3 s,** the rest are made without waiting, as before.

**The numbers are checked from what games see** (`CheckPlayers`), as a safety net. They have never been seen to go wrong: no log has a rebuild by the check, and a model of every slot action (on and off, plugging, unplugging, swapping, keeping, auto-assign, rebuilds and freeing the pads' device) kept them right in thousands of random runs.
- **How:** once no pad is being made, the driver reads XInput every second. A slot's pad is the player showing exactly what it was last sent. That is the window's "Games see XInput player N" test.
- **Only a settled report counts** (`players::kSettleMs`): one that had not changed for 50 ms when XInput was read, nor since. XInput shows a report a little late, so a controller just back at rest used to pass for the other one at rest. So did one just turned on, whose pad XInput did not show yet.
- **What that mistake did, until 2026-12-26:** the window showed a slot on the other's player, or listed one of our own players under "Other XInput players", and kept showing it while both controllers rested. That is most likely all there was to the swapped numbers reported on 2026-12-21, which "Recreate pads" seemed to put right. The driver's check logged 16 false `PLAYERS:` lines in four days, and could have made the pads again for no reason.
- **When it acts:** a slot on another number in two looks in a row, when its own number is free or held by another of its pads. It then makes the pads again in slot order, as `RebuildPads` does. Games see the controllers disconnect and come back once.
- **When it doesn't:**
  - **Pads sending the same thing,** such as two controllers at rest with deadzones, can't be told apart until one moves.
  - **A number held by something else,** another controller say: the log says so once.
  - **After two tries** in a row that didn't help, it stops and says so, until the numbers are right again or Rebuild is pressed.
  - **While the pads' device is being freed or is blocked,** so it never sets off the services' pause.
- **The log line** says which player games saw for each slot and which the driver had, and which other players were in use.

**Input.** The GIP input report is the pad's gamepad report, except for the triggers. The driver applies the controller's deadzones, then calls `SendReport`.
- **Triggers:** the pad takes them as 0–65535, where the controller sends 0–1023, so the driver scales them. XInput passes on their top 8 bits. Until 14 December 2026 they went through unscaled and reached games as at most 3 of 255, which games took as not pressed.

**Rumble.** Game rumble arrives through the pad's report callback, on the DLL's thread.
- **Sending it on:** the driver's thread sends it over the radio, to whichever controller feeds that pad now.
- **Spacing:** at most every 10 ms per controller, keeping only the newest.
- **Off switch:** each controller has a setting that stops it, also in the middle of a rumble. Turned on again while the game still rumbles, it carries on.
- **Leaving a pad:** a controller that is unplugged from its slot or moved to another stops rumbling, because the game's own stop goes to the old pad.

**Per-controller settings.** They are kept by radio address:
- **Rumble:** whether game rumble is passed on, and whether [Smart Rumble](#smart-rumble) shares it out.
- **Light:** the Xbox button's brightness (GIP LED command, 0–50). By default it follows the battery level from the controller's GIP status:
  - critical 5, low 10, medium 20 (xone's fixed value), full 40, doubling each step so that each looks different;
  - full with no batteries (powered by its cable), and medium until the first status report, which comes about a second after the identify;
  - sent again whenever the level changes, logged as `-> Xbox button light 10, for the battery`;
  - with following turned off, the brightness set by hand.
- **Idle power-off:** minutes without use before the driver turns the controller off (GIP power off), 15 by default, or never.
  - **The controller's own timer:** left alone, a controller turns itself off after about 15 minutes, under this driver as under Windows.
  - **Keeping it awake:** GIP's Set Device State value 0x03, "full power", "resets idle user timer to prevent wireless devices from turning off" ([MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/e7c90904-5e21-426e-b9ad-d82adeee0dbc) 3.1.5.5.5). The driver sends it every minute, logging the first as `-> keep awake (full power, every 60 s)`.
  - **Use:** a button, the Xbox button, a stick moved 3000 of 32767 (about 9%) or a trigger 64 of 1023 (about 6%) from where it was when last used. A drifting stick at rest stays inside that.
  - **The power-off:** logged as `unused for 15 min: power off`. Changing the setting starts the count again.
  - **Checked** on 2026-12-16 with the 1697 controller set to 30 minutes: twice it stayed on through 30 minutes without use, well past its own 15, until the driver turned it off.
- **Desktop controls:** while gipui sees no game using the controllers (`SetDesktop`), the right stick moves the pointer, the left stick scrolls, and RT or A, LT or X click ([gipui](../gipui/README.md#desktop-controls)).
  - **Moves:** sent as absolute positions, to the pixel, so Windows' pointer acceleration leaves the speed curve alone. The loop comes round every 8 ms while the pointer moves or the wheel turns.
  - **Clicks:** Windows hears only changes. A button held down is let go when the controls turn off, the setting is unticked, or the controller leaves.
  - **gipdongle on its own:** the controls stay off.
- **Deadzones:** see [gipui](../gipui/README.md#deadzones).

**Swapping slots creates and removes nothing.** Each slot keeps its pad, and only the controller feeding it changes. An earlier version removed and created both pads on every swap.
- **The hang:** after about 20 of each in ten seconds, Windows' `CreateController` never returned (2026-12-07). Every earlier call had taken 0–47 ms.
- **Naming the call:** every call into the DLL is now recorded, so gipui can name one that hangs.

### Smart Rumble

Most games rumble through XInput, which has two strengths: one for the heavy motor in the left grip, one for the light motor in the right. It has none for the trigger motors. Smart Rumble ([smartrumble.h](smartrumble.h)) moves part of that rumble to the trigger that caused it. It is off by default, and each controller has its own setting.

| What it sees | What it takes it for | At strength 80 |
|---|---|---|
| Rumble starts or jumps within 200 ms of a trigger press | **Fired:** it belongs to that trigger for as long as it is held, so automatic fire stays there | The trigger gets 80% of the stronger motor's strength. The heavy motor keeps 68%, the light one 36%. |
| A trigger is held, but the rumble didn't start with it | **Held:** perhaps the trigger, perhaps not | The trigger gets 40% of the light motor's strength, which keeps 68%. The heavy motor stays as it was. |
| No trigger is held | Not the triggers | As the game sent it |

- **Jolts:** if the heavy motor goes 30 points above what the press set off, as in a crash or an explosion, Fired ends until the next press.
- **Aiming with LT and firing with RT:** only the trigger pressed last gets the shot. Two pressed within 30 ms share it.
- **Letting go:** a burst stays in a released trigger for up to 500 ms, so a quick tap keeps its shot.
- **Games with trigger rumble of their own** (through Windows.Gaming.Input) are left alone, until two minutes after they last used it.
- **A dead trigger motor** can be left out with **LT** or **RT**. Its share stays in the grips.
- **Between the grips** nothing moves: their motors differ in feel, not only in side.
- **In the log:** `SMART RUMBLE` lines say what it took the rumble for each time that changes (the first 200).
- **Known limits:** a crash within 200 ms of pressing the throttle goes to the throttle. Buttons other than the triggers, and the game itself, play no part.

**Not checked yet:** how it feels. The times and shares are first guesses, tried only on simulated scenes and not on a controller.

### Pads only some games see

**What went wrong.** From 6 to 14 December 2026, every pad worked in games that use Windows.Gaming.Input (Stardew Valley, for one), and was missing from games that use XInput, DirectInput or Raw Input (Withering Realms).

**Why:**
- All virtual pads hang under one device, "Xbox Virtual Game Controller". Windows makes it for a program's first pad and removes it when that program ends.
- `xboxgip.sys` attaches to that device and gives each pad a child there (`USB\VID_045E&PID_02FF&IG_00`). XInput, DirectInput and Raw Input read the child. Windows.Gaming.Input does without it.
- If a program still has a pad open when the device goes, `xboxgip.sys` keeps the old device on its list. It allows only one, so it refuses the next (`0xC0000038`). The new pads' children then end up under the old device, where Windows never looks.
- The program was Microsoft's `XboxService` ("XBOX Input Service"), one of Windows' GameInput services. It kept one pad open for eight days, through every restart of Oxide.

**How to tell.** The device's driver stack (`DEVPKEY_Device_Stack`) lists `\Driver\xboxgip` when all is well, and only `\Driver\SoftwareDevice` when it was refused.

**What the driver does** ([paddevice.h](paddevice.h)), each time it makes the first pad:
1. It checks that stack, on a thread of its own.
2. If the device was refused, it removes its pads and runs [`gipbind pads`](../gipbind/README.md#how-it-works). That pauses the GameInput services so that they let go, then restarts the device so that `xboxgip.sys` accepts it. Then the driver makes the pads again. It all takes a few seconds.
3. It does this once by itself. If some other program is the one holding on, the log lists who holds what. `RebuildPads` tries again.

**Result (2026-12-14).** On its first real run, the pad was back five seconds after the driver found the device refused. XInput, Raw Input and DirectInput then all listed it, and `XboxService` no longer held the old one. Withering Realms' own log went from no controller to `XInput Gamepad 1`.

### Pads SDL games list twice

**What went wrong.** Since that repair, games built on SDL list every pad twice. Stardew Valley, which uses it through MonoGame, showed each of two controllers twice (2026-12-25).

**Why:** SDL finds each pad by two routes, and takes the two for one controller only if their product IDs match. Here they don't:

| Route | What it finds |
|---|---|
| Raw Input | `045E:02FF`, the child `xboxgip.sys` makes |
| Windows.Gaming.Input | `045E:0B09`, "Xbox Synthetic Game Controller" |

While the pads were missing from Raw Input, before the repair, the second route was the only one, so such games listed each pad once.

**What helps:** `SDL_JOYSTICK_WGI=0` in the game's environment turns the second route off. [Oxide sets it](../gipui/README.md#the-window) (**Fix doubled controllers**, [sdlgames.h](../gipui/sdlgames.h)); `gipdongle` on its own doesn't.

**What doesn't:** `SDL_GAMECONTROLLER_IGNORE_DEVICES=0x045E/0x0B09` hides only the pads' second entry, which would be narrower. But Steam replaces that variable with a list of its own for every game it starts.

**Result (2026-12-26).** With two controllers on, Stardew Valley's own SDL (2.30.9) listed four without the variable and two with it, and the game itself then showed each controller once.

**Not checked:** other SDL games, SDL 3, and whether a real controller on Microsoft's driver loses its trigger rumble in SDL games while the route is off.

**Extended commands.** After power on, the driver also sends GIP command `0x1E` (extended) twice: capabilities (`0x00`) and serial number (`0x04`). Replies are subcommand, status, then data.

| Controller | Capabilities reply | Serial number |
|---|---|---|
| 045E:02DD | `0x17`, then zeros | 14 digits |
| 045E:02EA | not seen (only the serial number came) | 14 letters and digits |

Neither reply carries the controller's colour. In the capabilities, bit n stands for command n ([MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/817c9a60-4630-4c1e-a202-fc27180f7195) 3.1.5.5.10.1), so `0x17` is:
- **0, 1 and 4:** capabilities, [telemetry](#telemetry) and serial number.
- **2:** not documented. The driver never sends it, as it might change something. `xboxgip.sys` doesn't send it by itself either.

**Latency.** At the end, the summary prints four figures:
- the time between a controller's input reports while something moves;
- from the USB read to the virtual pad having the input;
- of that, `SendReport` alone;
- from the game's rumble callback to the radio.

**Keeping it low** (2026-12-11):
- **USB reads:** eight are always queued on each pipe, so a packet never waits for the driver to ask for it. Before, there was one.
- **Priority:** the threads that read, forward and record run at Windows' highest ordinary priority. This only matters when the PC is overloaded. With 32 busy threads on 16 cores, handing a packet over took up to 384 ms at normal priority and up to 8 ms now. With cores to spare it takes 0.02 ms either way.
- **gipui's window** gets copies of the driver's state. It used to share a lock with the driver, so drawing could hold up an input.
- **Sending a command to the adapter** takes 0.03 ms, so sound packets don't hold up inputs.

What remains is mostly outside the driver: how often the controller reports, the radio, and Windows' virtual pad.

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
| Announce repeats | About every 510 ms for the whole run (222 times), while nothing answered it (Stage 3 answers it) |
| Pair button | Reported as event `0x04` |
| Leftover state | Right after the warm start, the firmware reported "client lost" for slot 1 about every 300 ms until our controller took that slot. Microsoft's driver had probably used that slot. |
| After the run | The controller had not reconnected to Microsoft's driver 35 s later. In earlier runs, one press of its Xbox button brought it back. |

### Stage 3 (`radio`, two controllers)

| Check | Original Xbox One controller | Xbox One S controller |
|---|---|---|
| Announce | 045E:02DD, firmware 2.3.2385.0, hardware 2.1.1.1 | 045E:02EA, firmware 4.8.1923.0, hardware 1284.1.1.1 |
| Identify | 214 bytes in 5 chunks; class `Windows.Xbox.Input.Gamepad` | 188 bytes in 3 chunks; same class |
| Authentication | Not needed: input started right after power on | Not needed either |
| Input | Every button, the D-pad, both bumpers, both sticks over their full range, both triggers 0–1023 | Buttons, D-pad and sticks |
| Xbox button | Reported as a virtual key (`0x5B`), down and up | Not pressed |
| Battery | AA batteries; "critical" with the old set (the controller then shut itself off), "medium" after a swap | AA batteries, "medium" |
| Rumble | Left motor, right motor and left trigger buzzed. The right trigger stayed silent, even at 100% for 1.5 s (`--trigger-test`), so its motor is most likely broken. | All four buzzed |
| Power off over the radio | Reported "disconnecting" 14–17 ms after the command, gone 0.5 s later | Same, 16 ms |
| Radio statistics | Sends client command `0x06` (statistics response) as it leaves | Same |

**Vibration did not show up in the input at 40%.** Neither controller sent a single input report during the 40% rumble test, although the motors ran. That led to the motor check below.

## Battery levels

**What a controller reports:** one of four levels in its status packet, with no voltage and no percentage. Microsoft's meanings ([MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/2ff8f722-5fa3-45bb-9902-0a909cdca2bf) 3.1.5.5.2.2.1):

| Level | Meaning | Bar in Oxide |
|---|---|---|
| 0, critical | less than 2 hours left | 5% |
| 1, low | about 25% left | 25% |
| 2, medium | about half | 50% |
| 3, full | close to full | 100% |

A controller on its cable without batteries always reports critical, so check the battery type first.

**Rechargeable AAs (NiMH) never get past medium.** Fully charged eneloops, straight into the original controller (02DD), reported medium (2026-12-19).
- **Why:** they have about 1.2 V, against 1.5 V for ordinary AAs. The controller most likely goes by the voltage; Microsoft publishes no thresholds.
- **The setting:** a controller can't tell which kind it has, so each one has a setting for it (`rechargeable`). With it, medium is taken as full (`BatteryLevel`). Low and critical are left as they are, and a battery kit is not affected.
- **Not known yet:** how much charge is left when they first report low. The [battery profile](#battery-profiles) will tell.

**One set of AA batteries running out** in the original controller (02DD), 2026-12-19:
- It connected at **low**, and went to **critical** 87 s later, during a game.
- It turned itself off 8 min 27 s after that.
- Turned on again, it reported critical from its first status packet, and stayed on for 36 s, then 12 s. Twice it left again before it had even identified itself.

So critical does come before the end, but here by minutes, not by 2 hours. The set before it ended the same way, at critical (2026-12-06).

**A battery type of "rechargeable" doesn't mean the chemistry.** By the spec it only means that the controller can charge the battery itself, so eneloops count as standard.

## Telemetry

Controllers can have a Get Telemetry Data command (extended command `0x01`, [MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/528bc878-7a20-4c9e-999a-86d32d8fe0ed) 3.1.5.5.10.3.1). The answer is a list of numbered 32-bit values. Microsoft doesn't say what any of them mean. The original controller (02DD) lists the command among its capabilities.

**Why ask:** a value that follows the battery, such as its voltage, would show far more than four levels, and could tell rechargeable AAs from ordinary ones. None has turned up so far.

**What came back** (2026-12-19): the 02DD gives 45 values and the 02EA 48. They are totals over the controller's whole life. These were found by pressing everything in turn and running Oxide's rumble test, and checked against the input reports in the log:

| Tag | Counts |
|---|---|
| `0001` | minutes switched on (5 in every 5 minutes, on both controllers) |
| `0020`-`0023` | presses of A, B, X, Y |
| `0024`-`0027` | D-pad up, right, down, left |
| `0028`-`002B` | the Xbox button, View, Menu, the pair button |
| `002C`-`002F` | L3, R3, LB, RB |
| `0040`, `0041` | left trigger: released, pulled |
| `0042`, `0043` | right trigger: released, pulled |
| `0050` | left stick: back to the middle |
| `0051`-`0054` | left stick: right, left, up, down |
| `0055` | right stick: back to the middle |
| `0056`-`0059` | right stick: right, left, up, down |
| `0060`-`0063` | how often each motor ran: left, right, left trigger, right trigger |
| `0064`-`0067` | how long each motor ran, in the same order |

**The motor times' unit is open.** 600 ms at 40% added 242 to 252. That fits milliseconds scaled by strength, but also a plain timer that ticks about every 2.4 ms. A run at full strength would tell. They count what the motor was told to do: the 02DD's right trigger motor doesn't work, and its counters went up all the same.

**Guesses, from the two controllers' history and how the values behave:**

| Tag | 02DD | 02EA | Likely |
|---|---|---|---|
| `0005` | 145,716 | 69,863 | **Times it saved these counters.** It went up by 1 just before the controller turned itself off, and was back at the old value after the restart, as if the save came first. When the 02EA left for pairing mode and came back, the 1 stayed. Between saves, time switched on gets lost with the power: the 02DD once came back with 6 minutes fewer. |
| `0011` | 3 | 1,426 | **USB cable plugged in.** The 02EA was often on a cable, the 02DD rarely. |

**Not known:**

| Tag | 02DD | 02EA | What is known |
|---|---|---|---|
| `0002`, `0003` | 0, 0 | 12, 9 | |
| `0004` | 0 | 0 | |
| `0006`, `0007` | none | 0, 7 | only the 02EA has them |
| `0010` | 47 | 265 | doesn't fit the headset jack, which was used more on the 02DD |
| `0036` | none | 68 | not pairing mode: it stayed the same when the 02EA was paired again. Not Bluetooth use either: it was never used that way |

**Series X|S controllers** (0B12) give 87 or 112 values. One of them was logged from its first minute, with every counter at 0 (2026-12-26 to 28), and compared with a second one. Tags `0001` to `0067` are the same as above. These come on top:

| Tag | What it seems to be |
|---|---|
| `0038` | the Share button? 0 on one, 11 on the other. Not checked by pressing it. |
| `0072`, `0074`, `0076`, `0078` | left stick far right, left, up, down? They go up with `0051`-`0054`, but less often |
| `007C`, `007E`, `0080`, `0082` | the same for the right stick |
| `0070`, `0071`, `007A`, `007B` | not known; they go up when the left (`0070`, `0071`) or right stick is used |
| `00C3`, `00C4` | times connected, times paired |
| `00C1`, `00C2` | how long the last connection and the last pairing took, probably in ms |
| `00C5`-`00C8` | not known, 0 so far. The same four for Bluetooth? |

**Some values are two 16-bit numbers in one,** and measurements rather than counters. They go down as well as up:

| Tag | High half | Low half |
|---|---|---|
| `00D6` | left trigger at rest, from the factory (never changes) | right trigger |
| `00D9` | left trigger pulled, from the factory (never changes) | right trigger |
| `00DA`, `00DD` | the same two as they are now. On the new controller they started out equal to the factory's | right trigger |
| `00DE`, `00E1` | how much `00DA` and `00DD` vary? 0 on the new controller | right trigger |
| `009E`, `009F` | left stick: how far it usually goes right; up (the middle is 32768) | left; down |
| `00A2`, `00A3` | right stick: the same | left; down |
| `009C`, `009D` | left stick, near the middle: something about its rest position, not worked out | |
| `00A0`, `00A1` | right stick: the same | |
| `00A8`, `00A9`, `00AE`, `00AF` | how much those vary? | |

The halves' sides come from the log: in 10 stretches where only the right trigger was pulled, `00DA`'s low half changed in 9 and its high half in 2. The other tags between `009A` and `00B3` were 0.

**Worth knowing:**
- **"Back to the middle" counts tiny moves.** The 02EA's right stick rests up to 8% off the middle. Pulling a trigger made it tremble, and `0055` went up by as much as 14 in a second.
- **No voltage:** both controllers had eneloops and reported medium, so a voltage should be about the same on both. No value small enough to be one was.
- **Not tested:** whether `0001` also counts under Microsoft's driver and on a console. If so, it can fill the gaps in the [battery profiles](#battery-profiles).

**What Microsoft's driver does with it** (read from `xboxgip.sys`, 2026-12-19): it asks once each time a controller connects, right after the capabilities, if they list it. It looks at none of the values. It hands the bytes on whole, as a diagnostics event called `DeviceCounters`, in a field called `CountersBlob`. So they may be counters, such as how often something was used or went wrong, rather than measurements such as a voltage.

**What the driver does** ([telemetry.h](telemetry.h)):
- **It asks** 3 s after a controller has identified itself, a minute later, every 5 minutes after that, and when the battery level changes. A controller only sends telemetry when asked.
- **While Oxide's Stats tab is open** (`WatchTelemetry`), it asks that controller once a second.
- **It stops** if the controller says it doesn't support it, or never answers the first three questions.
- **It logs those answers** to `%ProgramData%\XboxControllerCustom\telemetry-log.csv`, with the battery's status byte and how hard the motors work. The log stays on this PC. Oxide's own log shows the first answer, then only changes.
- **The once-a-second answers** are logged as `live` lines, only when something changed: the new values, and which buttons, triggers and sticks were used since the answer before. That shows which counter belongs to what.

## Battery profiles

A controller only reports four levels, but how long each one lasts can be learned. [battery.h](battery.h) does that for each controller and kind of battery (ordinary AAs, rechargeable AAs, a battery kit).

**The log,** `%ProgramData%\XboxControllerCustom\battery-log.csv`:
- **What it holds:** a line when a controller connects, leaves, changes level or is said to have new batteries, and every 5 minutes: how long it was in use at which level, how hard its motors worked, and how long its headset played. About 1 KB for each hour of use. It stays on this PC.
- **It holds what happened, not what was concluded.** The profiles are worked out from it again at every start, so a better way of working them out also learns from everything before it. Rumble and headset are only written down so far.

**When a set is new:**
- **Only after the controller was off,** except for a battery kit, which charges in place.
- **Two levels up or more:** new at once.
- **One level up:** batteries recover a little while they rest, so it has to stay up for 30 minutes of use. If it falls back, the old set goes on.
- **Full or part-used?** It only counts as full if it starts at the highest level that kind reaches. Ordinary AAs that start at medium are taken as part-used, and their length is not learned from.
- **Rechargeable AAs are recognised** once two sets in a row have started at medium.
- **The user can say so too** (`NewBatteries`).

**What is left:** for each level, the median length of the last five sets that had it from beginning to end. What is left is the rest of this level plus the levels below it. Before there is one full set, only the level is shown.

**Dips:** heavy rumble can pull the level down for a moment. A lower level counts after 2 minutes, and is taken back if the higher one returns for 10.

**Tested on made-up batteries** with a known charge (2% of reports dipping, 5 minutes of recovery after each rest), after four sets:

| Batteries | Sets all alike | Sets varying by 15% |
|---|---|---|
| Rechargeable AAs | off by 0.3 points on average | 3.3 |
| Ordinary AAs | 0.1 | 1.2 |
| Battery kit | 0.1 | 1.7 |

**Limits:**
- **Use without this driver is not seen,** such as on a console or under Microsoft's driver. A set used that way looks shorter than it was.
- **Real batteries** have not been through it from full to empty yet.

## Checking the rumble motors

GIP has no "motor OK" report, so `--motor-check` looks for the vibration itself.

**What it measures:**
- **The method:** a running motor shakes a trigger that is held part-way, and the controller reports every change in its reading. Vibration makes the reading flip direction many times a second; a steady hand drifts slowly.
- **The sequence:** once both triggers have been part-way in (4–96%) for 2 s, the check runs a 6 s quiet baseline, then each motor at 100% for 6 s with 4 s quiet pauses between.
- **The report:** for each window, it prints the number of reports, the range of every reading and the direction reversals per second on each trigger.
- **The verdict:**
  - 4 or more reversals per second: vibration seen.
  - Under 2.5 on both triggers: no vibration seen.
  - A trigger resting fully out or pressed fully in cannot wobble, so then it says it can't tell.

**Results (2026-12-06):**

| Motor | Original controller | One S controller |
|---|---|---|
| Quiet windows | 0–1.8 reversals/s | 0–1.8 |
| Left grip | **seen**: 53/s | can't tell (left trigger at 0) |
| Right grip | **seen**: 10/s on the right trigger | **seen**: 7.8/s |
| Left trigger | **seen**: 35/s | **seen**: 15/s |
| Right trigger | **not seen**: 0.3 and 0.7/s, the motor that never buzzed | can't tell (right trigger at 1023) |

Each motor shows most strongly on the trigger on its own side.

**Not yet confirmed:** a working right-trigger motor has not been measured with that trigger held part-way. That control run would show that the "not seen" above comes from the dead motor and not from the method.

**Battery data does not help** (see [Battery levels](#battery-levels)). Every status packet was logged raw throughout the check:
- **Rate:** they arrive about once a second for the first 10 s, then every 20 s.
- **Contents:** byte 0 holds the "connected" bit, the battery type and a 2-bit level (critical, low, medium, full). One byte changed once and stayed changed, so it is a flag. There is no voltage or current, and nothing changed during any motor window.
