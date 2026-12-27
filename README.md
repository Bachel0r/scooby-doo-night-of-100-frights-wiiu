# Scooby-Doo! Night of 100 Frights for Wii U

An unofficial, native Wii U port of **Scooby-Doo! Night of 100 Frights** (GameCube, 2002). There is no emulator inside:
the game's own code is translated ahead of time to C++, compiled for the Wii U's processor and drawn with its GPU.

It comes as a small Windows program that builds an installable Wii U title **from your own disc**.

![The main menu](docs/wiiu/menu.png)

## What you need

- **Your own GameCube disc image**: American version **1.01** (GIHE78, revision 1) as `.iso`, `.gcm`, `.ciso` or `.nkit.iso`.
  Other versions do not work. `.rvz` must be converted to ISO in Dolphin first.
- **Optional: your own Xbox disc image** (`.iso`). With it the story scenes are played live by the game, in full resolution.
  Without it you see the GameCube version's movies.
- A Windows 10 or 11 PC (64-bit), and a Wii U with [Aroma](https://aroma.foryour.cafe) and WUP Installer GX2.

You do **not** need any keys, Java or other tools. The game is not included, and there are no links to it.

## How to install

1. Download `Scooby-Doo-WiiU-Builder.exe` from the [latest release](../../releases/latest).
2. Put your disc image(s) in the same folder and open the program. It finds the discs by what is in them, not by name.
3. Press **Make the game**. It takes seconds, and every file is read back and checked.
4. If an SD card with a `wiiu` folder is in the PC you can save straight to it. Otherwise copy the finished folder to
   `install` on the card.
5. Install it on the Wii U with WUP Installer GX2.

> **Updating:** delete the installed game before you install a newer build. Installing on top of the old one can leave files
> cut short, and the game then stops on the start screen. Back up your save first.

![The builder](docs/wiiu/builder.png)

The program follows the language of Windows: English, Norwegian, Swedish, Danish, German, French, Spanish, Italian, Dutch
or Portuguese.

## What is in it

- Widescreen, with the title picture and the map filled out to the sides
- HD textures and FXAA, both switched on or off in the game's own options
- Live story scenes from the Xbox version
- Sharp fonts, menu and map icons
- 30 frames per second, like the original, in the areas measured on a real console
- Play on the TV or on the GamePad: touch the GamePad's screen to move the game there
- Five kinds of controllers, see below
- The real HOME menu and a clean exit
- The decorations in the hub follow the real date
- Everything lies in the installed title. Nothing is read from the SD card

## Supported controllers

- **Wii U GamePad**
- **Wii U Pro Controller**
- **Wii Remote + Nunchuk**, with a pointer in the menus. The Nunchuk is required: without it the game waits and tells you
  to connect one
- **GameCube controller** through the official USB adapter
- **Classic Controller** and Classic Controller Pro, connected to a Wii Remote. Supported, but not tested on a real console

You can change controller while playing: just press a button on the other one. The button pictures and hints in the game
follow the controller you use. If yours is disconnected, the game waits until you press a button on one.

### Controls while playing

| | GamePad / Pro / Classic Controller | Wii Remote + Nunchuk | GameCube controller |
|---|---|---|---|
| Move | Left stick | Nunchuk stick | Control stick |
| Jump | B | A | A |
| Attack | Y | B | B |
| Interact | A | D-pad up | X |
| Show status | X | D-pad down | Y |
| Run | ZR | Z | R |
| Sneak | R | C | Z + R |
| Bubble gum | ZL | D-pad left | L |
| Soap bubble | L | D-pad right | Z + L |

In menus A always selects.

## Known limits

- Tested mainly on one console. The game is long, and not every room has been played on real hardware.
- Only the American GameCube version 1.01 is supported.
- If the game dips every 30 seconds, look at Aroma plugins that use the network. One of them was found to cause exactly that.
- The small "Homebrew" animation on the start screen is new and not yet seen on a real console. If you have a
  `bootMovie.h264` of your own, put it next to the builder and it is used instead.

## Use of AI

Most of the Wii U code, the builder and this page were written with Claude (Anthropic), using Claude Code. The port has been
tested on a real Wii U.

## What it is based on

This would not exist without the work of others:

| Project | What it gives | License |
|---|---|---|
| [Scooby-Doo: Refrightened](https://github.com/josiahg2502-glitch/Scooby-Doo-Refrightened) by JosiahG | The PC port this is built on. Its own description is kept in [README-PC.md](README-PC.md) | GPLv3 |
| [WiiCompiled](https://github.com/patchzyy/Wiicompiled) by patchzyy and contributors | Translates the PowerPC code to C++, and the runtime underneath | GPLv3 |
| [FrightWorks (no100f)](https://github.com/FrightWorks/FrightWorks-no100f) | Live story scenes, the sharp font method, and several fixes | GPLv3 |
| Aurora by Luke Street | Parts of the GameCube graphics layer | MIT |
| HD texture pack by dogerki ([Dolphin forums](https://forums.dolphin-emu.org/Thread-scooby-doo-night-of-100-frights-hd-texture-pack-ai)) | The high-resolution textures, converted for the Wii U | the author's own |
| [Input Prompts](https://kenney.nl/assets/input-prompts) by Kenney | Button pictures | CC0 |
| [CafeGLSL](https://github.com/Exzap/CafeGLSL) by Exzap | Shader compiler on the console | its own |
| [devkitPro](https://devkitpro.org) and wut | Compiler and system libraries for the Wii U | their own |

Other components are listed in [`wiicompiled/THIRD-PARTY-NOTICES.md`](wiicompiled/THIRD-PARTY-NOTICES.md).

### Changed from the PC port

December 2026: everything in `wiiu/` (graphics on GX2, sound, controllers, saves, HOME menu, settings, HD loader, live
scenes, packaging and builder), plus Wii U support in `wiicompiled/runtime`, `launcher/` pictures and `tools/`.

## Building from source

Most people only need the release. Building takes a Windows PC, Python 3, Git and devkitPro with the `wiiu-dev` packages.

1. Follow "Building" in [README-PC.md](README-PC.md) up to and including `tools\build-no100f.ps1`. It extracts your disc and
   writes the translated code to `wiicompiled/generated`.
2. With `DEVKITPRO` set: `make -C wiiu native-game-product`. This gives a `.wuhb` and a `.rpx`.
3. `wiiu/tools/make-sharp-pack.py`, `wiiu/tools/add-boot-sound.py` and `wiiu/wup/make-wup.py` lay out the title. How each is
   used stands at the top of the file.
4. `wiiu/builder/make-data.py` and `wiiu/builder/build.ps1` make the Windows program.

The translated game code is made from your disc and is never part of this repository.

## License

GPLv3, see [LICENSE](LICENSE). Bundled components keep their own licenses.

Scooby-Doo ™ & © Hanna-Barbera / Warner Bros. Night of 100 Frights © THQ / Warner Bros. Interactive, developed by Heavy
Iron Studios. Wii U is a trademark of Nintendo. This is a free fan project, not affiliated with or endorsed by any of them.
