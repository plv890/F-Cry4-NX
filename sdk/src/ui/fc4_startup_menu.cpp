// Far Cry 4 (Switch) expanded startup menu, safe TOML persistence, service tools, and GitHub updater.
// Zero overhead when Y is not held at startup.

#include <rex/ui/fc4_startup_menu.h>

#include <rex/audio/fc4_musica_menu.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/pantalla_carga.h>
#include <rex/ui/presenter.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__SWITCH__)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>

#include <switch.h>

extern "C" {
void RexSwitchPerfIntervalSwap(unsigned vblanks);
void RexSwitchSetCrashReportsEnabled(bool enabled);
}
#endif

// Menu-managed FC4 cvars.
REXCVAR_DEFINE_INT32(fc4_escala_handheld, 4, "FC4",
                     "3D scene resolution scale in handheld mode (2 = 360p, 3 = 540p, 4 = 720p)")
    .range(2, 4);
REXCVAR_DEFINE_INT32(fc4_escala_docked, 4, "FC4",
                     "3D scene resolution scale in docked mode (2 = 360p, 3 = 540p, 4 = 720p)")
    .range(2, 4);
REXCVAR_DEFINE_INT32(fc4_fps_limit, 0, "FC4",
                     "Frame rate cap: 0 = unlimited, 30 = 30 FPS (swap interval 2)")
    .range(0, 60);
REXCVAR_DEFINE_BOOL(fc4_menu_music, true, "FC4",
                    "Play the theme of the game's main menu, read from sound.dat, in the startup menu");
REXCVAR_DEFINE_BOOL(fc4_crash_reports, true, "FC4",
                    "Write crash reports to logs/rex/rex_crash.log on fatal errors");
REXCVAR_DEFINE_BOOL(fc4_log_oneshot_info, false, "FC4",
                    "Internal flag: reset log_level back to error on next startup after one verbose session");
REXCVAR_DEFINE_STRING(fc4_update_repo, "plv890/F-Cry4-NX", "FC4",
                      "GitHub repository (owner/repo) checked by the built-in updater");
REXCVAR_DEFINE_BOOL(fc4_check_updates, true, "FC4",
                    "Check GitHub releases in the background on startup and show a banner if a new version is available");

namespace rex::ui {

namespace {

constexpr const char* kFc4Version = "1.0";
constexpr const char* kBaseDir = "/switch/fc4-nx";
constexpr const char* kNroPath = "/switch/fc4-nx/fc4.nro";
constexpr const char* kShadersPath = "/switch/fc4-nx/fc4dk_shaders.dslib";

static const char* const kLanguages[] = {
    "auto", "russian", "english", "polish", "german", "french", "spanish", "italian", "portuguese", "japanese",
};
constexpr int kLanguageCount = static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));

static const int32_t kAnisotropyValues[] = {0, 2, 4, 8, 16};
constexpr int kAnisotropyCount = 5;

struct ParsedVersion {
  int major = 0;
  int minor = 0;
  int patch = 0;
  std::string suffix;
};

ParsedVersion ParseVersion(const std::string& raw) {
  ParsedVersion v;
  size_t i = 0;
  while (i < raw.size() && std::isspace(static_cast<unsigned char>(raw[i]))) ++i;
  if (i < raw.size() && (raw[i] == 'v' || raw[i] == 'V')) ++i;
  auto read_num = [&]() -> int {
    int val = 0;
    while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
      val = val * 10 + (raw[i] - '0');
      ++i;
    }
    return val;
  };
  v.major = read_num();
  if (i < raw.size() && raw[i] == '.') { ++i; v.minor = read_num(); }
  if (i < raw.size() && raw[i] == '.') { ++i; v.patch = read_num(); }
  while (i < raw.size() && std::isalnum(static_cast<unsigned char>(raw[i]))) {
    v.suffix.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i]))));
    ++i;
  }
  return v;
}

std::string StripLeadingV(const std::string& s) {
  if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) return s.substr(1);
  return s;
}

std::string ToLower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool EqualIgnoreCase(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

int32_t GetCvarInt(const char* name, int32_t fallback) {
  std::string s = rex::cvar::GetFlagByName(name);
  if (s.empty()) return fallback;
  try {
    return std::stoi(s);
  } catch (...) {
    return fallback;
  }
}

bool GetCvarBool(const char* name, bool fallback) {
  std::string s = ToLower(rex::cvar::GetFlagByName(name));
  if (s == "true" || s == "1") return true;
  if (s == "false" || s == "0") return false;
  return fallback;
}

std::string GetCvarString(const char* name, const char* fallback) {
  std::string s = rex::cvar::GetFlagByName(name);
  return s.empty() ? std::string(fallback) : s;
}

struct EstadoGlobalMenu {
  std::mutex mtx;
  EstadoMenuRender render{};
  AjustesMenuFc4 iniciales{};
  std::atomic<bool> dirty{false};
  std::atomic<uint32_t> ui_version{1};  // see EstadoMenuRender::ui_version

  // Updater worker state
  std::string asset_name;
  std::string asset_url;
  std::string asset_sha256;
  std::atomic<bool> check_started{false};
  std::atomic<bool> install_started{false};
  std::thread check_thread;
  std::thread install_thread;
};

EstadoGlobalMenu& G() {
  static EstadoGlobalMenu* s = new EstadoGlobalMenu();
  return *s;
}

void MarcarDirty() {
  G().ui_version.fetch_add(1, std::memory_order_acq_rel);
  G().dirty.store(true, std::memory_order_release);
}
// Only the powder moved: repaint without rasterizing the text and panels again.
void MarcarAnimacion() { G().dirty.store(true, std::memory_order_release); }

int FilasEnSeccion(SeccionMenu s) {
  switch (s) {
    case SeccionMenu::kGrafica: return 6;
    case SeccionMenu::kControl: return 8;
    case SeccionMenu::kServicio: return 5;
    case SeccionMenu::kDiagnostico: return 5;
  }
  return 0;
}

bool FilaSaltada(SeccionMenu s, int fila, const AjustesMenuFc4& a) {
  if (s == SeccionMenu::kGrafica && fila == 1 && !a.fsr1) return true;  // RCAS disabled when FSR off
  if (s == SeccionMenu::kControl && (fila >= 1 && fila <= 3) && a.gyro_mode == 0) return true;  // Gyro sub-rows
  return false;
}

int SiguienteFilaValida(SeccionMenu s, int actual, int dir, const AjustesMenuFc4& a) {
  const int n = FilasEnSeccion(s);
  if (n <= 0) return 0;
  int f = actual;
  for (int i = 0; i < n; ++i) {
    f = (f + dir + n) % n;
    if (!FilaSaltada(s, f, a)) return f;
  }
  return actual;
}

int PrimeraFilaValida(SeccionMenu s, const AjustesMenuFc4& a) {
  const int n = FilasEnSeccion(s);
  for (int i = 0; i < n; ++i) {
    if (!FilaSaltada(s, i, a)) return i;
  }
  return 0;
}

AjustesMenuFc4 LeerAjustesDesdeCvars() {
  AjustesMenuFc4 a;
  a.fsr1 = GetCvarBool("fc3_dk_fsr1", true);
  const int32_t nit = std::clamp(GetCvarInt("fc3_dk_fsr1_nitidez", 20), 0, 100);
  a.rcas_sharpness_pct = ((100 - nit + 5) / 10) * 10;
  a.rcas_sharpness_pct = std::clamp(a.rcas_sharpness_pct, 0, 100);

  const int32_t aniso = GetCvarInt("nfsmw_nativo_anisotropico", 0);
  a.anisotropy = 0;
  for (int v : kAnisotropyValues) {
    if (aniso >= v) a.anisotropy = v;
  }

  const int32_t base_scale = std::clamp(GetCvarInt("fc3_dk_escala_3d", 4), 2, 4);
  a.scale_handheld = rex::cvar::HasNonDefaultValue("fc4_escala_handheld")
                         ? std::clamp(REXCVAR_GET(fc4_escala_handheld), 2, 4)
                         : base_scale;
  a.scale_docked = rex::cvar::HasNonDefaultValue("fc4_escala_docked")
                       ? std::clamp(REXCVAR_GET(fc4_escala_docked), 2, 4)
                       : base_scale;
  a.fps_limit = (REXCVAR_GET(fc4_fps_limit) >= 30) ? 30 : 0;

  a.gyro_mode = std::clamp(GetCvarInt("input_gyro_mode", 0), 0, 2);
  a.gyro_sensitivity = std::clamp((GetCvarInt("input_gyro_sensitivity", 100) + 5) / 10 * 10, 20, 200);
  a.gyro_invert_x = GetCvarBool("input_gyro_invert_x", false);
  a.gyro_invert_y = GetCvarBool("input_gyro_invert_y", false);
  a.xbox_layout = GetCvarBool("input_xbox_layout", true);
  a.deadzone_left = std::clamp((GetCvarInt("input_deadzone_left", 15) + 2) / 5 * 5, 0, 40);
  a.deadzone_right = std::clamp((GetCvarInt("input_deadzone_right", 15) + 2) / 5 * 5, 0, 40);
  a.rumble = GetCvarBool("input_rumble", false);

  a.language = ToLower(GetCvarString("language", "auto"));
  bool valid_lang = false;
  for (int i = 0; i < kLanguageCount; ++i) {
    if (a.language == kLanguages[i]) { valid_lang = true; break; }
  }
  if (!valid_lang) a.language = "auto";

  a.fps_overlay = GetCvarBool("switch_contador_fps", false);
  a.telemetry_csv = GetCvarBool("switch_profile_fps_csv", false);
  const bool log_file = GetCvarBool("log_to_file", true);
  const std::string log_lvl = ToLower(GetCvarString("log_level", "error"));
  if (!log_file) {
    a.log_mode = 0;
  } else if (REXCVAR_GET(fc4_log_oneshot_info) || log_lvl == "info" || log_lvl == "debug" || log_lvl == "trace") {
    a.log_mode = 2;
  } else {
    a.log_mode = 1;
  }
  a.crash_reports = REXCVAR_GET(fc4_crash_reports);
  return a;
}

bool GuardarAjustesEnToml(const std::filesystem::path& config_path,
                          const AjustesMenuFc4& a, bool modo_docked) {
  const int32_t nitidez = std::clamp(100 - a.rcas_sharpness_pct, 0, 100);
  const int32_t escala_activa = modo_docked ? a.scale_docked : a.scale_handheld;

  std::vector<std::pair<std::string, std::string>> kv;
  auto add_bool = [&](const char* k, bool v) { kv.emplace_back(k, v ? "true" : "false"); };
  auto add_int = [&](const char* k, int32_t v) { kv.emplace_back(k, std::to_string(v)); };
  auto add_str = [&](const char* k, const std::string& v) { kv.emplace_back(k, "\"" + v + "\""); };

  add_bool("fc3_dk_fsr1", a.fsr1);
  add_int("fc3_dk_fsr1_nitidez", nitidez);
  add_int("nfsmw_nativo_anisotropico", a.anisotropy);
  add_int("fc4_escala_handheld", a.scale_handheld);
  add_int("fc4_escala_docked", a.scale_docked);
  add_int("fc3_dk_escala_3d", escala_activa);
  add_int("fc4_fps_limit", a.fps_limit);

  add_int("input_gyro_mode", a.gyro_mode);
  add_int("input_gyro_sensitivity", a.gyro_sensitivity);
  add_bool("input_gyro_invert_x", a.gyro_invert_x);
  add_bool("input_gyro_invert_y", a.gyro_invert_y);
  add_bool("input_xbox_layout", a.xbox_layout);
  add_int("input_deadzone_left", a.deadzone_left);
  add_int("input_deadzone_right", a.deadzone_right);
  add_bool("input_rumble", a.rumble);

  add_str("language", a.language);

  add_bool("switch_contador_fps", a.fps_overlay);
  add_bool("switch_profile_fps_csv", a.telemetry_csv);
  if (a.log_mode == 0) {
    add_bool("log_to_file", false);
    add_str("log_level", "error");
    add_bool("fc4_log_oneshot_info", false);
  } else if (a.log_mode == 1) {
    add_bool("log_to_file", true);
    add_str("log_level", "error");
    add_bool("fc4_log_oneshot_info", false);
  } else {
    add_bool("log_to_file", true);
    add_str("log_level", "info");
    add_bool("fc4_log_oneshot_info", true);
  }
  add_bool("fc4_crash_reports", a.crash_reports);

  return ActualizarTomlSeguroFc4(config_path, kv);
}

bool EsArchivoNroValido(const std::filesystem::path& p, uint64_t& size_out) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return false;
  const uint64_t sz = std::filesystem::file_size(p, ec);
  if (ec || sz < 0x80) return false;
  FILE* f = std::fopen(p.string().c_str(), "rb");
  if (!f) return false;
  uint8_t hdr[20]{};
  const size_t got = std::fread(hdr, 1, sizeof(hdr), f);
  std::fclose(f);
  if (got < sizeof(hdr)) return false;
  // NRO0 magic at offset 0x10
  if (std::memcmp(hdr + 0x10, "NRO0", 4) != 0) return false;
  size_out = sz;
  return true;
}

bool BuscarRespaldoNro(const std::filesystem::path& base_dir,
                       std::filesystem::path& path_out,
                       uint64_t& size_out) {
  std::error_code ec;
  if (!std::filesystem::is_directory(base_dir, ec)) return false;

  std::filesystem::path best;
  std::filesystem::file_time_type best_time{};
  uint64_t best_size = 0;

  for (const auto& entry : std::filesystem::directory_iterator(base_dir, ec)) {
    // The name first: anything else asks the SD card about every single file, and the folder can hold a thousand.
    const std::string name = entry.path().filename().string();
    const bool is_backup = (name == "fc4.nro.prev" || name == "fc4.nro.bak" ||
                            name.rfind("fc4.nro.before-", 0) == 0);
    if (!is_backup) continue;
    uint64_t sz = 0;
    if (!EsArchivoNroValido(entry.path(), sz)) continue;
    const auto ft = entry.last_write_time(ec);
    if (best.empty() || (!ec && ft > best_time)) {
      best = entry.path();
      best_time = ft;
      best_size = sz;
    }
  }
  if (best.empty()) return false;
  path_out = best;
  size_out = best_size;
  return true;
}

#if defined(__SWITCH__)

std::string NombreIdiomaSistema(bool ruso_ui) {
  std::string out = ruso_ui ? "Английский" : "English";
  if (R_SUCCEEDED(setInitialize())) {
    u64 code = 0;
    SetLanguage lang = SetLanguage_ENUS;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &lang))) {
      switch (lang) {
        case SetLanguage_RU: out = ruso_ui ? "Русский" : "Russian"; break;
        case SetLanguage_JA: out = ruso_ui ? "Японский" : "Japanese"; break;
        case SetLanguage_DE: out = ruso_ui ? "Немецкий" : "German"; break;
        case SetLanguage_FR:
        case SetLanguage_FRCA: out = ruso_ui ? "Французский" : "French"; break;
        case SetLanguage_ES:
        case SetLanguage_ES419: out = ruso_ui ? "Испанский" : "Spanish"; break;
        case SetLanguage_IT: out = ruso_ui ? "Итальянский" : "Italian"; break;
        case SetLanguage_PT:
        case SetLanguage_PTBR: out = ruso_ui ? "Португальский" : "Portuguese"; break;
        default: out = ruso_ui ? "Английский" : "English"; break;
      }
    }
    setExit();
  }
  return out;
}

void PulsoPruebaVibracion() {
  hidPermitVibration(true);
  HidNpadIdType npad = HidNpadIdType_No1;
  uint32_t style = HidNpadStyleTag_NpadFullKey;
  int count = 2;
  const uint32_t hh = hidGetNpadStyleSet(HidNpadIdType_Handheld);
  if (hh & HidNpadStyleTag_NpadHandheld) {
    npad = HidNpadIdType_Handheld;
    style = HidNpadStyleTag_NpadHandheld;
    count = 2;
  } else {
    const uint32_t s1 = hidGetNpadStyleSet(HidNpadIdType_No1);
    if (s1 & HidNpadStyleTag_NpadFullKey) { style = HidNpadStyleTag_NpadFullKey; count = 2; }
    else if (s1 & HidNpadStyleTag_NpadJoyDual) { style = HidNpadStyleTag_NpadJoyDual; count = 2; }
    else if (s1 & HidNpadStyleTag_NpadJoyRight) { style = HidNpadStyleTag_NpadJoyRight; count = 1; }
    else if (s1 & HidNpadStyleTag_NpadJoyLeft) { style = HidNpadStyleTag_NpadJoyLeft; count = 1; }
    else return;
  }
  HidVibrationDeviceHandle handles[2]{};
  if (R_FAILED(hidInitializeVibrationDevices(handles, count, npad, static_cast<HidNpadStyleTag>(style)))) {
    return;
  }
  HidVibrationValue on{};
  on.amp_low = 0.45f;
  on.freq_low = 160.0f;
  on.amp_high = 0.55f;
  on.freq_high = 320.0f;
  HidVibrationValue vals[2] = {on, on};
  hidSendVibrationValues(handles, vals, count);
  svcSleepThread(110'000'000ULL);
  HidVibrationValue off{};
  off.freq_low = 160.0f;
  off.freq_high = 320.0f;
  HidVibrationValue stops[2] = {off, off};
  hidSendVibrationValues(handles, stops, count);
}

// ---- HTTPS + GitHub Updater (adapted from verified FC3 v1.6a updater) ----

void AsegurarSockets() {
  static std::once_flag once;
  std::call_once(once, []() {
    Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) {
      REXLOG_WARN("[updater] socketInitializeDefault failed: 0x{:X}", rc);
    }
  });
}

bool TieneInternet() {
  if (R_FAILED(nifmInitialize(NifmServiceType_User))) return false;
  NifmInternetConnectionType type = NifmInternetConnectionType_WiFi;
  u32 strength = 0;
  NifmInternetConnectionStatus status = NifmInternetConnectionStatus_ConnectingUnknown1;
  Result rc = nifmGetInternetConnectionStatus(&type, &strength, &status);
  nifmExit();
  return R_SUCCEEDED(rc) && status == NifmInternetConnectionStatus_Connected;
}

struct ParsedUrl {
  std::string host;
  std::string port = "443";
  std::string path = "/";
  bool https = true;
};

bool ParseUrl(const std::string& url, ParsedUrl& out) {
  size_t pos = 0;
  if (url.rfind("https://", 0) == 0) { out.https = true; out.port = "443"; pos = 8; }
  else if (url.rfind("http://", 0) == 0) { out.https = false; out.port = "80"; pos = 7; }
  else return false;
  size_t slash = url.find('/', pos);
  std::string hostport = (slash == std::string::npos) ? url.substr(pos) : url.substr(pos, slash - pos);
  out.path = (slash == std::string::npos) ? "/" : url.substr(slash);
  size_t colon = hostport.find(':');
  if (colon != std::string::npos) {
    out.host = hostport.substr(0, colon);
    out.port = hostport.substr(colon + 1);
  } else {
    out.host = hostport;
  }
  return !out.host.empty();
}

int ConnectWithTimeout(const std::string& host, const std::string& port, int timeout_ms) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return -1;
  int fd = -1;
  for (addrinfo* p = res; p; p = p->ai_next) {
    fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) continue;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, p->ai_addr, p->ai_addrlen);
    if (rc < 0 && errno != EINPROGRESS) { close(fd); fd = -1; continue; }
    if (rc < 0) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      int prc = poll(&pfd, 1, timeout_ms);
      int so_err = 0;
      socklen_t slen = sizeof(so_err);
      if (prc <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
        close(fd); fd = -1; continue;
      }
    }
    if (flags >= 0) fcntl(fd, F_SETFL, flags);
    break;
  }
  freeaddrinfo(res);
  return fd;
}

struct HttpResponse {
  int status = 0;
  std::string location;
  std::string body;
  uint64_t content_length = 0;
  bool chunked = false;
  std::string error;
};

using BodySink = bool (*)(const uint8_t* data, size_t len, void* user);

bool HttpsGet(const std::string& start_url, const char* accept_hdr,
              int connect_timeout_ms, int io_timeout_ms,
              HttpResponse& resp, BodySink sink, void* sink_user,
              int max_redirects = 6) {
  std::string current_url = start_url;
  for (int hop = 0; hop <= max_redirects; ++hop) {
    ParsedUrl u;
    if (!ParseUrl(current_url, u) || !u.https) { resp.error = "bad URL"; return false; }
    int fd = ConnectWithTimeout(u.host, u.port, connect_timeout_ms);
    if (fd < 0) { resp.error = "connect failed"; return false; }

    timeval tv{};
    tv.tv_sec = io_timeout_ms / 1000;
    tv.tv_usec = (io_timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    Result rc = sslInitialize(2);
    if (R_FAILED(rc)) { close(fd); resp.error = "ssl init failed"; return false; }

    SslContext ctx{};
    SslConnection conn{};
    bool ctx_open = false, conn_open = false;
    auto cleanup = [&]() {
      if (conn_open) sslConnectionClose(&conn);
      if (ctx_open) sslContextClose(&ctx);
      sslExit();
      close(fd);
    };

    rc = sslCreateContext(&ctx, SslVersion_TlsV12 | SslVersion_TlsV13);
    if (R_FAILED(rc)) rc = sslCreateContext(&ctx, SslVersion_Auto);
    if (R_FAILED(rc)) { cleanup(); resp.error = "ssl ctx failed"; return false; }
    ctx_open = true;

    rc = sslContextCreateConnection(&ctx, &conn);
    if (R_FAILED(rc)) { cleanup(); resp.error = "ssl conn failed"; return false; }
    conn_open = true;

    sslConnectionSetOption(&conn, SslOptionType_DoNotCloseSocket, true);
    errno = 0;
    int out_fd = socketSslConnectionSetSocketDescriptor(&conn, fd);
    if (out_fd < 0 && errno != ENOENT) { cleanup(); resp.error = "ssl sock failed"; return false; }
    if (out_fd >= 0 && out_fd != fd) close(out_fd);
    rc = sslConnectionSetHostName(&conn, u.host.c_str(), static_cast<u32>(u.host.size()));
    if (R_FAILED(rc)) { cleanup(); resp.error = "ssl sni failed"; return false; }
    sslConnectionSetVerifyOption(&conn, SslVerifyOption_PeerCa | SslVerifyOption_HostName);
    rc = sslConnectionDoHandshake(&conn, nullptr, nullptr, nullptr, 0);
    if (R_FAILED(rc)) { cleanup(); resp.error = "TLS handshake failed"; return false; }

    std::string req = "GET " + u.path + " HTTP/1.1\r\nHost: " + u.host +
                      "\r\nUser-Agent: fc4-nx\r\nAccept: " + std::string(accept_hdr ? accept_hdr : "*/*") +
                      "\r\nConnection: close\r\n\r\n";
    size_t sent = 0;
    while (sent < req.size()) {
      u32 w = 0;
      rc = sslConnectionWrite(&conn, req.data() + sent, static_cast<u32>(req.size() - sent), &w);
      if (R_FAILED(rc) || w == 0) { cleanup(); resp.error = "write failed"; return false; }
      sent += w;
    }

    std::string hdr_buf;
    hdr_buf.reserve(4096);
    std::vector<uint8_t> tmp(65536);
    size_t hdr_end = std::string::npos;
    std::vector<uint8_t> leftover;
    while (hdr_end == std::string::npos) {
      u32 got = 0;
      rc = sslConnectionRead(&conn, tmp.data(), 4096, &got);
      if (R_FAILED(rc) || got == 0) { cleanup(); resp.error = "header read failed"; return false; }
      hdr_buf.append(reinterpret_cast<const char*>(tmp.data()), got);
      hdr_end = hdr_buf.find("\r\n\r\n");
      if (hdr_buf.size() > 65536 && hdr_end == std::string::npos) { cleanup(); resp.error = "headers too large"; return false; }
    }
    const size_t body_start = hdr_end + 4;
    if (body_start < hdr_buf.size()) leftover.assign(hdr_buf.begin() + body_start, hdr_buf.end());

    resp = HttpResponse{};
    size_t line_end = hdr_buf.find("\r\n");
    if (line_end != std::string::npos) {
      std::string status_line = hdr_buf.substr(0, line_end);
      size_t sp = status_line.find(' ');
      if (sp != std::string::npos) resp.status = std::atoi(status_line.c_str() + sp + 1);
    }
    size_t cur = (line_end == std::string::npos) ? hdr_end : (line_end + 2);
    while (cur < hdr_end) {
      size_t next = hdr_buf.find("\r\n", cur);
      if (next == std::string::npos || next > hdr_end) next = hdr_end;
      std::string line = hdr_buf.substr(cur, next - cur);
      size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string key = ToLower(line.substr(0, colon));
        std::string val = line.substr(colon + 1);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
        if (key == "location") resp.location = val;
        else if (key == "content-length") resp.content_length = std::strtoull(val.c_str(), nullptr, 10);
        else if (key == "transfer-encoding" && ToLower(val).find("chunked") != std::string::npos) resp.chunked = true;
      }
      cur = next + 2;
    }

    if ((resp.status == 301 || resp.status == 302 || resp.status == 303 ||
         resp.status == 307 || resp.status == 308) && !resp.location.empty()) {
      current_url = resp.location;
      cleanup();
      continue;
    }
    if (resp.status < 200 || resp.status >= 300) {
      resp.error = "HTTP " + std::to_string(resp.status);
      cleanup();
      return false;
    }

    auto emit = [&](const uint8_t* data, size_t len) -> bool {
      if (len == 0) return true;
      if (sink) return sink(data, len, sink_user);
      resp.body.append(reinterpret_cast<const char*>(data), len);
      return true;
    };

    if (!resp.chunked) {
      if (!leftover.empty() && !emit(leftover.data(), leftover.size())) { cleanup(); resp.error = "cancelled"; return false; }
      uint64_t total = leftover.size();
      while (resp.content_length == 0 || total < resp.content_length) {
        u32 got = 0;
        rc = sslConnectionRead(&conn, tmp.data(), static_cast<u32>(tmp.size()), &got);
        if (R_FAILED(rc) || got == 0) break;
        if (!emit(tmp.data(), got)) { cleanup(); resp.error = "cancelled"; return false; }
        total += got;
      }
      cleanup();
      if (resp.content_length > 0 && total < resp.content_length) { resp.error = "truncated"; return false; }
      return true;
    } else {
      std::vector<uint8_t> cbuf = std::move(leftover);
      auto ensure = [&](size_t need) -> bool {
        while (cbuf.size() < need) {
          u32 got = 0;
          rc = sslConnectionRead(&conn, tmp.data(), static_cast<u32>(tmp.size()), &got);
          if (R_FAILED(rc) || got == 0) return false;
          cbuf.insert(cbuf.end(), tmp.data(), tmp.data() + got);
        }
        return true;
      };
      for (;;) {
        size_t crlf = std::string::npos;
        for (;;) {
          for (size_t i = 0; i + 1 < cbuf.size(); ++i) {
            if (cbuf[i] == '\r' && cbuf[i + 1] == '\n') { crlf = i; break; }
          }
          if (crlf != std::string::npos) break;
          if (!ensure(cbuf.size() + 1)) { cleanup(); return true; }
        }
        std::string size_str(reinterpret_cast<const char*>(cbuf.data()), crlf);
        size_t chunk_len = static_cast<size_t>(std::strtoull(size_str.c_str(), nullptr, 16));
        cbuf.erase(cbuf.begin(), cbuf.begin() + crlf + 2);
        if (chunk_len == 0) break;
        while (chunk_len > 0) {
          if (cbuf.empty() && !ensure(1)) { cleanup(); resp.error = "truncated chunk"; return false; }
          size_t take = std::min(chunk_len, cbuf.size());
          if (!emit(cbuf.data(), take)) { cleanup(); resp.error = "cancelled"; return false; }
          cbuf.erase(cbuf.begin(), cbuf.begin() + take);
          chunk_len -= take;
        }
        if (ensure(2)) cbuf.erase(cbuf.begin(), cbuf.begin() + 2);
      }
      cleanup();
      return true;
    }
  }
  resp.error = "too many redirects";
  return false;
}

bool ExtractJsonString(const std::string& json, size_t start, size_t end,
                       const char* key, std::string& out) {
  std::string pat = std::string("\"") + key + "\"";
  size_t pos = json.find(pat, start);
  if (pos == std::string::npos || pos >= end) return false;
  pos = json.find(':', pos + pat.size());
  if (pos == std::string::npos || pos >= end) return false;
  ++pos;
  while (pos < end && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
  if (pos >= end || json[pos] != '"') return false;
  ++pos;
  out.clear();
  while (pos < end && json[pos] != '"') {
    if (json[pos] == '\\' && pos + 1 < end) {
      ++pos;
      char c = json[pos];
      if (c == 'n') out.push_back('\n');
      else if (c == 'r') out.push_back('\r');
      else if (c == 't') out.push_back('\t');
      else out.push_back(c);
    } else {
      out.push_back(json[pos]);
    }
    ++pos;
  }
  return true;
}

bool ExtractJsonUint64(const std::string& json, size_t start, size_t end,
                       const char* key, uint64_t& out) {
  std::string pat = std::string("\"") + key + "\"";
  size_t pos = json.find(pat, start);
  if (pos == std::string::npos || pos >= end) return false;
  pos = json.find(':', pos + pat.size());
  if (pos == std::string::npos || pos >= end) return false;
  ++pos;
  while (pos < end && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
  if (pos >= end || !std::isdigit(static_cast<unsigned char>(json[pos]))) return false;
  out = std::strtoull(json.c_str() + pos, nullptr, 10);
  return true;
}

struct AssetInfo {
  std::string name;
  std::string url;
  std::string sha256;
  uint64_t size = 0;
};

bool ParseGithubLatestRelease(const std::string& json, std::string& tag_out, AssetInfo& best_asset) {
  if (!ExtractJsonString(json, 0, json.size(), "tag_name", tag_out)) return false;
  size_t assets_pos = json.find("\"assets\"");
  if (assets_pos == std::string::npos) return false;
  size_t arr_start = json.find('[', assets_pos);
  if (arr_start == std::string::npos) return false;

  AssetInfo nro_asset, zip_asset;
  size_t cur = arr_start + 1;
  while (cur < json.size()) {
    size_t obj_start = json.find('{', cur);
    if (obj_start == std::string::npos) break;
    int depth = 0;
    bool in_str = false;
    size_t obj_end = obj_start;
    for (size_t i = obj_start; i < json.size(); ++i) {
      char c = json[i];
      if (in_str) {
        if (c == '\\' && i + 1 < json.size()) { ++i; continue; }
        if (c == '"') in_str = false;
      } else {
        if (c == '"') in_str = true;
        else if (c == '{') ++depth;
        else if (c == '}') { if (--depth == 0) { obj_end = i; break; } }
      }
    }
    if (obj_end <= obj_start) break;

    AssetInfo a;
    ExtractJsonString(json, obj_start, obj_end, "name", a.name);
    ExtractJsonString(json, obj_start, obj_end, "browser_download_url", a.url);
    ExtractJsonUint64(json, obj_start, obj_end, "size", a.size);
    std::string digest;
    if (ExtractJsonString(json, obj_start, obj_end, "digest", digest) && digest.rfind("sha256:", 0) == 0) {
      a.sha256 = digest.substr(7);
    }
    if (!a.name.empty() && !a.url.empty()) {
      if (a.name == "fc4.nro") nro_asset = a;
      else if (a.name.size() > 4 && a.name.compare(a.name.size() - 4, 4, ".zip") == 0) {
        if (zip_asset.name.empty() || a.name.find("F-Cry4-NX") != std::string::npos) zip_asset = a;
      }
    }
    cur = obj_end + 1;
    size_t next_bracket = json.find_first_of("{]", cur);
    if (next_bracket == std::string::npos || json[next_bracket] == ']') break;
  }
  if (!nro_asset.url.empty()) { best_asset = nro_asset; return true; }
  if (!zip_asset.url.empty()) { best_asset = zip_asset; return true; }
  return false;
}

std::string HexSha256(const uint8_t hash[SHA256_HASH_SIZE]) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64, '0');
  for (int i = 0; i < SHA256_HASH_SIZE; ++i) {
    out[i * 2 + 0] = kHex[(hash[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[hash[i] & 0xF];
  }
  return out;
}

bool HashFileSha256(const char* path, std::string& hex_out) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  Sha256Context sha;
  sha256ContextCreate(&sha);
  std::vector<uint8_t> buf(65536);
  size_t n = 0;
  while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) sha256ContextUpdate(&sha, buf.data(), n);
  std::fclose(f);
  uint8_t hash[SHA256_HASH_SIZE];
  sha256ContextGetHash(&sha, hash);
  hex_out = HexSha256(hash);
  return true;
}

struct ZipEntry {
  std::string name;
  uint16_t method = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_header_offset = 0;
};

inline uint16_t Rd16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t Rd32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool ReadZipDirectory(FILE* f, std::vector<ZipEntry>& entries) {
  std::fseek(f, 0, SEEK_END);
  long fsize = std::ftell(f);
  if (fsize < 22) return false;
  long tail_len = std::min<long>(fsize, 65557);
  std::vector<uint8_t> tail(static_cast<size_t>(tail_len));
  std::fseek(f, fsize - tail_len, SEEK_SET);
  if (std::fread(tail.data(), 1, tail.size(), f) != tail.size()) return false;
  long eocd_pos = -1;
  for (long i = tail_len - 22; i >= 0; --i) {
    if (Rd32(tail.data() + i) == 0x06054b50u) { eocd_pos = i; break; }
  }
  if (eocd_pos < 0) return false;
  const uint16_t count = Rd16(tail.data() + eocd_pos + 10);
  const uint32_t cd_size = Rd32(tail.data() + eocd_pos + 12);
  const uint32_t cd_off = Rd32(tail.data() + eocd_pos + 16);
  std::vector<uint8_t> cd(cd_size);
  std::fseek(f, static_cast<long>(cd_off), SEEK_SET);
  if (std::fread(cd.data(), 1, cd.size(), f) != cd.size()) return false;
  size_t pos = 0;
  entries.clear();
  for (uint16_t i = 0; i < count && pos + 46 <= cd.size(); ++i) {
    if (Rd32(cd.data() + pos) != 0x02014b50u) break;
    ZipEntry e;
    e.method = Rd16(cd.data() + pos + 10);
    e.comp_size = Rd32(cd.data() + pos + 20);
    e.uncomp_size = Rd32(cd.data() + pos + 24);
    uint16_t nlen = Rd16(cd.data() + pos + 28);
    uint16_t xlen = Rd16(cd.data() + pos + 30);
    uint16_t clen = Rd16(cd.data() + pos + 32);
    e.local_header_offset = Rd32(cd.data() + pos + 42);
    if (pos + 46 + nlen > cd.size()) break;
    e.name.assign(reinterpret_cast<const char*>(cd.data() + pos + 46), nlen);
    entries.push_back(std::move(e));
    pos += 46 + nlen + xlen + clen;
  }
  return !entries.empty();
}

bool ExtractZipEntryToFile(FILE* zf, const ZipEntry& e, const char* out_path,
                           std::string& sha256_out, bool report_progress) {
  uint8_t lfh[30];
  std::fseek(zf, static_cast<long>(e.local_header_offset), SEEK_SET);
  if (std::fread(lfh, 1, 30, zf) != 30 || Rd32(lfh) != 0x04034b50u) return false;
  uint16_t nlen = Rd16(lfh + 26), xlen = Rd16(lfh + 28);
  std::fseek(zf, static_cast<long>(e.local_header_offset) + 30 + nlen + xlen, SEEK_SET);
  FILE* out = std::fopen(out_path, "wb");
  if (!out) return false;

  Sha256Context sha;
  sha256ContextCreate(&sha);
  std::vector<uint8_t> in_buf(65536), out_buf(65536);
  uint64_t written = 0;
  auto last_ui = std::chrono::steady_clock::now();
  bool ok = false;

  if (e.method == 0) {
    uint32_t rem = e.comp_size;
    ok = true;
    while (rem > 0) {
      size_t got = std::fread(in_buf.data(), 1, std::min<size_t>(rem, in_buf.size()), zf);
      if (got == 0 || std::fwrite(in_buf.data(), 1, got, out) != got) { ok = false; break; }
      sha256ContextUpdate(&sha, in_buf.data(), got);
      rem -= static_cast<uint32_t>(got);
      written += got;
      if (report_progress && e.uncomp_size > 0) {
        auto now = std::chrono::steady_clock::now();
        if (now - last_ui >= std::chrono::milliseconds(150)) {
          last_ui = now;
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.upd_progreso = static_cast<float>(written) / static_cast<float>(e.uncomp_size);
          MarcarDirty();
        }
      }
    }
  } else if (e.method == 8) {
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
      uint32_t rem = e.comp_size;
      int zret = Z_OK;
      ok = true;
      while (zret != Z_STREAM_END) {
        if (zs.avail_in == 0) {
          if (rem == 0) { ok = false; break; }
          size_t got = std::fread(in_buf.data(), 1, std::min<size_t>(rem, in_buf.size()), zf);
          if (got == 0) { ok = false; break; }
          rem -= static_cast<uint32_t>(got);
          zs.next_in = in_buf.data();
          zs.avail_in = static_cast<uInt>(got);
        }
        zs.next_out = out_buf.data();
        zs.avail_out = static_cast<uInt>(out_buf.size());
        zret = inflate(&zs, Z_NO_FLUSH);
        if (zret != Z_OK && zret != Z_STREAM_END) { ok = false; break; }
        size_t have = out_buf.size() - zs.avail_out;
        if (have > 0) {
          if (std::fwrite(out_buf.data(), 1, have, out) != have) { ok = false; break; }
          sha256ContextUpdate(&sha, out_buf.data(), have);
          written += have;
          if (report_progress && e.uncomp_size > 0) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_ui >= std::chrono::milliseconds(150)) {
              last_ui = now;
              std::lock_guard<std::mutex> lk(G().mtx);
              G().render.upd_progreso = static_cast<float>(written) / static_cast<float>(e.uncomp_size);
              MarcarDirty();
            }
          }
        }
      }
      inflateEnd(&zs);
    }
  }
  std::fclose(out);
  if (!ok || written != e.uncomp_size) { std::remove(out_path); return false; }
  uint8_t hash[SHA256_HASH_SIZE];
  sha256ContextGetHash(&sha, hash);
  sha256_out = HexSha256(hash);
  return true;
}

bool ExtractZipEntryToString(FILE* zf, const ZipEntry& e, std::string& out_str) {
  const std::string tmp = std::string(kBaseDir) + "/.fc4_sums.tmp";
  std::string dummy;
  if (!ExtractZipEntryToFile(zf, e, tmp.c_str(), dummy, false)) return false;
  FILE* f = std::fopen(tmp.c_str(), "rb");
  if (!f) { std::remove(tmp.c_str()); return false; }
  std::fseek(f, 0, SEEK_END);
  long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  out_str.resize(sz > 0 ? static_cast<size_t>(sz) : 0);
  if (sz > 0) std::fread(out_str.data(), 1, out_str.size(), f);
  std::fclose(f);
  std::remove(tmp.c_str());
  return true;
}

std::string FindShaInSums(const std::string& sums, const std::string& target) {
  size_t pos = 0;
  while (pos < sums.size()) {
    size_t nl = sums.find('\n', pos);
    if (nl == std::string::npos) nl = sums.size();
    std::string line = sums.substr(pos, nl - pos);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.size() > 65 && line.find(target) != std::string::npos) return line.substr(0, 64);
    pos = nl + 1;
  }
  return "";
}

void HiloComprobacion() {
  if (!TieneInternet()) {
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      G().render.upd_estado = EstadoActualizacion::kSinRed;
    }
    MarcarDirty();
    return;
  }
  AsegurarSockets();
  std::string repo = REXCVAR_GET(fc4_update_repo);
  if (repo.empty()) repo = "plv890/F-Cry4-NX";
  const std::string api_url = "https://api.github.com/repos/" + repo + "/releases/latest";

  HttpResponse resp;
  if (!HttpsGet(api_url, "application/vnd.github+json", 2500, 5000, resp, nullptr, nullptr)) {
    std::lock_guard<std::mutex> lk(G().mtx);
    if (resp.status == 404) {
      G().render.upd_estado = EstadoActualizacion::kSinRelanzos;
    } else {
      G().render.upd_estado = EstadoActualizacion::kError;
      G().render.upd_error = resp.error;
    }
    MarcarDirty();
    return;
  }

  std::string tag;
  AssetInfo asset;
  if (!ParseGithubLatestRelease(resp.body, tag, asset)) {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_estado = EstadoActualizacion::kSinRelanzos;
    MarcarDirty();
    return;
  }

  const std::string clean_tag = StripLeadingV(tag);
  const int cmp = CompararVersionesFc4(kFc4Version, clean_tag);
  {
    std::lock_guard<std::mutex> lk(G().mtx);
    if (cmp < 0) {
      G().render.upd_estado = EstadoActualizacion::kDisponible;
      G().render.upd_version_nueva = clean_tag;
      G().render.upd_total_bytes = asset.size;
      G().asset_name = asset.name;
      G().asset_url = asset.url;
      G().asset_sha256 = asset.sha256;
    } else {
      G().render.upd_estado = EstadoActualizacion::kActualizado;
    }
  }
  MarcarDirty();
}

struct DownloadSinkCtx {
  FILE* file = nullptr;
  Sha256Context sha{};
  uint64_t written = 0;
  uint64_t expected = 0;
  std::chrono::steady_clock::time_point last_ui;
};

bool DownloadSink(const uint8_t* data, size_t len, void* user) {
  auto* ctx = static_cast<DownloadSinkCtx*>(user);
  if (std::fwrite(data, 1, len, ctx->file) != len) return false;
  sha256ContextUpdate(&ctx->sha, data, len);
  ctx->written += len;
  auto now = std::chrono::steady_clock::now();
  if (now - ctx->last_ui >= std::chrono::milliseconds(180)) {
    ctx->last_ui = now;
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_descargado_bytes = ctx->written;
    if (ctx->expected > 0) {
      G().render.upd_progreso = static_cast<float>(ctx->written) / static_cast<float>(ctx->expected);
    }
    MarcarDirty();
  }
  return true;
}

void HiloDescargaEInstalacion() {
  std::string url, name, expected_sha;
  uint64_t expected_size = 0;
  {
    std::lock_guard<std::mutex> lk(G().mtx);
    url = G().asset_url;
    name = G().asset_name;
    expected_sha = G().asset_sha256;
    expected_size = G().render.upd_total_bytes;
    G().render.upd_estado = EstadoActualizacion::kDescargando;
    G().render.upd_descargado_bytes = 0;
    G().render.upd_progreso = 0.0f;
    G().render.upd_error.clear();
  }
  MarcarDirty();

  const bool is_zip = (name.size() > 4 && name.compare(name.size() - 4, 4, ".zip") == 0);
  const std::string dl_tmp = is_zip ? (std::string(kBaseDir) + "/fc4.update.zip.tmp")
                                    : (std::string(kBaseDir) + "/fc4.nro.download.tmp");
  const std::string nro_tmp = std::string(kBaseDir) + "/fc4.nro.download.tmp";

  auto fail = [&](const std::string& msg) {
    std::remove(dl_tmp.c_str());
    std::remove(nro_tmp.c_str());
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      G().render.upd_estado = EstadoActualizacion::kError;
      G().render.upd_error = msg;
    }
    MarcarDirty();
  };

  FILE* f = std::fopen(dl_tmp.c_str(), "wb");
  if (!f) { fail("cannot open tmp file"); return; }

  DownloadSinkCtx dctx{};
  dctx.file = f;
  sha256ContextCreate(&dctx.sha);
  dctx.expected = expected_size;
  dctx.last_ui = std::chrono::steady_clock::now();

  HttpResponse resp;
  bool ok = HttpsGet(url, "application/octet-stream", 10000, 30000, resp, DownloadSink, &dctx);
  std::fclose(f);
  if (!ok) { fail(resp.error.empty() ? "download failed" : resp.error); return; }
  if (expected_size > 0 && dctx.written != expected_size) { fail("size mismatch"); return; }

  uint8_t dl_hash[SHA256_HASH_SIZE];
  sha256ContextGetHash(&dctx.sha, dl_hash);
  const std::string dl_sha = HexSha256(dl_hash);
  if (!expected_sha.empty() && !EqualIgnoreCase(dl_sha, expected_sha)) { fail("SHA-256 mismatch"); return; }

  {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_estado = EstadoActualizacion::kExtrayendo;
    G().render.upd_progreso = 0.0f;
  }
  MarcarDirty();

  if (is_zip) {
    FILE* zf = std::fopen(dl_tmp.c_str(), "rb");
    if (!zf) { fail("cannot reopen zip"); return; }
    std::vector<ZipEntry> entries;
    if (!ReadZipDirectory(zf, entries)) { std::fclose(zf); fail("invalid zip"); return; }

    const ZipEntry* nro_entry = nullptr;
    const ZipEntry* sums_entry = nullptr;
    const ZipEntry* dslib_entry = nullptr;
    for (const auto& e : entries) {
      if (e.name == "switch/fc4-nx/fc4.nro" || e.name == "fc4.nro") nro_entry = &e;
      else if (e.name == "SHA256SUMS.txt") sums_entry = &e;
      else if (e.name == "switch/fc4-nx/fc4dk_shaders.dslib") dslib_entry = &e;
    }
    if (!nro_entry) { std::fclose(zf); fail("fc4.nro not in zip"); return; }

    std::string sums_txt;
    if (sums_entry) ExtractZipEntryToString(zf, *sums_entry, sums_txt);

    std::string extracted_nro_sha;
    if (!ExtractZipEntryToFile(zf, *nro_entry, nro_tmp.c_str(), extracted_nro_sha, true)) {
      std::fclose(zf); fail("extract fc4.nro failed"); return;
    }
    const std::string expected_nro_sha = FindShaInSums(sums_txt, "fc4.nro");
    if (!expected_nro_sha.empty() && !EqualIgnoreCase(extracted_nro_sha, expected_nro_sha)) {
      std::fclose(zf); fail("extracted NRO SHA-256 mismatch"); return;
    }

    if (dslib_entry) {
      const std::string expected_dslib_sha = FindShaInSums(sums_txt, "fc4dk_shaders.dslib");
      std::string local_dslib_sha;
      bool need_dslib = true;
      if (!expected_dslib_sha.empty() && HashFileSha256(kShadersPath, local_dslib_sha) &&
          EqualIgnoreCase(local_dslib_sha, expected_dslib_sha)) {
        need_dslib = false;
      }
      if (need_dslib) {
        const std::string dslib_tmp = std::string(kBaseDir) + "/fc4dk_shaders.dslib.download.tmp";
        std::string extracted_dslib_sha;
        if (ExtractZipEntryToFile(zf, *dslib_entry, dslib_tmp.c_str(), extracted_dslib_sha, false)) {
          if (expected_dslib_sha.empty() || EqualIgnoreCase(extracted_dslib_sha, expected_dslib_sha)) {
            const std::string dslib_prev = std::string(kShadersPath) + ".prev";
            std::remove(dslib_prev.c_str());
            std::rename(kShadersPath, dslib_prev.c_str());
            if (std::rename(dslib_tmp.c_str(), kShadersPath) != 0) {
              std::rename(dslib_prev.c_str(), kShadersPath);
              std::remove(dslib_tmp.c_str());
            }
          } else {
            std::remove(dslib_tmp.c_str());
          }
        }
      }
    }
    std::fclose(zf);
    std::remove(dl_tmp.c_str());
  }

  // Verify downloaded NRO header before swapping
  uint64_t check_sz = 0;
  if (!EsArchivoNroValido(nro_tmp, check_sz)) { fail("invalid NRO header"); return; }

  const std::string nro_prev = std::string(kNroPath) + ".prev";
  std::remove(nro_prev.c_str());
  if (std::rename(kNroPath, nro_prev.c_str()) != 0) { fail("cannot backup current fc4.nro"); return; }
  if (std::rename(nro_tmp.c_str(), kNroPath) != 0) {
    std::rename(nro_prev.c_str(), kNroPath);
    fail("cannot install new fc4.nro");
    return;
  }

  {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_estado = EstadoActualizacion::kCompletado;
    G().render.upd_progreso = 1.0f;
  }
  MarcarDirty();
}

// ---- Service actions ----

void EjecutarCopiaSeguridad(const std::filesystem::path& user_data_root, bool ruso) {
  std::error_code ec;
  const std::filesystem::path src = user_data_root.empty() ? std::filesystem::path("/switch/fc4-nx/fc4") : user_data_root;
  if (!std::filesystem::is_directory(src, ec)) {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.mensaje_error = true;
    G().render.mensaje_estado = ruso ? "Папка сохранений не найдена" : "Save folder not found";
    MarcarDirty();
    return;
  }

  // Calculate total save size (excluding cache/)
  uint64_t total_bytes = 0;
  std::vector<std::filesystem::path> files;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(src, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    auto rel = std::filesystem::relative(entry.path(), src, ec);
    if (!ec && !rel.empty() && *rel.begin() == "cache") continue;
    files.push_back(entry.path());
    total_bytes += entry.file_size(ec);
  }
  if (files.empty()) {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.mensaje_error = true;
    G().render.mensaje_estado = ruso ? "Сохранений пока нет" : "No save files found";
    MarcarDirty();
    return;
  }

  // Check free space on SD card
  struct statvfs st{};
  if (statvfs(kBaseDir, &st) == 0) {
    const uint64_t free_bytes = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
    if (free_bytes < total_bytes + (4ull * 1024ull * 1024ull)) {
      std::lock_guard<std::mutex> lk(G().mtx);
      G().render.mensaje_error = true;
      G().render.mensaje_estado = ruso ? "Недостаточно места на SD-карте" : "Not enough free space on SD card";
      MarcarDirty();
      return;
    }
  }

  // Timestamped backup folder
  std::time_t now = std::time(nullptr);
  std::tm tm_val{};
  localtime_r(&now, &tm_val);
  char stamp[96];
  std::snprintf(stamp, sizeof(stamp), "saves-%04d%02d%02d-%02d%02d%02d",
                tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
  const std::filesystem::path dst_root = std::filesystem::path(kBaseDir) / "backups" / stamp;
  std::filesystem::create_directories(dst_root, ec);

  uint64_t copied_files = 0;
  uint64_t copied_bytes = 0;
  bool copy_ok = !ec;
  for (const auto& f : files) {
    auto rel = std::filesystem::relative(f, src, ec);
    if (ec) { copy_ok = false; break; }
    const auto dst = dst_root / rel;
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (!std::filesystem::copy_file(f, dst, std::filesystem::copy_options::overwrite_existing, ec)) {
      copy_ok = false;
      break;
    }
    ++copied_files;
    copied_bytes += std::filesystem::file_size(dst, ec);
  }

  std::lock_guard<std::mutex> lk(G().mtx);
  if (copy_ok && copied_files == files.size()) {
    char buf[160];
    const double mb = static_cast<double>(copied_bytes) / (1024.0 * 1024.0);
    if (ruso) {
      std::snprintf(buf, sizeof(buf), "Копия создана: backups/%s (%llu ф., %.1f МБ)",
                    stamp, static_cast<unsigned long long>(copied_files), mb);
    } else {
      std::snprintf(buf, sizeof(buf), "Backup saved: backups/%s (%llu files, %.1f MB)",
                    stamp, static_cast<unsigned long long>(copied_files), mb);
    }
    G().render.mensaje_error = false;
    G().render.mensaje_estado = buf;
  } else {
    G().render.mensaje_error = true;
    G().render.mensaje_estado = ruso ? "Ошибка копирования на SD" : "Error copying saves to SD";
  }
  MarcarDirty();
}

void EjecutarLimpiarCache(const std::filesystem::path& cache_root, bool ruso) {
  std::error_code ec;
  std::vector<std::filesystem::path> targets;
  if (!cache_root.empty()) targets.push_back(cache_root / "nfsmw_dksh.bin");
  const std::filesystem::path fallback_cache = std::filesystem::path(kBaseDir) / "cache" / "nfsmw_dksh.bin";
  if (targets.empty() || targets[0] != fallback_cache) targets.push_back(fallback_cache);

  uint64_t freed = 0;
  bool removed_any = false;
  bool had_error = false;
  for (const auto& p : targets) {
    if (std::filesystem::is_regular_file(p, ec)) {
      const uint64_t sz = std::filesystem::file_size(p, ec);
      if (std::filesystem::remove(p, ec)) {
        freed += sz;
        removed_any = true;
      } else {
        had_error = true;
      }
    }
  }

  std::lock_guard<std::mutex> lk(G().mtx);
  if (had_error) {
    G().render.mensaje_error = true;
    G().render.mensaje_estado = ruso ? "Не удалось удалить кеш шейдеров" : "Failed to remove shader cache";
  } else if (!removed_any) {
    G().render.mensaje_error = false;
    G().render.mensaje_estado = ruso ? "Кеш уже пуст (библиотека .dslib сохранена)"
                                     : "Cache is already empty (.dslib preserved)";
  } else {
    char buf[140];
    const double mb = static_cast<double>(freed) / (1024.0 * 1024.0);
    if (ruso) {
      std::snprintf(buf, sizeof(buf), "Кеш очищен: освобождено %.1f МБ (.dslib сохранена)", mb);
    } else {
      std::snprintf(buf, sizeof(buf), "Cache cleared: freed %.1f MB (.dslib preserved)", mb);
    }
    G().render.mensaje_error = false;
    G().render.mensaje_estado = buf;
  }
  MarcarDirty();
}

void InspeccionarCarpetaOtchetov(bool ruso) {
  std::error_code ec;
  const std::filesystem::path rex_dir = std::filesystem::path(kBaseDir) / "logs" / "rex";
  int count = 0;
  std::string latest_name;
  std::filesystem::file_time_type latest_time{};
  if (std::filesystem::is_directory(rex_dir, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(rex_dir, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      ++count;
      const auto ft = entry.last_write_time(ec);
      if (latest_name.empty() || (!ec && ft > latest_time)) {
        latest_name = entry.path().filename().string();
        latest_time = ft;
      }
    }
  }
  std::lock_guard<std::mutex> lk(G().mtx);
  G().render.mensaje_error = false;
  if (count == 0) {
    G().render.mensaje_estado = ruso ? "Отчётов пока нет (/switch/fc4-nx/logs/rex/)"
                                     : "No crash reports yet (/switch/fc4-nx/logs/rex/)";
  } else {
    char buf[180];
    if (ruso) {
      std::snprintf(buf, sizeof(buf), "Папка: /switch/fc4-nx/logs/rex/ | Файлов: %d | Последний: %s",
                    count, latest_name.c_str());
    } else {
      std::snprintf(buf, sizeof(buf), "Folder: /switch/fc4-nx/logs/rex/ | Files: %d | Latest: %s",
                    count, latest_name.c_str());
    }
    G().render.mensaje_estado = buf;
  }
  MarcarDirty();
}

#endif  // __SWITCH__

}  // namespace

int CompararVersionesFc4(const std::string& a, const std::string& b) {
  const ParsedVersion va = ParseVersion(a);
  const ParsedVersion vb = ParseVersion(b);
  if (va.major != vb.major) return (va.major < vb.major) ? -1 : 1;
  if (va.minor != vb.minor) return (va.minor < vb.minor) ? -1 : 1;
  if (va.patch != vb.patch) return (va.patch < vb.patch) ? -1 : 1;
  if (va.suffix != vb.suffix) return (va.suffix < vb.suffix) ? -1 : 1;
  return 0;
}

bool ActualizarTomlSeguroFc4(const std::filesystem::path& path,
                             const std::vector<std::pair<std::string, std::string>>& updates) {
  if (path.empty() || updates.empty()) return false;

  std::unordered_map<std::string, std::string> map;
  for (const auto& [k, v] : updates) map[k] = v;

  std::vector<std::string> lines;
  std::string line_ending = "\n";
  {
    std::ifstream in(path, std::ios::binary);
    if (in) {
      std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (content.find("\r\n") != std::string::npos) line_ending = "\r\n";
      size_t pos = 0;
      while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string line = content.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        pos = (nl < content.size()) ? (nl + 1) : nl;
      }
    }
  }

  std::unordered_set<std::string> written;
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + updates.size());

  bool in_section = false;
  size_t first_section_idx = std::string::npos;

  for (const std::string& line : lines) {
    // Trim leading whitespace
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i < line.size() && line[i] == '[') {
      if (!in_section) {
        in_section = true;
        first_section_idx = out_lines.size();
      }
      out_lines.push_back(line);
      continue;
    }
    if (!in_section && i < line.size() && line[i] != '#') {
      size_t eq = line.find('=', i);
      if (eq != std::string::npos) {
        std::string key = line.substr(i, eq - i);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        auto it = map.find(key);
        if (it != map.end()) {
          if (written.insert(key).second) {
            out_lines.push_back(key + " = " + it->second);
          }
          // Skip duplicate top-level occurrences of the same managed key
          continue;
        }
      }
    }
    out_lines.push_back(line);
  }

  // Insert any newly added keys right before the first [section] header (or at EOF).
  std::vector<std::string> new_lines;
  for (const auto& [k, v] : updates) {
    if (written.find(k) == written.end()) {
      new_lines.push_back(k + " = " + v);
      written.insert(k);
    }
  }
  if (!new_lines.empty()) {
    if (first_section_idx != std::string::npos) {
      out_lines.insert(out_lines.begin() + static_cast<ptrdiff_t>(first_section_idx),
                       new_lines.begin(), new_lines.end());
    } else {
      out_lines.insert(out_lines.end(), new_lines.begin(), new_lines.end());
    }
  }

  std::string serialized;
  serialized.reserve(out_lines.size() * 48);
  for (const std::string& l : out_lines) {
    serialized += l;
    serialized += line_ending;
  }

  const std::filesystem::path tmp_path = path.string() + ".tmp";
  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    out.flush();
    if (!out.good()) return false;
  }
  std::error_code ec;
  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    // Fallback for FAT32 when target already exists
    std::filesystem::remove(path, ec);
    ec.clear();
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
      std::filesystem::remove(tmp_path, ec);
      return false;
    }
  }
  return true;
}

void AplicarAjustesInicioFc4(const std::filesystem::path& config_path) {
#if defined(__SWITCH__)
  // 1. One-shot verbose logging: reset log_level back to error on disk for the NEXT launch.
  if (REXCVAR_GET(fc4_log_oneshot_info) && !config_path.empty()) {
    ActualizarTomlSeguroFc4(config_path, {
        {"log_level", "\"error\""},
        {"fc4_log_oneshot_info", "false"},
    });
    REXLOG_INFO("[menu] one-shot verbose logging active for this launch; reset to error for next launch");
  }

  // 2. Apply handheld / docked resolution scale profile to fc3_dk_escala_3d.
  const bool docked = (appletGetOperationMode() == AppletOperationMode_Console);
  if (rex::cvar::HasNonDefaultValue("fc4_escala_handheld") ||
      rex::cvar::HasNonDefaultValue("fc4_escala_docked")) {
    const int32_t q = std::clamp(docked ? REXCVAR_GET(fc4_escala_docked) : REXCVAR_GET(fc4_escala_handheld), 2, 4);
    rex::cvar::SetFlagByName("fc3_dk_escala_3d", std::to_string(q));
    REXLOG_INFO("[menu] {} resolution profile -> fc3_dk_escala_3d = {}", docked ? "docked" : "handheld", q);
  }

  // 3. Apply frame rate cap (0 = unlimited, 30 = swap interval 2 on 60 Hz display).
  const int32_t cap = REXCVAR_GET(fc4_fps_limit);
  RexSwitchPerfIntervalSwap(cap >= 30 ? 2u : 0u);

  // 4. Sync crash-report writer toggle.
  RexSwitchSetCrashReportsEnabled(REXCVAR_GET(fc4_crash_reports));
#else
  (void)config_path;
#endif
}

bool ConsumirRedibujarMenuFc4() {
  return G().dirty.exchange(false, std::memory_order_acq_rel);
}

void LlenarEstadoMenuRenderFc4(EstadoMenuRender& out, bool ruso_sistema) {
  std::lock_guard<std::mutex> lk(G().mtx);
  out.ui_version = G().ui_version.load(std::memory_order_acquire);
  const uint32_t version = out.ui_version;
  out = G().render;
  out.ui_version = version;
  if (out.version_actual.empty()) out.version_actual = kFc4Version;
  // Respect explicit Russian/English choice in menu, else Switch OS language.
  if (out.modo == ModoPantalla::kInicio) {
    out.ruso = ruso_sistema;
  } else if (out.ajustes.language == "russian") {
    out.ruso = true;
  } else if (out.ajustes.language == "english") {
    out.ruso = false;
  } else {
    out.ruso = ruso_sistema;
  }
}

void IniciarComprobacionActualizacionFc4() {
#if defined(__SWITCH__)
  if (!REXCVAR_GET(fc4_check_updates)) return;
  if (G().check_started.exchange(true, std::memory_order_acq_rel)) return;
  {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_estado = EstadoActualizacion::kComprobando;
    G().render.upd_repo = REXCVAR_GET(fc4_update_repo);
  }
  try {
    G().check_thread = std::thread(HiloComprobacion);
  } catch (...) {
    std::lock_guard<std::mutex> lk(G().mtx);
    G().render.upd_estado = EstadoActualizacion::kError;
    G().render.upd_error = "thread start failed";
    MarcarDirty();
  }
#endif
}

#if defined(__SWITCH__)
namespace {

// Two threads on the other cores that share the drawing of the menu with the UI thread. Only while the menu runs: the
// game has not started yet and those cores are idle.
class AyudantesDibujo {
 public:
  AyudantesDibujo() {
    ueventCreate(&fin_, true);
    const s32 mio = static_cast<s32>(svcGetCurrentProcessorNumber());
    s32 nucleo = 0;
    for (Ayudante& a : a_) {
      if (nucleo == mio) ++nucleo;
      if (nucleo > 2) break;
      ueventCreate(&a.trabajo, true);
      a.dueno = this;
      if (R_FAILED(threadCreate(&a.hilo, &Entrada, &a, nullptr, 0x10000, 0x2C, nucleo++))) break;
      if (R_FAILED(threadStart(&a.hilo))) {
        threadClose(&a.hilo);
        break;
      }
      a.vivo = true;
      ++vivos_;
    }
    yo_ = this;
    if (vivos_) g_repartir_pantalla = &Repartir;
  }
  ~AyudantesDibujo() {
    g_repartir_pantalla = nullptr;
    salir_.store(true);
    for (Ayudante& a : a_) {
      if (!a.vivo) continue;
      ueventSignal(&a.trabajo);
      threadWaitForExit(&a.hilo);
      threadClose(&a.hilo);
    }
    yo_ = nullptr;
  }
  uint32_t vivos() const { return vivos_; }

 private:
  struct Ayudante {
    Thread hilo{};
    UEvent trabajo{};
    AyudantesDibujo* dueno = nullptr;
    bool vivo = false;
  };
  void Tiras() {
    for (uint32_t i; (i = sig_.fetch_add(1)) < n_;) f_(ctx_, i);
  }
  static void Entrada(void* p) {
    Ayudante& a = *static_cast<Ayudante*>(p);
    AyudantesDibujo& d = *a.dueno;
    for (;;) {
      waitSingle(waiterForUEvent(&a.trabajo), UINT64_MAX);
      if (d.salir_.load()) return;
      d.Tiras();
      if (d.faltan_.fetch_sub(1) == 1) ueventSignal(&d.fin_);
    }
  }
  static void Repartir(void (*f)(void*, uint32_t), void* ctx, uint32_t n) {
    AyudantesDibujo& d = *yo_;
    d.f_ = f;
    d.ctx_ = ctx;
    d.n_ = n;
    d.sig_.store(0);
    d.faltan_.store(d.vivos_);
    for (Ayudante& a : d.a_) {
      if (a.vivo) ueventSignal(&a.trabajo);
    }
    d.Tiras();
    // Every helper has to report before the next job may change f_, ctx_ and n_.
    waitSingle(waiterForUEvent(&d.fin_), UINT64_MAX);
  }
  static inline AyudantesDibujo* yo_ = nullptr;
  Ayudante a_[2];
  UEvent fin_{};
  uint32_t vivos_ = 0;
  void (*f_)(void*, uint32_t) = nullptr;
  void* ctx_ = nullptr;
  uint32_t n_ = 0;
  std::atomic<uint32_t> sig_{0}, faltan_{0};
  std::atomic<bool> salir_{false};
};

// What the menu needs before its first picture. Joined when it goes out of scope.
class PreparacionMenu {
 public:
  ~PreparacionMenu() {
    if (!vivo_) return;
    threadWaitForExit(&hilo_);
    threadClose(&hilo_);
  }
  void Empezar() {
    const s32 nucleo = (static_cast<s32>(svcGetCurrentProcessorNumber()) + 1) % 3;
    if (R_SUCCEEDED(threadCreate(&hilo_, [](void* p) { static_cast<PreparacionMenu*>(p)->Hilo(); }, this, nullptr, 0x20000,
                                 0x30, nucleo))) {
      vivo_ = R_SUCCEEDED(threadStart(&hilo_));
      if (!vivo_) threadClose(&hilo_);
    }
    if (!vivo_) Hilo();
  }
  EstadoMenuRender estado;
  std::atomic<bool> respaldo_listo{false};  // the three below are ready
  bool hay_respaldo = false;
  std::filesystem::path respaldo;
  uint64_t respaldo_bytes = 0;

 private:
  void Hilo() {
    const auto t0 = std::chrono::steady_clock::now();
    PrecalentarMenuFc4(1280, 720, estado);
    const auto t1 = std::chrono::steady_clock::now();
    hay_respaldo = BuscarRespaldoNro(kBaseDir, respaldo, respaldo_bytes);
    respaldo_listo.store(true, std::memory_order_release);
    REXLOG_INFO("[menu] letters ready in {:.0f} ms, backup search {:.0f} ms", std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count());
  }
  Thread hilo_{};
  bool vivo_ = false;
};

}  // namespace
#endif

bool EjecutarMenuInicioFc4(Presenter* presenter,
                           const std::filesystem::path& config_path,
                           const std::filesystem::path& user_data_root,
                           const std::filesystem::path& cache_root,
                           const std::filesystem::path& game_data_root) {
#if defined(__SWITCH__)
  if (!presenter || !PantallaCargaActiva()) return false;

  hidInitialize();
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  PadState pad;
  padInitializeDefault(&pad);

  AyudantesDibujo ayudantes;
  uint32_t pintadas = 0;
  double ms_pintar = 0.0;
  float hueco_max = 0.0f;
  uint32_t tardias = 0;
  auto pintada_t = std::chrono::steady_clock::now();
  auto repaint_if_dirty = [&]() {
    if (G().dirty.load(std::memory_order_acquire)) {
      const auto t = std::chrono::steady_clock::now();
      presenter->PaintFromUIThread(true);
      const float ms = g_ms_pantalla.load(std::memory_order_relaxed);
      ms_pintar += ms;
      const float hueco = std::chrono::duration<float, std::milli>(t - pintada_t).count();
      pintada_t = t;
      if (pintadas) {
        hueco_max = std::max(hueco_max, hueco);
        if (hueco > 42.0f) {
          ++tardias;
          REXLOG_INFO("[menu] gap of {:.0f} ms before picture {} (drawing {:.0f} ms)", hueco, pintadas + 1, ms);
        }
      }
      ++pintadas;
    }
  };

  // Guarantee Screen 1 ("ЗАПУСК / Удерживайте Y") is painted on screen immediately before polling Y.
  presenter->PaintFromUIThread(true);
  bool open_menu = false;

  // The powder moves at a steady 30 pictures per second. 60 does not hold while a throw crosses the screen (up to 17 ms
  // per picture), and going back and forth looks like stutter. The steps sit on a fixed grid: counting from the last
  // picture instead gave an uneven 33/50 ms rhythm.
  const auto anim_t0 = std::chrono::steady_clock::now();
  auto anim_proximo = anim_t0;
  auto avanzar_polvo = [&]() {
    const auto now = std::chrono::steady_clock::now();
    if (now < anim_proximo) return;
    constexpr auto paso = std::chrono::microseconds(33333);
    anim_proximo += paso;
    if (anim_proximo <= now) anim_proximo = now + paso;  // late: start the grid again
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      G().render.anim_tiempo = std::chrono::duration<float>(now - anim_t0).count();
    }
    MarcarAnimacion();
  };
  // The way into the game: an animation that ends in black. The black picture then stays until the game draws, instead of
  // a still startup screen that asks for a button nobody reads any more.
  // `desde`: seconds of it already shown.
  auto salir_a_negro = [&](float segundos, float desde, auto&& cada_paso) {
    const auto t0 = std::chrono::steady_clock::now() - std::chrono::microseconds(static_cast<int64_t>(desde * 1e6f));
    float s = 0.0f;
    do {
      s = std::min(segundos, std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count());
      {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.salida = s;
      }
      cada_paso(s);
      avanzar_polvo();
      repaint_if_dirty();
      svcSleepThread(3'000'000ULL);
    } while (s < segundos && appletMainLoop());
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      G().render.salida = segundos;
    }
    MarcarAnimacion();
    presenter->PaintFromUIThread(true);
  };
  bool open_directly_to_updater = false;

  // Give a comfortable 1.5s startup window on Screen 1 (2.0s if an update banner appears)
  // polling Y at 60 Hz so the user can reliably open the menu after seeing the splash screen.
  // Y has to be held while the ring around the button closes; letting go empties it again.
  constexpr float kMsMantenerY = 550.0f;
  float y_progreso = 0.0f;
  float apagado = -1.0f;  // the end of the window already fades to black, so that it delays the game by nothing
  auto y_ultimo = std::chrono::steady_clock::now();
  if (!open_menu) {
    const auto t_start = std::chrono::steady_clock::now();
    auto deadline = t_start + std::chrono::milliseconds(1500);
    bool banner_animated = false;
    auto banner_t0 = t_start;
    while ((std::chrono::steady_clock::now() < deadline || y_progreso > 0.0f) && appletMainLoop()) {
      const auto now = std::chrono::steady_clock::now();
      bool update_avail = false;
      {
        std::lock_guard<std::mutex> lk(G().mtx);
        update_avail = (G().render.upd_estado == EstadoActualizacion::kDisponible);
      }
      if (update_avail && !banner_animated) {
        banner_animated = true;
        banner_t0 = now;
        deadline = std::max(deadline, now + std::chrono::milliseconds(2000));
        {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.anim_banner = 0.0f;
        }
        MarcarDirty();
      }
      if (banner_animated) {
        const float elapsed_ms = std::chrono::duration<float, std::milli>(now - banner_t0).count();
        if (elapsed_ms <= 340.0f) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.anim_banner = std::min(1.0f, elapsed_ms / 280.0f);
          MarcarDirty();
        }
      }
      padUpdate(&pad);
      const bool y_abajo = (padGetButtons(&pad) & HidNpadButton_Y) != 0;
      const float y_ms = std::min(60.0f, std::chrono::duration<float, std::milli>(now - y_ultimo).count());
      y_ultimo = now;
      y_progreso = std::clamp(y_progreso + (y_abajo ? y_ms : -2.0f * y_ms) / kMsMantenerY, 0.0f, 1.0f);
      bool cambio = false;
      {
        std::lock_guard<std::mutex> lk(G().mtx);
        cambio = (G().render.y_presionado != y_abajo);
        G().render.y_presionado = y_abajo;
        G().render.y_progreso = y_progreso;
        const float falta = std::chrono::duration<float>(deadline - now).count();
        apagado = (y_progreso <= 0.0f && falta < kSalidaInicio) ? std::min(kSalidaInicio, kSalidaInicio - falta) : -1.0f;
        G().render.salida = apagado;  // Y brings the picture back at once
        if (y_progreso >= 1.0f) G().render.polvo_t0 = G().render.anim_tiempo;
      }
      if (cambio) MarcarDirty();
      if (y_progreso >= 1.0f) {
        open_menu = true;
        open_directly_to_updater = update_avail;
        break;
      }
      avanzar_polvo();
      repaint_if_dirty();
      svcSleepThread(3'000'000ULL);
    }
  }

  // Y is NOT held: fade the startup screen out and go on.
  // Never call std::thread::detach() on Horizon OS (libnx pthread_detach throws std::system_error).
  if (!open_menu) {
    salir_a_negro(kSalidaInicio, std::max(0.0f, apagado), [](float) {});
    return false;
  }

  // The theme of the game's own main menu, read from its files. Closed before the game opens the audio device.
  std::unique_ptr<rex::audio::fc4::MusicaMenu> musica;
  if (REXCVAR_GET(fc4_menu_music)) musica = std::make_unique<rex::audio::fc4::MusicaMenu>(game_data_root);

  // The folder can hold hundreds of files, and the letters of the menu take a while: both beside the animation, on another
  // core and below the drawing threads. std::thread would start on this same core and hold the pictures up.
  PreparacionMenu prep;
  {
    std::lock_guard<std::mutex> lk(G().mtx);
    prep.estado = G().render;
  }
  prep.estado.ajustes = LeerAjustesDesdeCvars();
  prep.estado.modo_docked = appletGetOperationMode() == AppletOperationMode_Console;
  prep.Empezar();
  std::filesystem::path backup_nro_path;
  uint64_t backup_nro_size = 0;
  bool has_backup = false;

  // User is holding Y -> enter expanded startup menu. The first throw of powder crosses the startup screen.
  for (const auto t_polvo = std::chrono::steady_clock::now();
       std::chrono::steady_clock::now() - t_polvo < std::chrono::milliseconds(700) && appletMainLoop();) {
    avanzar_polvo();
    repaint_if_dirty();
    svcSleepThread(3'000'000ULL);
  }
  bool ruso_sys = false;
  if (R_SUCCEEDED(setInitialize())) {
    u64 code = 0;
    SetLanguage lang = SetLanguage_ENUS;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &lang))) {
      ruso_sys = (lang == SetLanguage_RU);
    }
    setExit();
  }

  const bool docked = (appletGetOperationMode() == AppletOperationMode_Console);

  {
    std::lock_guard<std::mutex> lk(G().mtx);
    const auto prev_upd_st = G().render.upd_estado;
    const auto prev_upd_ver = G().render.upd_version_nueva;
    const auto prev_upd_tot = G().render.upd_total_bytes;
    const auto prev_upd_err = G().render.upd_error;
    G().iniciales = LeerAjustesDesdeCvars();
    const EstadoMenuRender previo = G().render;
    G().render = EstadoMenuRender{};
    G().render.anim_tiempo = previo.anim_tiempo;
    G().render.polvo_t0 = previo.polvo_t0;
    G().render.ruso = ruso_sys;
    G().render.version_actual = kFc4Version;
    G().render.modo = open_directly_to_updater ? ModoPantalla::kActualizacion : ModoPantalla::kMenu;
    G().render.seccion = open_directly_to_updater ? SeccionMenu::kServicio : SeccionMenu::kGrafica;
    G().render.foco_panel = open_directly_to_updater;
    G().render.fila = open_directly_to_updater ? 1 : 0;
    G().render.ajustes = G().iniciales;
    G().render.hay_cambios = false;
    G().render.modo_docked = docked;
    G().render.idioma_sistema = NombreIdiomaSistema(ruso_sys);
    G().render.tiene_respaldo_nro = has_backup;
    G().render.respaldo_nro_nombre = has_backup ? backup_nro_path.filename().string() : "";
    G().render.respaldo_nro_bytes = backup_nro_size;
    G().render.upd_repo = REXCVAR_GET(fc4_update_repo);
    G().render.upd_estado = prev_upd_st;
    G().render.upd_version_nueva = prev_upd_ver;
    G().render.upd_total_bytes = prev_upd_tot;
    G().render.upd_error = prev_upd_err;
    G().render.anim_panel = 0.0f;
  }
  MarcarDirty();
  presenter->PaintFromUIThread(true);

  bool need_restart = false;
  bool done = false;
  auto last_spin = std::chrono::steady_clock::now();
  auto last_stick_paint = std::chrono::steady_clock::now();
  auto last_frame_t = std::chrono::steady_clock::now();

  auto adjust_value = [&](int dir) {
    bool trigger_rumble = false;
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      auto& r = G().render;
      auto& a = r.ajustes;
      r.mensaje_estado.clear();
      if (r.seccion == SeccionMenu::kGrafica) {
        switch (r.fila) {
          case 0: a.fsr1 = !a.fsr1; break;
          case 1: a.rcas_sharpness_pct = std::clamp(a.rcas_sharpness_pct + dir * 10, 0, 100); break;
          case 2: {
            int idx = 0;
            for (int i = 0; i < kAnisotropyCount; ++i) if (kAnisotropyValues[i] == a.anisotropy) idx = i;
            idx = (idx + dir + kAnisotropyCount) % kAnisotropyCount;
            a.anisotropy = kAnisotropyValues[idx];
            break;
          }
          case 3: a.scale_handheld = 2 + ((a.scale_handheld - 2 + dir + 3) % 3); break;
          case 4: a.scale_docked = 2 + ((a.scale_docked - 2 + dir + 3) % 3); break;
          case 5: a.fps_limit = (a.fps_limit == 0) ? 30 : 0; break;
        }
      } else if (r.seccion == SeccionMenu::kControl) {
        switch (r.fila) {
          case 0: a.gyro_mode = (a.gyro_mode + dir + 3) % 3; break;
          case 1: a.gyro_sensitivity = std::clamp(a.gyro_sensitivity + dir * 10, 20, 200); break;
          case 2: a.gyro_invert_x = !a.gyro_invert_x; break;
          case 3: a.gyro_invert_y = !a.gyro_invert_y; break;
          case 4: a.xbox_layout = !a.xbox_layout; break;
          case 6:
            a.rumble = !a.rumble;
            if (a.rumble) trigger_rumble = true;
            break;
        }
      } else if (r.seccion == SeccionMenu::kServicio) {
        if (r.fila == 0) {
          int idx = 0;
          for (int i = 0; i < kLanguageCount; ++i) if (a.language == kLanguages[i]) idx = i;
          idx = (idx + dir + kLanguageCount) % kLanguageCount;
          a.language = kLanguages[idx];
          const bool ruso_now = (a.language == "russian") ? true : (a.language == "english" ? false : ruso_sys);
          r.idioma_sistema = NombreIdiomaSistema(ruso_now);
        }
      } else if (r.seccion == SeccionMenu::kDiagnostico) {
        switch (r.fila) {
          case 0: a.fps_overlay = !a.fps_overlay; break;
          case 1: a.telemetry_csv = !a.telemetry_csv; break;
          case 2: a.log_mode = (a.log_mode + dir + 3) % 3; break;
          case 3: a.crash_reports = !a.crash_reports; break;
        }
      }
      r.hay_cambios = !(a == G().iniciales);
    }
    MarcarDirty();
    if (trigger_rumble) PulsoPruebaVibracion();
  };

  bool respaldo_visto = false;
  while (!done && appletMainLoop()) {
    if (!respaldo_visto && prep.respaldo_listo.load(std::memory_order_acquire)) {
      respaldo_visto = true;
      has_backup = prep.hay_respaldo;
      backup_nro_path = prep.respaldo;
      backup_nro_size = prep.respaldo_bytes;
      if (has_backup) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.tiene_respaldo_nro = true;
        G().render.respaldo_nro_nombre = backup_nro_path.filename().string();
        G().render.respaldo_nro_bytes = backup_nro_size;
        MarcarDirty();
      }
    }
    padUpdate(&pad);
    const u64 down = padGetButtonsDown(&pad);
    const bool up = (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) != 0;
    const bool dn = (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) != 0;
    const bool lt = (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) != 0;
    const bool rt = (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) != 0;
    const bool btn_a = (down & HidNpadButton_A) != 0;
    const bool btn_b = (down & HidNpadButton_B) != 0;

    ModoPantalla modo;
    bool foco_panel = false;
    SeccionMenu seccion = SeccionMenu::kGrafica;
    int32_t fila = 0, sub_fila = 0;
    bool hay_cambios = false;
    bool ruso_ui = ruso_sys;
    EstadoActualizacion upd_st = EstadoActualizacion::kInactivo;
    TipoConfirmacion conf_type = TipoConfirmacion::kNinguna;
    {
      std::lock_guard<std::mutex> lk(G().mtx);
      modo = G().render.modo;
      foco_panel = G().render.foco_panel;
      seccion = G().render.seccion;
      fila = G().render.fila;
      sub_fila = G().render.sub_fila;
      hay_cambios = G().render.hay_cambios;
      ruso_ui = (G().render.ajustes.language == "russian") ? true
                : (G().render.ajustes.language == "english" ? false : ruso_sys);
      upd_st = G().render.upd_estado;
      conf_type = G().render.confirmacion;
    }

    if (modo == ModoPantalla::kMenu) {
      if (!foco_panel) {
        // Navigating the 4 category tiles (2x2 grid)
        int s = static_cast<int>(seccion);
        int ns = s;
        if (lt && (s % 2 == 1)) ns = s - 1;
        else if (rt && (s % 2 == 0)) ns = s + 1;
        else if (up && s >= 2) ns = s - 2;
        else if (dn && s < 2) ns = s + 2;
        if (ns != s) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.seccion = static_cast<SeccionMenu>(ns);
          G().render.fila = PrimeraFilaValida(G().render.seccion, G().render.ajustes);
          G().render.mensaje_estado.clear();
          G().render.anim_panel = 0.0f;
          MarcarDirty();
        } else if (btn_a) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.foco_panel = true;
          G().render.fila = PrimeraFilaValida(G().render.seccion, G().render.ajustes);
          MarcarDirty();
        } else if (btn_b) {
          if (hay_cambios) {
            std::lock_guard<std::mutex> lk(G().mtx);
            G().render.modo = ModoPantalla::kModalSalida;
            G().render.sub_fila = 0;  // "Применить и запустить"
            G().render.anim_panel = 0.0f;
            MarcarDirty();
          } else {
            done = true;
          }
        }
      } else {
        // Navigating rows inside the right panel
        if (up || dn) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.fila = SiguienteFilaValida(seccion, fila, dn ? 1 : -1, G().render.ajustes);
          G().render.mensaje_estado.clear();
          MarcarDirty();
        } else if (lt || rt) {
          adjust_value(rt ? 1 : -1);
        } else if (btn_b) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.foco_panel = false;
          G().render.mensaje_estado.clear();
          MarcarDirty();
        } else if (btn_a) {
          // Action rows vs toggle/cycle rows
          if (seccion == SeccionMenu::kControl && fila == 5) {
            // Open Deadzone sub-panel
            std::lock_guard<std::mutex> lk(G().mtx);
            G().render.modo = ModoPantalla::kZonaMuerta;
            G().render.sub_fila = 0;
            G().render.anim_panel = 0.0f;
            MarcarDirty();
          } else if (seccion == SeccionMenu::kControl && fila == 7) {
            std::lock_guard<std::mutex> lk(G().mtx);
            auto& a = G().render.ajustes;
            a.gyro_mode = 0;
            a.gyro_sensitivity = 100;
            a.gyro_invert_x = false;
            a.gyro_invert_y = false;
            a.xbox_layout = true;
            a.deadzone_left = 15;
            a.deadzone_right = 15;
            a.rumble = false;
            G().render.hay_cambios = !(a == G().iniciales);
            G().render.mensaje_error = false;
            G().render.mensaje_estado = ruso_ui ? "Настройки управления сброшены" : "Control settings reset to defaults";
            MarcarDirty();
          } else if (seccion == SeccionMenu::kServicio && fila == 1) {
            // Open Updater sub-panel
            {
              std::lock_guard<std::mutex> lk(G().mtx);
              G().render.modo = ModoPantalla::kActualizacion;
              G().render.anim_panel = 0.0f;
              if (!G().check_started.load(std::memory_order_acquire)) {
                G().render.upd_estado = EstadoActualizacion::kComprobando;
              }
            }
            if (!G().check_started.exchange(true, std::memory_order_acq_rel)) {
              try {
                G().check_thread = std::thread(HiloComprobacion);
              } catch (...) {
                std::lock_guard<std::mutex> lk(G().mtx);
                G().render.upd_estado = EstadoActualizacion::kError;
                G().render.upd_error = "thread start failed";
              }
            }
            MarcarDirty();
          } else if (seccion == SeccionMenu::kServicio && fila == 2) {
            EjecutarCopiaSeguridad(user_data_root, ruso_ui);
          } else if (seccion == SeccionMenu::kServicio && fila == 3) {
            std::lock_guard<std::mutex> lk(G().mtx);
            G().render.modo = ModoPantalla::kModalConfirmar;
            G().render.confirmacion = TipoConfirmacion::kLimpiarCache;
            G().render.sub_fila = 0;
            MarcarDirty();
          } else if (seccion == SeccionMenu::kServicio && fila == 4) {
            if (has_backup) {
              std::lock_guard<std::mutex> lk(G().mtx);
              G().render.modo = ModoPantalla::kModalConfirmar;
              G().render.confirmacion = TipoConfirmacion::kOtkat;
              G().render.sub_fila = 0;
              MarcarDirty();
            } else {
              std::lock_guard<std::mutex> lk(G().mtx);
              G().render.mensaje_error = true;
              G().render.mensaje_estado = ruso_ui ? "Резервная копия NRO не найдена" : "No backup NRO found";
              MarcarDirty();
            }
          } else if (seccion == SeccionMenu::kDiagnostico && fila == 4) {
            InspeccionarCarpetaOtchetov(ruso_ui);
          } else {
            adjust_value(1);
          }
        }
      }
    } else if (modo == ModoPantalla::kZonaMuerta) {
      // Live stick telemetry at ~30 Hz
      const HidAnalogStickState sl = padGetStickPos(&pad, 0);
      const HidAnalogStickState sr = padGetStickPos(&pad, 1);
      auto now = std::chrono::steady_clock::now();
      if (now - last_stick_paint >= std::chrono::milliseconds(33)) {
        last_stick_paint = now;
        std::lock_guard<std::mutex> lk(G().mtx);
        const float nlx = std::clamp(sl.x / 32767.0f, -1.0f, 1.0f);
        const float nly = std::clamp(sl.y / 32767.0f, -1.0f, 1.0f);
        const float nrx = std::clamp(sr.x / 32767.0f, -1.0f, 1.0f);
        const float nry = std::clamp(sr.y / 32767.0f, -1.0f, 1.0f);
        if (std::fabs(nlx - G().render.stick_lx) > 0.01f || std::fabs(nly - G().render.stick_ly) > 0.01f ||
            std::fabs(nrx - G().render.stick_rx) > 0.01f || std::fabs(nry - G().render.stick_ry) > 0.01f) {
          G().render.stick_lx = nlx;
          G().render.stick_ly = nly;
          G().render.stick_rx = nrx;
          G().render.stick_ry = nry;
          MarcarDirty();
        }
      }
      if (up || dn) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.sub_fila = 1 - G().render.sub_fila;
        MarcarDirty();
      } else if (lt || rt) {
        std::lock_guard<std::mutex> lk(G().mtx);
        int32_t& dz = (G().render.sub_fila == 0) ? G().render.ajustes.deadzone_left : G().render.ajustes.deadzone_right;
        dz = std::clamp(dz + (rt ? 5 : -5), 0, 40);
        G().render.hay_cambios = !(G().render.ajustes == G().iniciales);
        MarcarDirty();
      } else if (btn_b || btn_a) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.modo = ModoPantalla::kMenu;
        MarcarDirty();
      }
    } else if (modo == ModoPantalla::kActualizacion) {
      if (upd_st == EstadoActualizacion::kComprobando ||
          upd_st == EstadoActualizacion::kDescargando ||
          upd_st == EstadoActualizacion::kExtrayendo) {
        auto now = std::chrono::steady_clock::now();
        if (now - last_spin >= std::chrono::milliseconds(65)) {
          last_spin = now;
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.upd_anim_fase = std::fmod(G().render.upd_anim_fase + 0.06f, 1.0f);
          MarcarDirty();
        }
      }
      if (upd_st == EstadoActualizacion::kDisponible) {
        if (btn_a && !G().install_started.exchange(true, std::memory_order_acq_rel)) {
          try {
            G().install_thread = std::thread(HiloDescargaEInstalacion);
          } catch (...) {
            std::lock_guard<std::mutex> lk(G().mtx);
            G().render.upd_estado = EstadoActualizacion::kError;
            G().render.upd_error = "thread start failed";
            MarcarDirty();
          }
        } else if (btn_b) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.modo = ModoPantalla::kMenu;
          MarcarDirty();
        }
      } else if (upd_st == EstadoActualizacion::kCompletado) {
        if (btn_a) {
          need_restart = true;
          done = true;
        }
      } else if (upd_st != EstadoActualizacion::kDescargando && upd_st != EstadoActualizacion::kExtrayendo) {
        if (btn_b) {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.modo = ModoPantalla::kMenu;
          MarcarDirty();
        }
      }
    } else if (modo == ModoPantalla::kModalSalida) {
      if (up || dn) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.sub_fila = (G().render.sub_fila + (dn ? 1 : 2)) % 3;
        MarcarDirty();
      } else if (btn_b) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.modo = ModoPantalla::kMenu;
        MarcarDirty();
      } else if (btn_a) {
        if (sub_fila == 0) {
          // Apply & Launch
          AjustesMenuFc4 a;
          {
            std::lock_guard<std::mutex> lk(G().mtx);
            a = G().render.ajustes;
          }
          if (GuardarAjustesEnToml(config_path, a, docked)) {
            if (std::filesystem::exists(config_path)) {
              rex::cvar::LoadConfig(config_path);
            }
            REXLOG_INFO("[menu] saved settings to {}", config_path.string());
          }
          done = true;
        } else if (sub_fila == 1) {
          // Continue editing
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.modo = ModoPantalla::kMenu;
          MarcarDirty();
        } else {
          // Discard & Launch
          done = true;
        }
      }
    } else if (modo == ModoPantalla::kModalConfirmar) {
      if (lt || rt || up || dn) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.sub_fila = 1 - G().render.sub_fila;
        MarcarDirty();
      } else if (btn_b) {
        std::lock_guard<std::mutex> lk(G().mtx);
        G().render.modo = ModoPantalla::kMenu;
        G().render.confirmacion = TipoConfirmacion::kNinguna;
        MarcarDirty();
      } else if (btn_a) {
        if (sub_fila == 0) {
          if (conf_type == TipoConfirmacion::kLimpiarCache) {
            EjecutarLimpiarCache(cache_root, ruso_ui);
            std::lock_guard<std::mutex> lk(G().mtx);
            G().render.modo = ModoPantalla::kMenu;
            G().render.confirmacion = TipoConfirmacion::kNinguna;
            MarcarDirty();
          } else if (conf_type == TipoConfirmacion::kOtkat && has_backup) {
            const std::string prev = std::string(kNroPath) + ".rollback-prev";
            std::remove(prev.c_str());
            if (std::rename(kNroPath, prev.c_str()) == 0) {
              if (std::rename(backup_nro_path.string().c_str(), kNroPath) == 0) {
                need_restart = true;
                done = true;
              } else {
                std::rename(prev.c_str(), kNroPath);
                std::lock_guard<std::mutex> lk(G().mtx);
                G().render.modo = ModoPantalla::kMenu;
                G().render.mensaje_error = true;
                G().render.mensaje_estado = ruso_ui ? "Ошибка отката NRO" : "Failed to restore backup NRO";
                MarcarDirty();
              }
            }
          }
        } else {
          std::lock_guard<std::mutex> lk(G().mtx);
          G().render.modo = ModoPantalla::kMenu;
          G().render.confirmacion = TipoConfirmacion::kNinguna;
          MarcarDirty();
        }
      }
    }

    // Advance smooth panel/modal fade-in (~180 ms, stops redrawing once settled at 1.0)
    {
      const auto now_t = std::chrono::steady_clock::now();
      const float dt_ms = std::chrono::duration<float, std::milli>(now_t - last_frame_t).count();
      last_frame_t = now_t;
      std::lock_guard<std::mutex> lk(G().mtx);
      if (G().render.anim_panel < 1.0f) {
        G().render.anim_panel = std::min(1.0f, G().render.anim_panel + std::clamp(dt_ms, 8.0f, 40.0f) / 180.0f);
        MarcarDirty();
      }
    }

    avanzar_polvo();
    repaint_if_dirty();
    svcSleepThread(3'000'000ULL);
  }

  try {
    if (G().check_thread.joinable()) G().check_thread.join();
    if (G().install_thread.joinable()) G().install_thread.join();
  } catch (...) {}

  if (!need_restart) {
    salir_a_negro(kSalidaMenu, 0.0f, [&](float s) {
      if (musica && s > 0.75f) musica->Apagar();
    });
  }
  if (pintadas) {
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - anim_t0).count();
    REXLOG_INFO("[menu] {} pictures in {:.1f} s ({:.1f} per second), {:.1f} ms each, {} helper threads, longest gap {:.0f} ms, {} gaps "
                "over 42 ms", pintadas, s, pintadas / std::max(0.1, s), ms_pintar / pintadas, ayudantes.vivos(), hueco_max, tardias);
  }
  musica.reset();  // waits for the end of the fade and closes the audio device
  return need_restart;
#else
  (void)presenter;
  (void)config_path;
  (void)user_data_root;
  (void)cache_root;
  (void)game_data_root;
  return false;
#endif
}

}  // namespace rex::ui
