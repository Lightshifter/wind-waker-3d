<h1 align="center">Wind Waker 3D</h1>

> **Unofficial Lightshifter modification.** This fork adds features to [EstebanPdN's Wind Waker 3D port](https://github.com/EstebanPdN/wind-waker-3d). See [LIGHTSHIFTER_BUILD.md](LIGHTSHIFTER_BUILD.md) for the ver 1.2 release, credits, and installation instructions. The rest of this README is from the original project.
>
> **Quick install (ver 1.2 — ending cutscene and credits fixed in ver 1.2):** on your New 3DS open FBI › Remote Install › Scan QR Code and scan this:
>
> <img src="lightshifter/qr-fbi-cia.png" width="200" alt="FBI QR code for Wind Waker 3D Lightshifter v1.2">
>
> **Use at your own risk. Back up your saves first.** Please use my [Zelda Save Vault](https://github.com/Lightshifter/3ds-zelda-save-vault) app to back up and restore your Wind Waker saves.

<p align="center">
  <a href="#project-status">Status</a> ·
  <a href="#features">Features</a> ·
  <a href="Documentation/technical/building.md">Build guide</a> ·
  <a href="#game-data">Game data</a> ·
  <a href="#bug-reports">Bug reports</a>
</p>
<p align="center">
  <a href="#project-status"><img src="Documentation/badges/status.svg" height="22" alt="Source only"></a>
  <img src="Documentation/badges/platform.svg" height="22" alt="Old and New Nintendo 3DS">
  <img src="Documentation/badges/development.svg" height="22" alt="Experimental">
  <a href="THIRD_PARTY.md"><img src="Documentation/badges/license.svg" height="22" alt="Component licenses"></a>
</p>
<p align="center"><img src="Documentation/images/showcase-rounded.webp" width="1200" alt="Wind Waker 3D on a Nintendo 3DS mockup with Outset Island on the upper screen and its map on the touch screen"></p>
<p align="center">
  <a href="https://estebanpdn.github.io/"><img src="Documentation/images/website.svg" height="46" alt="Esteban’s Forge"></a>
  <a href="https://discord.com/servers/esteban-s-forge-1533248895663210506"><img src="Documentation/images/discord-official.svg" height="46" alt="Join the Discord community"></a>
  <a href="https://www.patreon.com/c/EstebanPdN"><img src="Documentation/images/patreon.svg" height="46" alt="Support EstebanPdN"></a>
</p>

## Project status

**Source preview.** This repository contains the port and its disc converter. There is no packaged release yet.

A native port of *The Legend of Zelda: The Wind Waker* (GameCube, USA or Europe, revision 0) for both Old and New Nintendo 3DS systems.
It is built from the decompiled game code and from the player's own disc.

**In development.** The USA version has passed a 435-room survey on New 3DS.
The [European build](Documentation/technical/room-validation.md#pal-full-package-on-new-3ds) has passed
a six-location performance run, creation of a Spanish save and a restart from that save.
A full playthrough and the performance reserve across the game remain unverified.
See the [disc conversion and installation guide](Documentation/technical/building.md#data-for-the-3ds)
for the region-specific builds and the single game data file.


## Features

- Sail in widescreen or choose the original 4:3 aspect ratio.
- The European version starts in the 3DS system language, even with an imported save. You can switch languages at file selection for the current session.
- Equip items, check charts and change settings on the touch screen.
- The lower screen shows the prologue engraving during file selection and name entry.
- Press START twice during a supported cutscene to skip with a fade. Interactive choices still require input.
- Transfer a matching regional GCI save between the port and Dolphin. Back up your card before replacing a file (for example with [Zelda Save Vault](https://github.com/Lightshifter/3ds-zelda-save-vault)).

See the [console guide](Documentation/technical/console.md) for controls, save locations and diagnostics.

## Rule number one: no GX translation

The GameCube draws through an interface called GX. **No line of this project translates GX to the 3DS**, not even
temporarily. Everything on the screen is drawn by code written for the PICA200, the graphics chip of the 3DS.
The reasons are in [Documentation/explained/02-why-nothing-is-translated.md](Documentation/explained/02-why-nothing-is-translated.md).

## Targets

| Target | Meaning |
| --- | --- |
| Complete | The whole game can be played from the title to the credits |
| Faithful | Pictures match the GameCube game, compared side by side at the same resolution |
| 60 pictures per second | In every scene. The game logic keeps its original 30 steps per second |
| 40 % time in reserve | Game logic, command building and GPU work each use at most 60 % of their respective periods. [HD measurements](Documentation/measurements/hd-effect-timings.csv) still show misses. |
| Upper screen | The game |
| Lower screen | Touch inventory, charts and settings. The developer terminal is under Opciones. |

A target is only called reached after it was measured on the console.

## Folders

| Folder | Content |
| --- | --- |
| `Source/game` | The decompiled game, with the parts that drew through GX rewritten for the PICA200 |
| `Source/render` | The native drawing engine |
| `Source/port` | The console services the game expects (files, memory, controller, saves, sound) |
| `Source/platforms/3ds` | Program start, log, packages and the model viewer for the 3DS |
| `Source/sdk` | Type definitions of the original development kit, without its graphics functions |
| `Source/disc_layout` | Names and positions of data on the disc. No game data |
| `Tools/convert` | Mac program that turns the player's disc into data the PICA200 reads directly |
| `Tools/mac`, `Tools/3ds` | Reference pictures, comparison and build checks |
| `Documentation` | Diary, explanations, technical texts, measurements and pictures |

## Game data

Use your own GameCube disc image, USA `GZLE01` or Europe `GZLP01`, revision 0.
Select The Wind Waker in the local Forge 3DS Converter and choose the ISO. Copy the resulting
`data.waker` to `sdmc:/3ds/WindWaker/data.waker` and use the program for the same region.
The European version reads English, German, French, Spanish and Italian text from the PAL disc.
The repository excludes the ISO, converted game data and save files.


## Bug reports

[Open an issue](https://github.com/EstebanPdN/wind-waker-3d/issues/new/choose) with the commit, console model, disc region, location and steps to reproduce the problem.
L + R + SELECT creates a diagnostic folder under `sdmc:/3ds/WindWaker/dumps/`. Wait for confirmation before turning off the system.
Keep the dump private. It includes game memory, screen captures and logs. Share only a short, redacted description in public.

## Credits

See [third-party credits and licenses](THIRD_PARTY.md). This independent fan project is unaffiliated with Nintendo.
