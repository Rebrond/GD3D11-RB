# GD3D11-RB

> **Built on SaiyansKing's GD3D11 17.8-rev.SK9.** The changes in this repository were made with the help of AI tools
> (large language models). If that bothers you, please don't download it.

A modified build of the GD3D11 renderer for **Gothic II: Night of the Raven (2.6 fix)**, made for the mod
**The Chronicles of Myrtana** (Polish: Kroniki Myrtany). It focuses on memory (the 32-bit game runs out of address space)
and on sun shadows. A few Union plugins with memory and performance fixes come with it.

- Base: [SaiyansKing/GD3D11](https://github.com/SaiyansKing/GD3D11), version **17.8-rev.SK9**, commit `a83df47`
  ("Update version", 2025-12-26). The full upstream history is kept in this repository; our changes are the commits
  after `a83df47`.
- The version label in the top-left corner of the game reads `17.8-rev'SK9-RB5`.
- Tested only with Gothic II NotR 2.6 fix + The Chronicles of Myrtana (release of 2026-12-21). Gothic 1 and the Spacer builds
  are not included.

## Installation

1. Back up your `Gothic II\system` folder (at least `ddraw.dll`, the `GD3D11` folder and `Autorun`).
2. Download the latest release zip ([GD3D11-RB.zip](https://github.com/Rebrond/GD3D11-RB/releases/latest/download/GD3D11-RB.zip),
   always the newest version) and copy the content of its `system` folder into the game's `system` folder
   (overwrite when asked). This installs the renderer and three Union plugins (see below).
3. Optional: copy the plugins you want from `Optional Plugins\Autorun` into `system\Autorun` and their `.ini` files
   into `system`. `Optional Plugins\README_EN.txt` describes each one.

Your existing `system\GD3D11\UserSettings.ini` is not replaced. The new options below use their default values until
you change them.

Requirements: Union (for the plugins; The Chronicles of Myrtana already ships it), the **latest** Microsoft Visual C++
Redistributable v14 for **x86** (the renderer DLLs use `MSVCP140.dll`/`VCRUNTIME140.dll` and are built with a recent
compiler; an old runtime can fail with "Access Denied (0x45a)"), a GPU with Direct3D 11. The Union plugins need no
runtime (static CRT).

### Playing above 60 FPS

Set `FPS_Limit = 0` in `system\SystemPack.ini` and limit the frame rate with the renderer instead
(F11 → "Framerate Limit", or `FpsLimit` in `system\GD3D11\UserSettings.ini`), or with your GPU driver.

Why: the SystemPack frame limiter (zUnionUtils.dll) sleeps when a frame is shorter than its limit and then writes the
nominal frame time (e.g. 4 ms at a limit of 250) into the game clock, although 5–6 ms really passed. Everything that
uses the frame time in that frame runs too slowly: dialogue windows stay on screen after the line has ended, and
animations, NPC movement and AI, the time of day and particles slow down, while sound, triggers and object timers keep
real time. Measured at 240 FPS: 12–20 % of the game time lost; the window of a 5.1 s line was still counting down
after 5.6 s. With `FPS_Limit = 0` it closes with the line (planned 5089 ms, closed after 5092 ms). The renderer limiter
uses its own clock and never touches the game clock. The Chronicles of Myrtana sets `FPS_Limit = 61` on the first
start; at about 60 FPS the effect is small (2–4 %).

## Changes compared to SK9

### Memory (always on)
Measured in The Chronicles of Myrtana, free 32-bit address space after loading the world:

| Change | What it does | Gain |
|---|---|---|
| A | frees the CPU copies of world and static mesh vertices after they are uploaded to the GPU | ~+400 MB |
| B | creates the per-object constant buffer only when the object is drawn on its own (most are drawn instanced) | ~+120 MB |
| D | does not create GPU buffers for the unused "FullMesh" copy of static meshes | ~+20 MB |
| WorldConverter | world mesh conversion keeps less temporary data | (part of the base fix) |
| N1 | point light shadow cache no longer keeps unused world geometry copies (also fixes wrong torch shadow geometry) | |

Side effect of A: vob picking in the renderer's own editor panel is disabled (players do not use it).

### Sun shadows (options in Ctrl+F11 → "Sun Shadows")
| Option | Default | What it does |
|---|---|---|
| Shadows from off-screen objects | on | objects outside the view (behind the camera) still cast their sun shadow into it, so shadows no longer appear and disappear when the camera turns |
| Stable shadow edges | on | the shadow map moves in whole texels, edges do not shimmer when it re-centres |
| Static shadow cache | on | the static part of the sun shadow (terrain, buildings) is drawn once and reused; only moving objects are drawn every frame (~60% fewer objects in the shadow pass) |
| Sun step fade (ms) | 500 | the sun direction changes in small steps; with the cache on, the old and new shadow are cross-faded instead of jumping |
| Skip indoor models | Indoor models except NPCs | models inside buildings (which never receive sun) are left out of the sun shadow; ~0.5 ms per frame in towns |

The options apply at once and are saved to `system\GD3D11\UserSettings.ini`. More settings (ini only):
`[SunShadowView] ShadowLength=4000`, `[SunShadowCache] RecenterDistance=1500 WindVobsInCache=0`,
`[SunShadowModels] NearList=1`. Every option set to 0 gives the original SK9 behaviour.

### Fixes
- **Quicksave crash** with `AtmosphericScattering=0` (RB3): the save thumbnail drew the engine sky outside the normal
  world render, so the engine polygon clipping pools were never reset and overflowed. The pools are now reset before
  the engine sky is drawn. Inherited from SK9. Found and fixed by **kwasowsky**.
- **ShadowmapSize in Ctrl+F11** (RB4): the list stored the position in the list instead of the size, so every choice
  became 512.
- **Fog zones** (RB5): near fog zones the sky and fog switched abruptly at the zone's edge (most visible in the
  evening); they now blend in with the position inside the zone.

### Performance
- **MT1**: bone matrices of animated models are computed once per frame and shared by the main and shadow passes.
- **TextureUpload** (`[TextureUpload] Direct=1`): texture mips are written with one update instead of a staging texture per mip.
- **AniTextureCache** (`[AniTextureCache] Enabled=1`): remembers the engine's texture variant lookups (head/body
  variants: mods have thousands, the engine walked the whole chain on every draw); +3-6 FPS in The Chronicles of Myrtana towns.
- **OcclusionFix** (`[OcclusionFix]`): fixes for the hardware occlusion culling (hidden objects still cast sun
  shadows, fewer pop-ins). Occlusion culling itself stays off by default, as in SK9.

### Performance options (RB4, Ctrl+F11 → "Performance")
Each option is applied at once and saved to `UserSettings.ini`.
- **Batch mobs (instancing)** (on): chests, doors, furniture and other rigid animated objects are drawn in batches
  like static objects instead of one by one (in our test the mob part of the frame went from 1.5-1.9 ms to 1.0 ms).
- **NPC fade in/out** (on): NPCs that appear at a distance fade in instead of popping in, and NPCs walking out of range
  dissolve before the game removes them (also in shadows). Fade-in time and fade-out band are adjustable.
- **Particle fade at range edge** (on): fire, smoke and other particle effects fade out over the last metres of the
  effects draw range instead of disappearing at once.
- **Object fade (experimental)** (off): objects dissolve before their draw distance. Some objects still pop in.
- **Light shadow budget** (on): at most 2 shadow maps of torches and lamps are drawn per frame (lights never drawn before go first, then the closest); a new light can appear a few frames later.
- **Texture load budget** (on): texture loading for objects aims at about 4 ms per frame; the rest loads in the next frames, so a new object can appear a few frames later.
- **Load monitor** (on): after an unusually slow frame the texture budget is halved for the next frame.

## Included Union plugins

Installed with the `system` folder:
- **0UnionStackReserveFix**: Gothic2.exe declares an 8 MB stack for every new thread (the NVIDIA driver alone starts
  dozens); the plugin lowers the default to 1 MB in memory (the exe is not changed). About +250 MB of free address space.
- **UnionCrashInfo** (+ `UnionCrashInfoHelper.exe`, which measures the game's memory from outside): when the game is
  close to running out of memory, an orange warning appears in the top-right corner so you can save in time
  (`ShowMemoryWarning=1`). Off by default: crash reports (`CrashReports=0`), the always-on memory numbers
  (`ShowMemoryMeter=0`) and the memory log file (`MemoryLogMs=0`).
  **Linux / Steam Deck (Proton):** since the 2026-12-28 update of the RB5 package the plugin turns itself off there
  (crash reports too): its memory measurement made the game stutter and gave wrong values. `RunOnWine=1` in
  `System\UnionCrashInfo.ini` runs it anyway (not recommended). With an older package, or if it still runs, delete
  `UnionCrashInfo.dll` and `UnionCrashInfoHelper.exe` from `System\Autorun\` (setting options to 0 there does not
  stop the measurement). The game does not need it. Since that update, with all four options above set to 0 the
  plugin does nothing.
- **UnionHighFpsFix** (installed by default since RB4): fixes for more than 60 FPS: deep water damping, slope slides,
  start speed of jumps and falls, 60 FPS cap in cutscenes (ordinary dialogues are not capped). Mainly for playing above
  60 FPS. Each fix can be switched off in `System\UnionHighFpsFix.ini`.

### Optional plugins (not installed by default)

They are in the `Optional Plugins` folder of the release zip. Unlike the renderer, they change how the engine itself
works (memory, NPC insertion, physics), were tested by fewer players, and some only help in certain setups, so each
one is your choice.

Install: copy `Optional Plugins\Autorun\<Name>.dll` to `<game>\system\Autorun\` and `<Name>.ini` to `<game>\system\`.
If `system\Autorun` does not exist, create it (installing the `system` folder of this release already does).
Remove: delete the `.dll`. Every plugin checks the exact Gothic2.exe (2.6 fix) and the code it changes, and stays
inactive if something differs. More details: `Optional Plugins\README_EN.txt` (Polish: `README_PL.txt`).

| Plugin | What it does | Why optional |
|---|---|---|
| UnionSoundCacheFix | The engine stopped freeing sounds (430-513 MB after 3 h instead of the 38 MB limit); frees old, unused ones above 160 MB. | Changes the engine's memory handling; helps mainly in long sessions. |
| UnionWaynetFix | Faster nearest-waypoint search, same result; up to +10 FPS in towns. | Replaces an engine function. |
| UnionWayBoxFix | Removes the small hitch every second when the game looks for NPCs to bring in near the player. | Replaces an engine function. |
| UnionSpawnSpread | NPCs that come into range together are inserted one per frame, not all in one 13-30 ms frame. | NPCs appear a few tens of milliseconds later. |
| UnionRayTurboPrebuild | Opening the inventory no longer deletes the world's ray trees (about 20 s of 60 ms hitches afterwards). | Optional prebuild while loading uses up to 150 MB more (off by default). |
| UnionFloorFix | Bit-identical fast rounding for particles, animated textures and flickering lights (about 0.2 ms per frame). | Small gain. |
| UnionAniTexFix | Remembers texture variant lookups (heads, bodies). | This renderer already does it (`[AniTextureCache]`); only for DX7 or other renderers. |
| UnionFilePrefetch | Reads the game archives once in the background at start, so Windows keeps them in its file cache: fewer hitches on first sight. | Reads about 2.6 GB from disk at every start; needs free RAM. |

All plugins write no log or report files by default (`Log=0`, UnionCrashInfo `CrashReports=0`). Sources: [`union_plugins/`](union_plugins).

## Building

- Renderer: Visual Studio 2022 or newer with C++ x86 tools; open `Direct3D7Wrapper.sln` (NuGet restore) and build
  `Release` (g2a.dll), `Release_AVX` (g2a_avx.dll) or `Release_AVX2` (g2a_avx2.dll). The output `ddraw.dll` is
  renamed to `system\GD3D11\Bin\g2a*.dll`; the loader `ddraw.dll` in `system` is the unchanged SK9 one.
- Plugins: `union_plugins\build_all.bat` (set `VCVARS` if Visual Studio is not in the default folder, and `GOTHIC_API`
  to a checkout of [gothic-api](https://gitlab.com/union-framework/gothic-api) for UnionCrashInfo).

## License

- GD3D11 and our changes: **GNU GPL v3** (`LICENSE`), as upstream. `CHANGES.md` lists what we changed.
- Union plugins in `union_plugins/`: GNU GPL v3.
- Third-party parts keep their own licenses, see `THIRD_PARTY_NOTICES.md` (HBAO+ is under the NVIDIA GameWorks
  Binary SDK EULA).

## Credits

GD3D11 was created by Degenerated (ataulien) and developed further by BonneCW, Keks1, Kirides, SaiyansKing and
many others; see [`docs/README_upstream.md`](docs/README_upstream.md) and the git history. This build would not exist without their work.

Thanks to everyone who reported bugs, sent crash dumps and helped test. People who helped with a specific fix
are named in the release notes and in [`CHANGES.md`](CHANGES.md).
