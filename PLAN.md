# Plan and findings

## Dump (2026-10-11)
`~/Hermes/Wii U ROM`: decrypted (loadiine layout), base + update v208 (1.5.0) + DLC v80.
`U-King.rpx` (update) = 23.3 MB.

## Probe 1: WWHD recompiler on U-King.rpx (unmodified)
| | |
|---|---|
| functions discovered | 203,444 |
| generated C | 304 files, ~690 MB |
| unhandled instructions | 53, all `op=0` words (data or padding in .text, e.g. 0x0421211C) |
| function imports | 437 used; ~310 already implemented by WWHD runtime, ~127 missing |
| test compile | `code_100.c` compiles cleanly with Apple clang -O1 in ~2.5 s |

The CPU side is essentially solved by the existing translator. The work is in the runtime.

### Missing imports by area (see build/missing_imports.txt)
- **gx2 (25), the hard part:** compute shaders (`GX2SetComputeShader`), stream-out / transform
  feedback (`GX2SetStreamOut*`; Metal has no transform feedback, so emulate by having the vertex
  function write to a buffer), occlusion queries + conditional render (`GX2Query*`), display-list
  copy/patch, depth->texture conversion, misc state regs.
- **coreinit (31):** semaphores, fast mutexes, `__tls_get_addr` (TLS!), allocator API, FS
  write ops (saves), overlay arena, MCP.
- **h264 (13):** cutscene/movie decode, so use VideoToolbox.
- **nn_nfp (19):** amiibo: dump files from Settings > Controls (2026-11-27).
- **nn_aoc (7):** DLC mounting, needed to load the `[DLC]` content.
- **zlib125 (6):** link real zlib.
- **vpad gyro (6), snd_core (5), nn_boss (8), sysapp, padscore:** small and mostly stubs.

## Roadmap
1. **Fork the runtime.** Copy WWHD `runtime/` + CMake into this repo, make the guest ABI
   game-agnostic (strip WWHD-only hooks, `wwhd_*` names), point the loader at U-King.rpx/RPLs and
   BotW content paths (base + update overlay + DLC).
2. **Build everything.** Compile all 304 files plus the runtime with stubs for every missing import
   (log on first call). `brew install cmake ninja sdl3 glslang` first.
3. **Boot to the first GX2 frame.** Implement coreinit gaps (TLS, semaphores, mutexes) as they're
   hit. Name functions with zeldaret/botw (Switch decomp: match by strings/RTTI/call shape, not
   bytes) so crash logs are readable.
4. **Graphics bring-up.** Add GX2-level tracing to *both* Cemu and our runtime and diff frame by
   frame. Do occlusion queries, compute, then stream-out. Treat Cemu's BotW graphic packs as the quirk list.
5. **Gameplay.** Get Great Plateau playable, then movies (h264), saves, DLC, audio polish.
6. **Ports and mods.** Resolution, 60 fps (FPS++ logic: physics is tied to frame time), mouse/keyboard, gyro.

## Progress log
### 2026-10-11: boots to the title screen
Forked the WWHD runtime into this repo (upstream commit in UPSTREAM_WWHD). Changes:
- `core.cpp`: dispatch table 16 to 36 MiB (U-King .text ends at 04347C2C); TLS template from
  SHF_RPL_TLS sections + `__tls_get_addr`.
- `main.cpp` / `hle/fs.cpp`: loads U-King.rpx; `--game` (update), `--base` (base game, content/meta
  fallback), `--aoc` (DLC at /vol/aoc<id>).
- `threads.cpp`: OSFastMutex_*, OSSemaphore, OSPeekMessage.
- `hle/coreinit_mem.cpp`: OSGetMemBound, overlay arena (A0000000).
- `gx2/gx2_core.cpp`: GX2DrawIndexedEx2 (base instance ignored, logged).
- `wwhd_unlinked.cpp` (tools/wwhd_stubs.py): 172 WWHD-only hook symbols, which stop the game if called.

Result: all game threads start (Havok, ActorCreate, Resource*, audio over CoreAudio), Metal presents
at 60 fps, and the title shows "(A) Start" on a black background (logo / 3D scene missing).
Run: `tools/run.sh [seconds] [log]`; screenshots: `WWHD_TEST_SCREENSHOT=600,1500 WWHD_SCREENSHOT_DIR=build/shots`.

Open from the logs: GX2SetStencilMaskReg / SetTargetChannelMasksReg / SetAlphaToMaskReg,
GX2SetGPUFence, GX2SetEventCallback, nn_aoc (DLC list), nn_nfp (amiibo), OSGetThreadAffinity, gyro, AX aux.
- Later the same day: with a Switch Pro controller over Bluetooth, A at the title starts a new game.
  The "Nintendo presents" intro plays, then the Shrine of Resurrection with Zelda's voice, and **Link
  renders**. About 290 draws/frame. Missing: music/SFX (only voice plays), plus the base-instance /
  query / depth-only GX2 calls above.

### 2026-10-27: dynamic resolution (Metal)
Ported from ZeldaWWHDRecomp d454eda + 8c8c383 (`runtime/src/dynres*`, test `dynres_test`). Settings >
Graphics > Dynamic resolution: Off (default), Down to 75%, Down to 50%. Every half second the busy share
(the per-frame GPU busy time metal_main.mm already measures) and the frame rate against the game's 30/60
target decide: GPU-bound (missing the rate, busy > 90 %) steps one level down (1, 7/8, 3/4, 5/8, 1/2),
room at the next level (< 80 % predicted) for two windows and the hold (2 s, doubling to 32 s after an
undone step) steps up. BotW differences from upstream: only the targets our rules scale with the internal
resolution take the factor (plus depth buffers matched to them, `Surface::dynMatched`, so colour and
depth keep one size), never below 1x (at 1x the setting does nothing; at 1.5x the floor is 1.125x);
shadow cascades, linear/readback targets and unscaled data targets keep their size. A change rescales
every surface at once (as an internal resolution change does); each keeps its last two textures, so a
step back reuses them. Pack shaders keep `$width/$height` of the full internal resolution (their
texel-step offsets keep the same screen-space size). The layout uses the full-resolution size; a lowered
picture is always presented filtered. Logs: `[dynres]` per change, `[gfx]` report line every 300 frames;
`WWHD_DYNRES_MIN`, `WWHD_DYNRES_TEST_AT=f:factor`, `WWHD_DYNRES_TEST_BUDGET=f:ms`, `WWHD_DYNRES_LOG_FRAMES=1`.
**UNTESTED** in game: Hateno/Kakariko at 2x, frame time, CPU %, hitch at a change, memory.

### 2026-11-04: 30 fps at real-time speed (issue #1), PR #2 merged
vasist15-source/BOTWRecomp#2 (shpodg) merged as 83c1a91: a host frame limiter at GX2SwapScanBuffers
now also caps 30 fps (`fps_limiter.h`), so the frame-locked game can't run above 1x when its own vsync
fence lets frames through early (an Oct 20 log showed 40-53 swaps/s at 30 fps; the fence leak itself
is not found, b0d39a2's grid moves are a suspect). Also from the PR: 90/120 fps, VFR-scaled
menu/map/audio clocks and FPS++-derived translator patches (`tools/botw_fps_patches.py`, applied as C
text in `probe_recomp.py`, so those functions are kept out of crlive/leaflocal via
`Recompiler.plain_funcs`), per-cutscene caps, three-axis motion, ADPCM/JPEG/FPSCR.NI fixes, Stasis
picking read back at DrawDone. The PR's limiter paced from each actual release, so the sleep's
oversleep added up (60 fps 56-58, 30 fps 29.4 swaps/s); it now keeps a fixed schedule and only resets
it after a late frame (60 fps 59.7-60.0, 30 fps 30.0). Play-tested: 30 fps at normal speed.
CPU % not measured yet.

### 2026-11-04: Liquid Glass settings menu and performance HUD (Metal)
The Cmd+, / F1 overlay is restyled as a macOS window: no title bar, close button top left, a sidebar
with icon tiles in place of the tab bar, a large page title and grouped cards (`heading()` opens
them), switches instead of checkboxes, capsule segments instead of radio buttons, SF Pro. The Saves
page is gone (save states and crash recovery stay in the menu bar and on F2-F5 / Shift+F1-F5);
Screenshots moved to Display. On Metal, `overlay::glass_panels()` lists the root windows on glass and
`display.mm` draws them: the composed picture at a quarter of the target's size, blurred in two
passes, then a rounded panel per window (rim light, edge refraction, shadow) just before that window's
draw list; only while overlay windows show. Vulkan keeps dense backgrounds. Play-tested (menu opened
three times, 60.0 swaps/s, GPU busy 10-13 ms/frame); the blur's own cost is not A/B measured yet.

### 2026-11-04: MetalFX upscaling, frame generation, Metal 4 residency and compiler (Metal)
Settings > Graphics > MetalFX, both off by default (saved as `metalfxUpscale` / `metalfxFrameGen`;
`WWHD_METALFX_UPSCALE`, `WWHD_METALFX_FRAMEGEN`, `WWHD_METALFX_LOG=1`). `gfx/metalfx.mm`, called by
`present_screens`:
- Upscaling: MetalFX's spatial scaler takes the TV scan image to the size of its box in the window when
  the box is larger (in place of the Picture scaling filter); made again on a size change (resize,
  dynamic resolution step). macOS 13+.
- Frame generation: one picture between each pair of game frames, presented first; the frame's own
  picture follows `afterMinimumDuration` half a game frame later (30 -> 60, 60 -> 120 on 120 Hz, +half a
  frame of latency). Only while game frame time >= 1.8 refreshes with vsync. Motion is estimated on the
  GPU (luma pyramid 1/4..1/32, coarse-to-fine block matching, sub-pixel, 3x3 median); the halfway picture
  samples both pictures half a vector away and leans to the newer one where they disagree. Standalone
  check on moving test pictures (scratch test, not in the tree): motion exact at the centre, still HUD box 0,
  halfway picture matches t=0.5 (mean error 6 vs 32 for either real picture), clean under Metal API and
  shader validation. MetalFX's own `MTLFXFrameInterpolator` is wired up behind
  `WWHD_METALFX_INTERPOLATOR=1` but does not interpolate with estimated motion and a constant depth: on the
  same pictures (macOS 27; any constant depth, reversed or not, any motion scale, camera matrices, own
  history) it puts out the current picture. A nil depth texture fails MetalFX validation; on macOS 27
  `contentWidth/Height` must be set or the whole picture is copied.
- Metal 4 on the existing queue (the full MTL4 command model was decided against: no hazard tracking):
  guest memory buffers in an `MTLResidencySet` on the main and probe queues (macOS 15+,
  `WWHD_RESIDENCY_SET=0` off); MSL libraries built by an `MTL4Compiler` (macOS 26+, `WWHD_MTL4_COMPILER=0`
  off; a library it fails on is retried with the device). Pipelines are still made by the device.
Play-tested (user, 2026-11-04): upscaling, frame generation and the Metal 4 changes all work. Not measured
yet: GPU cost, CPU % / heat with frame generation on vs off, shader compile times with MTL4Compiler.

### 2026-11-06: save states taken out of the menus
The Save States menu in the menu bar and its shortcuts (Cmd+1-5 / Cmd+Shift+1-5, F2-F5 / Shift+F1-F5)
are gone, so F2-F5 can be bound in Controls; crash recovery lost its switch with it
(`WWHD_CRASH_RECOVERY=1` still turns it on). Why: a full state loads into the running game only while
every guest thread is still parked where it was saved, because a thread's native call stack can't be
rebuilt. Play test: saving and loading on the spot works (Great Plateau, Kakariko), but from Kakariko
a slot saved earlier elsewhere was refused every time (a thread from the save had exited, a
WorkerMgr worker waited on another object). Making it work anywhere needs resumable recompiled
functions (a check at every non-leaf call), decided against for that per-call cost. The engine stays
for scripted runs (`tools/bench/run_bench.py` loads a state with `WWHD_STATE_LOAD_AT`); this change
touches no per-frame or per-call code.

### 2026-11-06: the release kit links with older SDKs again (issue #4)
0.1.7's installer stopped at "Linking the game" for players whose Command Line Tools have an SDK older
than macOS 26 (reported on macOS 15.8.2, M1 Air): `MTL4CompilerDescriptor`, `MTL4LibraryDescriptor` and
`MTLFXFrameInterpolatorDescriptor` were undefined. The installer links the kit against the player's own
SDK, and a class newer than the deployment target (13.0) is a weak import that this SDK must still list;
`@available` only makes it optional when the game runs. `MTLResidencySetDescriptor` (macOS 15) would
have failed the same way with a macOS 13/14 SDK. The four are now looked up by name (`NEWER_CLASS` in
`gfx/metal.h`, which checks the name at compile time), and `tools/release/botw_dmg.py` refuses a kit
with any weak import (0.1.7's kit: 4, now 0). Not run on macOS 15 yet: there the guarded paths should
fall back to the device's shader compiler and our own frame generation.

### 2026-11-06: cheats in the settings menu
Settings > Cheats: infinite arrows, weapons and bows don't break, shields don't break, Revali's Gale /
Daruk's Protection / Urbosa's Fury / Mipha's Grace without recharge, infinite hearts, infinite stamina,
Master Cycle Zero fuel and summoning anywhere, amiibo more than once a day. All off by default; each
switch applies at once (no restart) and is saved (`cheatArrows`, ...; `WWHD_CHEATS=arrows,shields|all`
decides for a run without saving). The sites are those of the v208 patches in Cemu's BotW Cheats
graphic packs (CC0), in `tools/botw_cheat_patches.py`: the translator keeps the game's instruction and
puts a switch around it (`botw_cheats[]`, `runtime/include/botw_cheats.h`; a byte load and a branch),
so with a cheat off the code runs as before. The 11 functions holding the 11 sites (both durability
switches share one) are kept plain (no crlive/leaflocal), like the FPS sites; regenerating changed 9
code files and nothing else.
Durability is ours, not the pack's (its patch replaces the `mtctr` of the next virtual call): the
weapon class (vtable 100C54AC, method 024AC534) passes its durability loss in f1 at 024ACC60, which
is zeroed by the weapon's type (+0x938: 0 one-handed, 1 two-handed, 2 spear, 3 bow, 4 shield,
5 other, from the profile names at 104FBAAC), so shields have their own switch. Urbosa's count is
"decremented" by 0 so cr0 stays right (the pack's nop leaves it stale). The translator change makes
installs re-translate (`recomp_stamp`, the kit lists the new file). Play-tested by the user
(2026-11-06): works. Not checked on their own: shield-surfing wear (it may take another path) and the
last arrow of a kind (still used up, as with the pack). Frame time / CPU % not measured (11 sites,
none in per-frame code with the cheats off beyond a byte load and a branch).

### 2026-11-06: controllers back at once after the settings menu (upstream #153)
Closing Settings (or answering the text prompt) kept every game input, keyboard included, until every
input of every controller read 0.3 or less (`g_wait_release`): a trigger or stick resting above that
left the game without input until the pad was unplugged, and a button held on one pad held back the
same button on another. Ported upstream WWHD's per-device release gate (003465b4, 7fa8823a;
`overlay/release_gate.h`): `gfx/input.mm` reads each GCController on its own and gives each a gate, so
only the inputs held while the overlay had the input stay from the game, each until it reads 0.5 or
less (the game's press threshold), and everything else reaches it at once; a controller missing from
a poll loses its gate. `overlay::blocks_input()` is `captures()` now, so the gyro no longer waits
either. The overlay's navigation and the Controls window still read the ungated values.
`release_gate_test` (ctest `overlay_release_gate`) passes; play-tested by the user (2026-11-06): works.
The SDL host (`platform/input_sdl.cpp`, Vulkan-only builds, not ours) is not gated: it now has no
release wait at all (upstream's commits have that half).

### 2026-11-06: the European release accepted (untested)
The installer takes the European release (base 00050000101C9500, update 0005000E101C9500, DLC
0005000C101C9500) as well as the USA one: BotW-Native's region.cpp says both v208 updates ship the same
U-King.rpx, the SHA-256 the installer checks, so the translated code is the same. Base game, update and
DLC must be of one release; Japan stays refused. The game takes its region from MCP_GetSysProdSettings'
platform region (byte 3 read at 03C707DC; 030AC9C4 makes 1/2/4 its Japan/USA/Europe) and its language
from UCReadSysConfig `cafe.language`, checks them against `content/System/RegionLangMask.txt` (USA:
`USen USes USfr`, RomType `US`; the update's copy is in `content/Local/System`) and loads
`Pack/Bootup_<USen|EUde|...>.pack`. MCP used to report the translated build's region (USA, always), so a
European dump would have been told it is the USA one; `game_release.cpp` now reads the dump's: the title
ID in meta.xml, else the RomType, the Bootup packs, meta.xml's region bits. MCP gets that region,
`cafe.cntry_reg` the language's country in Europe (110 UK, 78 Germany, 77 France, ...; 49 for the USA as
before), and the mods' title checks (SDCafiine folders, Cemu `titleIds`) the dump's title. The languages
on Language & About come from the update's Bootup packs as before; a new install starts in English. Cemu
saves are also looked for under `101c9500` (the same save files). `tools/run.sh` / `make_app.sh` use the
European folders when there are no USA ones. `game_release_test` covers the decision. **Not run with a
European dump yet**: check the `[config] release:` log line, the text language, the DLC and a Cemu save.

### 2026-11-06: more cheats: weather, no Blood Moon, no random enemy spawns
Settings > Cheats gains an Enemies card and a Weather choice (`cheatNoBloodMoon`, `cheatNoRandomEnemies`,
`cheatWeather` = 0 for the game's own, 1-9 for weather type 0-8; `WWHD_CHEATS=weather=3` takes values).
- Weather (sites of Cemu's Weather mod, 03668FC8/03668FEC in the WeatherMgr update): the current weather
  (+0x18) is compared with the forced one and the forced one stored, so it takes over when the game's
  own transition allows (+0x14 >= 0.99); the game's wanted weather (r26) is left alone. Places with a
  weather of their own keep it.
- No Blood Moon (ours; Cemu's Day Time pack only moves its threshold): TimeMgr's bloody-day check
  0365ECBC (FirstTouchdown and the timer at +0xA8 over 2520.0 = 7 * 360, the only reader of 10301850)
  answers no. handleNewDay (0365F214) then never marks a day WM_BloodyDay, so the midnight Blood Moon
  (Demo011_0 and the BloodyMoon/Schedule event) never comes; the timer keeps counting, so a Blood Moon
  follows within two days of the switch going off. Untouched: the relief Blood Moon the game forces
  to free memory (BloodyMoonRelief, another path) and a day already marked when the switch goes on.
- No random enemy spawns (Cemu's Prevent Random Spawns, "all enemies"): the auto-placement check at
  029FFB3C reports an actor whose name (*(r1 + 0x40)) starts with Enemy_ as placed already.
Regenerating changed code_087 and code_192 only (3 functions). **Not play-tested yet.**

### 2026-11-06: content mods and BCML .bnp mods (Settings > Mods), first part of the mod loader
Mods made for the Wii U version go in `~/Library/Application Support/BotW/Mods`, one folder each: a Cemu
graphic pack (`rules.txt` with `content/` and `aoc/`; its code patches and shaders are not used), an
SDCafiine folder (`<title id>/<mod>/content`), or just `content/` and `aoc/`, also inside a wrapper folder
as unzipped. Switch mods, `.bnp`, `.zip` and code-only packs are listed with the reason they can't be used.
Settings > Mods: on/off, order (higher wins), what each mod changed; changes apply at the next start.
At startup (`mods/mod_loader.cpp`, before guest code) the enabled mods are merged (`mods/content_merge.cpp`,
formats in `mods/botw_formats.cpp`) into `~/Library/Caches/BotW/Mods/<fingerprint of the mods' files>`, and
`hle/fs.cpp` reads `/vol/content` and `/vol/aoc…` files from the result (one map lookup per open):
- a file several mods have: the higher one's. Archives several mods change (packs, actor packs, nested
  ones) are merged file by file, each mod's changes taken against the game's archive (same data
  compressed differently counts as unchanged). Rebuilt archives keep each file's alignment class and the
  Yaz0 header's alignment word, and are compressed again (own LZ encoder, about Nintendo's ratio).
- a loose file the game only has inside packs (all but 7 files of TitleBG.pack and Bootup.pack, which
  the game reads from the packs, and DLC shrine packs) is also put into those packs.
- one mod's archive is used as it is only if it has all of the game's files (also in nested archives it
  changes); a partial one, as BCML's .bnp packs keep only the files they change, goes into the game's copy.
  Checked on the dump: a 2-file TitleBG.pack (one with a 1-file actor pack) merged in 89 ms, all 820 files there.
- the resource size table (`System/Resource/ResourceSizeTable.product.srsizetable`, 67,992 entries; packs
  have none): the mods' own entries (the larger one wins), entries of files that grew grow (fixed overhead:
  rounded size plus the game's overhead; large overhead such as params and models: the growth at the
  entry's ratio to the size, plus a quarter), an entry a mod's own table drops for its file is dropped, and
  the table's own entry follows its size. DLC entries are `Aoc/0010/...` where the game has one.
- saves are copied to `Save backups/<date>` (newest 10) when a start's set of mods differs from the last.
  `BOTW_MODS=0` starts without mods; `BOTW_MODS_DIR` uses another folder (headless runs use none).
- BCML mods: a `.bnp` in the Mods folder is unpacked at startup with `/usr/bin/tar` (bsdtar reads 7z) into
  `~/Library/Caches/BotW/Mods unpacked/<name-size-time>`; an unpacked one (`content/` with `logs/` or
  `info.json`) works the same. Its merge data is applied in the mod's turn (`mods/aamp.cpp` reads and writes
  AAMP v2): `deepmerge.aamp` (values set, new objects and lists added, by name hash, into the file its
  FileTable names, `content/X.sbactorpack//Actor/Y.bphysics`, inside the merged archives), `aslist.aamp`
  (AddReses by Anim, new ones `AddRes_N` after the game's; ASDefines by Name; CFDefines by CFPre Name) and
  `rstb.json` (sizes; 0 drops the entry). Options from `info.json` use BCML's defaults (switches: next entry).
  Mods with other logs (texts, gamedata, ActorInfo, maps, ...) are refused with their names.
  Why: The Linkle Mod 3.0.1 unpacked without its merge data crashed at the title screen (null pointer in
  039742E0+0xA6C, both runs) though its 130 partial actor packs merged complete. With it (checked on the dump,
  `content_merge_test --dump`): 195 parameter files changed (Link's cloth physics count 4 -> 5 plus the
  `Bust_Havok` entry for the new `Link.hkcl`, `Linkle_Extra_Animation` as AddRes_2, 622 of 622 support-bone
  values of Armor_012_Upper), 135 archives merged, all 331 sizes exact and 59 entries dropped, 674 ms at the
  first start; all 440 parameter files of the merged TitleBG.pack read, write and read back the same.
  Then it loaded forever (the game asked for a loose `Actor/ActorLink/GameROMPlayer.bxml`): rstb.json's
  3,071,360 for GameROMPlayer.bactorpack is BCML's own rebuild, ours was 3,080,168 bytes. Now files made
  here (rebuilt archives, changed parameters) get at least their grown entry whatever a mod's sizes say
  (a 0 still drops the entry), and AAMP files are written with equal values and strings stored once, as
  the game's are (Player.baslist 32,484 bytes, the game's 32,444; GameROMPlayer 3,071,976, entry 3,072,408).
  `content_merge_test --dump` now fails on any changed file larger than its entry: 0 of them, 133 grown,
  1,539 parameter files round-trip.
Not done: merges inside files of other mods (ActorInfo, gamedata flags, texts: the higher mod's whole file),
Cemu code patches through the translator, mod-only files in directory listings. Measured with sample
mods made from the dump (scratchpad only, synthetic edits): TitleBG.pack merged from 3 mods plus a DLC
shrine pack in 221 ms, 347 MB peak at startup (freed before the game starts); the next start takes the
cache in 1 ms. `content_merge_test` (ctest `content_merge`) passes. Play-tested by the user with The Linkle
Mod 3.0.1 (2026-11-06): it works.

### 2026-11-06: BCML options in Settings > Mods
A BCML mod's options (`info.json`) are listed under it: a switch for each `multi` option and a row of choices
for each `single` group, with None unless the group is required; greyed while the mod is off. Choices are
saved in `mods.json` per mod and option folder (`"options": {"Royal Weapons": true}`, a group's choice as all
of its options) and apply at the next start. Options not chosen take BCML's default: a `multi` option's
`default`; in a group the option marked `default`, else its first when the group is required, else none. BCML
has no defaults for groups and asks the player instead (`Selects.jsx`). A chosen option is merged over its mod
as an input of its own (`mod/folder`), so its files win over the mod's, archives they share merge file by
file, its logs apply after the mod's (as BCML's install and mergers do), and each choice of options is a cache
set of its own. BCML's defaults give the same fingerprint as before (no re-merge after the update). Checked on
the dump with a copy of the Mods folder (`content_merge_test --dump`), The Linkle Mod 3.0.1: Royal Guards
Armoury: 28 of 28 files used, 7 parameter files changed (every file its `deepmerge.aamp` names), 142 archives
merged, 664 ms; with the Umbrella Glider as well, its partial TitleBG.pack merges over the mod's (its
`Player_Animation.sbfres` wins), 822 files read back, 812 ms, 265 MB peak; no size entry smaller than its
file. `content_merge_test` passes (switches, groups, saved choices, a start with other options merging a new
set). Play-tested by the user (2026-11-06) with Royal Guards Armoury and the Umbrella Glider on (merged in
837 ms at that start): it works.
Restart now (Settings > Mods, under the restart note; `hostui::restart_game`): while a game is in progress it
asks as Quit does ("Restart Breath of the Wild?", `gfx/quit_prompt.mm`), then `render::restart()` does the
quit's teardown (`render::shutdown`: audio dump, screenshots, renderer caches; settings, `mods.json` and saves
are written when they change) and `execv`s the same executable with the same arguments (the app's
`--game/--base/--save/--aoc`, same log). If that fails it says so and quits. macOS only (the SDL host has no
prompt for it). Play-tested by the user (2026-11-06): twice, once asked in gameplay and once without asking
before it; the game came back each time and played on: it works.

### 2026-11-06: code mods: Cemu graphic packs' code patches in the game code (Settings > Mods)
A Cemu graphic pack with `patch_*.asm` (or a Cemuhook `patches.txt`) in the Mods folder is a code mod. Its groups
for v208 (`moduleMatches = 0x6267BFD0`, or `rpx`) are read when the game code is translated, the way Cemu reads
them (`tools/cemu_patches.py`, after Cemu's GraphicPack2PatchesParser/Apply, ExpressionParser and PPCAssembler):
groups, `.origin = codecave`, labels that stick to the next item after its alignment, `name = expression`
variables, `<address> = ...` lines, `.float/.int/.byte/.string/.align` data, Cemu's expressions (a leading 0
without a decimal point anywhere after it is hex, one @ha/@l that applies to the whole value, division by 0 is
0, comparisons) and a PowerPC assembler for what the BotW packs use (97 encodings checked against known words,
the game's own from the FPS++ and cheat site tables among them). `tools/botw_code_mods.py` builds them in
(called from `tools/probe_recomp.py`):
- an instruction a pack changes keeps the game's own, behind the mod's switch (`botw_patch_on`,
  `runtime/include/botw_patches.h`), as the cheats do; the functions with such sites stay in plain form.
- code caves become functions of their own in `build/gen/code_patches.c`, at 0x01800000 and up (below the
  game's code, so `bla` reaches them), 256-aligned one after another; calls into the game, to its imports
  (`bl import.coreinit.OSReport`) and between cave functions are direct C calls. The runtime writes the caves'
  bytes at startup and adds their functions to the dispatcher (`runtime/src/mods/code_patches.cpp`).
- what depends on presets the runtime computes from the chosen presets, at startup and when one changes: cave
  data (`.float $timeMultiplier`), the game data a pack changes (written while the mod is on, the game's bytes
  put back when it is switched off) and 16-bit immediates (`li r12, $dayTimeEnum` reads `botw_patch_value(slot)`;
  its place in ppc2c's C is found by translating with two sentinel immediates). The translator compiles those
  expressions to postfix programs; `mods/code_patch_rules.cpp` runs them with Cemu's arithmetic and chooses
  presets by Cemu's rules (one active preset per category, the saved choice or the default; a preset whose
  condition fails is hidden; values come from active visible presets, then active hidden ones, then
  [Default]). Presets are saved in `code_mods.json` next to the Mods folder, the switch in `mods.json`.
- `code_patches.c` holds a manifest of the packs (JSON), each with a SHA-256 of its `rules.txt` and patch
  files. A pack in the Mods folder that the game code doesn't hold, or holds in another version, is shown as
  needing a rebuild: Settings > Mods > Rebuild the game code runs, in a source checkout,
  `botw_setup.py recomp` into the build's GEN_DIR and `cmake --build`; in the installed app,
  `botw_setup.py install --keep-build` (a kept build is now translated in place, so only the changed files
  compile again). Then Restart now. The installer's translation stamp includes the code mods' fingerprints.
- refused, with the reason in Settings > Mods: packs that change game code the port changes itself (FPS++,
  Weather, the cheat packs; the Durability pack's site too, Settings > Cheats has it without the pack's bug),
  a second mod at the same instruction (by name), jumps into the middle of a game function (FPS++-style
  branches back), a code word computed from presets (Master Mode Options' `.int` trick), `[RAM]` (Extended
  Memory), shaders, `[TextureRedefine]` sizes. Draw Distance's LOD bias rule is noted as not used.
Checked: all 26 BotW v208 code packs of Cemu's graphic packs parse. With 16 of them in a test Mods folder,
9 are built in (Day Time, Camera Sensitivity, Draw Distance, Xbox Controller Button Layout, Menu Navigation
Speed, Arrow Draw Speed, 9999 Map Stamps Limit, LWZX Crash, NPC Stuttering Fix: 14 cave functions, 27
instructions in 14 functions) and 7 refused as above; the 11 changed code files and `code_patches.c` compile.
With no code mods the translation is byte-identical to before (`diff -rq` of all 310 files of build/gen, the
empty `code_patches.c` included). Rebuilding the dev checkout for Day Time and Camera Sensitivity: translation
1:47, build 5 s (3 game code files, `code_patches.c`, link). Tests: `tools/test_cemu_patches.py` (ctest
`cemu_patches`), ctest `code_patch_rules` (the runtime's programs, presets and fingerprints match the
translator's) and `code_patches` (startup, presets at once, the game's data back when switched off, which
packs need a rebuild, on a hand-written manifest), `content_merge`, `tools/test_botw_translator_package.py`.
Not done: Master Mode Options (code words from presets), Menu Navigation Speed has no effect (it sets values
only Cemu's FPS++ pack reads), packs with only data patches still need the rebuild. Play-tested by the user
(2026-11-06) with Day Time and Camera Sensitivity from the Mods folder, switched and set in Settings > Mods:
they work. Frame time and CPU % not measured (the runtime does no per-frame work for code mods; built in, a
patched function loses the register passes and reads its mod's switch byte at each changed instruction).
The Rebuild button also covers an app `tools/make_app.sh` made (it runs make_app.sh again after the build).

### 2026-11-07: BCML merge data for events, flags, save data and texts (layer 2 of the mod loader, part 1)
A `.bnp`'s `eventinfo.yml`, `gamedata.yml`, `savedata.yml` and `texts.json` are applied (before, the mod was refused).
New formats: `mods/byml.{h,cpp}` (BYML v2-4, either byte order, and the YAML text oead writes, which BCML's logs use:
`!u`/`!l`/`!ul`/`!f64`, floats with a '.', s32 otherwise), `mods/msbt.{h,cpp}` (MSBT files and msyt's JSON form of
texts, all of its control kinds). The mergers (`mods/bcml_merge.{h,cpp}`) follow BCML (bcml/mergers data.py, events.py,
texts.py and its Rust texts.rs), with UKMM's uk-content as a second reference and msyt/msbt-rs (MIT) for the texts'
control sequences; our own code, as a specification only:
- events (`Event/EventInfo.product.sbyml` in Bootup.pack): whole entries added or replaced.
- flags (`GameData/gamedata.ssarc`): per type added or replaced by DataName, then deleted; diffs combine as BCML's
  dict_merge (a later mod's deletion list replaces an earlier one's). The game's files stay as they are unless a flag
  in them changes; a new flag goes to the last file of its kind (stage flags such as MainField_... to the revival files,
  UKMM's rule), and a new file when that one has 4096.
- save data (`GameData/savedataformat.ssarc`): game_data.sav's flags, the highest mod's per hash, deletions of any,
  sorted by signed hash, 8192 per file, caption.sav and option.sav renumbered after them.
- texts (`Message/Msg_<lang>.product.ssarc` in `Pack/Bootup_<lang>.pack`): per MSBT file and label, for every language
  of the dump, the mod's texts chosen as BCML maps languages (the same, another region's, English, any). Texts the
  merge doesn't change stay as raw bytes; the game's attribute strings are kept when an entry has none.
These files are rebuilt from the game's copies after the archive merge and replace any mod's copy (as BCML's Bootup
injection). A mod with its own copy and no log for it (a plain content mod) has its changes against the game's copy
merged entry by entry, and a loose copy is no longer read instead of the rebuilt one. `kCacheFormat` 4 (one re-merge).
Checked on the dump: all 1091 MSBT files of USen, USes and USfr write back byte for byte and all 29,730 texts decode and
encode back the same; every BYML in Bootup.pack and TitleBG.pack writes back at the game's size (only the order of a
hash's child nodes differs). Gerudo Hero 1.0.0 (gamebanana 733520) alone: 580 ms at the first start, 371 MB peak, 3 ms
from the cache; 8 events, 5 flags, 4 save data flags and 71 texts (x3 languages) in the merged files; the merge changes 11
files in Bootup.pack, 27 in each language pack and 2 in TitleBG.pack; no size entry smaller than its file. With The Linkle
Mod 3.0.1 and both options too: 1.16-1.39 s, about 400 MB peak, 146 archives (both change TitleBG's
SignalFlowchart.bfevfl: the higher one wins). The peak counts freed memory: on macOS 27 freed medium and large blocks
stay resident (malloc's in-use bytes drop to about 1 MB between archives, the footprint doesn't, and
`malloc_zone_pressure_relief` releases nothing); a window-sized Yaz0 match table saved only 3 MB and was left out.
`content_merge_test` covers BYML and its YAML, MSBT and every control kind, the four merges (logs, a plain mod's copies in
a pack and loose, two languages, flags and save data overflowing into new files) and `--dump` now checks rebuilt data
tables and texts and that every logged change is in the merged files. Play-tested by the user (2026-11-07) with Gerudo
Hero: Gerudo Town lets Link in without the vai outfit and the NPCs' voe lines show. Seven lines its flows use are missing
from the mod's own texts.json (BCML misses them too). Switching Linkle off worked (Link only looked like Linkle in an
outfit). Still refused by name: actorinfo.yml, areadata.yml, drops.json, dstatic.yml, effects.yml, mainstatic.yml,
map.yml, quests.yml, residents.yml, shop.aamp. No per-frame work; frame time and CPU % not measured.

### 2026-11-07: the rest of BCML's merge data: actors, map units, shops, drop tables, quests, ... (layer 2, part 2)
A `.bnp`'s other ten logs are applied too, so every log BCML's mergers write is: `actorinfo.yml`, `map.yml`, `shop.aamp`,
`drops.json`, `quests.yml`, `residents.yml`, `areadata.yml`, `effects.yml`, `mainstatic.yml`, `dstatic.yml`. BCML 2.x logs
(`packs.log`, `rstb.log`, `deepmerge.yml`, ...) stay refused, as BCML refuses them. A BCML mod with only `logs/` (BCML leaves
out the files its logs have: map units, ActorInfo) now loads; before, it had "no content/ folder". The mergers are
`mods/bcml_tables.cpp` (BCML's actors.py and actorinfo.rs, mubin.py and maps.rs, shop.py, drop.py, quests.py, residents.py,
areadata.py, effects.py, mainstatic.py; UKMM's uk-manager and uk-content as a second reference; our own code). Each file is
rebuilt from the game's copy with every mod's log, or a plain mod's own copy's changes against the game's, in load order,
where the game reads it, and replaces the mods' copies:
- ActorInfo (`Actor/ActorInfo.product.sbyml`, loose): actors by the CRC-32 of their name, fields merged (lists replaced), new
  ones added, the list kept in hash order with its Hashes; an actor's instSize is the largest any mod gives.
- map units (`A-1_Static`, `A-1_Dynamic`): objects and rails by HashId: changes (the highest mod's), deletions (any mod's),
  new ones (the highest mod's first), sorted by HashId; BCML's first logs (objects only) too. With the DLC the DLC's units:
  static ones in `aoc/0010/Pack/AocMainField.pack` (which the game reads before the loose copies) and loose, dynamic ones
  loose; BCML empties AocMainField.pack and writes loose copies instead. Without the DLC: `Pack/TitleBG.pack`, loose.
- shops (`Actor/ShopData/*.bshop`) and drop tables (`Actor/DropTable/*.bdrop`) in their actor pack wherever the game has it
  (title actors in Pack/TitleBG.pack, whatever path the log gives). Shops: BCML's additions and removals per table and
  item; drop tables: a later mod's table replaces an earlier one's whole, the game's tables and items no log has go (as
  BCML: its logs hold whole files), UNDERRIDE takes the game's probability.
- quests (`Quest/QuestProduct.sbquestpack` in TitleBG.pack): by Name, a new one after its `prev_quest`; resident actors,
  area data (by AreaNumber, fields merged) and status effects in Bootup.pack; the main field's static data (entries by
  BCML's id: position rounded up and the first "name" key's value) and the shrines' entrances: the DLC's loose copies, else
  Bootup.pack's.
Where BCML's code loses data or can't mean what it does, this differs: drop tables number each table (BCML's writer puts
the first one's name under Table00, which the game doesn't read, and the last one's twice); a changed quest is the highest
mod's (BCML takes the lowest one's) and loses BCML's `prev_quest`; static entries that share an id (12 in the DLC's file)
are all kept (BCML keeps one per id in a category a mod changes); resident actors keep the game's order (BCML sorts them);
a shop table left with no items is left out and an UNDERRIDE item the game lacks is dropped (BCML stops with an error).
With the DLC, plain mods' base-game copies of map units are not merged into the DLC's (BCML diffs them against the base
game). `kCacheFormat` 5 (one re-merge). The written quest file is about half the game's size (466,780 bytes against
883,444): the game's file doesn't share equal nodes, ours (as BCML's oead) does; it reads back to the same values. On the
dump, ActorInfo with one price changed writes back at exactly the game's 1,963,744 bytes.
Tested on synthetic data only (the user has no mods with these logs): `content_merge_test` (ctest `content_merge`, passes)
merges all ten kinds from two .bnp-style mods and a plain mod's copies, with and without the DLC, and each merger alone
(a mod's copy as its diff gives its file back). `content_merge_test --dump` with the user's Mods folder (The Linkle Mod 3.0.1
with Royal Guards Armoury and the Umbrella Glider, Gerudo Hero) and three synthetic mods made from the dump (scratchpad
only: a log of each kind, a second one on the same files, a plain mod with its own ActorInfo, A-1 dynamic unit and
Bokoblin actor pack): 1174-1193 ms at the first start, 440 MB peak, 4-6 ms from the cache (the user's mods alone:
1019-1124 ms, 400 MB); without the DLC 1247 ms. Every rebuilt file reads back (ActorInfo, AocMainField.pack, the A-1 units,
both static files, TitleBG.pack, Bootup.pack, two actor packs), no size entry is smaller than its file, and every logged
change is in the merged files (3 actors, 5 map entries, 2 shop items, 11 drop tables, 2 quests, 1 resident actor, 1 area,
1 status effect, 2 static entries, 1 shrine entrance). No per-frame work; frame time and CPU % not measured. Not
play-tested yet.

### 2026-11-07: release 0.2.0: the mod loader (Settings > Mods), archives as downloaded, the installer kept for Rebuild
BOTWRecomp 0.2.0 (tag v0.2.0 at e92eb02, BOTWRecomp-0.2.0.dmg 6,231,356 bytes, SHA-256
ceeede58765aa8ae316f4e7e19a4ff5bd358ee843af1058dfe0ce83720485e9c) has everything since 0.1.8: the cheats, controllers back
at once after Settings, the European release (untested), and Settings > Mods with content mods, BCML mods and their
options, every BCML merge log, code mods, Restart now. Two changes came from checking the player's path:
- The installer's files are kept: a release copies its Resources/botwrecomp (botw_setup.py, the translator, the kit; 15 MB)
  to `~/Library/Application Support/BotW/installer`, and install.plist's `source` names that copy. Before, it named the
  installer app where it ran (on the DMG, or Gatekeeper's translocated copy), so an installed app's Rebuild the game code
  (code mods) failed once the DMG was ejected. The kit compile's stamp hashes the flags and the kit's headers instead of
  the kit's path, so a kept build survives a new mount point and the Rebuild compiles only what changed.
- `.zip`, `.7z` and `.rar` files in the Mods folder are unpacked at startup with `/usr/bin/tar`, as `.bnp` files are
  (`Mods unpacked/<stem>-<ext>-<size>-<time>`), and read as a folder; one `.bnp` inside an archive is unpacked too
  (`<archive's folder>/.bnp`). Code patches inside an archive are not used (mods::patches and the translator read pack
  folders): a code-only pack is refused, one with content gets a warning. Mods packaged for UKMM (`meta.yml` with
  `manifest.yml`, its own resource format) are refused by name. An unpack failure is kept for later scans of that file.
Checked: ctest 120 of 130 (the 10 known failures: mod_content_fs_off/on, language_sources and pad_delivery don't link,
`hle_traced`; build_coverage, guest_png, perf_metrics, catalogue_pilots, guest_original_art, setup_code_mods);
content_merge_test --dump with the user's Mods folder (Linkle 3.0.1 with both options, Gerudo Hero): 146 archives merged in
1.29 s, 398 MB peak, 5 ms from the cache, no size entry smaller than its file, every logged change present; the same two
mods as a .zip and as a .bnp in a .7z merge the same (unpacked in 0.95 s). The system tar (macOS 27, libarchive 3.7.4,
empty environment) unpacks the user's .bnp, a RAR5 and a 7-Zip download. The player's path from the DMG, mounted
read-only, in a scratch home with an empty environment: install with Day Time in the Mods folder (translation 114 s, 307
files compiled in 253 s), DMG detached, then the game's own Rebuild command with Camera Sensitivity added: it ran from the
kept copy, compiled 4 of 307 files and replaced the app in 1:50, and the new binary's manifest has both packs.
Released without a play-test of the release build, at the user's word (2026-11-07). Content mods, BCML options, the
part 1 merges and code mods were play-tested on dev builds (entries above); archives, the part 2 merges and a Rebuild from
the kept installer copy have not been played yet. The release build is installed in /Applications.

### 2026-11-07: Metal: command buffers batched while the GPU has work, upload chunks shared
- Commits (`chunk_commit_due`, metal_main.mm): while a committed command buffer is still running (`cmd_seq()` minus the
  completed ones is 2 or more), a pass end commits only after 256 draws or 2 ms of work (`WWHD_COMMIT_BATCH_DRAWS`,
  `WWHD_COMMIT_BATCH_US`; `WWHD_COMMIT_BATCH=0` off); with nothing queued on the GPU the early rule (16 draws or 0.5 ms)
  applies as before. Flips, DrawDone and swap flushes are unchanged. A command buffer costs 20-40 us of CPU to make and
  submit on an M4 (160 passes of 20 draws: 4.8 ms of process CPU a frame in 160 command buffers, 2.2 ms in 16, 1.9 ms in one).
- Upload pool (`gfx/upload_pool.h`, test `upload_pool`): a chunk is shared by every commit while it fills and given back
  once full and every commit holding it has completed. Before, each commit retired its 8 MiB chunk, so the pool grew to a
  chunk per command buffer in flight (48 chunks, 495 MiB in a Hateno run). `WWHD_POOL_SHARE=0` retires per commit.
- Measured at Hateno, 1.5x, 60 fps, standing still, in-run A/B (`WWHD_BUFFER_AB=4`; 7 windows of 10 s per mode against
  interpolated old windows): command buffers 30 -> 12 a frame, process CPU -28 points (243 -> 237 % while cool, 327 -> 283 %
  hot), render thread -0.9 ms/frame, encoding thread -0.5 ms/frame, GPU busy +0.8 ms/frame (first start to last end +0.3),
  frame time at the 60 fps cap (+0.1 ms, within noise). An earlier two-way run (14 pairs, with the index cache below):
  CPU -29 points, frame time 16.69 ms both while cool, 17.82 against 17.48 ms once hot.
- Tried and taken out: an index cache (persistent copies validated by page write tracking, the Vulkan buffer cache's
  `bufcache::Cache`): 99 % hits, index copies 8.6 -> 0.01 MiB/frame, no extra write faults, but no measurable CPU gain (-4
  points, render thread -0.24 ms, both within noise) and GPU busy +0.4 ms in all 7 windows. The per-draw copy probably leaves
  the indices in the system-level cache just before the GPU reads them; cached copies come from DRAM.
- `WWHD_BUFFER_AB=1` alternates new and old every 10 s (`[buffers-ab]` lines: CPU, frame time, thread times, GPU busy and
  span, command buffers, draws). Not measured: 2x (GPU-bound), where the GPU busy increase could cost frame time; there,
  try `WWHD_COMMIT_BATCH=0` or smaller batch limits.

### 2026-11-07: Metal: the encoding thread sleeps once caught up, woken in batches
- Hand-off (`gfx/encode_handoff.h`, test `encode_handoff`): caught up, the encoding thread sleeps on a semaphore at once.
  The render thread wakes it after every 32 draws (`WWHD_ENCODE_WAKE_DRAWS`), at a pass end that commits, at the first pass
  of a command buffer (the batched commit rule counts it) and when it waits for it (syncs, a full ring), and only if it is
  asleep: a wake-up is a kernel call. The render thread sleeps the same way while it waits; the encoding thread wakes it
  once the records it waits for are done. Before, the encoding thread spun up to 2,000 yields on the write position and any
  record ended the spin, so while the render thread drew (a record every ~0.5 us) it never slept; it fell asleep only in the
  render thread's pauses, ~1,700 times a frame, each woken by a kernel call at the next draw.
- Measured at Hateno, 1.5x, 60 fps, standing still, in-run A/B (`WWHD_ENCODE_AB=1`, 38 windows of 10 s after loading, each
  against its neighbours): process CPU -43 points (276 -> 232 %; -50 at the 60 fps cap, 263 -> 215 %), encoding thread CPU
  10.5 -> 4.4 ms/frame (its work 4.6 -> 4.0), render thread -1.1 ms/frame, frame time at the cap while cool (16.75 -> 16.67
  ms) and -0.8 ms once the Air throttled (18.81 -> 18.08), GPU busy -0.25 ms, command buffers 12.2 and 12.1 a frame. 150
  wake-ups a frame; the render thread waited for the encoding thread 13 times a frame, 0.49 ms (spinning: 11, 0.34 ms).
- `WWHD_ENCODE_SPIN=1`: the old spinning hand-off. `WWHD_ENCODE_AB=1` alternates the two every 10 s (`[encode-ab]` lines);
  `ab_frame` (was `buffers_ab_frame`, also runs `WWHD_BUFFER_AB`) now logs the encoding thread's CPU time beside its busy
  time, wake-ups, sleeps and syncs, and so does the 300-frame `[gfx]` encoding thread line. The ring's room check reads the
  encoding thread's position only when the last one seen says the ring may be full. Synthetic bench:
  `encode_handoff_test --bench` (Hateno-like frame: 21.9 -> 16.4 ms of process CPU a frame; 64 or 128 draws per wake-up save
  nothing more and double or quadruple the sync wait). Not measured: 2x.

### 2026-11-08: Metal: textures rewritten every frame stay unarmed (texture churn rule)
- Texture change detection write-protects a texture's pages at each check (write_watch.h); a texture written every frame
  paid every frame for a write fault (~6 us on the M4), a re-protect (~1.5 us) and a full hash. What churns at Hateno,
  standing still (`[texchurn]` report): the 512x512 linear render target at 42917A00, written back to guest memory every
  frame by our own copy, which faulted on all 65 of its pages (most of the ~78 faults a frame); and ~15 GPU-written
  surfaces of 64-900 KiB whose first or last page holds data the game writes every frame (their own bytes never change).
- Rule (`gfx/texture_churn.h`, `texchurn::check`, used by `check_texture` and `check_cpu_overwrite`): after 3 checks
  caused by writes, each within 4 frames of the last (forced checks count their written pages too), a texture stays
  unarmed and is hashed at every frame's first use for 64 frames, doubling to 2048 (the Vulkan buffer cache's rule).
  Only if neither its clean checks' hashing nor one full hash per write check costs more than its write checks' faults
  and re-protects (192 KiB per page written + 48 KiB per check, in bytes hashed meanwhile at ~37 GB/s). The size bound
  came from the first A/B: while the player moved, the 63 MiB terrain array AC455000 (1024x1024 x83 BC1, streamed a slice
  at a time) went dynamic and was hashed every frame, 26-59 MiB/frame. It now stays armed, as do surfaces whose one
  written page costs less than their hash (at Hateno 900, 288 and 256 KiB: ~2.4 faults a frame remain).
- Measured at Hateno, 1.5x, 60 fps, standing still, in-run A/B (`WWHD_TEXTURE_AB=1`, 10 windows of 10 s with the rule,
  each against its two neighbours without it): write faults 78.8 -> 2.4 a frame and pages re-protected 78.3 -> 2.3,
  render thread -0.31 ms/frame (se 0.06), process CPU -2.6 points (se 1.1; 230 -> 227 %), frame time unchanged (+0.04 ms,
  at the cap until the Air throttled), GPU busy +0.16 ms (se 0.14), bytes hashed and hashing time unchanged (2.56 MiB in
  0.07 ms a frame). Moving (3 pairs, too noisy for CPU): faults 93 -> 9 a frame, bytes hashed 6.75 -> 6.0 MiB a frame.
  No wrong or frozen images were reported in either run.
- Switches: `WWHD_TEX_CHURN=0` (off), `WWHD_TEXTURE_AB=1` (`[textures-ab]` lines: CPU, frame time, render thread, GPU
  busy, faults, pages protected, checks, unarmed checks, bytes hashed and hashing time, uploads; a `[texchurn]` report of
  the costliest surfaces after each window), `WWHD_LOG_TEXCHURN=1` (the report every 600 frames, and each texture that
  becomes dynamic). The 300-frame `[gfx]` line adds unarmed checks; its texture hash time now includes the hashes of
  GPU-written surfaces. Test: `texture_churn` (the rule, a cache over real page protection with the game's write
  patterns, rule on, off and switched, a racing writer; never stale).
- Found, not changed: every slice the game streams into the terrain array re-hashes and re-uploads all 63 MiB of it
  (33-83 times in 10 s while moving; texture hash 48-262 ms and decode+upload 58-258 ms per 300 frames). Re-hashing and
  re-uploading only the slices and levels whose pages were written would remove most of that.

### 2026-11-08: Metal: partial texture updates (only what was written is hashed and uploaded)
- A check caused by writes to a texture's armed pages hashed every byte of the texture, and a change re-decoded and
  re-uploaded all of it. While the player moved at Hateno the terrain array AC455000 (1024x1024 x83 BC1 sRGB, 11 levels)
  had 33-83 such checks per 10 s, each one a change: 63 MiB hashed and uploaded every time (texture hash 48-262 ms and
  decode+upload 58-258 ms per 300 frames).
- Pieces (`gfx/texture_pieces.h`): one per slice of each level where a level's slices are separate ranges of guest memory
  (2D arrays and cube maps in thin tile modes), else one per level (3D textures; thick tile modes interleave 4 slices);
  each hashed in chunks (its bytes in each 64 KiB-aligned block), the content hash being the hash of the chunk hashes. A
  check after writes (not forced, armed before and after it, `Check::since` the last arm's stamp, the chunk hashes taken
  after that arm) re-hashes only the chunks with a page stamped since, read after the new arm, and decodes and blits only
  the pieces with a changed chunk, consecutive slices of a level together (`decode_level` takes a slice range). First
  looks, forced checks (dirty, CopySurface, save states), unarmed (dynamic), scaled and rescaled textures and new level
  ranges keep the full path. GPU-written surfaces' checks (`check_cpu_overwrite`) hash only the chunks written too.
- Layout (`gfx/texture_pieces_layout.h`: the level ranges as before, slices from Cemu's address library): what follows a
  level's last slice is no longer hashed. The terrain array's levels 1-10 are laid out for 128 slices (7.6 MiB of its
  63.1 MiB is padding after the 83rd slice), and that padding is where the game's writes land: in the A/B's full windows
  its 24-64 write checks per 10 s never found a change, so its 63 MiB re-uploads are gone in both modes (decode+upload
  while moving 0-9 ms per 300 frames, against 58-258 in the run before; across runs).
- Measured at Hateno, 1.5x, 60 fps, riding and walking, in-run A/B (`WWHD_PARTIAL_AB=1`, 24 windows of 10 s after
  loading, each against its two neighbours): bytes hashed 7.43 -> 2.53 MiB a frame, hashing time 0.142 -> 0.079 ms a
  frame (se 0.004), process CPU -3.3 points (se 1.5; 209 -> 207 %), frame time, render thread and GPU busy unchanged
  (+0.13, +0.15, +0.08 ms; se 0.18, 0.13, 0.18), no frame over 45 ms in either mode. The two GPU-written surfaces whose
  edge page holds data the game writes every frame (42843000, 42A7F800): 150-165 -> 30-36 MiB hashed per window.
  Partial windows uploaded fewer textures (0.34 against 0.50 a frame, the full windows' extra in bursts mid-window), so a
  verification run followed (`WWHD_VERIFY_PARTIAL=1`, every partial check against a hash of every chunk, 4 minutes at
  Hateno): 70,885 partial checks, 1.83 M chunks hashed again, no missed change and no racing write. No wrong or stale
  textures were reported.
- Switches: `WWHD_TEX_PARTIAL=0` (off), `WWHD_PARTIAL_AB=1` (`[partial-ab]` lines: CPU, frame time, render thread, GPU
  busy, checks after writes, those that were partial, pieces uploaded, bytes hashed and hashing time, uploads, bytes
  decoded and uploaded and that time, write faults, frames over 25 and 45 ms, the longest; then a `[texchurn]` report of
  the 8 costliest surfaces, which now shows partial checks, pieces and MiB uploaded), `WWHD_VERIFY_PARTIAL=1`
  (`[partial-verify]`). The 300-frame `[gfx]` line adds partial checks. Test: `texture_pieces` (every block the decode
  reads inside its piece, for 27 layouts with the terrain array; a cache over real page protection with the game's write
  patterns, partial on, off and switched: never stale, exactly the changed pieces uploaded; the terrain array at full
  size; a racing writer with host writes). Not measured at 2x.
- Not changed: 42917A00 (the 512x512 linear render target written back every frame) is still hashed in full each frame
  after our own write-back; hashing the bytes we write back would need a write-back that keeps its pages armed, and a
  game write in between would go unseen.

### 2026-11-08: guest sync objects found without a lock (OSMutex and friends)
- Every OSLockMutex / OSUnlockMutex, OSFastMutex_*, GHS C library lock, OSSemaphore, OSEvent, OSMessageQueue,
  OSThreadQueue and OSRendezvous call looked its host object up in `ObjTable` (threads.cpp): one `std::mutex` per kind
  of object, then an `unordered_map`. Standing still in a village at 1.5x that was ~9,400 lookups a frame (8,700 of them
  mutex calls, 350 events, 250 message queues, 75 semaphores), all game threads on the same lock, and 157 a frame found
  it held (a kernel wait each: the `__psynch_mutexwait` of the Oct 21 profile).
- Table (`obj_table.h`, test `obj_table`): open addressing, (guest address, object) slots filled once under that lock
  (the object, then the address with release order) and read with acquire loads, no lock. Objects are never replaced or
  deleted, so every thread gets the same object for an address and may keep it. At most half full; it grows by a copy
  twice as large, the old arrays kept (a lookup may still read one; one that misses there looks again under the lock).
  Address 0 has a slot of its own. Iteration (save states, `wake_timed_events`) runs under the lock as before.
  `ObjTable::reset` had no callers and is gone. The tables are never destroyed (`std::exit` runs static destructors
  while game threads may be waiting).
- Measured at 1.5x, 60 fps, standing still in a village, in-run A/B (`WWHD_LOOKUP_AB=1`, 32 windows of 10 s after
  loading, each against its two neighbours): process CPU -5.0 points (se 0.6; 195.7 -> 190.5 %), game threads -0.74
  ms/frame (se 0.08; 18.0 -> 17.2; ~80 ns per lookup), cycles -2.6 % (121.6 -> 118.4 M a frame, se 0.35; instructions
  only -0.9 %: the old cost was stalls), frame time at the 60 fps cap in both modes, render thread and GPU busy
  unchanged. Guest mutex waits for another thread 8.0 -> 6.0 a frame (an unlock no longer queues for the table's lock
  while its guest mutex is still held); object locks found held 4.0 -> 5.3 a frame. No frame over 45 ms in either mode,
  no hang. Synthetic bench (`obj_table_test --bench`, lock+unlock pairs on 512 mutexes): 1 thread 23 -> 10 ns, 4
  threads 366 -> 33 ns.
- Switches: `WWHD_LOCKED_LOOKUP=1` (the old lookup), `WWHD_LOOKUP_AB=1` (`[lookup-ab]` lines in `ab_frame`: CPU, frame
  time, the game threads' CPU time, render thread, GPU busy, cycles and instructions, lookups of each kind, those that
  took the table's lock and found it held, OSMutex calls that found their object's lock held or waited for another
  thread, frames over 25 and 45 ms). Not measured at 2x or while moving.
- Not changed: every wake-up from an HLE wait still takes one global mutex in `park_gate` (`g_frz_m`, for save
  states), and each wait gives up and retakes its core (per-core locks).

### 2026-11-10: Metal: fetch shaders keyed by the vertex buffers they read (16x fewer pipelines)
- Symptom: the shader cache held 105,811 pipeline recipes (95,982 pipelines) and grew by ~12,000 in a day of play;
  every launch replayed it for 4.3 s, held 1.2 GiB of shader source and built the pipelines in the background for
  ~65 s (frame 3918 at 60 fps, ~1,460 a second), and Apple's GPU driver logged `AGX: exceeded compiled variants
  footprint limit` once per session, both times when about 18,000 of them were built (frames 754 and 770).
- Cause, from the cache file (its records parsed offline, then counted by the runtime under both keys): the
  pipeline key itself is fine (pipelines per shader pair: 1.27; formats, blending and the write mask are real
  differences). The vertex shaders were the problem: 1,376 vertex programs had 54,812 translations, pixel shaders
  1,349 for 1,300 programs. A vertex shader's key holds its fetch shader's, and the fetch shader's key hashed the
  strides of all 16 vertex buffer slots. Only the buffers the fetch shader's attributes read matter (manual fetch
  or not, the stride written into a manual fetch, the vertex descriptor's stride); the other slots keep whatever an
  earlier draw bound. Per vertex program and fetch program, the strides of the buffers read differ in 104 cases;
  the stale ones made 49,734 combinations. The PS input table, which PLAN's older note blamed, splits almost nothing
  now (54,504 -> 54,294 without it).
- Fix: `get_fetch_shader` hashes the strides of the fetch program's own buffers (learned at its first parse,
  `g_fetch_programs`); the vertex shader and pipeline keys follow. Recipes store only those strides.
- Old caches: a replay maps each record's old names too (the fetch shader's key over 16 strides, the vertex
  shader's narrow key over it, the wide key over it), so every old pipeline recipe resolves; recipes are then renamed
  and deduplicated before they are queued, and the first launch rewrites the file. An older build (or
  `WWHD_WIDE_FETCH_KEYS=1`) reading the rewritten file resolves only the pipelines whose stale strides were 0 (227 of
  5,987) and builds the rest on first use.
- Counted on a copy of the player's cache with `wwhd --shader-cache-report` (new: replays the cache as a launch
  does, compiles and writes nothing), old keys (`WWHD_WIDE_FETCH_KEYS=1`) -> new:
  fetch shaders 17,308 -> 558 (502 programs), shaders 56,161 -> 4,270 (vertex 54,812 -> 2,921, pixel 1,349),
  pipelines 95,982 -> 5,987 (0 unresolved), shader source held 1,207 -> 102 MiB, replay 4.26 -> 1.40 s (0.34 s once
  the file is rewritten), peak memory of the replay 866 -> 459 MiB, cache file 236 -> 15.6 MiB (175,950 -> 10,257
  records). The old count matches the last session's log (95,982 pipelines).
- Checked: `WWHD_MTL_SHADER_KEY_VERIFY=1` with the report translates every recorded state again and compares it
  with the shader it now shares (MSL, resource mapping, texture, output and uniform metadata): 54,761 states, 0
  differences. The rewritten copy read again gives the same counts. ctest: 125 of 135, the 10 known failures.
- Also: the background build cleared the latest draw's merged-pass write mask from the recipes it built (the mask
  stays set between frames), which could build a pipeline no draw asks for; it builds with the recipe's own mask now.
- New log lines: `[gfx] launch: ...` when the queue is done (time since the process started, replay, build, process
  CPU and energy since the replay began) and for the first 60 and 120 s; the 300-frame line counts the pipelines draws
  asked for this session ("bound by draws").
- What happens at the AGX line (old logs): nothing we can see. The build rate (7,200-7,800 pipelines per 300 frames),
  GPU busy (12.6-13.8 ms) and render thread time are the same before and after, no compile fails or is retried, no
  `[hitch]` follows within 1,000 frames, and our pipeline count never shrinks. Whether the driver drops compiled
  variants and compiles them again is not visible from here.
- Play-test (2026-11-10, 1.5x, 60 fps, 38,100 frames = 10.6 minutes: Hateno, Kakariko, a shrine, menus; the build
  reports itself as 806ebb6-dirty, its source is this commit's): no wrong or missing rendering reported. Against the
  last session of the old build (806ebb6, 2026-11-08, 16,200 frames):
  - cached shaders and pipelines ready 8.9 s after the process started (2.7 s to the first draw, replay with the
    one-time rewrite 1.5 s, pipeline build 4.7 s: done by frame 280), before by frame 3918 after a 4.3 s replay;
    from the replay's start to the end of the queue the process used 4.8 s of CPU and 21 J.
  - the AGX line did not appear.
  - the two hitches while the save loads are still there (59 and 64 ms, texture uploads) but build no pipelines
    (before: +125 and +337 in those frames, the queue being far from done). 4 hitches in 10.6 minutes: those two, one
    first visit (115 ms, 110 ms of it waiting for 4 new shaders), one of 67 ms with no texture or shader work. Before:
    3 in 4.5 minutes.
  - no draw skipped for a compile before frame 18,600; 84 in all, at two first visits.
  - the cache grew by 37 pipelines and 10 shaders in the session (before: +224 pipelines in 4.5 minutes).
  - 2,340 of the 6,024 pipelines were asked for by a draw (1,220 in the first minute).
  - GPU busy 12.95 ms and render thread 6.80 ms a frame after frame 900 (before 13.02 and 6.80; other places).
- Not measured: the first minute's CPU % and energy under the old keys (no launch with `WWHD_WIDE_FETCH_KEYS=1` was
  made; the old build did not log them), so the new build's 60 s and 120 s lines (165 % of a core, 5.2 W, while
  playing) have nothing to stand against. Not done, and not needed at this count: warming only recently used
  pipelines, setting state at draw time, a pipeline binary archive (5,987 pipelines build in 4.7 s).

### 2026-11-10: Metal: render thread per-draw trims (-0.70 ms/frame of render thread CPU)
- From the Time Profiler run of 2026-11-10 (town, 1.5x, 60 fps; render thread 7.0 ms/frame for ~4,200 draws): what
  the render thread spent outside real work.
  - Target scale rules: every bind of a target walked the rule list and looked up the graphic pack's `$shadowRes` by
    string (0.33 ms/frame). Now worked out once per surface (`Surface::rules`, checked against the size, format,
    layers, levels and tile mode they read); the pack value is read once (packs are fixed at launch). The factors
    themselves (internal resolution, dynamic resolution, aspect ratio) are still read at every call. A one-time check
    per surface compares the cached answer with the old path and logs `[gfx] target rules differ` (none in the run).
  - `bind_stage` retained and released every texture, sampler and uniform buffer it bound, twice with the inlined
    bind-cache calls (objc_retain/release 0.3 ms/frame). Its trimmed copy takes them unretained: the caches hold
    them (texture views, samplers, guest buffers; `texture_view_ptr`, `get_sampler_ptr`, `null_texture_ptr`,
    `guest_buffer_raw` return the cache's pointer without an autoreleased return) and `q_texture` / `q_sampler` /
    `q_buffer` retain what they queue. No retain or release is left in its bind loop. `draw()`'s own (pipeline,
    depth state, vertex buffers; 0.15 ms) are untouched.
  - The render profiler's untimed op path is inline (`render_prof.h`), program hashes are found through a 1,024-slot
    table in front of their map.
- Measured at 1.5x, 60 fps, in and around a town, in-run A/B (`WWHD_RT_TRIM_AB=1`, 17 windows of 10 s after loading,
  each against its two neighbours): render thread CPU 7.53 -> 6.92 ms/frame (-0.70, se 0.07; 1.68 -> 1.52 us per
  draw, se 0.007), process CPU -1.6 points (se 0.6; 188 -> 187 %), frame time at the cap in both (-0.05 ms, se 0.02),
  GPU busy -0.13 ms (se 0.03), no frame over 25 ms in either mode after loading. Standing at one spot (windows 13-20,
  ~4,450 draws): 7.50 -> 6.69 ms. No rendering difference reported in the play-test.
- Shader lookups (new counters, `[rt-ab]` and a 300-frame `[gfx]` line): per frame ~2,600 per stage took the
  generation's fast path and ~1,900 a full lookup, so the fast path hits as before (4c5e11c did not change its
  condition). Of the full lookups, 45 % (vertex) and 78 % (pixel) found the previous draw's shader again: the one
  generation shared by both stages makes a vertex-only change look up the pixel shader too. Lead: a generation per
  stage (VS-only: `SQ_PGM_START_VS`/`FS`, `SQ_VTX_SEMANTIC`, VS texture units; PS-only: `SQ_PGM_START_PS`, PS texture
  units; Vulkan keeps the shared one).
- Switches: `WWHD_RT_TRIM=0` (the old paths), `WWHD_RT_TRIM_AB=1` (`[rt-ab]` lines: CPU, frame time, render thread,
  GPU busy, draws, shader lookups, frames over 25 and 45 ms). In the A/B's old half the old `bind_stage` is one
  extra call per stage. Not measured at 2x. ctest: 125 of 135, the 10 known failures.

### 2026-11-14: controller rumble on the Mac host (not yet play-tested)
- Before, only the SDL host rumbled. The AppKit/Metal host's `has_rumble()` was false, so Settings > Controls > Rumble
  was greyed out. `gfx/rumble_apple.mm` now plays rumble.h's level on every connected controller with haptics. It is
  adapted from nxnative's `dm/host/haptics_apple.m` (NX2Apple engine, docs/reference/services.md):
  - Core Haptics engine on `GCHapticsLocalityHandles` (`Default` if the pad does not list it, or if that engine
    cannot be made or started). The game drives one motor here, so the route is always the one engine both handles
    share, which is what nxnative merges a split route into on Xbox (there, separate left/right handle engines
    override each other when no advanced players exist).
  - An advanced looping player first. If the pad's haptics server has none (Xbox, DualShock 4-mode pads:
    NSCocoaErrorDomain 4097, and the engine is unusable afterwards), a new engine with plain players playing 0.5 s
    pulses that end on their own. A stop only silences them: a plain player cut mid-event left an Xbox pad's motors
    running after the process was gone.
  - Every Core Haptics call is inside `@try` (an engine that stopped on its own raises an NSException). A raise drops
    the engine, and the next effect builds a new one after a backoff (1-8 s).
  - A pad GameController calls a DualShock 4 (Sony 054C / 05C4, 09CC, 0BA0, which includes pads that present
    themselves as one) is driven through its HID effects report (0x11 Bluetooth with CRC, 0x05 USB), both motors at
    the level.
- Threads: a serial queue owns every engine and device. A timer on it reads `rumble::host_level` 60 times a second
  while some motor runs (`rumble::host_active`), then suspends itself. The game's requests wake it
  (`rumble::set_host_wake`), so there are no wakeups when idle and no busy-wait. Main-thread stalls do not matter: the
  Pro motor counts as off after 0.5 s without a refresh, and GamePad patterns end by themselves.
- Still: the settings overlay open, the app not active, and for good from quit (Cmd+Q / willTerminate, before
  `_Exit`), the game's exit (atexit), Restart now (before execv) and the crash handlers. `input::stop_rumble_now`
  waits up to 0.3 s on the queue.
- `WWHD_LOG_RUMBLE=1` logs each pad's route (`[rumble] host: … Core Haptics on Handles`, `has no advanced players …
  plain players`, `DualShock 4 effects report`) and every level sent. Built only. To play-test: horse gallop, hits
  taken, charged attack (low levels may be too weak on rotating motors, as on nxnative), with the overlay
  opened mid-effect and Cmd+Tab away.

### 2026-11-17: release 0.3.0: the Home menu, the menu pause, rumble, the perf work since 0.2.0
- BOTWRecomp-0.3.0.dmg (6,325,005 bytes, tag v0.3.0): main with the Home menu (de065cd, play-tested), the menu pause
  and the game menu style (ba92ab4) and controller rumble on the Mac host (88d7d0f), plus everything since 0.2.0: batched
  commits, encoder sleeps, texture churn rule, partial texture updates, lock-free sync lookup, fetch keys, render thread
  trims and the display-list crash fix.
- Released at the user's word with the menu pause, the game menu style and rumble not play-tested yet; the release
  notes say so. ctest 125 of 135, the 10 known failures; rumble_test passes.
- The player's path from the DMG, mounted read-only, in a scratch home with an empty environment: install with
  --keep-build, 307 files compiled, linked and bundled in 335 s; the binary has the pause, rumble and menu style code.
- 2026-11-17: the menu pause play-tested by the user on the /Applications build (ba92ab4's code): works. Rumble still
  unplayed (not in that build); the game menu style not reported on.

### 2026-11-17: aspect ratio in Settings > Display: 5:4 to 48:9, Match window, Cemu's HUD rules (HUD not yet play-tested)
- A player on an ultrawide asked for 21:9; Cemu's Graphics pack copied into Mods was refused (its TextureRedefine
  sizes; the refusal now says the settings are built in). The inherited `aspect.cpp` hooked Wind Waker's camera and
  nw::lyt addresses, none of which exist in BotW, so the setting was hidden. Now, for BotW:
  - Settings > Display > Aspect ratio is one plain list (the user asked for no more than that): 16:9, 16:10, 3:2,
    4:3, 5:4, Match window, 21:9 (64:27), 24:10, 32:10, 32:9, 48:9; saved as `aspect` (the older `aspectMode` is
    still read). The HUD always uses Cemu's default, Edge HUD. For a run only: `WWHD_ASPECT=21:9`/`window`/`2.4`
    (any shape) and `WWHD_HUD=edges`/`centred`/`stretched`.
  - The run's aspect and HUD placement are fixed the first time the game asks (`latch`): the HUD's panes are changed
    as their layouts are built, so a changed setting applies at the next start (the Display page says so, with
    Restart now). Match window is the TV window's shape at launch; in full screen the screen below the notch
    (`display.mm` tells `aspect.cpp` before the first frame, and reads the saved setting on the main thread).
  - Render targets (`metal_surfaces.mm`): every target the Graphics pack's rules scale with the internal resolution
    (`kRuleRes`), not the GamePad's 854x480 / 864x480, is allocated A/(16/9) wider (or taller), as Cemu widens them
    at 21:9. Depth buffers drawn with a widened colour target follow it (`Surface::aspectMatched`).
  - 3D (`tools/botw_aspect_patches.py`, translation-time sites like the FPS ones; answered by `aspect.cpp`): the
    camera projection's aspect from its viewport (0386D020) becomes A for 16:9 viewports (Hor+); for pictures
    narrower than 16:9 its fovy (0386CFE8, radians, into setFovy) widens instead (Vert+); the inventory's 3D Link
    (02E2C578) has its aspect scaled by A/(16/9); grass culling factor (035B0A38) (16/9)/A. Read-only data Cemu's
    pack patches (101BF8E8, 1030A57C, 1036DD4C: 16:9; 1047BFB8: 120 -> 60) is written once at the latch.
  - HUD and menus, wider than 16:9 (`aspect_hud.h`, `aspect_hud.cpp`): Cemu's way. The first build narrowed the
    whole layout projection (everything in a centred 16:9 block); the user's play-test: works, but the HUD is not
    scaled properly, do it as Cemu does. Cemu's Graphics pack changes panes one by one as a layout is built
    (patch_GUIAspectRatio.asm, 2,900 lines of PowerPC: by screen, by the last parts pane, by pane name, to some forty
    routines that scale a pane's x by (16/9)/A and move it to the edge or keep it around the centre; backgrounds and
    fades stay stretched and cover the picture). `tools/botw_hud_rules.py` turns the pack's decision code into a
    table (`aspect_hud_rules.inc`, 598 steps, 17 routines used; the pack is read from the developer's Cemu folder,
    never shipped), `aspect_hud.h` walks it and has the routines, `aspect_hud.cpp` applies them at the pack's five
    sites: pane built (03C496B8), screen created (03A3EDC4, name in the caller's r24 as the pack takes it),
    animated x of the sensor gauges (03C46298), map open/close (02F60204), pane-based projection of the weather
    pane (03C56CD0). HUD placement: Cemu's Edge HUD (Centered HUD and no fixes only through `WWHD_HUD`). Differences from the pack: its "Alt" padding uses the render width in pixels, here it is
    the same as the normal padding (the 720-line size); the map routine tests the mode it meant to (the pack
    compares r4); a layout's width is widened once per loaded layout, not again on every rebuild.
  - Narrower than 16:9: the pack's rules would push menus off the sides (its Square HUD mode is "experimental"), so
    the HUD is stretched to the taller picture as in Cemu, or with `WWHD_HUD=centred` keeps its shape in a 16:9 band: nw::lyt's
    LoadProjectionMtx (03C479D4, upload at 03C479F8) and nw::font's text draw (0421A3A8, upload at 0421A784) tag
    their projection upload and the render thread narrows it (OP_SET_PROJ_REGS) for the 16:9 TV picture.
  - At 16:9 every site returns the game's values and nothing is changed or tagged.
- Play-test 1 (user, MacBook Air, 16:10 screen; first build): 16:10, 21:9 and Match window (1.595) switch and draw;
  HUD "not scaled properly" (that build: centred block).
- Movies: play-test 3 (user, a Champions' Ballad memory at 21:9) showed them stretched a third too wide. The
  bundled Graphics pack already has Cemu's movie shader (7cd338ce4c6ea935, replaced in every run); it pillarboxes
  when `$ultrawideHUDMode` is non-zero, with `$width` the wide width. `graphic_packs.cpp` now gives the pack those
  values when the run is wider than 16:9 (no other bundled shader reads `$width`/`$height`). Play-tested (e065e93,
  21:9): works.
- The P key started a debug frame capture (a 23.5 s stop and 1.1 GB the user took for a hang when opening the map,
  in 0.3.0 too): capture is on F12 only now (6f53067).
- Play-test 2 (d0f47bc, the plain list): works. Not checked in game yet: dialogs' choice cursor (the "Alt"
  padding), the inventory's Link, and that 16:9 is unchanged. `WWHD_ASPECT_LOG=1` logs every
  screen and every pane changed (`[hud] screen / parts / pane: x, scale`).
- Builds clean on the worktree's own gen (re-translated: the 8 files with sites differ from main's); ctest 126 of
  136, the 10 known failures, with the new `aspect_hud` test (the table's decisions and the routines' arithmetic at
  21:9) and the translator package test's site check. In /Applications for the user's play-test.

### 2026-11-17: release 0.3.1: aspect ratio, P capture key gone, a shorter installer README
- BOTWRecomp-0.3.1.dmg (6,325,997 bytes, tag v0.3.1): main at b748959 (aspect ratio in Settings > Display, movies
  pillarboxed, capture on F12 only) plus the installer README rewritten player-first (the DMG's Read Me). ctest 126 of
  136, the 10 known failures. The player's path from the DMG in a scratch home with an empty environment: installed in
  370 s, the binary has the aspect ratio setting. The aspect HUD's dialog cursor, inventory Link and 16:9 unchanged are
  still unchecked in game.

### 2026-11-17: two controller reports: Settings with the controller (play-tested, works), and a crash taken for a quit (lock not yet confirmed in play)
Reported: "the game closed when i pressed select button on controller. and i cant navigate settings with controller.
when i press a or right dpad to get into sub menu it doesn't work".
- **Settings navigation (7479013).** The sidebar and the page were child windows flattened into one Dear ImGui
  navigation scope. ImGui only moves sideways to an item that overlaps the focused one vertically, and counts an
  item off to the side as above or below: Right on a sidebar row stayed there unless a widget sat at the row's
  height, A chose the page and left the focus on the row, and Up / Down inside a page went to the nearest sidebar
  row. Each pane is now a scope of its own and `overlay/pane_focus.h` hands the focus over: A or Right on a row
  opens the page with the focus on its first setting; B, or Left with nothing left of the focused setting, goes
  back to the row; B on the sidebar goes back / closes as before, Esc as before from anywhere; B while a slider is
  being edited only ends the edit (it also closed the menu). ctest `overlay_pane_focus` drives a window laid out
  like the settings window through `gamepad_nav.h` (22 presses); `overlay_pane_focus_before` is the old layout.
- **"Closed on Select": a crash in the game's play report recorder, not a quit.** The run ended 18:40:08 with
  `captures/crash-20261117-184008.log`: signal 10 at guest address 44 in 0308E7E8 (a list push), on both
  "ActorCreate" threads (cores 0 and 2) at once, inside 038DED98 with `this` = the object of the game's
  "ProductReportBackGround Thread". That object keeps a pool of 1000 entries (free list +0xC0, used list +0xB4) that
  038DED98 fills and 038DE8EC (report thread, core 1) sends through nn::boss and frees, and the game takes no lock
  anywhere on those paths. Two adds at once pop the same free entry, the free list then points into an entry's
  text (r28 = 656D6768), and the next add gets no entry and writes through null + 0x40. It is the game's own race
  (three real cores on a Wii U too) and rare: first crash of this kind in six weeks of crash logs. Select / Minus
  is the controller's Options button: a press is the game's map, held 0.5 s it opens Settings; nothing quits on
  it, and whether the map set the race off or only coincided is not known. Not the freeze watchdog (it only logs;
  no `[freeze]` line). The 16:05 run's `[quit] answer: Quit` was an ordinary Cmd+Q: the quit prompt is an NSAlert
  no controller code answers.
  Fix (e57cf34): `tools/probe_recomp.py` (REPORT_LOCKED) emits the two functions as `f_X_report` behind a wrapper that takes
  `botw_report_lock` (threads.cpp: a guest mutex at the fake address C0FFEE20, so a waiting thread gives its core
  up). The recorder only runs for the first 1000 entries of a session here (nn::boss Task::Initialize fails, the
  entries are never freed, later adds return at once), so the lock costs two uncontended mutex calls per add for
  those and per call after. Only code_213.c changes; installs re-translate (the stamp covers probe_recomp.py).
- Built (`build/rt/wwhd`, with the regenerated code_213.c); ctest 128 of 138, the 10 known failures, with the two
  new `overlay_pane_focus` tests; the translator package test's new wrapper check passes. The game was not run:
  no frame time or CPU % measured, and the app in /Applications is still the build before these two commits.
  To play-test: Settings with the D-pad and A (into a page, around it, B and Left back out, L / R), and Select
  in game (the map) over a few sessions; a crash log in `captures/` naming 0308E7E8 again would mean the lock
  missed a path.
- Play-tested by the user the same evening (v0.3.1+4 in /Applications): "settings navigation works now with
  controller". The play report lock can only be confirmed by the crash staying away over more sessions.
- Seen on the way, not touched: `pad_delivery_test` does not link (`hle_traced` undefined), one of the 10.

### 2026-11-17: the Controls page draws the connected controller (not play-tested)
Asked: "instead of emulating wiiu gamepad how bout we hook switch pro, xbox, playstation, steam controller directly
removing a layer ... make this window show whatever controller we've connected".
- **No layer to remove.** The game is the Wii U binary: it reads input only through `VPADRead` (GamePad) and
  `KPADReadEx` (Pro Controller), and the Switch release's Pro Controller code is not in it. What sits between a
  pad and those calls: GameController's values polled 240 times a second on the main thread (25 floats per pad),
  the release gates, the mapping and dead zone (`input_map::controller_state`), a mutex-guarded copy, and the
  HLE call writing the 0xAC-byte VPADStatus on each read. That is microseconds per frame; the only
  latency is the poll interval (4.2 ms at most, about 2 ms on average, against a 33 ms game frame). Nothing is
  lost that the game could use: triggers are digital on the Wii U (ZL / ZR are bits), the gyro and accelerometer
  go through (`motion/`), rumble is one on/off motor in the game. A DualSense's touchpad is not read (the GamePad
  touch screen is the mouse). Nothing built for this part.
- **The page (Settings > Controls) shows the pad in the player's hands.** `input_map::pad_kind` takes
  GameController's productCategory and vendorName for an Xbox, DualSense, DualShock 4, Switch Pro (and a Joy-Con
  pair), Steam or generic pad; `gfx/input.mm` reports the controller used last (the first connected until one is
  used; `[input] Controls page shows ...` in the log, with the names the system gave). `overlay/controls_view.cpp`
  then draws that controller (schematics made in code: sticks, D-pad, face and small buttons where that pad has
  them, PlayStation's shapes, the touchpad / trackpads as decoration) with its own names, and each Wii U input's
  callout line goes to the button it is bound to; an unbound input keeps its row and loses its line. The chips,
  the list view, the status line and the gyro recalibrate list use the pad's names ("L2", "ZL", "Create"). The
  rows stay the Wii U inputs (the game's prompts name those) and controls.json is unchanged. With no controller
  connected the page is as before: the Wii U GamePad or Pro Controller, whichever is chosen. The macOS Input >
  Controls... window keeps its Wii U drawing and only takes the names.
- **Found on the way:** a click on a part of the drawing never started a rebind in the overlay (the part under
  the mouse was unknown while the button was down, so only chips worked). Fixed.
- ctest `overlay_controls_view` (`controls_view_test`): every controller laid out and drawn without the game,
  the mouse swept over it (every input keeps its three chips, every bound input can be picked on the drawing),
  clicks, rebinding, the names real pads report; `--bmp <prefix>` writes a picture of each drawing. ctest 129 of
  139 (the 10 known failures). `WWHD_TEST_PAD_KIND=xbox|dualsense|dualshock4|switchpro|steam|generic` shows a
  drawing without a controller. The game was not run: the drawings were only seen through the test's own raster,
  and no real controller's names were read (none was connected). Steam Input's virtual pad is not a
  GCController on macOS (upstream 64025079, 24b08dbc), so a Steam Controller run through Steam is not seen at
  all: not handled here.
  To play-test: Settings > Controls with each pad; plug one in and pull it while the page is open; with two
  connected, press a button on the other; rebind from a chip and by clicking a button on the drawing.

### 2026-11-17: a controller run through Steam Input works (Steam's virtual pad read over IOKit; not play-tested)
Follow-up to the entry above: the port read controllers only as `GCController`s (`gfx/input.mm`; IOKit was used
for nothing but the DualShock 4's rumble reports). Started from Steam, or with Steam Input on for a pad, a
controller reaches macOS as Steam's virtual HID pad (Xbox 360 IDs 045E:028E, named "GamePad-<n>"), which
GameController claims and never shows: the 2015 Steam Controller, which macOS sees no other way, did nothing.
- **The reader** (from upstream ZeldaWWHDRecomp 64025079, 24b08dbc, ddb12921, bd7a5743; only this part was
  taken): an `IOHIDManager` on the main run loop matches gamepads and joysticks, and
  `platform/hid_gamepad.h` admits exactly that one device (virtual, those IDs, that name). Every other device
  is left to GameController or left alone, with one `[input] HID device ignored: ...` line naming it and why (the
  line to read if Steam's pad is ever not recognised). Its values go into the same per-device list as a
  GCController's (`devices_values`), so the mapping, dead zone, release gates, the settings overlay's navigation,
  rebinding and the Input > Controls... window take it unchanged. Steam's own numbering is used (stick clicks on
  7 / 8, Start / Back on 9 / 10, the D-pad as buttons 12 to 15). The Automatic face preset takes it as an Xbox pad
  when GameController has no pad of its own.
- **No double input from a Steam Controller GameController also shows:** with exactly one such controller and
  one virtual pad, the virtual pad takes over once it has reported an input, and the GameController one comes
  back when the virtual pad goes. Any other combination is not guessed at: every pad stays live. A pad of another
  make with Steam Input on for it is still read both ways, as upstream does (the same press twice, merged by
  maximum; a Steam remap of such a pad would add to the pad's own buttons, not replace them).
- **Controls page:** the virtual pad is reported like any pad (`input_map::note_host_pad`), drawn as the
  generic controller named "Steam Input controller". It is drawn as the Steam Controller only with one virtual
  pad and either one Steam Controller among GameController's pads, or Steam Controller hardware in the I/O
  registry (Valve 28DE: 1102, 1106, 1142, 1302, 1303, 1304; looked up, not opened) while GameController shows
  no pad at all. The IDs are SDL's and Linux's, not checked against hardware here.
- **Not covered:** rumble and gyro for a pad that exists only as the virtual pad (it has neither; they still
  work when GameController shows the physical controller too, as before). Input in the background: HID values
  keep arriving when the app is not in front, so the reader reports nothing then, as GameController does.
- **Cost:** values arrive by callback when a button or axis changes; nothing is polled from the device. Per
  240 Hz poll: nothing with no virtual pad (one empty-list test), 0.23 µs with one (timed outside the game,
  the list's allocation included), about 0.006 % of a core. No waits of any kind.
- ctest `hid_gamepad` (`hid_gamepad_test`, 122 checks: which device is admitted, the element table, the pairing
  and drawing rules); ctest 130 of 140 (the 10 known failures). `WWHD_NO_HID_PAD=1` switches the reader off.
  Not run with the game, and no Steam virtual pad was connected: the device's IDs, name and numbering are
  upstream's, read from a 2015 Steam Controller.
  To play-test: start the app from Steam (added as a non-Steam game) or with Steam Input on for the pad; the
  log should say `[input] Steam Input's virtual pad connected`; Settings > Controls shows the pad and lights
  what is pressed; sticks, triggers, D-pad and Start / Back do what they should in the game; rebind one input
  from the page; quit Steam while it runs (the pad should go, or fall back to GameController's).

### 2026-11-17: the Controls page shows vector pictures of the controllers (play-tested 2026-11-18: works)
The page of ed99f2d was play-tested the same evening ("your session work works"), but the controllers drawn in
code did not please: "can u get open source images from web for each controllers?". Public-domain photos from
Wikimedia Commons were tried first and turned down ("i dont like this realistic style vector ones would look
better").
- **The pictures** (`runtime/data/controllers`, all CC0; README there): the Xbox One and DualShock 4 drawings of
  TheHoodieGuy02's "8th Gen Console Vector Gamepad Collection" (opengameart.org) as they are. No open vector
  drawing of a Switch Pro Controller or a DualSense was found (Commons, OpenGameArt, itch.io: only button
  prompts), so `tools/controller_images.py` makes those two in the set's style from its parts (`switchpro.svg`:
  a body drawn in the script, the Xbox drawing's sticks and D-pad, the Joy-Con drawing's letters and Home icon;
  `dualsense.svg`: the DualShock 4 with a new body, a dark centre, plain symbols, no lettering or light bar).
  A GitHub pack with all of them under an MIT label was left alone: its author says most of it is ripped from
  the platform holders' own art. Steam and generic pads keep the page's own drawing, and so do the Wii U
  GamePad and Pro Controller shown without a controller.
- **How:** the script renders the drawings 1000 pixels wide (`tools/svg2png.swift`) into HEIC with alpha,
  137 KB for the four; CMake puts each into the executable (`__PADS,<name>`), `platform/controller_picture.mm`
  decodes it with ImageIO, the overlay keeps it as a texture. `controls_view.cpp` lays the inputs out as spots
  on the picture (`picture_def`, printed by the script from the drawings' own coordinates) and draws over it
  only what is pressed or picked; each callout's line ends on the rim of its button. `WWHD_PAD_PICTURES=0`
  brings the drawings back.
- ctest `controller_pictures` (the sections of a test executable, decoded: size, clear corners, solid
  controller) and `overlay_controls_view` with the picture layouts (every input pickable; `--bmp ... --pictures`
  renders the page with the pictures); ctest 131 of 141, the 10 known failures. The game was not run: the page
  was seen through the test's raster only.
  To play-test: Settings > Controls with each pad: the picture, the lines ending on the right buttons, a pressed
  button lighting up on it, a click on a button of the picture starting a rebind.
- **Play-tested 2026-11-18** (the app built from f705f32): "works". The report does not say which pads were
  connected, so the four pictures are not each confirmed on a real pad.

### 2026-11-18: time played (Home menu, Settings > Language & About; play-tested: works)
- `runtime/src/play_time.h` (header only): the seconds played, kept in `<config dir>/playtime.txt` as two lines,
  `played` (this port) and `earlier` (carried over from other versions of the game: Cemu, a Switch emulator, a
  console; written by hand, the port only reads it). Shown as "84 h 20 min played" under the Home menu's list and
  as "Time played" with the split under About.
- Nothing runs while playing: no thread, no timer, nothing per frame. The clock is read at the start
  (`play_time::start`, main.cpp), when the game closes a `game_data.sav` it wrote (FSCloseFile, hle/fs.cpp: the
  time goes to disk with the save, so a crash loses at most the time since the last in-game save), in
  `render::shutdown` (Quit and Restart leave with _Exit / execv) and in an atexit handler (the game's own exit());
  the menus read it only while they are drawn. CLOCK_UPTIME_RAW: sleep does not count; time in the menu or paused
  does, as in Cemu and Ryujinx. Each note re-reads the file first, so two copies of the game do not lose time.
- Scripted and headless runs do not count (WWHD_HIDDEN_WINDOWS, WWHD_EXIT_AT_FRAME, WWHD_NO_HOST_INPUT,
  WWHD_KEYS, WWHD_CONTROLS_SELFTEST), nor WWHD_PLAY_TIME=0; WWHD_PLAY_TIME_FILE=path for tests.
- Where other versions keep theirs (for seeding `earlier`): Ryujinx and its forks in
  `~/Library/Application Support/Ryujinx/games/01007ef00011e000/gui/metadata.json` (`timespan_played`), Cemu in
  `mlc01/usr/save/system/pdm/80000001/PlayStats.dat` (big-endian: count, then per title id high, id low, minutes,
  launches u16, first and last day u16; settings.xml's `time_played` can be 0), and the game itself in every
  `game_data.sav` as the s32 flag `PlayReport_PlayTime` (seconds of that save's play, counted by the game in
  this port too).
- **Play-tested 2026-11-18** on the /Applications build: "works"; the file went from 12747 to 12790 s over the
  session.

### 2026-11-22: view distance sliders (Settings > Graphics > View distance; play-tested: works)
- Cemu's Draw Distance pack (Mods/DrawDistance, Crementif, CC0) as live sliders: people/enemies/animals 0.5-1.5x,
  buildings/rocks/bushes 0.75-1.25x, trees and grass in the pack's six levels, distant texture detail -3..+2.
  Upper ends are the pack's maxima without its Extended Memory pack (the port keeps the Wii U memory layout and
  the game's fixed heap sizes).
- Game code: `DISTANCE_SITES` in `tools/botw_cheat_patches.py` (5 sites, the cheats' mechanism: the game's own
  instruction unless a value is set), read from `botw_distance[]` (`runtime/include/botw_distance.h`). Grass is
  the pack's data word 1030A774, written by `mods/distance.cpp`; tree and grass are checked against the v208
  values (0.5, 1000) before anything changes. Texture detail adds to the shader LOD bias of BC1-BC5 textures
  (metal_draw.mm; Metal only). Defaults run the game's code unchanged. WWHD_DISTANCE=off for a run.
- Settings sliders now step with Left/Right (d-pad, left stick, arrow keys) while focused, without A first, and
  Left on a slider no longer leaves the page (`PaneFocus::keep_left`). Not play-tested with a controller yet.
- Frame time and CPU % at the higher settings not measured.

### 2026-11-22: More memory (Settings > Graphics > View distance; play-tested: works)
- Cemu's Extended Memory pack (Mods/ExtendedMemory, CC0) as a boot-time switch (host setting moreMemory,
  WWHD_MORE_MEMORY=0/1 for a run). On: MEM2 0x10000000-0xA0000000 (OSGetMemBound, the default heap and the GPU
  mapping follow), overlay arena 0xA0000000 + 0x40000000, and the pack's 27 heap sizes (main game heap +1.25 GiB,
  resource heaps, Havok, terrain, ForestRenderer, overlay FixedHeap/MoveableMemory, PlacementMgr) at
  `MEMORY_SITES` in `tools/botw_cheat_patches.py`, asked through `botw_more_memory()` (`runtime/include/botw_memory.h`).
  The sliders then go to 2x actors and 1.5x objects. Off: the Wii U layout and the game's own heap code.
- Layout (`runtime.h mem::Layout`): the runtime's own region (stacks, OS structs, host scratch, fixed slots) sat
  inside the larger MEM2 at 0x60000000; with More memory it is at 0xE4000000-0xF4000000 (after the foreground
  bucket's GPU mapping). Data-import storage moved from 0xC1000000 (inside the larger overlay arena) to 0xF6000000
  for both layouts (`DATA_IMPORT_BASE`, recomp.py). Import and host-function numbers (0xC0000000, 0xC2000000) are
  call targets only, never memory. The Mod SDK region 0x7F000000 is inside MEM2, so no SDK module loads with it on.
- Play-tested 2026-11-22: works. Log of that run: OSGetMemBound(2) 105DC000 size 8FA24000, overlay arena
  A0000000 size 40000000, 68k+ frames without a fault. Host footprint, frame time and CPU % at 2x / 1.5x not measured.

### 2026-11-23: index runs (Metal; on by default; play-tested: picture fine)
- Draw-run census (`WWHD_DRAW_RUN_CENSUS=1`, `gx2/draw_run_census.h`): upstream's instanced rule (draws differing only in
  VS uniform block addresses) joins ~1 draw/frame in BotW, so only the index runs were ported (ZeldaWWHDRecomp
  546255ba, `gx2/draw_runs.h`). Consecutive indexed triangle lists/strips (same primitive, index type, base vertex and
  base instance, one instance) with no register value changed and no command between them become one draw: one
  contiguous range, or the indices copied into host scratch that metal_draw reads (`render::g_host_indices`; no guest
  ring). Strips are joined with zero-area triangles at each piece's parity. Non-indexed lists whose vertices follow on
  are joined too. Breakers: changed register writes, every other op (fences, invalidates, queries...), the end of a
  render-thread batch; no runs with a geometry shader or stream out on; a restart index in a strip draws piece by piece.
- Town A/B (`WWHD_INDEX_RUNS_AB=1`, 7 on / 8 off windows, 60 fps cap): draws 4,230 -> 3,730/frame (~670 draws in ~172
  runs, 69 copied, 0 refused), render thread 6.65 -> 6.47 ms/frame (lower in 7 of 7), GPU busy 13.74 -> 13.49 ms,
  CPU 200 -> 199 % and 102.6 -> 102.4 mJ/frame (noise). Joins ~500/frame vs the census's 700 (fences break runs here).
  `WWHD_INDEX_RUNS=0` turns them off.

### 2026-11-24: release 0.4.0: view distance, More memory, controller pictures, time played
- BOTWRecomp-0.4.0.dmg (6,539,688 bytes, tag v0.4.0): everything since 0.3.1 (view distance sliders, More memory,
  Controls page pictures, Settings with a controller, time played, the play report lock, index runs, the SDK 26
  build fix of issue #6). The kit now carries the controller pictures (`kit/data/controllers/*.heic`, linked as
  `__PADS` sections from `@KIT@`); the first build stopped on their absolute paths in the link line. The player's path
  from the DMG in a scratch home with an empty environment: installed in 390 s, the binary has all four `__PADS`
  sections at their file sizes. The Steam Input pad (5ead565) is still unplayed (no Steam Controller).


### 2026-11-27: amiibo (Settings > Controls > amiibo; not play-tested yet)

nn_nfp is no longer a stub. A dump file (.bin, 532-572 bytes) chosen in the overlay waits on the GamePad
reader until the game searches (amiibo rune), signals the activate event, and is lifted 1 s after the game
unmounts it (5 s if never mounted), signalling the deactivate event. Tag info, ROM/common/register info and
the application area (Wolf Link's TPHD data) come from `hle/amiibo_tag.cpp`, which decrypts with Cemu's
key derivation and master keys (MPL-2.0, attributed); own SHA-256/HMAC/AES-128, no OpenSSL. BotW imports no
write/create/flush, so dumps are opened read-only. `amiibo_tag_test`: crypto vectors and round trip; a
scratch harness of Cemu's AmiiboCrypto.h on CommonCrypto agreed both ways. No real dump tried yet.
### 2026-11-29: render-thread lookasides (Metal; on by default; play-tested: picture fine)
- Shader generation per stage (`g_shader_gen_stage`, `register_class.h` metal_key_stages: which stage's key each
  register feeds; PS input table, VGT_GS_MODE and the rest count for both; wide keys and WWHD_SHADER_KEY_ALL_* both).
  The shared `g_shader_state_gen` stays for Vulkan. Last draw's pipeline (compared by everything pipeline_key reads,
  ready pipelines only) and depth-stencil state kept. Frame-end surface frees drop only their own texture views
  (`g_views` entries carry their TexView) instead of clearing all; the rescale path still clears all.
- A/B (`WWHD_LOOKASIDE_AB=1`, 26 on / 26 off windows, moving around, 60 fps cap): render thread 1.69 -> 1.61 us/draw
  (steady ~2,840 draws/frame: 4.51 -> 4.14 ms/frame), CPU % and mJ per draw ~1 % lower (noise). Pixel full lookups
  that found the previous shader 300-770 -> ~30/frame; pipeline lookaside hits ~80 % of draws, depth state ~97 %;
  texture views made 8-114 -> ~1/frame. `WWHD_LOOKASIDE=0` turns all three off; `WWHD_VERIFY_SHADER_GEN=1` not run.

### 2026-11-29: encoding trims (Metal; on by default; play-tested: picture fine)
- `q_raster` skips a raster record identical to the pass's previous one (reset when a pass begins); the encoding
  thread publishes its progress every 16 records, at a batch's end and before blocks / pass begin / pass end.
- A/B (`WWHD_ENCODE_TRIM_AB=1`, 10 on / 11 off windows at ~3,350 draws/frame): records 4.83 -> 3.89/draw (~3,100
  raster records skipped/frame), encoding thread busy 0.959 -> 0.933 us/draw, render thread 1.658 -> 1.635 us/draw,
  CPU % per draw the same, mJ ~1 % lower (noise), render-thread waits unchanged. `WWHD_ENCODE_TRIM=0` turns them off.

### 2026-12-05: Game style menus redone with the game's own pieces (play-tested: looks good)
- Settings > Display > Menu style > Game style now reads its look from the user's game files at run time
  (nothing stored in the port): the menu font Normal_00 (content/Font/Font_*.sbfarc) as a Dear ImGui font source
  with the system font merged for missing characters, and BFLIM pictures from Layout/Common.sblarc in
  Pack/Bootup.pack: message-window corners and side brackets, the cursor's corners and glow, the Sheikah eye,
  the diamond rule, a fade band and the shrine-wall swirl pattern on near-opaque slate panels.
- `overlay/game_ui_art.cpp` decodes BFLIM / BFFNT (GX2 tiling via LatteAddrLib, BC1-5; font sheets are stored
  bottom-up); `overlay/game_style.cpp` holds the font loader and drawing helpers, each with a plain fallback.
  One-time load under 50 ms each. `game_ui_art_test` (synthetic BFLIM) and `game_style_preview <game> <bmp>`
  (the style without the game; the picture holds game lettering, keep it out of the repo).

### 2026-12-05: FXAA with an edge walk; code mods kept off after a start that never got going
- FXAA (key 8, Graphics menu), Metal `display.mm` and Vulkan `present.cpp`: low-contrast areas left alone, the
  edge's two ends found by a walk along it, pixels moved across it by at most half a texel plus a capped blend
  for one-pixel details (idea from nxemu 563ba3f, written anew). Offline A/B on a test picture: the old
  console FXAA doubled small text, the new one keeps it as with FXAA off. Play-tested: looks good.
- Code mods: `code_mods_starting.txt` (next to the Mods folder) names this start's code mods until 600 frames
  are drawn or the game quits / restarts normally (`mods::patches::leaving` from `render::shutdown` and the
  rebuild restart). Found at the next start: those mods stay off (saved off), named in a notice over the game
  and on their Mods card (idea from BOTWRecompAndroid #656). `code_patches_test` covers both starts.

### 2026-12-16: AX sound filters and packed waiting shader sources (from upstream WWHD)
- Sound (`hle/ax.cpp`, `hle/ax_resample.h`, upstream 9add5573, #995): voices the game sets to a 4-tap SRC type
  use the DSP's 4-tap polyphase filter (64 phases, three strengths) instead of a straight line, and the 32 -> 48 kHz
  step is a 72-tap polyphase low-pass instead of Cemu's linear upsampler. `ax_resample_test`: flat to 12 kHz,
  images >= 88 dB down. `WWHD_AX_LINEAR=1` restores the old sound for A/B.
- Metal (`gfx/metal_draw.mm`, upstream 43433c90, #503): shaders replayed from the cache wait LZ4-packed until they
  compile (we already freed the MSL after a compile, 62db779). Memory saving not measured.
- Played 2026-12-16 with both: no problems reported, performance "extremely good" (not measured, cause unknown).

### 2026-12-22: draw trims (render thread -0.18 ms/frame)
- Shader programs are hashed again only after a write to their pages (`program_hash`, write_watch.h; ~470 -> 3 a frame)
  and the render thread's short compares are inline (`same_bytes.h`). `WWHD_DRAW_TRIM=0` off, `WWHD_DRAW_TRIM_AB=1`
  alternates ([drawtrim-ab]). A/B in a town at 60 fps, 25 windows, ~4,700 draws/frame: render thread 6.65 -> 6.47 ms,
  CPU % and GPU busy the same, no program change missed. Play-tested, picture fine.
- `WWHD_ALIAS_CENSUS=1`: copies into render targets that share a guest address: 9.1/frame, 8.0 MiB, of which only
  0.1 MiB come before a draw that could cover the target. Nothing to skip there.
- `tools/bench/metal_submit_bench.mm`: submit cost follows passes, draws and textures; the number of command buffers and
  a residency set hardly matter.

### 2026-12-22: registers in C locals in 9,059 more functions (town: CPU 158 -> 146 %)
- Step 1 of `docs/translator-plan.md`, on by default (`WWHD_RECOMP_NONLEAF_FP=0` when translating: off). The functions with calls that round
  to single precision now keep guest registers in locals too. `tools/verify/xlate_diff.py`: old and new C agree on
  all of them.
- In-run A/B (`WWHD_GAMECODE_AB`, `tools/gamecode_ab.sh`, `tools/bench/gamecode_ab.py`), town at 1.5x, standing still, 13
  pairs: guest threads -1.42 ms/frame, process CPU -10.6 points, CPU energy -4.6 %/frame; frame rate no better (51.9 ->
  51.0 fps).

### 2026-12-22: effect shaders prepared while installing (optional; play-tested, effects look right)
- `wwhd --prepare-shaders` reads the effect sets (EFTB) in the player's own files (`gfx/effect_shaders.cpp`), derives the
  Metal shaders and pipelines their emitters use and compiles them, so macOS's shader cache has them before the first
  draw. Installer checkbox "Prepare effect shaders" (on), `botw_setup.py --prepare-shaders`; a failure is only noted.
- Compared with a recorded play cache: 811 of 812 effect vertex shaders, 416 of 421 pixel shaders and 871 of 897
  pipelines come out the same. Materials aren't covered: the archives hold far more than is drawn, and don't say which.
- Installer step on an app with an empty Metal cache: 5,169 programs, 8,775 pipelines in 91 s (M4, busy with other
  builds), 5 s when run again; 295 MB of macOS's cache. How much less an effect stutters in play: not
  measured against a run without it; one session after preparing met 14 new shaders and waited 3 ms for compiles in all.
- Fixed on the way: binding a vertex shader now clears the attribute slots it doesn't name (`SQ_VTX_SEMANTIC_CLEAR`).
  Left over from the shader before, they made one effect program compile again for each shader it followed (917 -> 812
  effect vertex shaders in the recorded cache). Effects recorded before this compile once more when next seen.

### 2026-12-22: release 0.5.0: lower CPU use, effect shaders prepared, game style menus, amiibo
- Tag v0.5.0 (afa09f1). Installed from the DMG in a scratch home with "Prepare effect shaders" on: 6 min 4 s in all, the
  shader step 36 s, and the installed app then finds them all cached (2 s). The release build itself was not played;
  the same code was, as a dev build. amiibo has still not been play-tested.

## Audio investigation (parked 2026-10-11)
Symptom: no world audio. AX stats (`WWHD_AX_STATS=1`): zero voices ever acquired outside the menu.
Menu cursor sounds untested.
- Cemu reference log (`build/cemu_audio.log`, Audio API + PPC context): setup calls are identical to
  ours; Cemu then calls `AXSetAuxReturnVolume` + `AXRegisterAuxCallback(..., 03C1D838)` from
  LR 03C1DE5C (f_03C1DCE4) ~1.5 s after AXInit, and acquires voices from the AX frame callback.
- That code is the handler `03C1EB34` of aal command channels at 105983B0 / 10598870 (two
  OSMessageQueues each, consumer `03C1525C`). In ours nothing is ever submitted to them.
- Submit to 10598870 is `03C1942C`, called each frame from `03BE6920` only if
  `ld32(foundation+0x890)` (here 3DC11910, holder 3DC1190C) is non-null. It is always null; a
  hardware watchpoint shows nothing ever writes it. The only static setter found (`03C18D04`) is
  reached only via destructors (037DB2C8, 03BB11B8) or an unconstructed class (vtable 1027BA28).
- Next: find what writes foundation+0x890 in Cemu (Cemu PPC debugger memory-write breakpoint; an
  execution breakpoint on 03C18D04 crashed Cemu). Tools: WWHD_TRACE_LIB, WWHD_TRACE_MSG,
  WWHD_WATCH / WWHD_WATCH_R3, tools/callgraph.py, tools/cemu_gdb_stack.py, lldb recipes in build/*.lldb.

## Session 1 end state (2026-10-11)
Done after the first commit: point limits, nn_aoc (DLC loads), overlay arena mapped for the GPU,
stream-out (GX2 regs + OP_STREAMOUT_UPDATE + Metal sb binding, useTFViaSSBO). The last
stream-out fix (useTFViaSSBO) is built but not play-tested yet.
Next: play-test stream-out (look for "stream-out draws so far" in the log and shader-failed staying
at 0), save thumbnails are black (GPU-to-guest readback), performance (~25 fps at 1x), audio (above).

### Audio, later lead (2026-10-12)
Comparing with Cemu showed the AX frame callback (03C23E1C) is fine: it runs every frame and the init flags
(1047F1DC, 1047F1DF) are set. Inside it, f_03C23BF8 loops over 96 voice slots and calls f_03C23B50
(the whole voice/mix subtree, ~30 functions) only for slots whose flag byte (array at 1047F1FC) is nonzero.
No slot ever becomes active, so the gap is upstream: the game never *requests* a sound. Tools:
`WWHD_PEEK=addr:len`, build/axcb.json (reachable set), lldb recipe build/axcb.lldb.

## State at the end of session 1 (2026-10-12)
Playable: boots, intro, Great Plateau, menus, NPCs, saving, DLC mounted, ~30 fps at 1x on an M4.
Not working / open, in the order I would take them:
1. **Hitches.** `[hitch]` log lines (frames over 45 ms, WWHD_HITCH_MS) showed 47 of 62 hitches came with
   bursts of new pipelines (hundreds in one frame). Cause: the cache replay queues ~60k pipelines but
   built 16 + 16 shaders per frame. cache_warm_step now has a time budget scaled by frame slack
   (WWHD_WARM_MS=0 restores the old fixed counts, WWHD_BG_COMPILES caps compiles in flight).
   **UNTESTED**: compare `[hitch]` counts with the previous session (62 hitches, 47 with >=20 pipelines).
2. **Vertex shader variants.** The remaining shader-variant growth is vertex shaders split by the pixel
   shader's input layout (WWHD_KEY_DIFF=1 prints the fields). Fix idea: name VS outputs / PS inputs by
   semantic id so the two stages do not depend on each other (Metal links `[[user(...)]]` by name);
   unfed PS inputs become constants (see linkPSInputsToVS, GLSL header). Touches LatteDecompilerEmitMSLHeader.hpp.
3. **Audio** (see "Audio investigation"): the game never requests a sound.
4. Black save thumbnails (GPU -> guest readback), real occlusion queries, 60 fps / resolution options.
Done this session beyond the first commits: base instance, point limits, DLC, stream-out (also without a
render target), per-page surface index for texture invalidation, shader cache writer thread, shader keys
limited to the texture units and stage registers a program reads (cache 1.1 GB -> 0.25 GB), Cemu's fast
tile decode written straight into staging memory (verified on 27k textures).
Debug switches: WWHD_TRACE_LIB, WWHD_PEEK, WWHD_AX_STATS, WWHD_KEY_DIFF, WWHD_VERIFY_DETILE, WWHD_HITCH_MS.

## Audio status (2026-10-12)

Working: menus, title and gameplay sound. Two fixes: OSWaitRendezvous counted callers instead of
cores (aal initialized nw::snd's SoundArchivePlayer before its launcher thread set up the sound
system, so the game never sent a real command), and AX voice positions overflowed 32 bits (ADPCM
nibble addresses of sample data at 0xA5xxxxxx). Open: a burst of noise was heard once after loading
a save; if it recurs, suspects are the per-voice biquad/LPF filters (BotW updates them constantly,
WWHD never used them) and stream voices (type 1).

## State 2026-10-12 (end of day)

Fixed today: GX2DrawDone stall (2x 10 -> ~28 fps), audio (rendezvous per core, 64-bit AX positions),
save thumbnails, 463 failed pipelines, async linear write-back, render-pass merging (-25% attachment
traffic), GX2 vsync/flip callbacks + GX2SetGPUFence (menus ran at 60 fps, now the game's own 30 cap),
OSGetThreadAffinity.
Open: white pond water (lighting pass PS 3C44E300 adds it; its depth/normal/albedo inputs check out,
cube-array index fine; next: compare that shader's MSL with Cemu's GLSL / render it in Cemu);
foliage looks flat/bright; first-visit shader hitches; GPU ~30 ms/frame at 2x.
Tools: F12 capture (draws.log, full-screen pass targets, their inputs and PS MSL), WWHD_PASS_DUMP,
WWHD_FUNC_COUNT, WWHD_ORDER, WWHD_MSG_DUMP, WWHD_PROFILE=1.

### 2026-10-27: GX2 register classes, Metal narrow shader keys (ported from ZeldaWWHDRecomp)
- Register writes (upstream bde7fb1): one class byte and Metal key mask per register (`gx2/register_class.h`)
  instead of range walks per written word, an inline path for ALU constants, display-list recording slots
  found by `pthread_self` instead of `thread_local`, shader-bind and uniform temporaries on the stack.
  `register_class_test` checks the tables against the reference functions.
- Shader keys (upstream ba509f2, `gfx/shader_linkage.h`): linkage + variant key, with units and VS exports
  from the program's first translation. Pixel-shader keys no longer hold the VS export table, render-target
  formats the shader doesn't write or read, or sampler depth-compare bits. Framebuffer fetch is keyed
  exactly (address, format, tile mode, active targets), and graphic packs add what their names hash.
  Recipes name shaders by the narrow key; replay also maps the old wide key, and compaction renames
  pipeline recipes, so old caches and the head start still resolve.
- Found: the old key hashed texture word 1 bits 20-25 (DEPTH) as the "format"; the data format is 26-31.
- Switches: `WWHD_MTL_SHADER_KEY_VERIFY=1` (retranslate per new wide key, log `[gfx shader key] VIOLATION`),
  `WWHD_MTL_WIDE_SHADER_KEYS=1` (old keys). Not measured yet (the user skipped it):
  `measure_keys.sh` in the side-session notes folder compares before/after binaries from empty caches.
- First run with an old cache compacts it; the compacted file names pipelines by narrow keys, which an
  older build drops (it would rebuild those pipelines on demand).

### 2026-10-30: sampler LOD bias applied, cube map index fix (from upstream WWHD)

Metal samplers ignore the GX2 LOD bias; BotW sets -1 level on its textures, so everything sampled a
mip blurrier than on the Wii U. The translated shaders now add it (per-draw `texNLodBias` in the
support buffer, gfx/sampler_lod_bias.h); shaders a graphic pack replaces are translated without it.
SET_CUBEMAP_INDEX on a non-cube unit now declares its index. Hateno 1.5x, 60 fps mode, in-run A/B:
16.70 ms/frame, 297 % CPU with the bias vs 16.99 ms/frame, 327 % without; 0 shader failures,
graphic packs replaced as before. Switches: WWHD_LOD_BIAS=off|ab, WWHD_LOD_BIAS_LOG=1.

## Recompiler code-quality passes (2026-10-27)

Ported from upstream ZeldaWWHDRecomp (4b5e2a0, 79ae761, e658359, 4af135f, 2e6c6d1, f0e6fcb; our
tools/recomp and ppc.h were still byte-identical to the fork point, so they applied cleanly):
guest registers in C locals (leaflocal.py: all 203,444 functions, 125,346 leaf + 78,098 with calls),
condition-register liveness (crlive.py: 703,049 CR writers), cheaper fcmp/mfcr, paired-single fast
path, static GQR0/1 (BotW writes only GQR2-5; 210,375 of its 211,416 paired loads/stores use GQR0),
and recomp.py writes only changed files (regenerating identical code rebuilds nothing). BotW has no
mffs/mcrfs/mtfsf at all, so dropping fcmp's FPSCR FPCC update is safe. probe_recomp.py turns the
hook files off, so no function needs the plain form; save states only snapshot threads parked in HLE
calls, after which the non-leaf form reloads every register.
Game code __text 210.3 MB -> 139.9 MB. Switches when generating: WWHD_RECOMP_PLAIN=1 (all off,
output byte-identical to before), WWHD_RECOMP_CRLIVE/LEAF/NONLEAF/GQR=0 each; checking build:
WWHD_RECOMP_LEAF_POISON=1 WWHD_RECOMP_CR_CHECK=1 (aborts with "CR liveness: bit N read at ...").
