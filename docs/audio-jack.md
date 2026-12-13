# The controller's 3.5 mm jack

What a host can do with the headset jack on our Xbox One controllers, and what stands between us and it. Both controllers have one: the 1697 (045E:02DD) and the One S (045E:02EA).

Researched 2026-12-07 from Microsoft's spec, xone's source and Windows' own DLL. Tested on 2026-12-08: Windows' virtual headset ([test 1](#test-1-windows-virtual-headset-2026-12-08)), the jack over our driver ([test 2](#test-2-the-jack-over-our-driver-2026-12-08)), the jack after our own security handshake ([test 3](#test-3-after-the-handshake-2026-12-08)), and **the first sound through the jack** ([test 4](#test-4-first-sound-2026-12-08)). On 2026-12-08 and 2026-12-09, **Windows' own sound** through the jack ([test 5](#test-5-windows-sound-2026-12-08-and-2026-12-09)).

## Short answer

- **We get audio both ways plus a small mixer, nothing lower-level.**
  - The controller's own audio chip drives the jack, and the controller presents it as a GIP audio device.
  - The host picks the format, streams 16-bit PCM to the headphones and receives the mic.
  - The host can set speaker volume, mic volume, game/chat balance, sidetone and mute, but only those the jack marks as writable.
  - The chip itself is out of reach: the spec leaves the link between the controller and its sub-devices undefined.
- **Windows' own driver already does the basics.** When Microsoft's driver owns the adapter, a headset in the jack becomes a Windows sound device; the spec notes that Windows exposes its mic level in the legacy Sound control panel. xone does the same on Linux.
- **Our driver now drives the jack.** `gipdongle radio --jack-test` authenticates the controller, starts the jack and plays a test tone, which was heard on 2026-12-08.
- **Windows' sound plays through it.** `gipdongle radio --headphones` and gipui's Headphones switch record a Windows output device by loopback and send it to every controller's jack. While a headset plays, Windows' default output moves to a device that plays nowhere, such as Steam's virtual output or Voicemeeter VAIO3 Input, so only the headsets have the sound ([test 5](#test-5-windows-sound-2026-12-08-and-2026-12-09)). Every headset gets the same sound. How far it lags, and what was done about it, is in [gipdongle's README](../tools/gipdongle/README.md#delay).
- **Authentication was the blocker, and it is solved.** The spec says sub-devices like the jack appear only after the controller finishes the security handshake, which Stage 3 skipped; in test 2 the jack sent nothing without it. gipdongle now runs the handshake (`--auth`), and in test 3 the jack appeared and described itself.
- **Windows' virtual headset gives us no sound device.** The virtual-controller DLL's `AddAudioHeadset` works, and Windows streams audio to the headset at once. On Windows 10 19045, though, no sound device appears for it, so games have nothing to play to. Getting sound out of Windows needs another route, such as loopback capture.

## How the jack shows up in GIP

- **A sub-device with its own expansion index** (MS-GIPUSB 2.2.1.4). The spec's example table lists sub-device 1 as "3.5 mm Audio", with its own product ID (0x0B01 beside the controller's 0x0B00) and its own device ID derived from the controller's. **On the 1697 the jack is sub-device 3,** product 045E:02E4 ([test 3](#test-3-after-the-handshake-2026-12-08)).
- **The index sits in every packet:** the low 3 bits of the GIP flags byte (2.2.10.2). The controller itself is 0. xone calls this the client ID.
- **It enumerates like a controller,** with its own hello and metadata.
  - The metadata lists `SupportedAudioFormats`, pairs of capture and render formats with the preferred pair first (2.2.2.4.3).
  - It also lists the interface `IHeadset` {BC25D1A3-C24E-4992-9DDA-EF4F123EF5DC}. xone's headset driver binds to the class `Windows.Xbox.Input.Headset`.
  - That is why the controller's own metadata, read in [feasibility.md](feasibility.md), listed no audio formats: they belong to the jack's device.
- **Set-up order** (2.2.11):
  1. The host sends Set Device State **Stop**.
  2. The host sends Audio Control **Format** with the first format pair listed.
  3. The jack echoes it, or answers with another pair from its list.
  4. The host sends **Start**.
  5. The jack reports its **volume** state.
  6. Audio flows continuously, silence included, until a stop or power-off.

## What the host controls

| Message | Payload | Direction | What it does |
|---|---|---|---|
| Set Device State (`0x05`) | `00` Start, `01` Stop | host → jack | Stop before configuring, Start to stream (3.1.5.5.5) |
| Audio Control: Format (`0x08`) | `02`, capture format, render format | both | Codes `0x01`–`0x10` step through 8, 12, 16, 20, 24, 32, 40 and 48 kHz; odd is mono, even is stereo; `0x00` is none. All 16-bit little-endian PCM. |
| Audio Control: Volume Extended (`0x08`) | `03`, flags, speaker, game/chat, mic, sidetone, `00`, `00` | both | Fields below |
| Audio data (`0x60`) to the jack | PCM | host → jack | The headphones |
| Audio data (`0x60`) from the jack | 2-byte flow rate, then PCM | jack → host | The mic. The flow rate says how many render bytes to send per packet, which absorbs clock drift (3.2.5.1.5). gipdongle follows it since 2026-12-11. |

**Volume Extended fields** (3.2.5.1.1):
- **Flags:** `0x01` mic muted, `0x02` headphones muted, `0x04` headset detected.
- **Speaker volume:** 0–100, default 50.
- **Game/chat balance:** 0–100, where 0 is all game and 100 is all chat.
- **Mic volume:** 0–100, default 100.
- **Sidetone** (hearing your own mic): 0–100, default 0.
- **Who may change them:** bit 7 of each byte says whether the host may write it. The jack decides which fields are writable, so we only learn what ours allow from their first volume message.
- **On the 1697's jack, all four are writable** ([test 4](#test-4-first-sound-2026-12-08)). It started at speaker 90, game/chat 90, mic 100 and sidetone 62, not the spec's defaults, and took our values at once.

**xone agrees byte for byte, under other names:**
- Its `gip_pkt_audio_volume` reads `mute, out, chat, in, unknown1`. `unknown1` is sidetone, and its "unmuted" value `0x04` is the headset-detected flag.
- It sets speaker 100, balance 50 and mic 100, then ignores the hardware volume and leaves volume to software.

**Not on offer:**
- EQ or bass boost.
- Any sample format other than 16-bit PCM.
- Direct access to the audio chip. Per the spec (3.2.5.1.5), the controller may buffer for the jack rather than pass packets through.

**Over the wireless adapter, as xone does it:**
- Audio travels as ordinary data frames to the controller, on queue 2 instead of 0 (`XONE_DONGLE_QUEUE_AUDIO`).
- One packet goes every 8 ms (`GIP_AUDIO_INTERVAL`) with 8 ms of sound: 1,536 bytes at 48 kHz stereo. Audio is exempt from GIP's usual 58-byte packet limit.
- Microsoft's limit per adapter is 4 controllers with chat headsets or 2 with stereo headsets ([feasibility.md](feasibility.md)).

## What is in the way

1. ~~**Authentication.**~~ Solved on 2026-12-08.
   - MS-GIPUSB 2.2.1.4: sub-devices are enumerated "after the primary device has completed the Security Handshake successfully."
   - Our controllers send input without it (Stage 3), but the jack stays silent until it is done ([test 2](#test-2-the-jack-over-our-driver-2026-12-08)).
   - gipdongle now runs xone's handshake through Windows CNG (`--auth`), loads the session key into the adapter chip, and encrypts the link ([gipdongle README](../tools/gipdongle/README.md#authentication---auth)).
2. ~~**Our driver mixes the jack's packets with the controller's.**~~ Fixed on 2026-12-08: each expansion index now has its own session state in [driver.h](../tools/gipdongle/driver.h) (`SubDevice`).
3. ~~**A steady 8 ms clock in user mode.**~~ It held in test 4: with a 1 ms timer and pacing by the performance counter, every packet went out on time for 135 s. The flow-rate feedback is not used yet.
4. **No Windows sound device per controller.** Windows makes none for a virtual headset ([test 1](#test-1-windows-virtual-headset-2026-12-08)), and a virtual sound device of our own needs a kernel driver Microsoft has signed. Scream, the open-source one, would not install: its signature expired in 2023. So all headsets share one existing device ([test 5](#test-5-windows-sound-2026-12-08-and-2026-12-09)).

## Getting sound in and out of Windows

**Windows' virtual-controller DLL has a headset API.** Besides the functions gipui uses, `xboxgipsynthetic.dll` (Windows 10 19045) exports three for audio. Read from its disassembly:

| Export | What the code does |
|---|---|
| `SyntheticController_AddAudioHeadset(pad, callback, context)` | Sets up a headset on the virtual pad, as sub-device 1 with the class `Windows.Xbox.Input.Headset`. It stores `callback` and `context` in the second of the pad's three callback slots, with a 2,050-byte buffer. The other slots hold 12 bytes (rumble reports are 12 bytes) and 8 bytes (the state notices gipvpad logged are 8 bytes). |
| `SyntheticController_SendAudio(pad, buffer, size)` | Passes the buffer down with index 1, at most 2,048 bytes. `SendReport` passes index 0 for report type 0 and index 2 for type 1. That matches the spec's numbering (controller 0, jack 1, other 2), so `SendAudio` most likely speaks as the jack: mic audio into Windows. |
| `SyntheticController_RemoveAudioHeadset(pad)` | Removes it. |

### Test 1: Windows' virtual headset (2026-12-08)

`gipvpad --audio` created a virtual pad, connected it, added a headset and watched for 60 s.

**What works:**
- **`AddAudioHeadset` succeeds** after `Connect`, and so does `RemoveAudioHeadset`.
- **Windows streams to the headset at once.** About 55 ms after the headset is added, the callback starts receiving a buffer every 8 ms (125 a second), and keeps going until it is removed.
- **The callback** is `callback(pad, 1, buffer, size)`, the report callbacks' shape with kind 1.
- **Each buffer is 1,538 bytes:** a 2-byte little-endian length (always 1,536), then 8 ms of 48 kHz stereo 16-bit PCM. That is the same packet xone sends the real jack.
- **All of it was silence:** in 3,131 buffers every sample was zero. This is the spec's continuous stream, silence included, which `xboxgip.sys` sends on its own; Windows' kernel driver has GIP audio code (`GipConn_AudioInit`, `OutOfAudioSlots`).
- **`SendAudio` accepted** 376 packets of 1,536 bytes (8 ms of a tone) without an error. Where they went could not be checked.
- **State notices** (the 8-byte kind −1 callback) read as two 32-bit values, sub-device then event:
  - `(0, 0)` when the pad connects, `(1, 0)` when the headset is added
  - `(1, 1)` when the headset is removed, `(0, 1)` when the pad disconnects
  - `(0, 2)` twice in between, meaning unknown

**What doesn't:**
- **No sound device appears.** Over 60 s, Windows added no playback or recording device, and no device node besides the virtual controller itself. The default playback device did not change.
- **This Windows has no driver to make one.** The Xbox drivers in the driver store (`xboxgip`, `dc1-controller`, `xboxgipsynthetic`, and `mt7612us` for the adapter) contain no audio component. This PC has never shown a controller headset as a sound device either.

**What it means:**
- **The headset API won't give each player a Windows sound device**, at least on Windows 10 19045. Windows 11 may differ; gipvpad `--audio` is ready to check it.
- **It does confirm the format** our driver should send the real jack: 1,536 bytes of 48 kHz stereo every 8 ms.
- Since there is no device, the tone and recording parts of the test had nothing to run on.

**Routes for getting sound out of Windows:**
- **Loopback capture** (WASAPI, no admin): record what Windows plays on an existing output device and send it to a controller.
  - This PC already has spare virtual outputs: the Voicemeeter VAIO inputs and Steam Streaming Speakers.
  - A game set to output on one of them could feed one player's headphones.
- **gipui's own sounds,** generated in the app.
- **Our own virtual sound device** would need a signed kernel driver, which is out of scope.

## What we could build

Once sound reaches the jack:
- **Headphones per player with the bridge on,** as with Microsoft's driver.
- **Different sound per controller,** picked in gipui from Windows' output devices by loopback, or music to one and the game to another.
- **gipui sliders** for whatever the jack marks writable: sidetone, mic level, game/chat balance, mute.
- **A headset indicator** on each controller cell, from the detected flag.
- **Cues in one player's ears** from gipui, for example "you're player 2" or "battery low".
- **The mic,** received by our driver. Getting it into Windows as a microphone has the same problem as playback, since `SendAudio` creates no recording device.

## Next tests, cheapest first

1. ~~**Windows side, no controller needed.**~~ Done; see [Test 1](#test-1-windows-virtual-headset-2026-12-08). Windows streams to a virtual headset but makes no sound device for it.
2. ~~**Controller side.**~~ Done; see [Test 2](#test-2-the-jack-over-our-driver-2026-12-08). Without the handshake the jack sends nothing.
3. ~~**Port xone's authentication** and repeat test 2.~~ Done; see [Test 3](#test-3-after-the-handshake-2026-12-08). The jack says hello and lists its formats.
4. ~~**First sound, off the ear.**~~ Done; see [Test 4](#test-4-first-sound-2026-12-08). The tone was heard.
5. ~~**Real sound:** feed the stream from Windows by loopback capture of an output device, in the bridge, with volume and sidetone in gipui.~~ Done; see [Test 5](#test-5-windows-sound-2026-12-08-and-2026-12-09). One device for all headsets, not one per player.

### Test 2: the jack over our driver (2026-12-08)

gipdongle now gives each expansion index its own session, logs every packet from a sub-device, and asks an announcing one to identify ([gipdongle README](../tools/gipdongle/README.md#sub-devices-the-headset-jack)).

- **Setup:** `gipdongle radio --seconds 150` with the 1697 controller (045E:02DD, firmware 2.3.2385.0). A headset with no mic was plugged in, unplugged and plugged in again while the controller was connected.
- **The controller's session was normal:** announce, identify, input, rumble test and power off. Its identify lists the class `Windows.Xbox.Input.Gamepad` and no audio formats.
- **Nothing came from the jack.** In 2 minutes not one packet arrived with a nonzero expansion index: no hello, no metadata, no volume message.
- **So the handshake comes first.** The jack is hidden until the controller is authenticated, as the spec says. There is no way around it through the format or volume messages, since the host has no sub-device to send them to.

### Test 3: after the handshake (2026-12-08)

`gipdongle radio --auth`, with the 1697 controller and the headset plugged in ([gipdongle README](../tools/gipdongle/README.md#authentication---auth)).

- **The handshake:** v1 (RSA). It took 1.5 s, and the controller's finished message matched ours.
- **The encrypted link:** with the session key in the chip, 967 frames from the controller were decrypted and none were rejected.
- **The jack appeared** 47 s after encryption started:
  - announce from **sub-device 3**, product **045E:02E4**, firmware 2.3.2385.0, the controller's own version
  - identify: class `Windows.Xbox.Input.Headset`, and the `IHeadset` interface GUID
- **Its audio formats** (capture/render), preferred first:
  - `09/10`: 24 kHz mono mic, **48 kHz stereo headphones**
  - `09/09`: 24 kHz mono both ways, the chat format
- **Then it waited.** It sent nothing more: as the spec says, the host has to pick a format and start it.

### Test 4: first sound (2026-12-08)

`gipdongle radio --jack-test`, with the 1697 controller and wired headphones without a mic, an earcup held near the ear ([gipdongle README](../tools/gipdongle/README.md#the-headset-jacks-audio---jack-test)).

- **The jack appeared 1 s after encryption started**, this time with the headset plugged in from the start.
- **Set-up took about 30 ms:**
  1. gipdongle sent idle, then the format `09/10`.
  2. The jack echoed the format.
  3. gipdongle sent start, and the jack reported its volume straight away.
  4. gipdongle set its volume and started streaming.
- **Volume:** flags `0x84` (headset detected), speaker 90, game/chat 90, mic 100 and sidetone 62, all writable. gipdongle set speaker 30, game/chat 50 and sidetone 0, and the jack confirmed them.
- **Headphones:** 48 kHz stereo, 1,536 bytes every 8 ms on the adapter's audio queue. The test tone (440 Hz, 3 s at -30 dBFS, then 3 s at -20 dBFS) **was heard** through the earcup.
- **The mic stream** came back at the same rate even with no mic attached. Each packet started with the flow rate `0x0600`, which is 1,536 bytes per packet, exactly what we sent.
- **Timing:** 16,875 packets over 135 s, none late.

### Test 5: Windows' sound (2026-12-08 and 2026-12-09)

`gipdongle radio --headphones`, with the 1697 controller and wired headphones without a mic ([gipdongle README](../tools/gipdongle/README.md#headphones---headphones)). Every run recorded a Windows output device by loopback and sent it to the jack. They differ in how they kept the sound off the speakers.

**Copying the speakers** (2026-12-08). gipdongle recorded the default output, the FiiO USB DAC, and left it playing.
- The sound was clean in the headset, and the speakers played it too. This was `--copy` until 2026-12-12; now the driver plays the sound on the speakers itself.
- 28,749 blocks over 230 s, none late, no underflows.

**Muting the speakers** (2026-12-08). The same, with the FiiO muted while the headset played. Loopback still records a muted device.
- In the first run the speakers came back on soon after: something had unmuted them.
- The next run re-muted them whenever they came unmuted, 50 times in two minutes. Every volume key press unmutes the device as it changes the volume. Even re-muted within 50 ms, a little sound escaped through the speakers each time.
- So muting was dropped.

**A sound device of our own** (2026-12-09). Scream 4.0, the open-source virtual sound card, would not install. Its driver is signed with a certificate that expired on 2023-07-06, without a timestamp, and Windows 10 treated it as unsigned.

**Switching Windows' output** (2026-12-09). `--device VAIO3`: while the headset played, Windows' default output was *Voicemeeter VAIO3 Input*, which Voicemeeter Banana routes nowhere.
- **Start:** the jack was streaming 6 s after the run started, and Windows' output switched 64 ms later. The speakers stayed silent.
- **Volume keys** set the headset's level: the reports followed VAIO3's volume from -11.0 dB to -10.5 and then -7.7 dB.
- **Unplugging:** the jack was taken as unplugged 1.5 s after it went quiet, and the FiiO was Windows' output again 20 ms later.
- **Plugging in again,** 3 s later: the jack announced itself, was streaming 89 ms after that, and the output switched back to VAIO3.
- **Timing:** 26,271 blocks over 210 s after the replug, none late, no underflows and no overflows.
- **The end:** the controller powered off at the end of the run, and the FiiO was the default again 0.6 s later. The crash marker was gone.
- **Level:** with the jack's speaker volume at 30, the headset was very quiet next to the speakers, even with VAIO3 at -7.7 dB. In a second run with the jack at 100, VAIO3 at 20% to 30% (-24.4 to -18.2 dB) was just right. So the jack's scale is steep: 30 to 100 adds well over 10 dB. gipdongle now sets 100, as xone does, and Windows' volume turns it down from there.
- **The jack remembers its volume,** even through power-off and overnight. Every run since test 4 found it at speaker 30, the value the run before had set, not the 90 that test 4 found.

## Sources

- [MS-GIPUSB](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-gipusb/e7c90904-5e21-426e-b9ad-d82adeee0dbc) 1.0 (2024-09-16):
  - 2.2.1.4 Secondary Device ID
  - 2.2.2.4.3 SupportedAudioFormats
  - 2.2.10.2 Flags
  - 2.2.11 Audio Initialization
  - 3.1.5.5.5 Set Device State Command
  - 3.2.5.1 Audio System Messages
  - product note 8
- [xone](https://github.com/dlundqvist/xone): `bus/protocol.c`, `bus/protocol.h`, `driver/headset.c`, `transport/dongle.c`.
- `xboxgipsynthetic.dll` from Windows 10 19045, disassembled with `dumpbin /disasm`.
- `gipvpad --audio` runs on Windows 10 19045, 2026-12-08 ([gipvpad README](../tools/gipvpad/README.md)).
