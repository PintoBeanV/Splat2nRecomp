# Splat2nRecomp

An unofficial static recompilation of Splatoon 2 (v5.5.2) to PC. Single-player and offline only.

This repository and its releases contain **no game code or assets**. You need your own legally dumped copy of the game.
Your PC turns it into the PC version during setup. Never use modified code online.

## Playing it

### What you need
- A Windows 10 or 11 PC (64-bit) with a graphics card that supports Vulkan.
- Your own Switch dumps, made on your own console:
  - Splatoon 2 (the game), as an `.nsp` or `.xci` file (nxdumptool),
  - the 5.5.2 update, as an `.nsp` file,
  - Octo Expansion (optional, recommended), as an `.nsp` file,
  - your console's `prod.keys` and `title.keys` (Lockpick_RCM).
  Or, instead of the files above, a folder with the game already extracted (`exefs` + `romfs`, with the 5.5.2 update applied).
- Free disk space for setup: about 20 GB while it runs, about 13 GB afterwards (with all shaders built).
- Time: building the game takes about 30 minutes on a recent 8-core PC (longer on fewer cores), building all shaders about 1 to 3 hours more. Both run only once.

### Setup
1. Unzip the release anywhere you like (a folder you can write to, not Program Files).
2. Start `Splat2nRecomp.exe`. The first time, it opens the setup:
   - **Your files**: point it to the files above. They stay where they are and are never uploaded anywhere.
   - **Build the game**: your PC unpacks your game, checks it is version 5.5.2, translates the game code to C and
     compiles it. You can use your PC meanwhile. If you close the window, the next start continues where it stopped.
   - **Shaders**: builds the graphics shaders ahead of time, so the game does not stutter the first time it shows
     something. Recommended; you can also play right away and let it build in the background.
3. Then the main menu opens: Continue, Save Files, Shaders, Options.

Everything made from your game stays inside the Splat2nRecomp folder.

## Building it yourself (developers)
- `recompiler/`: game-agnostic tools (NSO -> ELF, AArch64 -> C lifter, compile and link steps)
- `runtime/`: game-agnostic host runtime (Switch services, NVN on Vulkan, input, audio)
- `games/splat2/`: everything specific to Splatoon 2 (lifter config, patches, the launcher screens)
- `prepare/`: the setup step a player's PC runs (`splat2nrecomp_prepare.py`)
- `tools/`: numbered scripts. `tools/87_release_pack.ps1` makes a release from an allowlist; `tools/88_release_check.ps1` checks it.

## Credits
- **OpenSmash-Ultimate / ssbu-recomp** (GPL-3.0): `recompiler/extract/nso2elf.py` and `recompiler/lifter/recomp.py`
  are ported from its `tools/extract` and `tools/lifter`. The overall recompiler and runtime design follows it.
- **K0NL / B2recomp** (GPL-3.0): reference for splitting a game off the ssbu-recomp base.
- **RAMDRAGONS / BlitzPatches** (GPL-3.0) and its patch authors: function labels for 5.5.2, imported into Ghidra.
- **open-ead** (sead, agl) and the nnheaders project: library reference.
- **Ryujinx** (MIT): its shader translator runs as the shader helper (`build/splat2/bin/shader_helper`).
- **Kenney** (www.kenney.nl): Input Prompts 1.5 (CC0), the keyboard, mouse and gamepad icons.
- Bundled in a release, each under its own licence (the licence files are next to them):
  LLVM / clang (Apache-2.0 with LLVM exception), hactool by SciresM (ISC), Python (PSF licence),
  oead by leoetlino (GPL-2.0-or-later), python-lz4 (BSD), SDL3 (zlib), glslang (BSD/Apache-2.0), Dear ImGui (MIT).
- Splat2nRecomp by Splat_Prodder.

Splatoon is a trademark of Nintendo. This project is not affiliated with or endorsed by Nintendo.

## Licence
GPL-3.0-or-later. See LICENSE. Ported files keep their original GPL notice and say where they came from.
