# Controller ports of the theme consoles

Researched 2026-12-12. The question: Oxide drew an empty slot as the dashed outline of a GameCube controller socket, whatever the theme. What would the matching outline be for each of the 16 themes: which port the console uses for controllers, its shape as you face it, and the details around it?

**Built the same day.** Oxide now draws each theme's own outline (`PortOutline` in `tools/gipui/gipui.cpp`). See [What was chosen](#what-was-chosen) and [The drafts](#the-drafts). Two themes were added afterwards, PlayStation 3 and Xbox: see [Themes added later](#themes-added-later).

Every shape here is described **looking straight into the socket on the console, as mounted**. A plug's face is the mirror image of its socket and many pinout pages draw the plug, so each outline was taken from a photo or drawing of the console side, not from a pinout diagram alone.

## Short answer

- **Nine themes have a wired controller port of their own.** NES, Super Nintendo, Nintendo 64, GameCube, PlayStation, PlayStation 2, Genesis, Dreamcast and Atari 2600. Seven outlines between them: PlayStation and PlayStation 2 share one port, Genesis and Atari 2600 share the DE-9.
- **Four are USB:** Xbox 360, Xbox One, Xbox Series X|S (USB-A) and PlayStation 5 (USB-C, plus USB-A on the 2020 model).
- **Three have no controller port:** Wii, Switch and Game Boy. Each has a recognisable stand-in (below).
- **The GameCube outline Oxide already drew is right.** The flat sits 0.68 to 0.76 radii above the centre in the sources; Oxide uses 0.70.

| Theme | Port | Outline, facing the console | Width : height | Inside | Around it |
|---|---|---|---|---|---|
| Xbox One | USB-A | Plain rectangle | 2.44 : 1 | Tongue in one half | 2013 model: on the left side, among diagonal vent slats. One S: front, bottom left |
| Xbox Series X\|S | USB-A | Plain rectangle | 2.44 : 1 | Tongue in one half | Small round Pair button beside it: above on the X (port upright), to the right on the S |
| Xbox 360 | Two USB-A | Two rectangles end to end | 2.44 : 1 each | Tongue in one half | Behind one pill-shaped door |
| PlayStation | 9-pin | Flat top, straight sides, both lower corners cut in a curve | about 5 : 1 | Three blocks of three holes | Memory card slot above; both in one rounded recessed panel; numeral above |
| PlayStation 2 | Same 9-pin | Same | about 5 : 1 | Same | No panel; small chevron above the port; ribbed fascia |
| PlayStation 5 | USB-C | Stadium (fully round ends) | 3.26 : 1 | Thin centre tongue | 2020: USB-C left, USB-A right (lying flat). 2023: two USB-C |
| NES | 7-pin | Tall rounded rectangle, top-right corner cut at 45 degrees | 0.6 : 1 | 4 holes in the left column, 3 in the right (bottom-aligned) | Rounded-rectangle bezel; red 1 and 2 above |
| Super Nintendo | 7-pin | Slot with one square end and one round end | 3.6 : 1 | 4-hole block at the square end, 3-hole block at the round end | Port 1 and port 2 are mirror images; one or two dots at lower right |
| Nintendo 64 | 3-pin | Arched top, flat bottom, rounded lower corners | 1.3 : 1 | Three holes in a row near the bottom | Round grey bezel; 1 to 4 raised dots under the opening |
| GameCube | 6-pin and shield | Circle with a flat top | 1 : 0.86 | Tongue across the middle | Outer ring 1.6 times the opening; 1 to 4 raised dots above |
| Wii | None (stand-in: the Remote's extension connector) | Rounded rectangle, notch in the middle of one long edge | 1.7 : 1 | Tongue | Small square hole either side |
| Switch | None (stand-in: the Joy-Con rail edge) | Long thin strip | 9.5 : 1 | SL, four LED squares, round SYNC button, SR | |
| Game Boy | None (stand-in: the link port) | Wide rectangle, both lower corners cut at 45 degrees | 2 : 1 | Tongue across the middle | Raised label tab above: EXT. CONNECTOR |
| Genesis | DE-9, pins | D, wide side up, well-rounded corners | 2 : 1 | 5 pins over 4 | Two ports on one low panel; CONTROL 1, CONTROL 2 moulded beside them |
| Dreamcast | 5-contact | Flat top, straight sides, round bottom (a U) | 1.2 : 1 | Tongue across the middle | Scooped recess of the same shape, 1.4 times as wide; A B C D above |
| Atari 2600 | DE-9, pins | D, wide side up | 2 : 1 | 5 pins over 4 | On the back; label strip above; set in a square notch on the six-switch |

## How it was checked

Two background researchers read the sources and looked at photos, one for Nintendo and one for the rest. Image searches of the form "{console} console controller port detail closeup" gave the best straight-on pictures; whole-console product photos are too small and too angled.

I then looked at a straight-on close-up myself for NES, Super Nintendo, Nintendo 64, GameCube (a drawing), PlayStation, Dreamcast and Game Boy, and at an angled photo of the Genesis with its pins visible. Each matched the researcher's description. An angled photo had made me read the NES port mirrored, which the close-up corrected. The Wii, Switch, Xbox, PlayStation 5, PlayStation 2 and Atari entries rest on the researchers' reading alone.

No maker's drawing with socket dimensions was found for any proprietary port. Millimetres below are from [raphnet-tech's drawings][raphnet] of aftermarket replica connectors, from connector makers' drawings (USB, D-sub), or scaled from photos.

## Nintendo

### NES (NES-001)

- **Outline:** an upright rectangle with rounded corners and the top-right corner cut off at about 45 degrees. The recess and the raised pin block inside it have the same shape. Both ports face the same way. ([close-up][nes-photo], [NESdev][nesdev-pinout])
- **Pins:** left column of four (GND, CLK, OUT, D0 from the top), right column of three level with the lower three rows (+5V, D3, D4). The top-right position is empty. ([NESdev][nesdev-pinout])
- **Proportions:** recess 0.62 wide to 1 tall. The cut takes 48% of the top edge and 35% of the right edge, measured on the close-up for the drafts. Hole pitch 4.06 mm in a replica part. ([raphnet drawing][raphnet-nes], [photo][nes-photo])
- **Around it:** two ports side by side at the lower right of the front, each in its own rounded-rectangle bezel, with a red 1 and 2 printed above. Nintendo calls them Controller Socket 1 and 2. ([manual][nes-manual])

### Super Nintendo (SNS-001, SHVC-001, PAL)

- **Outline:** a long slot with one square end and one semicircular end. A 4-hole block sits at the square end and a 3-hole block at the round end, with a gap between them. ([straight-on front][snes-photo])
- **The two ports are mirror images.** Port 1 has its round end on the left, port 2 on the right, so the round ends point outward. Seen on the US, Japanese and PAL cases and in the US design patent's front view. ([photo][snes-photo], [D333,686][snes-patent], [SNES-dev wiki][snesdev]) A single pinout diagram therefore matches only one port.
- **Pins:** pin 1 (+5V) at the square end, pin 7 (GND) at the round end; pins 1 to 4 are the group of four. ([NESdev][nesdev-pinout], [repair FAQ][snes-faq])
- **Proportions:** opening about 36 x 10 mm (3.6 : 1); pin pitch 4.0 mm; 6.5 mm between pins 4 and 5. ([raphnet drawing][raphnet-snes])
- **Around it:** US console: each port in its own block, one moulded dot at the lower right of port 1 and two for port 2. Super Famicom and PAL: both ports on one pill-shaped panel with a circled 1 and 2.

### Nintendo 64

- **Outline:** arched top, flat bottom, rounded lower corners, inside a round light-grey bezel. Three holes in a row close to the flat edge. ([straight-on close-up][n64-photo])
- **Caution:** [raphnet's drawing][raphnet-n64] shows the part flat side up, which is upside down compared with the console.
- **Proportions:** as fractions of the bezel's diameter: opening 0.74 wide and 0.56 tall (1.3 : 1), set slightly high in the bezel. Pin pitch 3.81 mm, bezel about 21 mm. (photo, raphnet)
- **Around it:** four ports in two pairs either side of the logo, with 1, 2, 3 and 4 raised dots on the bezel under each opening. ([manual][n64-manual])

### GameCube

- **Outline:** a circle with the top cut flat. Three sources agree on flat-up: [int03's socket diagram][gc-int03], [design patent D456,853][gc-patent] and a straight-on photo of the same sockets on a Wii ([Commons][gc-wii-photo]).
- **Where the flat sits:** 0.68 R (raphnet), 0.70 R (patent), 0.74 to 0.76 R (photo). Oxide uses 0.70, as it did before.
- **Inside:** a flat tongue across the middle, contacts 1 to 3 on top and 4 to 6 beneath, about 0.69 x 0.22 of the opening's diameter. ([int03][gc-int03], [raphnet drawing][raphnet-gc])
- **Around it:** four in a straight row, numbered by raised dots above each; a ring about 1.6 times the opening's diameter. The patent shows sockets 1 and 4 set higher, which the production console does not have.

### Wii (RVL-001)

No wired port for its own controller. Candidates:

- **The Wii Remote's extension connector** (where the Nunchuk plugs in): a rounded rectangle about 1.7 : 1 with a rectangular notch in the middle of one long edge, a tongue inside, and a small square hole either side. ([Commons drawing][wii-ext], [wiibrew][wiibrew]) The notch faces the Remote's button side according to one unofficial multi-view image.
- **The four GameCube sockets** under the top flap: the same socket as the GameCube, with dots reading 4, 3, 2, 1. ([manual][wii-manual], [photo][gc-wii-photo])
- **The SYNC button:** a small button, not a socket.

### Switch (HAC-001)

No classic controller port. Candidates:

- **The Joy-Con's rail edge:** a black strip about 9.5 : 1 carrying SL, four square LEDs, a small round SYNC button and SR. ([Nintendo diagram][switch-joycon], [photo][switch-rail-photo])
- **The console's rail:** a long metal channel down each short side, about 12 : 1. ([photo][switch-side-photo])
- **USB-C** at the bottom centre, 8.34 x 2.56 mm; and the dock's USB-A ports. ([Nintendo diagram][switch-console])

### Game Boy (DMG-01)

No controller port. Candidates:

- **The link port**, labelled EXT. CONNECTOR on a raised tab above it, beside the volume wheel on the right side: a wide rectangle about 2 : 1 with both lower corners cut at 45 degrees and a tongue across the middle. ([close-up][gb-photo], [Pan Docs][gb-pandocs], [D318,884][gb-patent]) The Pocket and Color port is the same shape, smaller. ([Game Link Cable][gb-link])
- **The cartridge:** nearly square (58 x 65 mm) with a stepped notch at the top right. ([Game Pak][gb-pak])

## Sony

### PlayStation (SCPH-100x) and PlayStation 2

- **Outline:** one wide opening with a flat top, short vertical sides and both lower corners cut away in a large curve. Inside stand three raised blocks, each with three holes in a line. The plug's two dividers go into the gaps between the blocks. ([port assembly, square on][ps-photo], [PS2 macro][ps2-macro])
- **Pins:** looking into the console, `9 8 7 | 6 5 4 | 3 2 1`, so pin 1 is at the right. ([psx-spx][psx-spx]) Most other sites draw the plug.
- **Proportions:** in units of one pin pitch the opening is about 10.1 wide and 2.0 high, roughly 40 x 8 mm with a hobbyist's 4 mm pitch. ([Fritzing thread][ps-pitch]) These are photo estimates.
- **PlayStation:** the memory card slot (a flap lettered MEMORY CARD) sits directly above the port, and both are in one recessed panel with rounded corners. A large 1 or 2 is printed above each panel.
- **PlayStation 2:** no panel. The ports are cut into a ribbed black fascia with a small downward chevron moulded above each. The memory card slots are separate flaps above. Two USB-A ports are stacked on the original and side by side on the slim. ([front][ps2-front], [slim][ps2-slim])

### PlayStation 5

- **2020 model:** USB-A (Hi-Speed) and USB-C on the front. Lying flat, USB-C is on the left and USB-A on the right, centres about 1.3 USB-A widths apart. ([Sony][ps5-ports], [photo][ps5-photo])
- **2023 slim:** two USB-C on the front, side by side. ([Sony][ps5-ports]) Only Sony's line diagram was seen.
- The DualSense's own port is USB-C.

## Microsoft

- **Xbox 360 (white 2005 model):** two USB-A ports end to end behind a pill-shaped door at one end of the front. The layout behind the door rests on one user photo. The two memory unit doors are also pills. ([front][x360-front])
- **Xbox One:** the 2013 model has one USB-A low on the left side, in a flat patch among diagonal vent slats; the One S has one at the bottom left of the front. ([Xbox Support][xone-support], [Microsoft's side photo][xone-side])
- **Xbox Series X|S:** one USB-A on the front with a small round Pair button beside it: directly above the upright port on the X, to the right of the horizontal port on the S. ([Microsoft's picture][xsx-pair], [Series S photo][xss-photo])

## Sega

### Genesis (Model 1)

- **Outline:** a D with the wide side up, moulded in the black case with well-rounded corners. There is no metal shell. Bare pins stand in it, five over four. ([Mega Drive photo][gen-photo], [Genesis photo][gen-photo2])
- **Contrary source:** consolemods.org calls the console side female. The photos show pins on the console.
- **Around it:** two ports close together on one low, wide panel at the right of the front, with CONTROL 1 and CONTROL 2 moulded beside them.

### Dreamcast

- **Outline:** flat top with slightly rounded corners, straight sides for a little over half the height, then a broad round bottom. About 1.2 : 1 seen square on; photos taken from above make it look wider. ([socket photo][dc-port], [front panel][dc-photo])
- **Inside:** a tongue across the middle with contacts 1, 3, 5 on top and 2, 4 beneath. ([Maple bus][dc-maple])
- **Around it:** four ports in a row, each in a scooped recess of the same shape about 1.4 times as wide, with A, B, C, D moulded above.

## Atari 2600

- **Outline:** the same D as the Genesis, wide side up, pins five over four, on the back of the console. ([six-switch back, square on][atari-photo], [four-switch back][atari-photo2])
- **Six-switch:** each port sits at the bottom of a square-cornered notch, under a dark label strip reading RIGHT CONTROLLER, POWER ADAPTER, LEFT CONTROLLER.
- **Four-switch:** the ports are far apart in a black plastic shroud with the pin numbers moulded inside.
- **Pins:** 1 up, 2 down, 3 left, 4 right, 5 paddle B, 6 trigger, 7 +5 V, 8 ground, 9 paddle A. ([Atari joystick port][atari-port])

## Themes added later

Added on 2026-12-12 at the owner's request, after the sixteen above.

### Xbox (2001)

- **Outline:** a pill: flat top and bottom, semicircular ends. The owner supplied a photo of the plug on a breakaway cable; it is taken at an angle, so the proportions come from a straight-on photo of both connectors. ([connector photos][xbox-photo])
- **Proportions:** the console's socket is 403 x 200 pixels on that photo (2.0 : 1) and the plug's shell 403 x 191 (2.1 : 1). Oxide draws 2.06 : 1. A pill of the plug's proportions, tilted to match, sits on the plug's rim in the owner's photo.
- **Inside the socket:** a second pill-shaped wall, and a tongue across the middle with five contacts on its upper face. The same picture labels the wires: 5 V, data minus, data plus, an unused clock line, ground.
- **Around it:** each port sits in a scooped recess, with its number moulded in a circle above. ([front of a console][xbox-front]; ports 3 and 4 are visible, from above and to the left, and port 4 in that photo has been modified.)
- **Not established:** dimensions in millimetres, and a straight-on photo of the socket in the console's face.

### PlayStation 3

The owner asked for a USB port, as for the Xbox themes. Nothing about the console was looked up.

## Standard connector sizes

| Connector | Opening | Notes | Source |
|---|---|---|---|
| USB-A receptacle | 12.50 x 5.12 mm | Tongue in the upper half as normally mounted; which way up each console mounts it was not established | [GCT USB1046][usb-a], [USB hardware][usb-wiki] |
| USB-C receptacle | 8.34 x 2.56 mm | Fully rounded ends, thin centre tongue, no up or down | [GCT USB4210][usb-c], [USB hardware][usb-wiki] |
| DE-9 shell | 16.92 x 8.36 mm | Ends slanted 10 degrees, so the short side is about 14 mm; pins 5 over 4, the lower row under the gaps | [ITT Cannon][dsub], [D-subminiature][dsub-wiki] |

## Telling apart the themes that share a connector

These are suggestions. Each detail is one seen on the console.

| Group | Theme | What would set it apart |
|---|---|---|
| PlayStation port | PlayStation | The port with the memory card slot above it, inside one rounded panel |
| | PlayStation 2 | The port alone with the small chevron above it |
| USB | PlayStation 5 | The USB-C stadium |
| | Xbox 360 | Two USB-A side by side inside a pill outline |
| | Xbox One | One USB-A |
| | Xbox Series X\|S | One USB-A with the small round Pair button beside it |
| DE-9 | Genesis | A rounded D on a low rounded panel |
| | Atari 2600 | A D inside a square notch |

## Fitting the slot

The slot's drawing area is 300 : 212, and the GameCube socket fills about 41% of its width and half its height. Shapes near 1 : 1 to 2 : 1 fit as they are. The wide ones (PlayStation at 5 : 1, Super Nintendo at 3.6 : 1) would span more of the width. The Switch's rail at 9.5 : 1 only fits lying across the slot or as a pair.

## What was chosen

- **How much detail:** the outline alone. The drafts also drew the pins, blocks, tongues and bezels; the owner liked those but chose the plain outlines for the app, and asked for the detailed drafts to be kept.
- **Wii:** the Remote's extension connector, notch up (the button side). The GameCube sockets are literally on the console, but would repeat the GameCube theme.
- **Switch:** the GameCube socket, because many people play the Switch with GameCube controllers through its adapter. The Joy-Con rail edge was drafted and built first, then replaced at the owner's request.
- **Game Boy:** the link port. The cartridge is more recognisable, but it says "game".
- **Super Nintendo:** every slot is drawn as port 1, round end on the left. Mirroring alternate slots, as the console does, was not done.
- **Xbox:** all three Xbox themes show a single USB-A port. The 360's pair of ports and the Series' Pair button were drafted and built first, then dropped at the owner's request.
- **Shared connectors:** with the outline alone, PlayStation and PlayStation 2 are the same shape, as are the three Xbox themes, and GameCube and Switch. Genesis and Atari 2600 differ only in corner rounding.

## The drafts

[controller-ports/drafts.png](controller-ports/drafts.png) shows every theme twice on its own slot card: with inner details, and outline only. Its first sixteen themes are the sheet the owner chose from; PlayStation 3 and Xbox were appended when those themes were added.

| File | What it is |
|---|---|
| [drafts.png](controller-ports/drafts.png) | The sheet as an image |
| [drafts.html](controller-ports/drafts.html) | The same sheet as a page of vector drawings |
| [drafts.py](controller-ports/drafts.py) | The script that makes the page; it holds every shape's numbers, details included |

**How the shapes were checked.** Eight were measured on a straight-on photo and then laid over that photo: NES, Super Nintendo, Nintendo 64, PlayStation, Dreamcast, the Wii Remote's connector, the Joy-Con rail and the Game Boy's link port. All eight lined up; `drafts.py ov` prints the overlay used. The USB and D shapes come from the connector drawings above and were not overlaid. The GameCube socket is Oxide's earlier drawing.

**Checked in the app.** A scratch program that includes `gipui.cpp` rendered `DrawPort` for every theme, and the main window in several of them. The outlines match the sheet's outline-only column, except for the three themes changed afterwards: Xbox 360, Xbox Series X|S and Switch.

## What was not established

- Any maker's dimension for the proprietary sockets.
- The Xbox 360's two ports behind the door, beyond one user photo.
- A close-up photo of the 2023 PlayStation 5's two USB-C ports.
- A straight-on close-up of a Genesis Model 1 socket; the D's exact corner radius comes from angled photos.
- Which side the Wii Remote's notch faces, beyond one unofficial image.
- Which way up each console mounts its USB-A port.
- Whether every Super Nintendo board revision mirrors its ports; the three case styles looked at do.
- The Nintendo 64's left-to-right pin order (3.3 V, data, ground) rests on a search snippet.

## Best images to measure from

| Console | Image |
|---|---|
| NES | [Both ports, straight on][nes-photo] |
| Super Nintendo | [Front of the US console, straight on][snes-photo] |
| Nintendo 64 | [All four ports, straight on][n64-photo] |
| GameCube | [Sockets on a Wii, straight on][gc-wii-photo]; [raphnet's drawing][raphnet-gc] |
| Wii | [Extension socket and plug][wii-ext] |
| Switch | [Joy-Con rail edge][switch-rail-photo] |
| Game Boy | [EXT. CONNECTOR close-up][gb-photo] |
| PlayStation | [Port assembly, square on][ps-photo] |
| PlayStation 2 | [One port in the fascia][ps2-macro] |
| PlayStation 5 | [2020 model's front ports][ps5-photo] |
| Xbox 360 | [Front, door closed][x360-front] |
| Xbox One | [Left side of the 2013 model][xone-side] |
| Xbox Series X\|S | [Series X corner][xsx-pair]; [Series S front][xss-photo] |
| Genesis | [Mega Drive, port 2][gen-photo] |
| Dreamcast | [Socket with pin numbers][dc-port]; [front panel][dc-photo] |
| Atari 2600 | [Six-switch back, square on][atari-photo] |

[raphnet]: https://www.raphnet-tech.com/products/gc_controller_connector/index.php
[raphnet-nes]: https://www.raphnet-tech.com/products/nes_controller_connector/nes_connector_vertical_dims.png
[raphnet-snes]: https://www.raphnet-tech.com/products/snes_controller_connector/snes_connector_drawing.png
[raphnet-n64]: https://www.raphnet-tech.com/products/n64_controller_connector/n64_connector_drawing.png
[raphnet-gc]: https://www.raphnet-tech.com/products/gc_controller_connector/gamecube_connector_drw.png
[nes-photo]: https://www.emulationonline.com/systems/nes/controller/nes_controller_ports_cleaned.jpg.jpg
[nesdev-pinout]: https://www.nesdev.org/wiki/Controller_port_pinout
[nes-manual]: https://archive.org/download/NESManuals/NES%20Control%20Deck_text.pdf
[snes-photo]: https://i0.wp.com/gametrog.com/wp-content/uploads/2019/01/snes-front-controller-ports.jpg
[snes-patent]: https://patents.google.com/patent/USD333686S/en
[snesdev]: https://snes.nesdev.org/wiki/Controller_connector
[snes-faq]: https://www.repairfaq.org/REPAIR/F_SNES.html
[n64-photo]: https://www.flickr.com/photos/145685015@N04/29430743414/
[n64-manual]: https://archive.org/download/Nintendo64Manuals_201812/N64%20System_text.pdf
[gc-int03]: https://www.int03.co.uk/crema/hardware/gamecube/gc-control.html
[gc-patent]: https://patents.google.com/patent/USD456853S1/en
[gc-wii-photo]: https://commons.wikimedia.org/wiki/File:Wii_GameCube_slots.jpg
[wii-ext]: https://commons.wikimedia.org/wiki/File:Conectores_nunchuk_wiimote.png
[wiibrew]: https://wiibrew.org/wiki/Wiimote/Extension_Controllers
[wii-manual]: https://csassets.nintendo.com/noaext/image/private/t_KA_PDF/WiiOpMn_EN_setup
[switch-joycon]: https://en-americas-support.nintendo.com/app/answers/detail/a_id/22634/
[switch-console]: https://en-americas-support.nintendo.com/app/answers/detail/a_id/22633/
[switch-rail-photo]: https://commons.wikimedia.org/wiki/File:Nintendo-Switch-JoyCon-Rail.jpg
[switch-side-photo]: https://commons.wikimedia.org/wiki/File:Nintendo-Switch-Console-Flat-Side.jpg
[gb-photo]: https://blog.gbplay.io/images/dmg_link_cable_port.jpg
[gb-pandocs]: https://gbdev.gg8.se/wiki/articles/External_Connectors
[gb-patent]: https://patents.google.com/patent/USD318884S/en
[gb-link]: https://en.wikipedia.org/wiki/Game_Link_Cable
[gb-pak]: https://en.wikipedia.org/wiki/Game_Boy_Game_Pak
[ps-photo]: https://inspirevideogames.co.uk/cdn/shop/products/img9525_0a89e1dc-9984-4bd6-bd31-9e7acc405616.jpg?v=1657996887
[ps2-macro]: https://commons.wikimedia.org/wiki/File:Sony_Playstation_2_SCPH-5001_V9_(19478489935)_(controller_port_1).jpg
[ps2-front]: https://commons.wikimedia.org/wiki/File:Sony_Playstation_2_SCPH-5001_V9_(19478489935).jpg
[ps2-slim]: https://commons.wikimedia.org/wiki/File:Playstation2_slim_front.jpg
[psx-spx]: https://psx-spx.consoledev.net/pinouts/
[ps-pitch]: https://forum.fritzing.org/t/ps2-gamepad-port/12618
[ps5-ports]: https://www.playstation.com/en-us/support/hardware/ps5-usb-ports-guide/
[ps5-photo]: https://www.psu.com/wp/wp-content/uploads/2021/01/ps5-usb-ports-2.jpg
[x360-front]: https://commons.wikimedia.org/wiki/File:Xbox360_white_HDMI_203W_front_horizontal.jpg
[xone-support]: https://support.xbox.com/en-US/help/hardware-network/console/get-to-know-xbox-console
[xone-side]: https://assets.xboxservices.com/assets/31/c4/31c4a5dc-d00f-4065-9b7d-ff058c41ae6c.png?n=original-xbox-one-side-of-console.png
[xsx-pair]: https://assets.xboxservices.com/assets/56/0a/560a09e0-9d98-41d3-bea2-bd40c9ec69cd.png?n=SXC-Article-MagnifySeriesXPairButton-L-16x9794x445-01.png
[xss-photo]: https://commons.wikimedia.org/wiki/File:Xbox_Series_S_(July_8,_2026).jpg
[gen-photo]: https://commons.wikimedia.org/wiki/File:Sega-Mega-Drive-JP-Mk1-Console-Set.jpg
[gen-photo2]: https://commons.wikimedia.org/wiki/File:Sega-Genesis-Mod1-Bare.jpg
[dc-port]: https://dreamcast.wiki/wiki/images/2/21/Dreamcast_Port.png
[dc-photo]: https://arcadesupplycompany.com/cdn/shop/products/IMG_5033.png?v=1603932291
[dc-maple]: https://dreamcast.wiki/Maple_bus
[atari-photo]: https://apps.lib.umich.edu/online-exhibits/files/fullsize/c3dd15c8e6e9f86c39400453c6135260.jpg
[atari-photo2]: https://commons.wikimedia.org/wiki/File:Atari-2600-Woody-BR.jpg
[atari-port]: https://en.wikipedia.org/wiki/Atari_joystick_port
[xbox-photo]: https://www.s-config.com/core/wp-content/uploads/2016/04/Original-Xbox-Pinouts-DIY-cabling.jpg
[xbox-front]: https://lh6.googleusercontent.com/-0vydwvS7Xoo/TIHq4C98NUI/AAAAAAAAAvo/3ISzItUUrTs/s1024/IMG_5307.JPG
[usb-a]: https://gct.co/files/drawings/usb1046.pdf
[usb-c]: https://extranet.mandieselturbo.com/electronics/datasheets/GCT/USB4210/usb4210.pdf
[usb-wiki]: https://en.wikipedia.org/wiki/USB_hardware
[dsub]: https://assets.rs-online.com/v1699677445/Datasheets/fb34f868757e4e4d66dda52a8ffa377c.pdf
[dsub-wiki]: https://en.wikipedia.org/wiki/D-subminiature
