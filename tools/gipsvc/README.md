# gipsvc and gipctl

`gipsvc` is a small Windows service (the Xbox Controller Helper) that turns Xbox controllers off on request. `gipctl` is the client for it.

Turning a controller off needs administrator rights. The service holds those rights, so normal programs and terminals can do it without a UAC prompt.

It also gives the adapter back to Microsoft's driver when Oxide ends ([below](#giving-the-adapter-back-when-oxide-ends)).

## Use

From any terminal, no admin needed:

```bat
build\gipctl.exe status          rem what the helper can do, and its recent actions
build\gipctl.exe list            rem connected controllers
build\gipctl.exe off             rem turn every controller off
build\gipctl.exe off <id>        rem turn one controller off (id from 'list')
```

`off` waits until the controller has actually disconnected (up to 5 s) and says how long that took. Press the Xbox button to turn a controller back on.

## Sleep policy

By default the helper turns every connected controller off when the PC goes to sleep, so controllers don't sit searching for a sleeping PC.

```bat
build\gipctl.exe policy              rem show the setting
build\gipctl.exe policy sleep off    rem leave controllers alone on sleep
build\gipctl.exe policy sleep on     rem turn them off on sleep (default)
```

**Where the setting lives:** `OffOnSleep` (DWORD, default 1) under `HKLM\SYSTEM\CurrentControlSet\Services\XboxGipHelper\Parameters`. It survives reboots and reinstalls. Uninstalling removes it.

**How it works:**
- The service accepts power events and acts on `PBT_APMSUSPEND` before returning, so the controllers are told to turn off before the PC suspends.
- Windows only allows about two seconds for this. So the helper sends the requests without waiting for the disconnects, and records each one in `gipctl status` under "recent".

**Which PCs it covers:** classic sleep (S3) and hibernate both send this event. "Modern Standby" (S0 low-power idle) PCs may not send it on screen-off. This PC uses S3 only.

## Install and remove

Run these from an elevated terminal:

```bat
build\gipsvc.exe install          rem copy to Program Files, register, start
build\gipsvc.exe install --system rem same, but go straight to LocalSystem
build\gipsvc.exe uninstall        rem stop, unregister, delete the copies
```

**What `install` does:**
1. Copies itself and `gipbind.exe` from its own folder to `C:\Program Files\XboxControllerCustom\`. A normal user cannot replace the programs that run with elevated rights there.
2. Registers the service `XboxGipHelper` with automatic start. A shutdown waits up to 60 s for it, so that it can finish putting the adapter back.
3. Tries the low-privilege `LocalService` account first. If that account cannot reach the controller driver, it switches to `LocalSystem`.
4. Reports what the running service can do.

Run `install` again after rebuilding to update the service and its copy of gipbind. If the existing service already runs as LocalSystem, the update keeps that account. If Oxide is running meanwhile, the new service carries on watching it.

**The log:** `C:\Program Files\XboxControllerCustom\gipsvc.log`, with what the service did and everything gipbind printed. If it is past 1 MB when the service starts, it starts afresh.

## Giving the adapter back when Oxide ends

Oxide takes the adapter over while it runs: it moves it to WinUSB and runs our driver. Microsoft's driver has to come back however Oxide ends, and Task Manager ends a process without letting it run anything. So the service does it, from outside Oxide.

**How:**
1. **Oxide asks first.** When it starts, it sends `guard`. The service takes the asking program from the pipe itself (`GetNamedPipeClientProcessId`), so it cannot be told to watch another one. Only a program running as administrator gets the guard.
2. **The service holds a handle to Oxide's process.** It is signalled when the process ends, however it ends: closed, Alt+F4, Task Manager, a crash, or a shutdown closing it.
3. **Then it runs `gipbind microsoft`** from its own folder in Program Files, never from a folder named by the program that asked.
   - If the adapter is already on Microsoft's driver and running, there is nothing to do.
   - If the adapter is not plugged in, it looks again every 5 s until it is.
   - If gipbind fails, it tries again after 10 s, three times in all.
4. **Oxide started again meanwhile** waits until the adapter is back before it takes it over, so the two never switch at once.

**Kept in the registry until the adapter is back:** `GuardPid` and `GuardStarted` (when that process started) under the service's `Parameters` key. When the service starts:
- if that same process is still running (the service was restarted or updated), it carries on watching it;
- otherwise it puts the adapter back. This covers a power cut, a crash of Windows, and a shutdown that came before the hand-back could finish.

**Shutdowns.** Windows closes Oxide before it stops services, so the hand-back starts then. The service accepts *preshutdown*, which comes while drivers can still change, and finishes a hand-back under way before it stops. Windows waits up to 60 s for that (set at install). A shutdown never cuts a driver change in half; at worst the hand-back happens when Windows next starts.

**Fast startup** would skip the service's start after a shutdown. It is off on this PC (`HiberbootEnabled` 0).

## How it works

**The pipe.**
- The service answers one-line requests on the named pipe `\\.\pipe\XboxGipHelper`. The protocol is described in [common/helper.h](../common/helper.h).
- Only SYSTEM, administrators and users logged in at this PC can open it. Remote clients are rejected.
- The pipe is created with `FILE_FLAG_FIRST_PIPE_INSTANCE`, so no other process can take over the name first.

**Requests it understands.** Only `status`, `list`, `off`, `policy` and `guard`. Nothing else reaches the controller driver: no reset, no firmware-update modes, no pairing changes. `guard` can only ever put the adapter back on Microsoft's driver.

**Power-off.** It sends IOCTL `0x40001C4C` sub-command `0x02` to the driver.
- It tries `\\.\XboxGIP` first, then `\\.\XboxGIP_Admin`.
- It then polls the driver until the controller stops announcing itself.

**Probe at startup.** The service checks which driver path its account can use. It sends the control IOCTL for a device ID that cannot exist, so no real controller is touched.

## Results on this PC (Windows 10 19045, 1713 adapter, 1697 controller)

**LocalService** could use neither path. The installer switched to LocalSystem automatically.

**LocalSystem:**
- `\\.\XboxGIP` control: refused, error 5. Even SYSTEM is refused, contrary to xbpoweroff's notes.
- `\\.\XboxGIP_Admin`: works.

**Power-off.** `gipctl off`, run as a normal user, turned the controller off. It was gone from the driver 406 ms later.

**Sleep policy:**
- `policy sleep off/on` switches the setting and writes `OffOnSleep`.
- The service registers for power events (accepted controls `0x45`, which includes `SERVICE_ACCEPT_POWEREVENT`).
- **Not yet verified by an actual sleep:** that the controller turns off at the moment the PC suspends.

**Giving the adapter back:**
- **Oxide started on Microsoft's driver:** the adapter was on WinUSB 2 s later, and our driver started by itself.
- **Oxide closed with Alt+F4:** the service ran gipbind in the same second. The adapter was back on Microsoft's driver, and running, 4 s later.
- **Oxide ended in Task Manager** (exit code 1): the same, 3 s later.
- **The service reinstalled while Oxide ran:** it carried on watching the same process.
