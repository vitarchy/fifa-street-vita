# Third-party code

The port's own code is under the GNU General Public License, version 3 ([LICENSE](LICENSE)).
It includes, links or was adapted from the pieces below, which keep their own licences.

**Additional permission** (GPL-3.0, section 7): you may combine this port with the code translated
from FIFA Street's executable and with Sony's `libshacccg.suprx`, and distribute the result, without
the GPL applying to those two. The source of everything else has to be there, as it is here.

## In this repository

| Path | What | Origin | Licence |
|---|---|---|---|
| `vita/ext/` | The recompiled program's runtime: the Xbox kernel, memory, threads and graphics chip | [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz and contributors, as [DestroyAllHumans2-Vita](https://github.com/arielxflores/DestroyAllHumans2-Vita) changed it for the Vita, with this port's changes | MIT ([LICENSE](vita/ext/LICENSE)); the files listed in [NOTICE](vita/ext/NOTICE) come from [xemu](https://github.com/xemu-project/xemu), LGPL-2.1-or-later |
| `vita/inc/`, `vita/tools/clang-gen-cc.sh`, and in `vita/src/`: `log.c`, `main.c`, `mixer.c`, `sound.c`, `input.c` and the `vita_*` files | Registers and arithmetic of the translated code, start-up, threads, sound, log | adapted from DestroyAllHumans2-Vita by arielxflores; each file says so | MIT |
| `pc/`, `vita/src/manual.c`, `vita/src/host.c` | The desktop host used for testing | xboxrecomp's new-game template | MIT |
| `vitagl/vitagl-fifastreet.patch` | Changes to vitaGL: DestroyAllHumans2-Vita's and this port's | on [vitaGL](https://github.com/Rinnegatamante/vitaGL) by Rinnegatamante, commit in `vitagl/BASE` | LGPL-3.0 |
| `patches/xboxrecomp.patch` | Two fixes for the desktop build | own work, on xboxrecomp's code | MIT |
| `vita/src/vita_font.h` | Letters of the start-up messages, as a bitmap | [DejaVu Sans](https://dejavu-fonts.github.io/) | Bitstream Vera / DejaVu licence |

The profiler that looks at where each thread is (`vita/src/vita_pc.c`, off unless asked for) follows an
idea of [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) (MIT).

## street-nx

[street-nx](https://github.com/xsaja/street-nx) (GPL-3.0) is a port of this same game to the
Switch. **None of its code is here**, but its technical notes and its list of addresses (American
edition) helped to find the same functions in the European executable. It is the reason this port is
under the GPL too. Thank you.

## Fetched and linked at build time (not in this repository)

| Component | Use | Licence |
|---|---|---|
| [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) at `e71693b` | Recompiler (translates the player's own executable) | MIT |
| [vitaGL](https://github.com/Rinnegatamante/vitaGL) at `a85cb8d`, with the patch above | OpenGL on the Vita's GPU (linked) | LGPL-3.0 |
| [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) | Shader compilation on the console (linked) | LGPL-3.0 |
| [SceShaccCgExt](https://github.com/bythos14/SceShaccCgExt) | Extensions to Sony's shader compiler (linked) | LGPL-2.1 |
| [math-neon](https://github.com/Rinnegatamante/math-neon), Lachlan Tychsen-Smith | NEON maths for vitaGL (linked) | MIT |
| [taiHEN](https://github.com/yifanlu/taiHEN) stubs | (linked) | MIT |
| [VitaSDK](https://vitasdk.org) toolchain and newlib | Compiler, C library, system stubs | GPL toolchain (not linked); newlib and stubs under permissive licences |
| `libshacccg.suprx` | Sony's shader compiler, loaded at run time from the player's own console | not distributed |

**LGPL note.** The LGPL pieces are linked statically into `eboot.bin`. This repository holds the
complete source of the port plus `scripts/build.sh`, so the VPK can be rebuilt with modified
versions of those libraries.

## Not part of the port

- The game. FIFA Street and all its files are © Electronic Arts. The port reads them from the
  player's own copy; nothing of the disc is in this repository. The code translated from the game's
  executable is generated on the builder's machine and is never committed. `vita/pgo/` holds counts
  of how often each translated function runs, without any of its code.
- The optional HD texture pack is a separate download. The tools that made it (`tools/hd.py`,
  `kits.py`, `padart.py`...) used [Real-ESRGAN ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan)
  (BSD-3-Clause).
- The LiveArea pictures (`profile/vita/`) show FIFA Street artwork, © Electronic Arts.
