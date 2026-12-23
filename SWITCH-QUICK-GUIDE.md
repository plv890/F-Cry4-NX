# Switch Quick Guide — F-Cry4-NX

## Launching the Game

1. Open **hbmenu in application mode** (hold **R** while launching any installed game) or use your HOME forwarder.
2. Launch **Far Cry 4**.
3. On the `STARTING` / `ЗАПУСК` screen, **hold Y** to open the expanded settings & update menu, or do nothing to boot straight into the game.

## Startup Menu (`Hold Y`)

Inside the startup menu, **A** always selects/confirms and **B** always goes back (regardless of your in-game button layout).

### 1. Graphics & Performance
- **FSR 1.0 & RCAS Sharpness:** Spatial upscaling and sharpening for scaled 3D resolution modes.
- **Anisotropic Filtering:** Off / 2× / 4× / 8× / 16× (`4×` is recommended for crisp ground textures at minimal GPU cost).
- **Resolution (Handheld / Docked):** Separate 3D scene resolution targets (`360p` / `540p` / `720p`) applied automatically based on dock mode. HUD and world map always render at native 720p.
- **Frame Rate Limit:** `30 FPS` (steady pacing via swap interval 2) or `Unlimited` (lowest latency).

### 2. Controls & Gyro
- **Gyro Aiming:** `Off`, `While ZL Held` (recommended for fine aiming down sights), or `Always`, with `20%–200%` sensitivity and X/Y axis inversion.
- **Button Layout:** `Xbox` (bottom button B = Xbox A, matching Xbox 360 prompts) or `Nintendo` (by printed letter).
- **Stick Deadzone:** Interactive calibration sub-screen with live circular deflection indicators for both sticks (0–40%).
- **HD Rumble:** Enables controller vibration (triggers a short test pulse when switched on).

### 3. Service & Recovery
- **Game Language:** `Auto` (follows Switch OS language) or explicit language override.
- **Check for Updates:** Connects to GitHub Releases (`plv890/F-Cry4-NX`), verifies SHA-256, backs up `fc4.nro` to `fc4.nro.prev`, and installs safely without touching saves or `fc4.toml`.
- **Backup Saves to SD:** Copies `/switch/fc4-nx/fc4/` to `/switch/fc4-nx/backups/saves-YYYYMMDD-HHMMSS/`.
- **Clear Shader Cache:** Deletes only rebuildable `cache/nfsmw_dksh.bin` (never removes `fc4dk_shaders.dslib`).
- **Rollback NRO:** Restores the newest valid `fc4.nro.prev` / `fc4.nro.bak` backup and restarts.

### 4. Diagnostics & Reports
- **FPS Counter:** Lightweight top-left FPS + frame-time counter (no ImGui overhead).
- **Telemetry (CSV):** Local FPS/frametime CSV logging for performance profiling.
- **Event Log:** `Off`, `Errors` (recommended), or `Verbose (1 launch)` (automatically resets to `Errors` on the next boot).
- **Crash Reports & Folder:** Toggle `rex_crash.log` creation and inspect `/switch/fc4-nx/logs/rex/`.
