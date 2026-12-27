# Getting your files for Splat2nRecomp

Splat2nRecomp builds the PC version from **your own** copy of Splatoon 2. It never downloads the game, and nothing
from it is in this repository or its releases. Only dump a game and a console you own, and never share the files.

You need a Switch that can run homebrew (custom firmware such as Atmosphère). How to set that up is outside this
guide; the homebrew community's own guides cover it for each console model.

## What to dump

| File | Needed? | What it is |
|---|---|---|
| Splatoon 2 (the game) | yes | the base game, from the cartridge or the installed copy |
| Update 5.5.2 | yes | the last update; Splat2nRecomp only works with this version |
| Octo Expansion | optional, recommended | the DLC (it can also be added later: Options > GAME > Octo Expansion) |
| `prod.keys` + `title.keys` | yes for `.nsp` / `.xci` | your console's keys, so your PC can unpack the files |

Make sure the console has the 5.5.2 update installed first (on the Home menu, press + on Splatoon 2 > Software
Update, or start the game online once).

## Dumping the game, update and DLC (nxdumptool)

1. Put **nxdumptool** on the SD card (`/switch/nxdumptool/`) and start it from the homebrew menu.
2. Cartridge: choose the gamecard menu and dump it as an **NSP** (or XCI). Installed copy: choose the installed
   titles menu, pick Splatoon 2 and dump the **base application** as an NSP.
3. In the same menu, dump the **update** (version 5.5.2) as an NSP, and, if you have it, the **Octo Expansion**
   add-on content as an NSP.
4. Copy the files from the SD card (`/switch/nxdumptool/`) to your PC.

## Dumping your keys (Lockpick_RCM)

1. Start **Lockpick_RCM** as a payload (from Hekate or your payload launcher).
2. Choose "Dump from SysNAND". It writes `prod.keys` and `title.keys` to `/switch/` on the SD card.
3. Copy both files to your PC. Keep them private: they belong to your console.

## Or: one .nup file

A `.nup` file can hold the game, the 5.5.2 update and Octo Expansion together, and Splat2nRecomp then needs no
keys. Make it from your own dumps with the NUP tools (github.com/a55uka/nup), then give Splat2nRecomp the `.nup` as
the game.

## Then

Start `Splat2nRecomp.exe` (or install it through RecompLauncher) and point the setup to these files. They stay where
they are; Splat2nRecomp only reads them.
