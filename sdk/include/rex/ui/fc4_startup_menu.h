// Far Cry 4 (Switch) expanded startup menu, settings persistence, service tools, and GitHub updater.
// Zero overhead on normal boot when Y is not held: menu buffers and threads are allocated only on demand.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace rex::ui {

class Presenter;

enum class ModoPantalla : uint8_t {
  kInicio = 0,         // Normal startup splash ("ЗАПУСК" / "STARTING" + "Hold Y" hint)
  kMenu = 1,           // 4-section expanded menu
  kZonaMuerta = 2,     // Deadzone sub-panel with live stick deflection indicators
  kActualizacion = 3,  // GitHub updater sub-panel with FC4-style progress bar
  kModalSalida = 4,    // Unsaved changes exit prompt (Apply & Launch / Continue / Discard)
  kModalConfirmar = 5, // Confirmation prompt for destructive/restart actions (Cache / Rollback)
};

enum class SeccionMenu : uint8_t {
  kGrafica = 0,
  kControl = 1,
  kServicio = 2,
  kDiagnostico = 3,
};

enum class EstadoActualizacion : uint8_t {
  kInactivo = 0,
  kComprobando = 1,
  kDisponible = 2,
  kActualizado = 3,
  kSinRed = 4,
  kSinRelanzos = 5,  // Repo has no published releases yet (HTTP 404)
  kDescargando = 6,
  kExtrayendo = 7,
  kCompletado = 8,
  kError = 9,
};

enum class TipoConfirmacion : uint8_t {
  kNinguna = 0,
  kLimpiarCache = 1,
  kOtkat = 2,
};

// All user-editable settings exposed in the startup menu.
struct AjustesMenuFc4 {
  // Section 1: Graphics & Performance
  bool fsr1 = true;
  int32_t rcas_sharpness_pct = 80;  // 0..100% (maps to fc3_dk_fsr1_nitidez = 100 - pct)
  int32_t anisotropy = 0;           // 0, 2, 4, 8, 16 -> nfsmw_nativo_anisotropico
  int32_t scale_handheld = 4;       // 2 (360p), 3 (540p), 4 (720p) -> fc4_escala_handheld
  int32_t scale_docked = 4;         // 2 (360p), 3 (540p), 4 (720p) -> fc4_escala_docked
  int32_t fps_limit = 0;            // 0 = unlimited, 30 = 30 FPS cap -> fc4_fps_limit

  // Section 2: Controls & Gyro
  int32_t gyro_mode = 0;            // 0 = Off, 1 = On ZL, 2 = Always -> input_gyro_mode
  int32_t gyro_sensitivity = 100;   // 20..200% -> input_gyro_sensitivity
  bool gyro_invert_x = false;       // input_gyro_invert_x
  bool gyro_invert_y = false;       // input_gyro_invert_y
  bool xbox_layout = true;          // true = Xbox by position, false = Nintendo by letter
  int32_t deadzone_left = 15;       // 0..40% -> input_deadzone_left
  int32_t deadzone_right = 15;      // 0..40% -> input_deadzone_right
  bool rumble = false;              // input_rumble

  // Section 3: Service
  std::string language = "auto";    // auto, russian, english, polish, german, french, spanish, italian, portuguese, japanese

  // Section 4: Diagnostics
  bool fps_overlay = false;         // switch_contador_fps
  bool telemetry_csv = false;       // switch_profile_fps_csv
  int32_t log_mode = 1;             // 0 = Off, 1 = Errors, 2 = Verbose (1 launch)
  bool crash_reports = true;        // fc4_crash_reports

  bool operator==(const AjustesMenuFc4& o) const = default;
};

// Complete read-only render snapshot consumed by RenderizarPantallaCarga / RenderizarMenuFc4.
// Shared identically between Switch (deko3d) and PC (standalone preview tool).
// How long leaving the menu / the startup screen for the game takes, seconds.
constexpr float kSalidaMenu = 1.25f, kSalidaInicio = 0.45f;

struct EstadoMenuRender {
  bool ruso = false;
  std::string version_actual = "1.0";
  ModoPantalla modo = ModoPantalla::kInicio;
  bool y_presionado = false;

  // Powder animation. ui_version changes whenever anything but the animation does: the text and panels are kept
  // rasterized between two versions and only the powder is redrawn (0 = always rasterize).
  uint32_t ui_version = 0;
  float anim_tiempo = 0.0f;  // seconds
  float y_progreso = 0.0f;   // 0..1 while Y is held on the startup screen
  float polvo_t0 = -1.0f;    // anim_tiempo when the powder of the menus started (< 0: title screen background)
  float salida = -1.0f;      // seconds since the way into the game began (< 0: not leaving)

  // Navigation
  SeccionMenu seccion = SeccionMenu::kGrafica;
  bool foco_panel = false;   // false = left 4 tiles, true = right options list
  int32_t fila = 0;          // selected row in right panel
  int32_t sub_fila = 0;      // selected row in deadzone / modal

  // Smooth fade-in animation progress (0.0 -> 1.0, cubic ease-out; 1.0 = settled)
  float anim_panel = 1.0f;
  float anim_banner = 1.0f;

  // Current settings snapshot
  AjustesMenuFc4 ajustes{};
  bool hay_cambios = false;
  bool modo_docked = false;
  std::string idioma_sistema = "English";

  // Live stick telemetry for deadzone calibration sub-panel (-1.0 .. +1.0)
  float stick_lx = 0.0f;
  float stick_ly = 0.0f;
  float stick_rx = 0.0f;
  float stick_ry = 0.0f;

  // Service / Diagnostics info & transient status message
  bool tiene_respaldo_nro = false;
  std::string respaldo_nro_nombre;
  uint64_t respaldo_nro_bytes = 0;
  std::string mensaje_estado;
  bool mensaje_error = false;
  TipoConfirmacion confirmacion = TipoConfirmacion::kNinguna;

  // Updater state
  EstadoActualizacion upd_estado = EstadoActualizacion::kInactivo;
  std::string upd_repo = "plv890/F-Cry4-NX";
  std::string upd_version_nueva;
  uint64_t upd_total_bytes = 0;
  uint64_t upd_descargado_bytes = 0;
  float upd_progreso = 0.0f;
  float upd_anim_fase = 0.0f;
  std::string upd_error;
};

// Starts a lightweight background GitHub release check (no-op if offline or disabled via fc4_check_updates).
void IniciarComprobacionActualizacionFc4();

// Applies FC4 runtime settings from cvars (dock/handheld scale -> fc3_dk_escala_3d,
// fps_limit -> swap interval, crash_reports -> exception handler, and resets one-shot verbose log in TOML).
void AplicarAjustesInicioFc4(const std::filesystem::path& config_path);

// Checks if Y is held on startup; if not, returns false immediately with zero overhead.
// If Y is held, runs the interactive 4-section menu until the user launches or requests restart.
// Returns true ONLY when the app should cleanly exit/restart (after installing an update or rollback).
bool EjecutarMenuInicioFc4(Presenter* presenter,
                           const std::filesystem::path& config_path,
                           const std::filesystem::path& user_data_root,
                           const std::filesystem::path& cache_root,
                           const std::filesystem::path& game_data_root);

// Called by PresentadorDeko3d on the paint thread to know whether to re-rasterize the splash/menu texture.
bool ConsumirRedibujarMenuFc4();
void LlenarEstadoMenuRenderFc4(EstadoMenuRender& out, bool ruso_sistema);

// Safe in-place TOML updater: preserves comments, formatting, and non-menu keys; updates existing top-level keys
// or inserts new keys above the first [section] header without ever creating duplicates.
bool ActualizarTomlSeguroFc4(const std::filesystem::path& path,
                             const std::vector<std::pair<std::string, std::string>>& updates);

// Helper for version comparison (e.g. "1.0" vs "1.1a").
int CompararVersionesFc4(const std::string& a, const std::string& b);

}  // namespace rex::ui
