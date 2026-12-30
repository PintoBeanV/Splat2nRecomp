# Splat2nRecomp patch notes

Each version's notes, newest first. The same text is the GitHub release's description (what RecompLauncher shows
for an update). Sections used, in this order, and only the ones a version changes:
Launcher, Setup, Hero Mode, Octo Expansion, Plaza and menus, Graphics, Performance, Controls, Audio, Stability,
Known issues.

## 0.7.0 (first public beta)

### Launcher
- Main menu with Continue (or Start a New Save), Save Files, Shaders and Options.
- A big note on the main menu until the shaders are built (click it to open Shaders).
- Shaders: Octo Expansion shows "not installed" without the DLC, and then counts as built.
- Save Files: every save with its Hero Mode progress, Octo Expansion map and play time.
- Options: Video, Audio, Controls and Game tabs. Settings save at once.
- Options > GAME > Problem report: one zip with the logs and settings for a bug report (no saves, game files or
  keys; your user name, PC name and save names are taken out).

### Setup
- First start walks you through it: your files, building the game on your PC, then the shaders.
- Takes `.nsp` / `.xci` with your keys, or one `.nup` file with no keys.
- Octo Expansion can be added later: Options > GAME > Octo Expansion.
- Works with RecompLauncher: everything the game makes stays in the launcher's data folder.
- RecompLauncher shows Game Settings on the game's page (display, render resolution, VSync, input delay, texture
  filtering, console mode); they are the same settings as the in-game Options menu.
- RecompLauncher setup fixed: the setup step no longer stops at once with "unknown option --game=" (beta 1 and 2),
  setup no longer stops at "Reading the game's object table" (beta 3), and Play works when the game's folder has a
  space in its path.
- The game is now built the same way on every PC. On slower PCs, setup made a slightly different build that could crash at start (beta 4).
- An update no longer compiles the whole game again (30-60 min) when the game code did not change.
- If setup can't read the game's object table, it now finishes anyway and still sorts the shaders by game mode (a little less completely).
- RecompLauncher's setup takes you back to the file that is wrong (game, update, Octo Expansion or keys) and says why.
- RecompLauncher's setup steps now say to build the shaders from the game's menu.

### Performance
- First visits are smooth on a new PC: the game ships the list of graphics pipelines it needs and makes them when it
  starts (about 10-25 seconds), instead of while you play. Level 24 on a fresh PC: 2 % slow frames instead of 93 %.
- The shader build now also makes the game's post-process, lighting and ocean shaders, so the first Plaza visit no
  longer stops for a few seconds.

### Hero Mode
- The whole story, from the tutorial to the final boss, has been played through.

### Octo Expansion
- Can be added and played; a full playthrough test is coming very soon.

### Known issues
- See [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md).
