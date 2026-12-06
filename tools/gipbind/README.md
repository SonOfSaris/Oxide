# gipbind

gipbind switches the Xbox Wireless Adapter (045E:02E6) between Microsoft's driver (`mt7612US`) and Windows' inbox WinUSB driver, headlessly and without Device Manager.

WinUSB is what our own adapter driver will use (see [the plan](../../docs/dongle-driver-plan.md)).

## Usage

```bat
build\gipbind.exe status      rem which driver the adapter is on (no admin needed)
build\gipbind.exe winusb      rem bind Windows' inbox "WinUsb Device" driver   (elevated)
build\gipbind.exe microsoft   rem reinstall Microsoft's Xbox adapter driver    (elevated)
build\gipbind.exe cycle       rem power-cycle the adapter's USB port            (elevated)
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
