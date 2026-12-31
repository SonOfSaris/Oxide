# Oxide

Oxide is a window for [our own adapter driver](../../docs/dongle-driver-plan.md). It runs the driver from [gipdongle](../gipdongle/README.md) (`tools/gipdongle/driver.h`) on a thread of its own. It shows:
- every controller, live;
- the virtual slots games see;
- each controller's settings.

It is drawn with [Dear ImGui](https://github.com/ocornut/imgui) (MIT; vendored in [third_party/imgui](../../third_party/README.md)) on Direct3D 11.

**Two names.** Oxide is the app's name, and what its windows are titled. `gipui` is its working name: the exe, this folder and the settings file keep it, and the other documents here still call it that.

## Running it

```bat
tools\build.bat
build\gipui.exe
```

**It asks for administrator rights.** Two things need them:
- creating Windows' virtual controllers;
- switching the adapter's driver, which Oxide does by running `gipbind` from the same folder.

**It takes the adapter over while it runs.** When Oxide starts, it moves the adapter from Microsoft's driver to WinUSB and starts our driver, with no button to press. When it ends, Microsoft's driver comes back. This holds however Oxide ends: closed, Alt+F4, **Quit** in the tray, ended in Task Manager, crashed, or closed by a shutdown.
- **Who puts it back:** the [helper service](../gipsvc/README.md#giving-the-adapter-back-when-oxide-ends), not Oxide. Oxide asks it first, and it then watches Oxide's process, so nothing in Oxide has to run at the end. Task Manager ends a process without letting it run anything.
- **Without the service,** or with one older than this, Oxide leaves the adapter's driver alone and says **not started by itself** under **stopped**, with the reason. **Start** then works only if the adapter is already on WinUSB (`gipbind winusb`). Install the service from an elevated terminal: `build\gipsvc.exe install`.
- **Plugging the adapter in** while Oxide runs takes it over too.
- **Stop** or **Stop and turn controllers off** end the taking over until Oxide starts again or **Start** is pressed. The adapter stays on WinUSB meanwhile; Microsoft's driver comes back when Oxide ends.
- **If the switch fails** (a game holding a controller can refuse to let go), Oxide leaves the adapter on Microsoft's driver and the log says why. **Start** tries again.
- **Close to tray** still only hides the window: the driver runs on. **Quit** in the tray ends Oxide.
- **Controllers stay paired.** Oxide puts each controller that connects on Microsoft's own list of allowed controllers. Otherwise Microsoft's driver would turn away a controller paired only in Oxide, and it would have to be paired again ([details](../gipdongle/README.md#authentication---auth)).

Settings are kept in `%ProgramData%\XboxControllerCustom\gipui.ini`.

**Why there.** They used to be in `%LOCALAPPDATA%\XboxControllerCustom\gipui.ini`. Windows gives a program started from a packaged (Store-style) app that app's private copy of `AppData`, so Oxide found different settings depending on what had started it. `%ProgramData%` is the same folder for every caller.

**Carrying old settings over.** The first time Oxide finds no file in the new place, it reads the old one and saves it to the new place. The old file is left where it was and is not read again.

## The window

**Title:** the name, a controller symbol, then what is going on:
- `Oxide 🎮 2 Connected`: how many controllers are connected now.
- `Oxide 🎮 Ready`: none connected, and our driver is running.
- `Oxide 🎮 Stopped`: none connected, and our driver is not running. It says this while the driver is starting or stopping too.

The title keeps up while the window is minimized, so the taskbar shows it. The log window is titled `Log - Oxide`.

**Close to tray** (off unless you tick it) puts an icon beside the clock. Windows may keep it behind the arrow there until you drag it out.
- **Closing the window** then only hides it, and the log window with it. The driver runs on, and the controllers keep working.
- **The icon** says how many controllers are connected. A click opens the window again; a right click has **Open Oxide** and **Quit**.
- **If Windows can't show the icon,** closing only minimizes the window, so there is always a way back.

**Fix doubled controllers** (on unless you untick it) is for games built on SDL, such as Stardew Valley. Without it, they list each controller twice ([why](../gipdongle/README.md#pads-sdl-games-list-twice)).
- **What it does:** when Oxide starts, it sets the environment variable `SDL_JOYSTICK_WGI=0` for your Windows account. Unticking it removes the variable.
- **Restart Steam after a change,** from its tray icon, and any game that is open. A program only gets the variable when it starts, and a game started from Steam gets it from Steam.
- **It stays set while Oxide is closed,** and it applies to every SDL game. Untick it before you delete Oxide, as nothing else removes it.
- **If the variable already says something else,** Oxide leaves it alone. The log and the tick's tooltip say so.
- **Another administrator's password:** if you start Oxide with one, the variable goes to that account, not to yours.

**Only one Oxide runs at a time,** since only one can use the adapter. Starting it again opens the one already running, from the tray too.

**Top right corner:** the logo with the name under it, together filling the height of the top bar's three rows, down to the line under them. The logo is the icon's largest picture, scaled down by gipui itself so that it stays sharp; the name is in Segoe UI Semibold.

**Top bar:** the driver's and the audio's rows on the left, and the logo on the right. There is no row for the adapter: Oxide moves it to our driver by itself.
- **Driver:**
  - **Start**, **Stop**, and **Stop and turn controllers off**. **Start** moves the adapter to WinUSB first if it is on Microsoft's driver; meanwhile the row says **taking the adapter over...**.
  - Hovering over **Driver** says that Microsoft's driver comes back when Oxide closes.
  - **While it is stopped,** the rows under it say what is wrong, a row each:
    - **the adapter is not plugged in**: Oxide looks once a second, and takes the adapter over once it is plugged in, unless it was stopped.
    - why the driver stopped, if an error stopped it.
    - **not started by itself**, and why: the helper service can't promise to put Microsoft's driver back. Hovering over it says how to install the service.
  - **A radio that passes on nonsense** ([why](../gipdongle/README.md#starting-the-firmware-demo-and-radio)) makes the driver start again by itself, which resets the adapter's chip, if no controller is connected. If that fails twice in a row, the driver stops and says to unplug the adapter and plug it back in, rather than looking ready while no controller can connect.
  - **A controller whose connection stalls** (it associated, but sent nothing for 6 s) is dropped so that it can connect again. If the adapter's chip is what is stuck, the driver starts again by itself, unless another controller is connected, and pairing goes on if it was on ([how](../gipdongle/README.md#starting-the-firmware-demo-and-radio)).
  - **quiet** beside **running**: the adapter has received nothing for 30 s, which is normal on a quiet channel. If a controller won't connect, Stop and then Start resets the adapter.
- **Audio,** under the driver's row: **Headphones: Send audio to headphone jack** sends what Windows plays to every controller's headset jack ([gipdongle's headphones](../gipdongle/README.md#headphones---headphones)). Its two checkboxes are on the first row, the device on the second.
  - **Using dummy device:** the controllers' own output device, one that plays nowhere. While a headset plays, Windows' output switches to it, so the speakers play only with Copy on. Windows' volume keys then set the headsets' volume. When the last headset stops, the output goes back.
    - **Automatic,** the default, picks the quickest device that plays nowhere: Steam's virtual output if nothing listens to it, or else *Voicemeeter VAIO3 Input*, which standard Voicemeeter and Banana have no strip for. The list shows what it picked. The headsets' volume carries over when the device changes.
    - If nothing fits (neither is there, or Potato is running, which plays VAIO3), the device turns the warning colour, the log window says why, and the headsets get a copy of Windows' output until a device is picked.
  - **Copy: Speakers keep playing:** the driver plays the same sound on the speakers. Turning it on or off doesn't touch the headsets' sound ([how](../gipdongle/README.md#headphones---headphones)).

**Virtual slots:** four cards. Each one is one of Windows' built-in virtual Xbox controllers.
- **Virtual pads are always on** while the driver runs. A switch used to turn them off, which left the controllers connected but invisible to games; to keep one controller out of games, use **Unassign** on its slot. The old `bridge=` line in `gipui.ini` is ignored.
- **A new controller takes the first free slot.** This used to be a checkbox (**Auto-assign**); it is always on now, and a controller can be dragged to another slot afterwards.
- **Slot 1 is XInput player 1,** slot 2 is player 2, and so on, whichever controller is turned on first ([how](../gipdongle/README.md#the-bridge-stage-4)). A controller in slot 2 is player 2 even on its own, so for a game that only listens to player 1, put it in slot 1.
- **What games see:** while a controller feeds the slot, the card draws the slot's live XInput state in the controller's colour. Otherwise it draws the dashed outline of an empty port: the controller port of the theme's console ([Themes](#themes)).
- **Plugging in:** drag a controller onto a slot. Drag from one slot to another to swap them; games see no disconnect (see [Swapping slots](#swapping-slots)).
- **Keep:** keeps the slot's virtual pad while its controller is off, so games keep its player number.
- **Unassign:** takes the controller out of the slot.
- **Recreate pads in slot order:** removes every pad and creates them again. It is only needed if another controller, one on a cable for example, had a slot's player number and is now gone.
- **Wrong numbers put right by themselves:** if games see a slot on another slot's player number, the driver does what this button does, and the log says what games saw ([how](../gipdongle/README.md#the-bridge-stage-4)). Games see the controllers disconnect and come back once.
- **Pads after Stop and Start:** Windows' pad library talks to its service over COM, and the pads' parent device lasts only as long as that connection. Oxide keeps COM running for as long as Oxide runs. Before, COM ended with the driver thread on Stop, the parent device went with it, and every pad made after Start was invisible to every game (14 December 2026). On quitting, Oxide unloads that library while COM still runs; left to the end, its cleanup crashed on every quit since 5 December.
  - **Not yet seen:** whether a clean quit also removes the parent device at once. A crashed Oxide's device stayed behind, and the next Oxide used it without trouble.
- **An old pad in the way:** if a program still holds a pad from before, many games can't see the new ones. The driver notices and frees it, which takes a few seconds; the line above the slots says so. If it can't, the line turns into a warning and the log lists the programs to close ([why](../gipdongle/README.md#pads-only-some-games-see)).

**Pair,** at the right above the controllers, lets a new controller pair for 60 s, as the adapter's own button does. Meanwhile the button reads **Pairing...**, and **Stop** under the mouse: a click ends the pairing early. Starting the driver does not pair: the radio starts on the channel where a controller last connected, so controllers paired before come straight back. If that channel is busy, it starts on a quieter one, and controllers follow in a few seconds. While running, it moves to a quieter channel when controllers report congestion, and they stay connected ([Channels](../gipdongle/README.md#channels)).

**Controllers:** a 2 × 2 grid of large live drawings. The controllers in slots come first, on or off, in slot order; then the other connected ones, then the other remembered ones. Those that are off are dimmed and say **Off**. Each has its slot, if any, in the top left corner, and its name under the drawing: the nickname, or else the model. The gears in a cell's top right corner open **Customize**, a dialog with five tabs:
- **General:**
  - a nickname;
  - **Rumble:** whether game rumble is passed on;
  - **Smart Rumble** (off by default): moves part of a game's rumble to the trigger that caused it, with a strength, and a tick for each trigger so that one with a dead motor can be left out ([how](../gipdongle/README.md#smart-rumble));
  - **Rechargeable AAs:** tick it for NiMH cells such as eneloop. A controller reports those as medium even when fully charged ([why](../gipdongle/README.md#battery-levels)), so medium then counts as full, for the battery and the Xbox button's light. Oxide also notices by itself, once two sets in a row have started at medium;
  - the Xbox button's light: by default it shows the battery, bright when full and dimmer as it runs down, and the slider shows the brightness it is using. Untick **Xbox button light shows the battery** to set the brightness yourself with the slider;
  - how long it stays on when idle: off after 5, 10, 15 (the default, about what the controller does on its own), 30 or 60 minutes without use, or never. A drifting stick doesn't count as use ([how](../gipdongle/README.md#the-bridge-stage-4));
  - the body colour;
  - rumble tests and power off (or **Forget**, for a controller that is off);
  - **Headphones:** whether this controller's jack gets sound, its volume (the ceiling that Windows' volume turns down from) and sidetone, and what the jack is doing.
- **Deadzones:** inner and outer deadzones for each stick and trigger (below).
- **Desktop:** what the controller does while no game is using it ([below](#desktop-controls)): whether it works the desktop (on by default), and the pointer's speed.
- **Stats:**
  - Every lifetime counter the controller keeps, live: they refresh about once a second while the tab is open ([where they come from](../gipdongle/README.md#telemetry)).
  - One that changes lights up. The **+** is how much it has gone up since the tab was first opened for that controller, also while another tab was open. **Start over** counts from now.
  - The top line has the hours it has been switched on and all its button presses.
  - Microsoft doesn't say what they count; the names come from pressing everything in turn. A question mark means a guess, or not known.
  - **Sticks and triggers,** only for Series X|S controllers: where each trigger rests and how far it pulls, as set in the factory and now, and about how far each stick usually gets pushed.
- **Details:**
  - model and USB ID;
  - firmware;
  - serial number;
  - radio address;
  - slot;
  - how long it has been connected.

**Battery.** A connected controller shows a small battery under its name, as full as the level it reports. **Customize** shows the same as a bar.
- **Four levels,** which is all a controller reports: critical (drawn at 5%), low (25%), medium (50%) and full.
- **Learned from use:** Oxide times how long each level lasts, for each controller and kind of battery. After one set from full to empty, it shows a percentage and about how long is left ([how](../gipdongle/README.md#battery-profiles)). Hover over the battery, or open **Customize**.
- **New batteries:** Oxide mostly sees by itself that they were changed or charged. **New or fully charged** in **Customize** tells it, which helps most with the first set. If the level is only one step up, it may just be that they rested, so Oxide waits for half an hour of use before it decides.
- **Rechargeable AAs** show full until they are low, or until Oxide has learned how long they last: the controller reports nothing in between.
- **At critical the battery flashes red.** The controller can turn itself off within minutes ([measured](../gipdongle/README.md#battery-levels)).
- **No battery is shown** for about a second after it connects, until its first report, or while it runs on its cable without batteries.

**Headset icon.** A controller with a headset in its jack shows headphones beside its gears. The icon is lit while the headset plays.

**The drawing.** It is our own drawing of an Xbox One controller, with no logo and none of Microsoft's artwork. Its outline and the places of its controls were measured from a photograph of one.
- **Sticks:** each cap sits centred in its dark ring at rest and moves with the stick. It lights when clicked.
- **Triggers:** they show as fins behind the bumpers, and fill outward as they are pulled.
- **Buttons:** anything pressed lights in the theme's pressed colour, and a face button takes its own colour. The Xbox button lights white, or in the pressed colour on a light body, where white would not show.
- **Small sizes:** the letters and the View and Menu marks are left off.

**Colour.** Neither controller tested reports its colour. GIP has no documented field for it; the identify data and the extended capabilities reply carry none. So the colour is picked in Customize and kept by radio address. With a colour chosen, the sticks, D-pad and dark parts take shades of it; with none, the theme colours every part.

**Bottom row:**
- **Show log,** at the left, with the log's newest line beside it until it is 20 s old, when it fades out. It opens the log in a window of its own, which can filter the log and copy it, and shows errors in its warning colour.
  - **Above its buttons** are two rows. **Radio** has the channel, the adapter's address and counts, while the driver runs. **Audio** says where the sound is playing, or what is being recorded while no headset plays.
  - **The log is also kept in a file:** `%ProgramData%\XboxControllerCustom\oxide-log.txt`, so it is still there after Oxide closes. The run before is in `oxide-log.old.txt`, and so is the first part of a run that passes 20 MB. It has the controllers' radio addresses and serial numbers, and stays on this PC.
- **Fix doubled controllers,** at the right: SDL games list each controller once (see above). It is saved as `fixdoubled=` in `gipui.ini`.
- **Controllers off on close,** beside it (on unless you untick it): the controllers turn off when Oxide quits. Hiding Oxide in the tray leaves them on. It is saved as `offonclose=` in `gipui.ini`. If Oxide crashes or is ended in Task Manager, it can't turn them off.
- **Close to tray,** beside that: closing the window keeps Oxide running (see above).
- **Theme,** in the corner: picks a colour scheme (see [Themes](#themes)). Its menu opens upwards.

## Themes

**Theme** in the top bar opens a menu of colour schemes after the major consoles:

| Maker | Themes |
|---|---|
| Microsoft | Xbox One (the original look, and the default), Xbox Series X\|S, Xbox 360, Xbox (the first one, from 2001) |
| Sony | PlayStation, PlayStation 2, PlayStation 3, PlayStation 5 |
| Nintendo | NES, Super Nintendo, Nintendo 64, GameCube, Wii, Nintendo Switch, Game Boy |
| Sega | Genesis, Dreamcast |
| Atari | Atari 2600 |

**What a theme covers:**
- **The window:** every colour, and the log window's.
- **The title bars:** dark or light to match. On Windows 11 they also take the theme's own colours.
- **The controller drawings:** for controllers with no colour chosen, the body, the sticks and D-pad, and the dark parts (bumpers, stick bases, face buttons). For every controller, the pressed colour and the face buttons' letters in that console's colours.
- **Labels:** the PlayStation themes label the face buttons with shapes in the places they share: cross for A, circle for B, square for X, triangle for Y.
- **Shape:** the corner rounding. The NES, Game Boy and Atari themes outline their buttons and fields.
- **Empty slots:** the dashed outline is that console's controller port, as you face the console:

  | Themes | Outline |
  |---|---|
  | Xbox One, Xbox Series X\|S, Xbox 360, PlayStation 3 | A USB-A port |
  | Xbox | Its controller port: a pill about twice as wide as tall |
  | PlayStation, PlayStation 2 | Their controller port: flat on top, both lower corners cut away |
  | PlayStation 5 | A USB-C port |
  | NES | Its socket: upright, the top right corner cut off |
  | Super Nintendo | Its socket: a long slot with one round end (port 1, round end on the left) |
  | Nintendo 64 | Its socket: arched on top, flat below |
  | GameCube, Nintendo Switch | The GameCube socket: a circle with a flat top |
  | Wii | The Wii Remote's extension connector, where the Nunchuk plugs in |
  | Game Boy | Its link port (EXT. CONNECTOR): both lower corners cut off |
  | Genesis, Atari 2600 | Their 9-pin D, wide side up; the Genesis one has rounder corners |
  | Dreamcast | Its socket: flat on top, round below |

  The Wii and Game Boy have no port for a controller, so each shows the nearest thing. The Switch has none either; it shows the GameCube socket, because many people play it with GameCube controllers through its adapter. [docs/controller-ports.md](../../docs/controller-ports.md) has where each shape comes from. [The drafts](../../docs/controller-ports/drafts.png) show them with their pins, tongues and bezels, which the app leaves out.

**What it doesn't change:** the drawing stays an Xbox controller. The themes borrow each console's colours and the outline of its controller port, with no logos or artwork.

**Choosing one.** Pointing at a theme in the menu shows it at once; clicking keeps it. The choice is saved as `theme=` in `gipui.ini`.

**Readable text.** Text must keep at least 4.5:1 contrast against buttons, fields and tabs. A theme's own pick that falls short is shaded until it reads.

## The icon

The icon is Oxide's own controller drawing in a glossy style. It has no tile behind it: it fills the icon's width and sits on whatever is behind it. The left half is solid white, for the real controller, with a thin dark edge so that it shows on light backgrounds. The right half is four heavy circuit traces, for the virtual one games see. The traces run from rust to the green of weathered copper, after the name. Like the drawing, it uses none of Microsoft's artwork.

**Where it shows:** Explorer, the taskbar, Alt+Tab, and the title bars of both windows.

**The files,** all in `tools/gipui`:
- `logo.svg`: the drawing.
- `gipui.ico`: the icon, made from `logo.svg` at 16, 20, 24, 32, 40, 48, 64 and 256 pixels.
- `gipui.rc`: names the icon as a resource. `tools\build.bat` compiles it and links it into `gipui.exe`.
- `make-icon.ps1`: makes `gipui.ico` again. It needs Microsoft Edge, which draws each size.

**Changing it.** Edit `logo.svg`, run the script, then build:

```bat
powershell -ExecutionPolicy Bypass -File tools\gipui\make-icon.ps1
tools\build.bat
```

**Small sizes.** Each size is drawn from `logo.svg` itself, not shrunk from a bigger picture. The traces are few and heavy so that they stay separate lines down to 16 pixels.

## Which XInput player a slot is

The driver makes each slot's pad the XInput player of the same number. The slot cards show what Windows really gave it, which Oxide works out by comparing:
- **What the driver last sent the slot's pad:** with deadzones applied.
- **Every XInput player's state:** read on a thread of its own every 5 ms.

**The match:** the one player whose state matches is that slot's player. The tolerances are ±2 on the sticks and ±8 on the triggers, because XInput carries them at 8 bits.

**Why it settles at once:** resting sticks are never exactly centred, so the match is almost always unique. While two pads send the same thing, the last answer stands. Players that are none of our slots are listed as "Other XInput players".

## Deadzones

The driver applies them before the virtual pad, so every game gets them. The controller's own drawing still shows its raw input.

| Setting | Effect |
|---|---|
| Stick deadzone (0–50%) | **Radial:** nothing within that radius of the centre. Beyond it, output ramps linearly from zero and keeps the stick's direction. |
| Stick outer deadzone (0–50%) | Full output that far short of the edge |
| Trigger deadzone and outer deadzone (0–50%) | The same along the trigger's 0–1023 travel |

**All zeros** passes input through untouched.

**Live preview:** the Deadzones tab plots each stick (from above) and each trigger. It draws the raw position in grey and what games get in green.

## Desktop controls

While no game is using the controllers, each controller with **Work the desktop when no game is using it** ticked works the mouse:
- **Right stick:** moves the pointer. Its speed grows with the square of how far the stick is pushed past a 15% deadzone (or the stick's own inner deadzone, if larger), so small pushes are fine. At **Pointer speed** 50, the stick pushed all the way moves it 1,500 pixels a second.
- **Left stick:** up scrolls up, down scrolls down, in whole wheel notches (some programs ignore less than one): one at once, then faster the further it's pushed, up to 12 a second. Sideways does nothing.
- **RT or A:** left click; hold to drag. A trigger clicks past 300 of 1023 and lets go below 200.
- **LT or X:** right click.

**Which program counts as a game.** It is the program in front, if it has a virtual pad open. Oxide looks at its open handles once a second, and at once when another window comes to the front:
- **Pads:** the "Xbox Virtual Game Controller" devices and the devices Windows makes under them. XInput and DirectInput open these.
- **`\Device\XboxGIP`,** Windows' Xbox controller driver: Windows.Gaming.Input reads the pads through it instead. Chrome, Edge and the apps built on them (Electron, this includes the Claude app) open it too as soon as a pad exists, whether or not anything reads it. So it counts only for a program that doesn't run as several processes of its own program file, as those do and games don't.
- **In front only:** Steam holds the pads whenever it runs, so a program in the background never counts. Steam's own window in front does count. Oxide never counts, as it reads XInput to draw the controllers.
- **Not tried:** games using GameInput, Windows' newest input API. It has a Windows service of its own (GameInputSvc), so such a game may hold neither and go unseen.
- **Locked programs:** a program that can't be looked into, as anti-cheat protects some games, counts as a game.
- **Cost:** a busy program takes about 4 ms to look into. The first look takes longer, up to about 300 ms: a handle that another thread is waiting on (a pipe, mostly) can't be named, and each one found is skipped from then on.

The virtual pads get every input either way. The log says when the controls turn on and off, and which program counted as a game.

**Checked (2026-12-16)** with a pad present, against the running programs: test readers using Windows.Gaming.Input and XInput, and Steam, count as games; Chrome, the Claude app and Explorer don't.

## Swapping slots

**Swapping two filled slots creates and removes nothing.** Each slot keeps its virtual pad; only the controller feeding it changes. Each pad gets its new controller's latest input at once, with that controller's deadzones, and games see no disconnect.

**Why:** the first version removed both pads and created two new ones on every swap. After about 20 removes and creates in ten seconds, Windows' `CreateController` never returned (2026-12-07). Every earlier call had taken 0–47 ms.

**Moving into an empty slot** still removes the old slot's pad (unless it is kept) and creates the new one's.

## If Windows hangs

The window never waits for the driver:
- **Its state:** the window copies the driver's state only when the driver is free, and otherwise shows the last copy.
- **XInput:** it is read on a thread of its own.

**In the top bar.** If a call into Windows' virtual controller DLL does not return within a second, the top bar names it, for example: "driver stuck for 12 s: Windows' CreateController has not returned".

**Closing.** Oxide waits at most 5 s for the driver to stop, or 10 s when it also turns the controllers off, then exits anyway. It doesn't linger in the background holding the adapter open.

## Results (Windows 10 19045, 2026-12-07)

| Check | Result |
|---|---|
| Two controllers (02DD and 02EA) | Both live in their slots, with each slot matched to its XInput player |
| Two-player play session | Worked throughout, including random disconnects and reconnects |
| Swapping slots, many times quickly | Held up after the fix above |
| Deadzones | Worked as set, in game |
| Serial numbers (extended command `0x04`) | both controllers answer, with 14 characters |

**Not measured yet:**
- **Game rumble:** the round trip from a game through Oxide.
- **Latency:** the driver records it and prints it in the log when it stops, but no figures have been written down.
