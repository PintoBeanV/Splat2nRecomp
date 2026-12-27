# Splat2nRecomp

An unofficial static recompilation of Splatoon 2 (v5.5.2) to PC. Single-player and offline only. Version 0.7.0 (first
public beta). What changed in each version: [CHANGELOG.md](CHANGELOG.md).

**Hero Mode is fully tested:** the whole story, from the tutorial to the final boss, has been played through on PC.
**Octo Expansion is coming very soon** (it can already be added, but it has not been played through yet).

This repository and its releases contain **no game code or assets**. You need your own legally dumped copy of the game.
Your PC turns it into the PC version during setup. Never use modified code online.

## Playing it

### What you need
- A Windows 10 or 11 PC (64-bit) with a graphics card (or built-in graphics) that supports Vulkan 1.3, and 16 GB of RAM
  (less is not tested yet). See "Tested on" below for the PC it is played on.
- Your own Switch dumps, made on your own console (step by step: [docs/DUMPING.md](docs/DUMPING.md)):
  - Splatoon 2 (the game), as an `.nsp` or `.xci` file (nxdumptool),
  - the 5.5.2 update, as an `.nsp` file,
  - Octo Expansion (optional, recommended), as an `.nsp` file,
  - your console's `prod.keys` and `title.keys` (Lockpick_RCM).
  Or a `.nup` file holding the game with the 5.5.2 update (and Octo Expansion if you have it): no keys needed.
  Or a folder with the game already extracted (`exefs` + `romfs`, with the 5.5.2 update applied).
- Free disk space for setup: about 20 GB while it runs, about 13 GB afterwards (with all shaders built).
- Time: building the game takes about 30 minutes on a recent 8-core PC (longer on fewer cores), building all shaders about 1 to 3 hours more. Both run only once.

### Tested on
So far on one PC, a laptop:
- AMD Ryzen 7 7735HS (8 cores, 16 threads) with its built-in Radeon 680M graphics (no separate graphics card),
- 32 GB RAM, Windows 11 Pro, AMD graphics driver 32.0.21037.3009.

The whole Hero Mode story was played through on it. Other PCs (NVIDIA or Intel graphics, less RAM, Windows 10) are not
tested yet: if you try one, a problem report (below) helps a lot, even when it works.

### Build the shaders first
Building all shaders takes a while (about 1 to 3 hours, once) and it is tempting to skip it. Please don't: without them
the game stops for a moment every time it shows something new (a new place, weapon or effect) while it builds that
shader. With them built it plays smoothly from the start. The setup offers it after the game is built; later it is
under Shaders in the main menu. You can leave the PC alone while it runs: it carries on where it stopped if you close it.

### Setup
**With RecompLauncher:** find Splat2nRecomp, press Install and give it your files when it asks. The launcher keeps
everything the game makes in its own data folder (`Splat2nRecomp.exe --data=<folder>`) and backs up your saves.

**By hand:**
1. Unzip the release anywhere you like (a folder you can write to, not Program Files).
2. Start `Splat2nRecomp.exe`. The first time, it opens the setup:
   - **Your files**: point it to the files above. They stay where they are and are never uploaded anywhere.
   - **Build the game**: your PC unpacks your game, checks it is version 5.5.2, translates the game code to C and
     compiles it. You can use your PC meanwhile. If you close the window, the next start continues where it stopped.
   - **Shaders**: builds the graphics shaders ahead of time, so the game does not stutter the first time it shows
     something. Strongly recommended (see above); you can also play right away and let it build in the background.
3. Then the main menu opens: Continue, Save Files, Shaders, Options.

Everything made from your game stays inside the Splat2nRecomp folder (or RecompLauncher's data folder).

**Adding Octo Expansion later:** Options > GAME > Octo Expansion > "Add your DLC file...". Only the DLC is unpacked;
nothing is compiled again.

### Something went wrong?
First check [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md). If it is not there:
Options > GAME > Problem report > "Make a report zip". It collects the logs and settings (no saves, no game files, no
keys; your user name, PC name and save names are taken out) and opens its folder. Open a GitHub issue, describe what
happened and attach the zip. It is plain text inside if you want to read it first.

## Building it yourself (developers)
- `recompiler/`: game-agnostic tools (NSO -> ELF, AArch64 -> C lifter, compile and link steps)
- `runtime/`: game-agnostic host runtime (Switch services, NVN on Vulkan, input, audio)
- `games/splat2/`: everything specific to Splatoon 2 (lifter config, patches, the launcher screens)
- `prepare/`: the setup step a player's PC runs (`splat2nrecomp_prepare.py`) and the problem report (`problem_report.py`)
- `tools/`: `11_link_boot.ps1` builds and links the game from a dump (`16`/`17` fetch and build the graphics libraries first),
  `33` builds the shader helper, `59` the `Splat2nRecomp.exe` starter, `45`/`51`/`52` are used by the setup step,
  `87_release_pack.ps1` makes a release from an allowlist and `88_release_check.ps1` checks it.

## Credits
- **OpenSmash-Ultimate / ssbu-recomp** (GPL-3.0): `recompiler/extract/nso2elf.py` and `recompiler/lifter/recomp.py`
  are ported from its `tools/extract` and `tools/lifter`. The overall recompiler and runtime design follows it.
- **K0NL / B2recomp** (GPL-3.0): reference for splitting a game off the ssbu-recomp base.
- **RAMDRAGONS / BlitzPatches** (GPL-3.0) and its patch authors: function labels for 5.5.2, imported into Ghidra.
- **open-ead** (sead, agl) and the nnheaders project: library reference.
- **Ryujinx** (MIT): its shader translator runs as the shader helper (`build/splat2/bin/shader_helper`).
- **Kenney** (www.kenney.nl): Input Prompts 1.5 (CC0), the keyboard, mouse and gamepad icons.
- **a55uka / nup** (MIT): the NUP file format spec; `recompiler/extract/nup.py` is our own reader written from it.
- **RecompLauncher**: installing, updating and save backups for players.
- Bundled in a release, each under its own licence (the licence files are next to them):
  LLVM / clang (Apache-2.0 with LLVM exception), hactool by SciresM (ISC), Python (PSF licence),
  oead by leoetlino (GPL-2.0-or-later), python-lz4 (BSD), python-zstandard (BSD), SDL3 (zlib), glslang (BSD/Apache-2.0),
  Dear ImGui (MIT).
- Splat2nRecomp by Splat_Prodder (Recompster on GitHub).
- Written together with **Claude** (Anthropic's AI, via Claude Code): much of the recompiler, runtime, launcher and
  tools code was written by Claude under Splat_Prodder's direction and testing. Commits it helped with carry a
  `Co-Authored-By: Claude` line.

Splatoon is a trademark of Nintendo. This project is not affiliated with or endorsed by Nintendo.

## Licence
GPL-3.0-or-later. See LICENSE. Ported files keep their original GPL notice and say where they came from.
