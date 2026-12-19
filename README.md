# Splat2nRecomp

An unofficial static recompilation of Splatoon 2 (v5.5.2) to PC. Single-player and offline only.

**Work in progress.** Phase 0 (decompilation and analysis) is done; Phase 1 (recompiler + runtime) has started.
See PROGRESS.md for the current state.

This repository contains **no game code or assets**. You need your own legally dumped copy of the game
(base + update 5.5.2). Never use modified code online.

## Layout
- `recompiler/`: game-agnostic tools (NSO -> ELF, Ghidra scripts, AArch64 -> C lifter)
- `runtime/`: game-agnostic host runtime (not started)
- `games/splat2/`: everything specific to Splatoon 2 (lifter config, later patches and hooks)
- `tools/`: numbered pipeline scripts, run in order

## Credits
- **OpenSmash-Ultimate / ssbu-recomp** (GPL-3.0): `recompiler/extract/nso2elf.py` and `recompiler/lifter/recomp.py`
  are ported from its `tools/extract` and `tools/lifter`. The overall recompiler and runtime design follows it.
- **K0NL / B2recomp** (GPL-3.0): reference for splitting a game off the ssbu-recomp base.
- **RAMDRAGONS / BlitzPatches** (GPL-3.0) and its patch authors: function labels for 5.5.2, imported into Ghidra.
- **open-ead** (sead, agl) and the nnheaders project: library reference.
- **Kenney** (www.kenney.nl): Input Prompts 1.5 (CC0), the keyboard, mouse and gamepad icons in the options menu.
- Splat2nRecomp by Splat_Prodder.

Splatoon is a trademark of Nintendo. This project is not affiliated with or endorsed by Nintendo.

## Licence
GPL-3.0-or-later. See LICENSE. Ported files keep their original GPL notice and say where they came from.
