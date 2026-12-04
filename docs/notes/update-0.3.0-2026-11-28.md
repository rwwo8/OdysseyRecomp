# Update 0.3.0 (in progress, 2026-11-28)

What the reports on 0.2.9 showed (GitHub #32-#35 and comments, 57 "has problems" / 6 "won't run" store reports, the
game logs attached to them, read in the developer hub) and what was done. A council review of the plan agreed on one
goal for the stutter: no frame over 50 ms in play, whatever the cause (shaders, textures, the game), measured apart from
scene starts (behind the loading screen); and the right log in every report first.

## The launcher still attached the wrong log

- **Evidence:** of the 0.2.9 store reports with a log, most still carry `prepare.log`.
- **Cause:** 0.2.9 made the game write `OdysseyRecomp.log`, but the install still had other `.log` files
  (`cache/prepare.log`, `update/*.log`) and RecompLauncher took one of those.
- **Fix:** they are `.txt` now and old ones are removed at start (`main.c`): `OdysseyRecomp.log` is the only `.log`.

## Memory: 19.6 GB committed at the title screen (GitHub #32, 8 GB PCs, the Steam Deck)

- **Evidence:** the stats line's `ram` (private bytes) was 17-19.7 GB at the title on our PC; a Ryzen 5600G with 8 GB
  stopped with "Out of graphics memory" at 540p (#32). `ODYSSEY_MEMMAP=<s>` (new) lists the largest allocations: the
  guest's 3.27 GB, ~25 blocks of 256 MB, and seven of 1-2 GB (8.7 GB).
- **Cause 1:** every guest thread's host stack is 256 MB (guest recursion runs on it), and a thread's stack size on
  Windows is committed in full: ~6.4 GB of commit never used.
- **Fix 1:** the thread runs on a fiber whose 256 MB stack is reserved and committed as it grows
  (`plat_run_on_big_stack`, kernel.c `thread_main`). 19.6 -> 13.5 GB; the game runs at 60 fps on it.
- **Cause 2:** libraries made from pipeline binaries. Balanced order (on, off, off, on), the driver's cache empty each
  time (`__GL_SHADER_DISK_CACHE_PATH` on E: the earlier "cold" runs were warm - NVIDIA's own cache answered): 13.9-14.9
  GB with binaries, 8.1-9.6 GB without; preparation 82-83 s against 79-80 s; play the same. Off now (`ODYSSEY_PBIN=1`).

## "Can not open the game" (GitHub #33)

- Windows (RTX 3060): `FATAL: can't load extracted/odyssey_game.dll (error 193)` at Play, after any rebuild; the
  program had been started as "odysseyrecomp.exe" plus a stray character. The game code imports the runtime from
  "OdysseyRecomp.exe" by name: started under another name, Windows loads OdysseyRecomp.exe again as that import and
  refuses it (error 193; 126 with no such file). Reproduced with a renamed copy (`ODYSSEY_ANY_EXE_NAME=1`). Fix: the
  program restarts as OdysseyRecomp.exe next to it (copied there if missing), or says what to rename. Verified: the
  renamed copy restarts and plays at 60 fps. Also a UTF-8 code page manifest (install folders outside the system code
  page).
- Linux (Fedora 45, RTX 3090): `FATAL: no usable system font substitute`: none of the TrueType fonts looked for is
  installed there. Fix: Liberation / Noto Sans paths, and the Roboto every release ships as the last choice. Verified:
  the game runs with Roboto as its only font.

## Stutter: a new game's opening (GitHub #3, the cutscene reports)

- **Evidence:** a new game from a truly cold start: freezes of 406-463, 489-598 and 825-964 ms at frames 1591, 2099 and
  7154, the same in five runs. Not graphics programs (0 built or loaded in those draws) and not the cutscene list:
  three compute shaders, each compiled at its first dispatch on the render thread (nothing prepared compute shaders).
- **Fix:** the 64 compute shaders the game sets up at boot are translated and compiled on the workers then
  (`compute_hint`, exec.c). Same build: `ODYSSEY_CS_AHEAD=0` 463 / 535 / 912 ms, on: none. Four screenshots
  bit-identical.
- In play (Cap, Sand, truly cold): no hitch from shaders before the fix either; 3 and 30-38 draws left out.
- A player's 2-hour log (0.2.8): its worst moment was a scene start with 192 programs compiled. The shipped lists were
  ~95 % complete: a new tour added 603 pipelines to 9,177 and 185 programs to 3,470.

## The stage tour's crashes

- The released 0.2.9 fails the same groups at the same stages with the same call chains (SceneHeapResource full after
  several worlds; `SandWorldPyramid001Stage`; `WorldMapStage`): the warp's, not a regression.

## The world map is black (store report, RTX 4050)

- A likely cause (the world map itself was not reproduced): it draws its environment cube once when it opens (OdysseyDecomp: `requestGraphicsPresetAndCubeMapWorldMap`,
  `StageSceneStateWorldMap` opened from the Odyssey's helm, a talk). A draw into a layered target (cube, 3D, array)
  waited for its shaders only in a scene's first frames; in play it was skipped while they built, and a target drawn
  once stayed empty. Fix: such draws wait in play too (`g_draw_layered`, exec.c). `ODYSSEY_LAYERED_WAIT=0`: as before.

## No gyro through Steam Input (GitHub #35)

- Steam hides the real controllers from a game it starts (`SDL_GAMECONTROLLER_IGNORE_DEVICES`) and gives it a virtual
  pad without motion sensors. Fix (`input_steam_reveal`): the list is lifted before SDL starts; buttons and sticks still
  come only from Steam's pad (the hidden ones are never player 1 or 2, and the menus ignore them), the gyro from the
  real controller. Not tried here (no Steam Input controller with a gyro).

## Review by three independent reviewers (2026-12-02) and what it changed

Every finding was checked in the code first. Tests are named where there is one; the rest is code only.

- Binaries off: the launcher makes the device (and reads the pipeline cache) before Play, the preparation's process
  writes the file after that: never read, then written over. Now read when the preparation ends (`prep_finish`).
- The preparation's marker (`cache/precompiled`) holds the driver too; its result is saved every 30 s and at the end
  (a failed save isn't marked done); the cache file is replaced in one step; autosaves at most 5 MB a second.
- Steam: a pad is "hidden" by its own GUID (SDL reports the real controller's ids for Steam's virtual pad: the first
  version would have left no controller). Not tried with Steam.
- #34: the whole-pipeline preparation (Intel's path) had no shader keys, so it neither skipped nor recorded a bad one.
- Layered targets: cube maps have depth 1 here; targets 8 and 9 count too. OdysseyDecomp does not show that the world map
  renders its cube once: the cause of the black map is not known.
- Compute: keyed by the code itself, one build each, a dispatch can take a queued build over, no stuck entry.
- Update: the installer script is UTF-8 and leaves our job object; a renamed exe starts the newer of the two programs.
- The background ("rest") preparation is gone: never shown to help.

## #32, reproduced as far as it goes here

A job object that limits the process's memory (Sand Kingdom): the released 0.2.9 stops at boot at 12 GB and at 10 GB
("nvn: out of host memory for commands"); the new build plays at 60 fps with 8.0 / 7.8 GB. Not the reporter's message
("Out of graphics memory", first Cappy scene, a Radeon iGPU).

## Shipped lists

A new stage tour added 603 pipelines and 185 programs. Cold, Sand + Lost + Wooded: 334 links in play against 391 and
387 with the old lists (old, new, old); no shader hitch in any of the three.

## Corrections and what is still open (2026-12-02)

- The no-library comparison (`ODYSSEY_NO_GPL=1`) ran the released 0.2.9 from `build/win-release`, which has no shipped
  lists next to it ("no remembered pipelines yet"): its 19.6 s preparation and 353 draws left out are not a real
  install's. Only the opening (compute shaders, independent of the lists) compares: 0.2.9 434 / 568 / 897 ms, now none.
  The new build's preparation on that path, 4 cores: 79 s translating + 78 s whole pipelines.
- Old / new / new / old in Sand (cold): 2 / 2 / 3 / 0 hitches in play, all about 70 ms: no regression from this work.
- Found and fixed: the 55-74 ms stalls in play, about once a minute (Sand: ~1,950 and ~5,650 frames after arriving in
  most runs) were this update's own: the stats line's heap figure (HeapSummary walks every heap on the render thread,
  45-60 ms). "In 0.2.9 too" was wrong: the runs taken for old ones were this work's builds. Found with a new profiler
  mode, `ODYSSEY_SPROF=hitch[:<frame>]` (every frame over 50 ms gets where its threads were, in the log). Removed: two
  cold 240 s runs in Sand, no hitch after arriving (before: 6 runs of 9).
- Also measured and dropped: redrawing the button pictures took 133-155 ms - once, at the title (the font loading);
  the other styles take 1-3 ms. No change.
- Not reproduced here: the black world map (the normal map draws on both builds, cold), the pause background, AMD / Intel
  / Linux / Steam Deck reports. The fixes for #32, #34, #35, #27 (the cause proven with a virtual pad), #15 and the
  world map's possible cause need their reporters.

## Before the release (2026-12-04)

- **Compiler:** clang / lld 23.1.5 (MSYS2). A clean build of the program and the game code: no warnings.
- **A random crash in the first seconds** (likely the many "closed with code -1073740791" reports after 5-50 s, #1, #2,
  #6, #13, #20): a walk through the kingdoms crashed at boot in `nn::hid::GetTouchScreenState`, reading the touch
  screen's lifo at 0x7092c04400 (its ring size read as 0x9e819e10). The SDK maps hid's shared memory at a random free
  address (six boots: 723cc04000, 7055804000, 71d0604000, 7088c04000, 7207004000, 731ae04000), and QueryMemory called
  the host's own heap (`hle_alloc`, 0x7092000000-0x70a0000000) free: the mapping landed on host objects (and zeroed
  them), the host's writes landed in the lifo. Fix: that heap and the HLE functions' fake addresses are listed as
  taken (`region_reserve`, kernel.c). Verified: six boots, none mapped there, no crash; the walks below ran on it.
- **Linux sound (#15):** the queue ahead of the device is at least 60 ms on Linux (was ~20 ms: crackled for a player
  even through PulseAudio); Windows unchanged (20 ms). `ODYSSEY_AUDIO_QUEUE_MS`. Not tried on Linux here.
- **Shipped lists:** two hidden walks through all 14 kingdoms (walk, turn, then jumps, cap throws, other directions)
  added 488 pipelines (8,312 -> 8,800) and 75 programs (3,655 -> 3,730). NVIDIA, 14 kingdoms (prepared cache, warm driver cache): no shader hitch
  in play (the only frame over 150 ms in play: the game opening a tutorial video, `PlayGuideMovieHipDrop.mp4`, 182 ms,
  not reproduced on the next run). The path without pipeline libraries (AMD / Intel), cold: Lake 13 whole pipelines
  built for draws in play (157 before the new lists), Sand 2; no hitch from shaders.
