# gipbind

gipbind switches the Xbox Wireless Adapter (045E:02E6) between Microsoft's driver (`mt7612US`) and Windows' inbox WinUSB driver, headlessly and without Device Manager.

WinUSB is what our own adapter driver will use (see [the plan](../../docs/dongle-driver-plan.md)).

## Usage

```bat
build\gipbind.exe status      rem which driver the adapter is on (no admin needed)
build\gipbind.exe winusb      rem bind Windows' inbox "WinUsb Device" driver   (elevated)
build\gipbind.exe microsoft   rem reinstall Microsoft's Xbox adapter driver    (elevated)
build\gipbind.exe cycle       rem power-cycle the adapter's USB port            (elevated)
build\gipbind.exe holders     rem who holds the adapter or a controller open    (elevated)
build\gipbind.exe pads        rem make virtual pads visible to every game again  (elevated)
```

While the adapter is on WinUSB, Microsoft's Xbox stack sees no controllers. They only work through our own driver once it exists. `gipbind microsoft` always gets you back.

## How it works

Nothing needs signing: both INFs are Microsoft's own and already in the driver store. No Zadig, certificates or test mode are involved.

**`winusb`** does what Device Manager does for Update driver → Let me pick → Universal Serial Bus devices → WinUsb Device:
1. It builds a class driver list from `%windir%\INF\winusb.inf`.
2. "WinUsb Device" is not offered while the adapter is in its normal `Net` class, so gipbind first moves the adapter into the `USBDevice` setup class (`SPDRP_CLASSGUID`).
3. It selects that driver and installs it with `DiInstallDevice`.

**`microsoft`** builds the adapter's compatible driver list from the whole driver store, which offers "Xbox Wireless Adapter for Windows" by Microsoft (`oem41.inf` on this PC). It installs that driver node the same way, and the INF moves the adapter back into `Net`.

**`cycle`** sends `IOCTL_USB_HUB_CYCLE_PORT` to the adapter's parent hub for its own port. That is a soft replug; other devices on the same hub are untouched.

**When the port cycle runs automatically.** After a switch, gipbind waits for the adapter to come up on the wanted driver. It cycles the port if Windows asked for a reboot, or if the adapter does not come up within 15 s.

**`holders`** lists every process with an open handle to the adapter, one of its controllers or `\Device\XboxGIP`. It also lists handles to Xbox devices that are already gone. It reads the system handle table and names each process and the services it hosts.

**`pads`** is for when a program still holds a virtual controller that is gone, which hides new ones from many games ([why](../gipdongle/README.md#pads-only-some-games-see)). It pauses Windows' GameInput services so that they let go, restarts the virtual controllers' device, and starts the services again. If nothing is in the way, it changes nothing. The driver runs this by itself when it has to, after removing its own pads.

## Stopping the adapter first

Before either install, gipbind asks Windows to stop the adapter and its controllers, the way a safe removal does (`CM_Query_And_Remove_SubTree`).

**Changing the driver while something still holds a controller breaks the adapter.** Windows asks for a reboot, and the old instance of Microsoft's driver stays in memory. The adapter then fails with problem code 31 (status `0xC00002F0`). A replug does not clear it.

**Who holds the controllers:**
- **Windows' GameInput services** (`XboxService`, "XBOX Input Service", and `GameInputRedistService`) keep every controller open. They refuse to let go.
- **Steam** can hold them too.

**What gipbind does about it:**
1. If something refuses, gipbind pauses the GameInput services and asks again. It starts them again when it exits.
2. If something still refuses, gipbind names the processes holding the adapter and changes nothing.

## Repairing problem code 31 without a reboot

`gipbind microsoft` repairs an adapter left in that state. `gipbind status` points to it.
1. **Let the old instance unload.** The GameInput services keep handles to the controllers that are gone. Pausing them lets the old `mt7612US` instance unload within a second. If it stays loaded, gipbind lists who still holds those handles and stops.
2. **Pass through WinUSB.** The broken switch also left the adapter's network registration half-deleted, so reinstalling Microsoft's driver alone still fails with code 31. Switching to WinUSB first makes Windows rebuild it.
3. **Reinstall Microsoft's driver** the usual way, and start the services again.

## Problem code 10: resetting the chip on the way back

**What goes wrong:** after a session that went wrong on WinUSB, Microsoft's driver can fail to start the adapter. It reports problem code 10 (status `0xC0000001`).
- **Why it sticks:** the chip keeps power through a port cycle and through driver changes, so its firmware stays in memory, in whatever state it was left in.
- **The fix:** Linux mt76's "vendor reset" (vendor request `DEV_MODE`, value `0x01`) stops the firmware. After it, `FCE_DMA_ADDR` reads `0x80000000` instead of `0x80000001`, and Microsoft's driver starts the adapter normally.

**What gipbind does:** `gipbind microsoft` now sends that reset whenever the adapter comes back from WinUSB, so Microsoft's driver always gets a fresh chip. `gipbind microsoft` on an adapter already failing with code 10 passes through WinUSB first, so the same reset applies.

**Results (2026-12-06):**
- **The failure:** it happened once, after a run in which the controller connected at the radio level but never started its session. The port cycle and the WinUSB round trip both failed to clear it.
- **The recovery:** `gipdongle reset` followed by `gipbind microsoft` brought the adapter back with no replug.
- **Since then:** the automatic reset has run on two hand-backs, and both ended with the adapter running.

## Do not remove the device

An earlier version restored Microsoft's driver by deleting the device and rescanning. On this PC that left the adapter stranded:
- The hub kept the old device object.
- Windows wanted a reboot.
- The rescan never brought the adapter back.

A physical replug fixed it. Reinstalling the driver node in place avoids the problem entirely.

## Results (Windows 10 19045, adapter behind an ASMedia USB hub, 2026-12-05)

**Round trip:** Microsoft → WinUSB → Microsoft ran headlessly in one elevated script, with no reboot and no replug.
- **On WinUSB:** class `USBDevice`, service `WINUSB`, `winusb.inf [WINUSB]`, running. Microsoft's stack listed no GIP devices and XInput no controllers.
- **Back on Microsoft's driver:** class `Net`, service `mt7612US`, `oem41.inf [MTWLAN.ndi.NT]`.
- **The controller** reconnected on its own within 15 s, in XInput slot 0.

**First attempt.** The first run used the delete-and-rescan restore and got stuck as described above. In that run Windows also asked for a reboot after switching to WinUSB, and Microsoft's GIP stack briefly still listed the controller. In the second run it did neither.

**Untested:** the automatic port cycle was not needed in the successful run.

## Results with a controller connected (2026-12-06)

**The breakage.** An earlier version changed the driver without stopping the adapter first, while a controller was connected and Steam was open. The adapter got stuck with problem code 31, and a replug did not help.

**The repair, by hand.** The steps were tested by hand, without a reboot:
1. Stopping the GameInput services unloaded the old driver instance at once.
2. Reinstalling Microsoft's driver alone still failed with code 31.
3. A pass through WinUSB fixed it.

`gipbind microsoft` now runs these steps itself. That path has not been run end to end yet, because the adapter has not been stuck since.

**With the safe stop.** The round trip ran again with the controller connected and Steam closed:
- **Before the switch:** `holders` listed `XboxService`, `GameInputRedistService` and `dwm.exe` holding the controller or `\Device\XboxGIP`.
- **The stop:** it succeeded on the first request; all three let go, so no services needed pausing.
- **The round trip:** WinUSB and back, with no reboot.
- **The controller** was off the radio for about a minute. It turned itself off, then reconnected in XInput slot 0 after one press of the Xbox button.

**Untested:** pausing the GameInput services after a refusal. Nothing has refused since the safe stop was added.
