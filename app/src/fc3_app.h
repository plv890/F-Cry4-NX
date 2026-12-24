// Far Cry 3: the ReXGlue application object (paths, GPU plugin choice, analysis aids).

#pragma once

#if defined(FC3_DEKO3D)
#include "fc3dk_gpu.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <system_error>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>

#include "cpu/fc3_enhancements.h"
#include "me/me_native_system.h"
#include "me/fc3_render_mode.h"
#include "profiler/fc3_cpu_profile_pc.h"
#include "fc3_capture.h"
#include "fc3_dlc.h"
#include "fc3_install.h"
#include "fc3_language.h"
#include "fc3_pgo.h"

#if defined(fc3_BUILTIN_CONFIG)
#include "fc3_builtin_config.h"  // generated from app/fc3_switch_defaults.toml (CMake)
#endif

class fc3App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
#if defined(FC3_GAME_FC4)
    // fc4-switch: the name gives the config file (fc4.toml) and, on the Switch, the user folder next to the NRO
    // (/switch/fc4-nx/fc4: saves and cache), so nothing on the SD card reads as Far Cry 3's.
    return std::unique_ptr<fc3App>(new fc3App(ctx, "fc4", PPCImageConfig));
#else
    return std::unique_ptr<fc3App>(new fc3App(ctx, "fc3", PPCImageConfig));
#endif
  }

  // The Switch build's fixed settings (app/fc3_switch_defaults.toml, compiled in): applied before fc3.toml, which
  // holds only the player's options (and may still override any of these).
  std::string_view BuiltInConfig() const override {
#if defined(fc3_BUILTIN_CONFIG)
    return kfc3BuiltInConfig;
#else
    return {};
#endif
  }
  // Without an fc3.toml next to the NRO, the player's default one is written there (app/fc3_switch.toml).
  std::string_view DefaultConfigFile() const override {
#if defined(fc3_BUILTIN_CONFIG)
    return kfc3PlayerConfig;
#else
    return {};
#endif
  }

  void OnPostInitLogging() override {
    // The runtime defaults to no GPU plugin: select ReXGlue's Xenos implementation, keeping an explicit
    // command-line or config-file choice.
    if (!rex::cvar::HasNonDefaultValue("gpu_plugin")) {
      rex::cvar::SetFlagByName("gpu_plugin", "xenos");
    }
#if defined(FC3_GAME_FC4)
    // fc4-switch: the disc keeps common.dat, shadersobj.dat and the worlds in installation1/, the game opens them at
    // game:\ (boot test 2, 2026-11-23). An explicit choice wins.
    if (!rex::cvar::HasNonDefaultValue("game_overlay_dir")) {
      rex::cvar::SetFlagByName("game_overlay_dir", "installation1");
    }
#endif
    // Which enhancements run (own key + group master), in one line; before any guest thread exists.
    fc3::enh::Resolve();
    // The game's language (fc3.toml "language"; auto = the system language): before the game asks for it.
    fc3::language::Apply();
    // What the ISO / title update lookup did before logging was up (fc3_install.h).
    fc3::install::FlushLog();
  }

  void OnApplyStartupMenuSettings() override {
    fc3::language::Apply();
  }

#if defined(FC3_GAME_FC4)
  // fc4-switch: the disc's default.xex is only the launcher; the recompiled image is game.xex (app/fc3_manifest.toml).
  void OnLoadXexImage(std::string& xex_image) override { xex_image = "game:\\game.xex"; }
#endif

  // Without --game_data_root, use a game_root/ folder next to the executable (on the Switch:
  // sdmc:/switch/fc3-nx/game_root), and on a PC build tree the repository's assets/game_root.
  // An explicit path always wins.
  void OnConfigurePaths(rex::PathConfig& paths) override {
    std::error_code ec;
#if defined(FC3_GAME_FC4) && REX_PLATFORM_WIN32
    // fc4-switch: the app's name is still "fc3", so the PC default would be FC3's own user folder (its saves). FC4 keeps
    // its data in user_data/ next to the executable unless user_data_root / cache_root say otherwise.
    const auto exe_dir = rex::filesystem::GetExecutableFolder();
    if (!exe_dir.empty()) {
      if (!rex::cvar::HasNonDefaultValue("user_data_root")) {
        paths.user_data_root = exe_dir / "user_data";
      }
      if (!rex::cvar::HasNonDefaultValue("cache_root")) {
        paths.cache_root = paths.user_data_root / "cache";
      }
    }
#endif
    // PROTOTYPE (fc3-switch, 2026-11-01): the paths are resolved before fc3.toml is read, so on the Switch (no
    // command line) update_data_root from fc3.toml never applies. Without an explicit one, use an update/ folder
    // holding patch.fat next to the executable (sdmc:/switch/fc3-nx/update: TU5 patch.dat/.fat).
    if (paths.update_data_root.empty()) {
      const auto exe_folder = rex::filesystem::GetExecutableFolder();
      // fc3-switch (2026-12-21): a title update package (tu00000004_00000000) next to the executable or in update/
      // gives update/patch.dat + patch.fat on first start (fc3_install.h); nothing to prepare on a PC.
      // Not in Far Cry 4: no title update for its disc (media 09D5655A) is known, so none was ever tested.
#if !defined(FC3_GAME_FC4)
      fc3::install::PrepareTitleUpdate(exe_folder);
#endif
      if (!exe_folder.empty() && std::filesystem::is_regular_file(exe_folder / "update" / "patch.fat", ec)) {
        paths.update_data_root = exe_folder / "update";
      }
    }
    if (!paths.game_data_root.empty()) {
      return;
    }
    const auto folder = rex::filesystem::GetExecutableFolder();
    if (folder.empty()) {
      return;
    }
    // fc3-switch (2026-12-21): the game's ISO next to the executable (one file, or the FAT32 parts folder DBI writes) is read in place.
    // It wins over an extracted game_root/, which then is no longer read.
    if (auto image = fc3::install::FindGameImage(folder); !image.empty()) {
      paths.game_data_root = image;
      return;
    }
    for (auto candidate = folder; !candidate.empty(); candidate = candidate.parent_path()) {
      for (const auto& sub : {std::filesystem::path("game_root"),
                              std::filesystem::path("assets") / "game_root"}) {
        // The folder itself, or only its asset cache (game_root.nxpack + .nxidx, see sdk pack_device.h).
        auto pack = candidate / sub;
        pack += ".nxpack";
        if (std::filesystem::is_regular_file(candidate / sub / "default.xex", ec) ||
            std::filesystem::is_regular_file(pack, ec)) {
          paths.game_data_root = candidate / sub;
          return;
        }
      }
      if (candidate == candidate.parent_path()) {
        break;
      }
    }
  }

  // Stage 2: with fc3_renderer_native = true the graphics system is the app's own native Vulkan renderer
  // (src/me), and the emulated Xenos GPU plugin is not loaded (ReXApp only loads it when config.graphics is empty).
  void OnPreSetup(rex::RuntimeConfig& config) override {
    fc3::enh::ApplyGpuBoost();
#if defined(FC3_DEKO3D)
    // fc3-switch (2026-11-01): the deko3d PM4 renderer (app/src/deko, from ds1-nx / rexglue-sdk-nx) draws on the
    // Switch instead of the Xenos plugin on NVK (docs/DEKO3D-PLAN.md).
    if (!config.graphics) {
      config.graphics = fc3dk::gpu::CreateGraphicsSystem();
      REXLOG_INFO("graphics: deko3d PM4 renderer (app/src/deko)");
      return;
    }
#endif
    if (me::native::Enabled()) {
      config.graphics = me::native::CreateGraphicsSystem();
      REXLOG_INFO("graphics: native Vulkan renderer (PM4 ring)");
    }
  }

  // Video recording of the game image for testing (fc3_video_s = N seconds after start; 0 = off). Taken from the
  // presenter's guest output, so it works minimized and nothing can cover it.
  void OnPostSetup() override {
    // PC only: the sampling CPU profiler (fc3_cpu_profile_from_s) and the stack dump (fc3_stack_dump_s).
    nfsmw::perfil_pc::Arrancar();
    // Every 10 s: how often each active enhancement was used (a log shows they really ran).
    fc3::enh::StartReport();
    // DLC packages from dlc/ next to the executable go into the content store before the game starts looking.
    fc3::dlc::InstallPackages(runtime());
    // PC: the key that simulates docking / undocking (render resolution, bind_fc3_docked = F9).
    fc3::render::RegisterKeys();
    fc3::capture::Start([this]() -> rex::ui::Presenter* {
      const auto* rt = runtime();
      const auto* graphics = rt ? rt->graphics_system() : nullptr;
      return graphics ? graphics->presenter() : nullptr;
    });
    // The PGO-instrumented build (fc3_PGO=generate) saves its counts to pgo/ every 2 minutes (nothing otherwise).
    fc3::pgo::Start();
  }

  // The PGO-instrumented build saves its counts when the game loses focus (HOME menu): it may be closed from there.
  void OnWindowFocusChanged(bool focused) override {
    if (!focused) fc3::pgo::DumpNow();
  }

  void OnShutdown() override {
    nfsmw::perfil_pc::Parar();
    fc3::capture::Stop();
    fc3::pgo::Stop();
  }

  // Analysis aid: with fc3_DUMP_IMAGE=<file>, write the loaded guest image (image_base..image_base+image_size) so
  // code pointers stored in data can be scanned for (tools/pointer_scan.py). Does nothing unless the variable is set.
  void OnPostLoadXexImage() override {
    if (!runtime() || !runtime()->memory()) {
      return;
    }
    const char* path = std::getenv("fc3_DUMP_IMAGE");
    if (!path) {
      return;
    }
    const uint8_t* image =
        runtime()->memory()->TranslateVirtual<const uint8_t*>(PPCImageConfig.image_base);
    if (std::FILE* f = std::fopen(path, "wb")) {
      std::fwrite(image, 1, PPCImageConfig.image_size, f);
      std::fclose(f);
      REXLOG_INFO("guest image written to {}", path);
    }
  }
};
