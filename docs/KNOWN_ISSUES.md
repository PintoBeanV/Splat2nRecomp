# Known issues (version 0.7.0)

Hero Mode has been played through from start to finish. These are the problems we know of. If you hit one that is not
here, or one of these happens a lot for you, please send a problem report (Options > GAME > Problem report) with a
GitHub issue.

## Performance
- **Frame drops the first time a level loads.** Some levels (for example Hero levels 19, 24 and 26, and the World 5
  hub) run below 60 fps for a while on the first visit. Visiting again is smooth. Building all shaders first
  (Shaders in the main menu) helps a lot.
- **Short stops when something new appears** if the shaders are not all built yet. Build them first (see the
  README).

## Graphics
- **Quick black flickers** of the whole screen now and then, mostly when a level starts or ends and when pausing.
  Nothing is lost; the game carries on.
- **Garbled posters** on some walls in a World 2 mission.
- **"Sunset Octocopter ~ Dash and Jump ~"** looks very yellow and washed out.
- **One very bright effect** during the World 3 boss fight.

## Stability
- **Rare crash right after finishing a level** (seen once, after Hero level 14). A guard is in place and it has not
  happened since. If it happens to you, start the game again (that level may need playing again) and please send a
  problem report: it helps find the cause.

## Octo Expansion
- Octo Expansion can be added and played, but it **has not been played through yet**: a full test is coming very
  soon. Some stations look **too bright**, more on some runs than others.

## Not in this version
- Online play: never. Splat2nRecomp is offline only.
- Offline battles with bots, Salmon Run, the Deca Tower, mods and the level editor: not in this release.
- Linux and macOS: Windows only for now.
