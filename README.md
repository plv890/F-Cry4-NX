# F-Cry4-NX

Version 1.0 (First Look)

An unofficial, non-commercial port of the Xbox 360 version of Far Cry 4 to the Nintendo Switch, made by static
recompilation with [ReXGlue](https://github.com/rexglue/rexglue-sdk) and drawn with a deko3d renderer. It is not an emulator.
Not affiliated with or endorsed by Ubisoft or Nintendo. Far Cry is a trademark of Ubisoft.

**The game disc files are not included.** You need your own compatible Xbox 360 copy of Far Cry 4.

## Performance: run the console at maximum clocks

**Low FPS at stock clocks is expected, not a bug.** Please do not open issues about frame rate alone; see below.

This port needs an overclocked console. Set the CPU, GPU and RAM to the highest clocks your console runs stably,
using a homebrew overclocking tool (for example Horizon OC or sys-clk), for this title in every power mode:

| | Minimum | Tested on the owner's console |
|---|---|---|
| CPU | 2.0 GHz, preferably 2.2–2.3 GHz | 2000–2295 MHz |
| GPU | 1000 MHz | 1075 MHz |
| RAM | 3000 MHz (3 GHz) | 3000 MHz |

Whether your console reaches these clocks depends on its model and setup. Overclocking is at your own risk: it raises
heat and battery drain.

Why the CPU matters most:

- The frame rate is limited mainly by single-core CPU throughput, not GPU fillrate. On the Switch, the recompiled
  PowerPC game code and the translation of the Xbox 360 Xenos PM4 command stream into deko3d draw calls both run on
  the CPU.
- **First visit stutter is expected.** The first time a location, effect, or cutscene is seen, the console compiles
  newly encountered shaders and saves them to `switch/fc4-nx/cache/nfsmw_dksh.bin` on the SD card, so later visits run
  smoother. Do not delete the precompiled `fc4dk_shaders.dslib` library.

When you report a frame-rate problem together with a bug (a crash, a hang, or a rendering glitch), include the clocks
your console was running at.

## Screenshots

Captured on a Nintendo Switch (1280×720). The overlay is Status Monitor.

![Main menu](media/01-main-menu.jpg)

| | |
|---|---|
| ![Kyrat hills](media/03-kyrat-hills.jpg) | ![Hang-gliding over Kyrat](media/04-hang-glider.jpg) |
| ![Banapur at night](media/02-banapur-night.jpg) | ![Bell tower](media/06-bell-tower.jpg) |

![Himalayan forest](media/05-forest-trail.jpg)

## Download and install

Download from [F-Cry4-NX Releases](https://github.com/plv890/F-Cry4-NX/releases).
Keep the documented `switch/fc4-nx/` SD paths unchanged.

**Far Cry 4 runs directly from an Xbox 360 ISO** and includes a **native startup screen with an expanded settings menu
and built-in GitHub auto-updates**. No need to extract the disc or transfer thousands of loose files.

1. Unzip the release package and copy its `switch` folder to the SD card root.
2. Place your own intact Xbox 360 `.iso` (any `.iso` filename) beside `fc4.nro`. It must match Media ID `09D5655A`
   (Title ID `555308CA`, `game.xex` version `0.0.0.3`). The disc image is not included.
3. Launch hbmenu in **application mode** (commonly by holding **R** while launching a game), then select Far Cry 4.
   Do not use Album/applet mode.

```text
sdmc:/switch/fc4-nx/
  fc4.nro
  fc4.toml
  fc4dk_shaders.dslib
  shadercache_dksh.bin
  Far Cry 4.iso
```

Use storage that accepts files larger than 4 GiB for a single ISO (or FAT32 split-parts folders created by DBI).
Existing extracted `game_root/` installations also work; a valid ISO takes priority over `game_root/`.

### Expanded Startup Menu & Built-in GitHub Updates

- On startup, a native loading screen appears (~0.2 s to first frame, following your Switch system language:
  English / Russian) and checks `plv890/F-Cry4-NX` releases in the background (0 ms delay offline or when up to date).
- If a newer release is available, a gold banner appears directly on the startup screen (`UPDATE vX.Y AVAILABLE — HOLD Y`).
- **Hold Y during startup** to open the 4-section settings menu (zero memory/boot overhead when Y is not held):
  - **Graphics & Performance:** AMD FSR 1.0, RCAS sharpness, anisotropic filtering (Off / 2×–16×), separate Handheld and
    Docked 3D resolution profiles (360p / 540p / 720p), 30 FPS cap / Unlimited.
  - **Controls & Gyro:** SixAxis gyro aiming (Off / While ZL held / Always, sensitivity, X/Y inversion), Xbox vs Nintendo
    button layout, live stick deadzone calibration, HD Rumble toggle with test pulse.
  - **Service & Recovery:** Game language selector, built-in GitHub updater (SHA-256 verified, preserves `fc4.toml` and
    saves, backs up previous NRO to `fc4.nro.prev`), SD save backup, safe shader cache clear (preserves `.dslib`),
    and NRO rollback.
  - **Diagnostics & Reports:** Lightweight corner FPS counter, local CSV telemetry, event log (Off / Errors / One-shot
    Verbose), crash-report toggle, and crash-report folder inspector.

Full installation details: [INSTALL.md](INSTALL.md). Controls & everyday tips: [SWITCH-QUICK-GUIDE.md](SWITCH-QUICK-GUIDE.md).
Change history: [CHANGELOG.md](CHANGELOG.md).

## Supported game

Only one edition is verified.

| | |
|---|---|
| Title ID | `555308CA` |
| Media ID | `09D5655A` |
| `game.xex` version | `0.0.0.3` |
| Title update | None required |

Other editions are not verified.

## Status and known limitations

**This is a first look, not a finished port.**

- Booting, loading saves, open-world gameplay, missions, hang-gliding, driving, world map, and cutscenes have been
  tested on one overclocked Nintendo Switch (2.0–2.3 GHz CPU, 1075 MHz GPU, 3000 MHz RAM), typically running around
  25–30 FPS in open-world gameplay with occasional drops in heavy villages/outposts. Recorded handheld runs
  averaged 29.0 FPS at 720p (the default) and 28.2 FPS at 540p, on different routes. 720p drops to 24-25 FPS more often;
  choose 540p in the startup menu for a smoother game, or 360p for the most stable frame rate.
- A complete 100% playthrough has not yet been independently verified. There is no guaranteed locked 30 FPS.
- With the default Xbox button layout (`input_xbox_layout = true`), **Switch B confirms** and **Switch A cancels**
  in-game. Inside the startup menu (`Hold Y`), **Switch A always confirms** and **Switch B always goes back**.

## Source code

| Folder | What it is |
|---|---|
| `app/` | the port: hooks, configuration, renderer glue |
| `sdk/` | modified ReXGlue SDK with the Switch layer, the deko3d renderer and the startup menu |
| `sdk/thirdparty/uam/` | modified shader compiler, see its `PATCHES.md` |
| `shaders/` | shader translation tools |
| `patches/`, `mesa/` | changes to third-party code |
| `tools/` | build and analysis tools |

This is the source the 1.0 release was built from, without what is made from the game. Not included:

- the game, the C++ generated from its executable (`app/generated/`) and its translated shaders: everyone makes them
  from their own copy (`tools/extract_iso.py`, `tools/codegen.ps1`, `shaders/`);
- unchanged third-party sources: `tools/fetch_thirdparty.py` fetches those of the SDK; put
  [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) `vulkan-sdk-1.4.363.0` in `sdk/thirdparty/SPIRV-Cross`;
- the PGO profile of the release, and two Far Cry 3 files that the Far Cry 4 build compiles to nothing.

There is no step-by-step build guide yet, and a build from a clean checkout has not been verified. Comments mention
working notes (`docs/`, `work/`, `logs/`) that are not part of this repository. Internal names keep the `fc3` prefix of
the code base this port grew from.

## License and credits

GPL-3.0, see [LICENSE](LICENSE). Parts are under other licenses, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
Based on [fc3-nx](https://github.com/barbaruiva25/fc3-nx) and the projects listed there.
