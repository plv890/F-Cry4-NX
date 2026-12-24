# Installation Guide — F-Cry4-NX

## Requirements

- Nintendo Switch with Atmosphere CFW and hbmenu launched in **application mode** (full RAM access; do not use Album/applet mode).
- Overclocking tool (e.g. Horizon OC or sys-clk): recommended minimum **CPU 2.0 GHz (2.2–2.3 GHz preferred), GPU 1000–1075 MHz, RAM 3000 MHz**.
- Your own Xbox 360 copy of **Far Cry 4** matching:
  - **Title ID:** `555308CA`
  - **Media ID:** `09D5655A`
  - **`game.xex` version:** `0.0.0.3`

## SD Card Layout

Copy the release archive contents to the root of your SD card so the folder structure is:

```text
sdmc:/switch/fc4-nx/
  fc4.nro
  fc4.toml
  fc4dk_shaders.dslib
  shadercache_dksh.bin
  Far Cry 4.iso          <-- your own Xbox 360 ISO (any .iso filename)
```

### Notes on ISO & FAT32

- The port mounts your Xbox 360 `.iso` directly in place — no extraction is needed.
- On **FAT32** SD cards (which cannot hold a single file > 4 GiB), copy the ISO via **DBI MTP** so DBI automatically creates a split-parts folder; `fc4-nx` reads DBI split folders natively.
- Alternatively, an extracted `game_root/` directory beside `fc4.nro` is also supported (a valid `.iso` takes priority over `game_root/`).

## User Data & Cache Locations

- **Saves & profile:** `/switch/fc4-nx/fc4/`
- **Runtime shader cache:** `/switch/fc4-nx/cache/nfsmw_dksh.bin` (safe to clear via Startup Menu -> Service -> Clear Shader Cache)
- **Precompiled shader library:** `/switch/fc4-nx/fc4dk_shaders.dslib` (**do not delete**)
- **Ready-compiled shaders:** `/switch/fc4-nx/shadercache_dksh.bin` (**do not delete**; without it shaders are compiled during play)
- **Save backups:** `/switch/fc4-nx/backups/saves-YYYYMMDD-HHMMSS/`
- **Crash reports:** `/switch/fc4-nx/logs/rex/rex_crash.log`

## Release Checksums (SHA-256)

| File | SHA-256 |
|---|---|
| `fc4.nro` | `77fdc1c93019afcb03c3ce79e6af91b5f9f48aa5234b7ead4fe5f63c25839fe7` |
| `fc4dk_shaders.dslib` | `eec27fe6a1c8d1db9b28522c4fc16bdf107ed7094debf2ecd8bc2340c34444b4` |
| `shadercache_dksh.bin` | `b83179e4fa4906b742b2795fb7ad0477c8e5a7e88466f1cad3f214d33a5ebd27` |
| `fc4.toml` | `43bf3ae1868dc22ddcdb868d4d4ba969f1b89cd239d889d76dcf97a87e0dbdb8` |

The same list is inside the archive as `SHA256SUMS.txt`.
