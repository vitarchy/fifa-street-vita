# FIFA Street for PS Vita (native recompilation)

A native PS Vita port of the first **FIFA Street** (2005), made by statically
recompiling the original **Xbox** version to ARM with
[xboxrecomp](https://github.com/sp00nznet/xboxrecomp). It is not an emulator: the
game's code runs natively on the Vita, with its graphics, sound, movies and saves
rebuilt for the console.

> **You need your own copy of the game.** This repository contains no game file,
> no executable from the disc and no recompiled game code. The VPK on the
> Releases page holds the port, with the game's code translated to ARM, but no
> file of the game: it reads everything else from your own copy and does nothing
> without it.

## Features

- **Targets 60 fps**, with the picture capped at 60. How close each venue gets is in
  [Performance](#performance), measured on a real Vita.
- **Native resolution, 960x544**, with 2x multisampling (MSAA).
- Music, sound effects, movies and the match commentary, in English, French or German
  (the disc's three: there is no Spanish commentary).
- **English, French, German and Spanish**, chosen on the first start or in OPTIONS → SELECT
  LANGUAGE. The first three are the disc's own. The Spanish texts are this port's: the
  Xbox disc has none, so they were translated again, with the names of the modes and
  menus taken from pictures of the game's Spanish edition.
- Saves, kept on the memory card, the same ones in every language.
- **HD texture pack, optional but highly recommended** (separate download, see below): venues, balls, kits,
  scoreboard and menus upscaled with AI. The players' faces are the game's own.
- **The Vita's buttons** in the menus, the scoreboard, the loading screens and the controls screen, with or
  without the pack.
- **All 10 venues**, and an option that unlocks everything from the start.

## What you need

- A PS Vita with HENkaku / Ensō and
  [VitaShell](https://github.com/TheOfficialFloW/VitaShell) (the file manager every
  hacked Vita has). It should run on a PS TV too, but nobody has tried it yet.
- **`libshacccg.suprx`**, the Vita's shader compiler, in `ur0:data/` (or
  `ur0:data/external/`). Every vitaGL port needs it, so if you have played other
  ports you most likely have it already. If not, get it from your own console with
  [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D) (install it, run it
  once, done).
- **Your own copy of FIFA Street for the original Xbox, European version** (English,
  French, German). Other regions and the PS2 and GameCube versions do not work: the
  port checks the game's executable at start-up and tells you if yours is a different
  one.
- **About 1.9 GB free** on `ux0:` for the whole game and the HD texture pack, or 1.1 GB
  without the French and German commentary (see [Getting the files](#getting-the-files)).
  The files go on `ux0:`; `uma0:` and `imc0:` are not looked at.
- **For the best speed:** the processor at **500 MHz**, with an overclocking plugin,
  and **CapUnlocker**, which gives the game the Vita's fourth core. The game works
  without them, but slower: every figure below was measured with both.

### Getting the files

The port reads the files of the disc, not the disc image. On a computer, take them out
of your own dump with [extract-xiso](https://github.com/XboxDev/extract-xiso):

```
extract-xiso "FIFA Street.iso"
```

You get a folder with **`default.xbe`** and a **`data`** folder (1.7 GB). Those two are
all the port needs.

To save space, two files of `data/audio` can stay out: `pbpdat_f.big` and `pbpdat_d.big`,
the French and German commentary (about 780 MB together). Without them the commentary is
in English, whatever the language of the texts. With the Spanish texts it always is: the
game has no Spanish one.

## Installation

1. **Install the port.** Download `fifa-street-vita-1.1.1.vpk` from the
   [Releases](../../releases) page, copy it to the Vita (in VitaShell, **SELECT**
   starts USB or FTP transfer) and open it in VitaShell to install it.
2. **Copy the game's files** to **`ux0:data/fifastreet/`** (create the folder if it is
   not there): `default.xbe` and the whole `data` folder.
3. **Start the game** from its bubble. The first time it asks for the language.

The first time each venue is shown the port prepares some graphics and keeps them, so
the game can hitch a little the first time only.

### HD texture pack (optional)

Highly recommended: the game looks much better with it, and the speed in
[Performance](#performance) was measured with it.

A separate download, `fifa-street-vita-hd-textures-1.0.zip`. It is not kept in this
repository: the link and its SHA-256 are in the notes of each release. It is also the one for
1.1: if you have it, there is nothing to download again.

1. Copy the zip to the Vita and open it in VitaShell.
2. Copy the **`fifastreet`** folder inside it, go to **`ux0:data/`** and paste. It merges
   with yours; nothing is overwritten.

It adds two files, `hd.pak` and `hd.lst` (170 MB), and they go together. Delete them to
play without the pack.

Without it the game runs the same and the pictures are its own, with the Vita's buttons in place
of the Xbox pad's (since 1.1).

When everything is in place, `ux0:data/fifastreet/` looks like this:

```
ux0:data/fifastreet/
├── default.xbe       from your disc
├── data/             from your disc
├── hd.pak, hd.lst    the HD texture pack (optional)
├── env.txt           options (optional)
├── language.txt      the language you chose
├── UDATA/, TDATA/    your saves
└── boot.log          the log of the last run
```

### If something goes wrong

| What you see | What to do |
|---|---|
| "default.xbe is missing" | Copy it to `ux0:data/fifastreet/`, not to a folder inside it |
| "The game's data folder is missing" | Copy the whole `data` folder of your disc next to `default.xbe` |
| "This default.xbe is not the one of FIFA Street for Xbox, European version" | Your copy is of another region or has a modified executable |
| "libshacccg.suprx is not installed" | Get it with ShaRKBR33D (see What you need) |
| Slower than the table below | Check that the processor runs at 500 MHz and that CapUnlocker is installed |
| A line of `env.txt` does nothing | Check that the file is not called `env.txt.txt`, and that the line is written as in [Options](#options) |
| It closes or stops with all of the above right | Copy the `data` folder again: a copy cut short leaves files missing or incomplete |

## Controls

| Vita | With the ball | Without the ball |
|---|---|---|
| Left stick | Move | Move |
| Right stick | Trick stick | |
| Cross | Low pass | Switch player |
| Circle | Shoot | Tackle |
| Square | High pass | Slide tackle |
| Triangle | Random trick | Intercept |
| L | Trick shift | Beat block |
| R | Sprint | Sprint |
| D-pad | Taunt | |
| START / SELECT | Pause / Replay | Pause / Replay |

The same table is in the game, in OPTIONS → GAMEPLAY → CONTROLS. The Xbox pad's White and
Black buttons are on the left and right halves of the rear touch pad.

## Performance

One whole match in each venue, on a PCH-1000 at **500 MHz** with **CapUnlocker** and the
HD texture pack, capped at 60 fps. The buttons were pressed by a script, not a person.
"On time" is the share of frames that were ready for their 1/60 of a second.

| Venue | Frames on time | Average fps | Slowest 5 seconds |
|---|---|---|---|
| Barcelona | 99.7 % | 59.8 | 57 fps |
| Berlin | 99.6 % | 59.7 | 57 fps |
| Marseille | 99.5 % | 59.7 | 55 fps |
| Nigeria | 99.1 % | 59.4 | 54 fps |
| Dyckman, New York | 98.8 % | 59.2 | 53 fps |
| Mexico | 98.6 % | 59.1 | 56 fps |
| Trainyard | 98.4 % | 59.0 | 53 fps |
| Rome | 97.1 % | 58.3 | 54 fps |
| Rio, Brazil | 96.7 % | 58.0 | 48 fps |
| Amsterdam | 94.6 % | 56.9 | 46 fps |

After the first 20 seconds of each match. Counting everything, 98 % of the frames were on time.
It is one match per venue, and no two matches are the same: expect a few points up or down.

The table was measured the day before the release. The released build draws the players'
shadows in more situations, and the three venues measured again with it came out about one
point lower: Marseille 98.5 %, Barcelona 98.6 %, Nigeria 98.6 %.

The first seconds of a match are the hardest, while its textures load. Most of the slower
moments come from many players on the screen at once.

## Options

Lines of a text file, `ux0:data/fifastreet/env.txt`. The game reads it at start-up.

| Line | Effect |
|---|---|
| `FIFS_UNLOCK=1` | Every venue, kit, tournament and player, with the game's own switches |

## Known issues

- Not a steady 60 fps everywhere: see [Performance](#performance).
- There is no online mode; the original game has none either.
- One player only.
- The STREET TRAINING movie shows an Xbox pad, with or without the HD pack: it is
  recorded that way on the disc. See
  [Controls](#controls) for the Vita's buttons.
- The Spanish texts were made with the help of an AI and checked on the console, but not
  every line of the game has been seen: if one reads wrong, please say so.
- To change the language, use OPTIONS → SELECT LANGUAGE and answer YES when the game asks
  to keep the changes: the language is kept with your save too.
- Saves made on a real Xbox have not been tried.
- Only the European version works.

## Reporting a bug

Please attach **`ux0:data/fifastreet/boot.log`** and say which venue, teams and mode you
were playing and what you were doing.

## How it works

- The game's x86 executable is translated ahead of time to C by xboxrecomp (13,667
  functions), prepared for the Vita by `vita/tools/postgen.py` and compiled with clang,
  link-time optimisation and a profile taken from real matches.
- The Xbox's system calls, sound and controllers are reimplemented in `vita/src/` and
  `vita/ext/`.
- The commands for the Xbox's graphics chip (NV2A) are read as the game writes them and
  drawn with [vitaGL](https://github.com/Rinnegatamante/vitaGL). Its vertex and pixel
  programs become shaders for the Vita.
- The work is split across the cores: the game, the graphics chip's commands, and the
  drawing calls with the sound.
- The busiest functions of the game's engine and of the Xbox's Direct3D were written
  again with NEON (`vita/src/native.c`, `vita/src/d3d.c`). `tools/tests` checks that
  each one leaves the same bytes in memory as the original.

## Building from source

You need Linux (or WSL), `git`, `cmake`, `ninja`, `make`, `python3` with `capstone`,
`clang` and `lld` 23 or newer (the profile in `vita/pgo` was written by LLVM 23 and an
older clang cannot read it; the script checks), and [VitaSDK](https://vitasdk.org) with
`vdpm vitaShaRK math-neon SceShaccCgExt taihen`. Then:

```sh
export VITASDK=/usr/local/vitasdk      # where VitaSDK is installed
scripts/build.sh /path/to/the/folder/with/default.xbe
```

The script checks `default.xbe`, fetches xboxrecomp and vitaGL at pinned commits, applies
the patches of this repository, translates the executable and builds
`build/fifastreet.vpk`.

The generated code is a translation of the commercial game: it stays in `build/` and
must not be shared.

## Made with AI

Said plainly, so nobody has to guess:

- **The port's code was written with the help of an AI assistant** (Anthropic's Claude):
  the code of this repository, the tools and most of the debugging on the console. A
  person decided what to do, played it on a real Vita and judged the results.
- **The optional HD texture pack was made with AI upscaling models** (Real-ESRGAN
  ncnn-vulkan with realesr-animevideov3, 4xLSDIRCompactC3 and 4xNomos8kSC).
- **The Spanish texts** were translated with the same assistant.
- The game itself is EA's own code, translated to ARM by xboxrecomp, with the few
  functions above written again.

## Credits and licences

- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz and contributors (MIT):
  the recompiler and runtime.
- [DestroyAllHumans2-Vita](https://github.com/arielxflores/DestroyAllHumans2-Vita) by
  arielxflores (MIT): another Xbox game recompiled for the Vita, and the base of this
  port's Vita side. This port would not exist without it.
- [street-nx](https://github.com/xsaja/street-nx) by xsaja (GPL-3.0): the Switch port of
  this same game, whose notes helped to find our way around it.
- [vitaGL](https://github.com/Rinnegatamante/vitaGL) and
  [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) by Rinnegatamante (LGPL-3.0),
  [math-neon](https://github.com/Rinnegatamante/math-neon) (MIT),
  [SceShaccCgExt](https://github.com/bythos14/SceShaccCgExt) (LGPL-2.1).
- [xemu](https://github.com/xemu-project/xemu) (LGPL-2.1-or-later), by way of xboxrecomp.
- [VitaSDK](https://vitasdk.org), [VitaShell](https://github.com/TheOfficialFloW/VitaShell)
  and [vitacompanion](https://github.com/devnoname120/vitacompanion), used during
  development.

Details: [THIRD_PARTY.md](THIRD_PARTY.md); licence texts: [LICENSES/](LICENSES/). The
port's own code is under the **GNU GPL, version 3** ([LICENSE](LICENSE)): if you publish
something made with it, publish its source too.

FIFA Street is a trademark of its owners. This project is not affiliated with or endorsed
by Electronic Arts, FIFA, Microsoft or Sony.
