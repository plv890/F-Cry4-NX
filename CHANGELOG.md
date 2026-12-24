# Changelog — F-Cry4-NX

## v1.0 (First Look)

### Core Port & Stability
- Static recompilation of Far Cry 4 (Xbox 360, Title ID `555308CA`, Media ID `09D5655A`, `game.xex` `0.0.0.3`) to Nintendo Switch (ARM64) via ReXGlue + custom deko3d PM4 renderer.
- Direct Xbox 360 ISO mounting (single `.iso` and DBI FAT32 split-parts folders) without disc extraction.
- Multi-hour Profile-Guided Optimization (PGO) build tuned on real Switch gameplay (missions, open-world traversal, driving, hang-gliding, menus).

### Graphics & Rendering Fixes
- Fixed world map rendering (skipped stale EDRAM resolve hijacking on block-compressed DXT1/DXT5 map textures).
- Fixed distant outpost smoke and light flares bleeding through trees/obstacles under dynamic resolution (generalized half-res particle depth feed across all dynamic EDRAM pitches and bases).
- Fixed character hair showing a shifted, lens-like image of the scene behind it when 3D resolution is below 720p.
- Fixed water reflection distortion, ambient lighting byte-order (PS 4229), post-processing exponent adjustment, and dynamic resolution scaling.

### Startup Menu, Input & Service Tools
- Added native atmospheric startup loading screen (`RU` / `EN`) with background GitHub release check and visible gold update banner.
- Added an animated background of flying paint, a hold-to-open ring around `Y`, and the game's own main menu theme in the startup menu. The theme is read from your ISO or extracted files; it is not bundled.
- Leaving the startup menu: a paint comet sweeps the menu away and the screen fades to black until the game's first picture.
- Faster start: the ready-compiled shader caches are read in one piece, about 2 seconds less from launch to the first game picture.
- Added expanded 4-section startup menu (`Hold Y`) with smooth fade-in animations and zero overhead when not opened:
  - Graphics (FSR 1.0, RCAS, Anisotropy, Handheld/Docked resolution profiles, 30 FPS cap).
  - Controls (SixAxis gyro aiming on ZL/Always, live stick deadzone calibration, Xbox/Nintendo layout, HD Rumble with test pulse).
  - Service (Language selector, built-in GitHub SHA-256 updater with Far Cry 4 loading-screen style progress bar, SD save backup, safe shader cache clear, NRO rollback).
  - Diagnostics (Lightweight FPS counter, local CSV telemetry, one-shot verbose logging, crash-report toggle & folder inspector).
