// menu_nx.cpp - the port menu of the Twin Snakes Switch port (22/11/2026).
//
// Applied from the standard port menu: ports criados/modelo-menu-port (LEIA-ME.md, textos-ajuda.md, codigo/*.h), which was
// extracted from the B3deko port (Budokai3-nx 0.1.44+). This file keeps the template's structure - Profiles (perfis.h),
// PortMenu (menu_rapido.h), AdvancedSettings (menu_avancado.h), the pad filter of dock.h and the overlay painting of
// presentador.cpp (same 5x7 dot font, colours, 44x16 box, 13-row scroll window, marquee) - on top of this port's own
// machinery instead of the ReXGlue SDK (no cvar system, no superposicion.h): a tiny settings table stands in for the cvars,
// and the box is composed by gpu_deko.cpp (appended block) over the last frame.
//
// Fase 117 (2026-12-12): the menu now has the Lost Planet 3 look (modelo-menu-port 1.1), drawn on the CPU by mgs_painel.cpp
// (console font via pl + stb_truetype) into one alpha-blended layer; the tabs follow the ports' common organisation:
//   SETTINGS     CONTROLLER PORT, FPS LIMIT, FPS COUNTER, PROFILE (R), MUTE AUDIO, SAVE AND CLOSE, QUIT GAME, RESTORE DEFAULTS
//   CONTROLS     the button mapping (one row per game input, table in input_nx.c), live and saved in MGSTTS.toml
//   GRAPHICS     FOG (R), INDIRECT TEXTURES (R), VSYNC, XF ON CPU (R), GX ON GAME THREAD (R)
//   LOGS AND DIAGNOSTICS   PERFORMANCE DETAILS, L3 + R3 CAPTURE, LOG TO FILE (R)
//   TESTS        TEST BATTERY, RECORD FRAME, REPLAY MODE (temporary)
// RESTORE DEFAULTS reads config/mgs_padrao.toml (same format as MGSTTS.toml, every setting incl. the mapping); no file = the
// compiled defaults, which are the user's current config.
// (Older notes below describe the original dot-font box.)
// What this port supports, and therefore lists (LEIA-ME section 6):
//   quick menu   PROFILE (R), FOG (R), INDIRECT TEXTURES (R), FPS COUNTER, SAVE AND CLOSE, RESTORE DEFAULTS, QUIT GAME
//   advanced     FRAME PACING: VSYNC / DEKO RENDERING: GX ON GAME THREAD (R), XF ON CPU (R) / AUDIO: MUTE AUDIO /
//                LOGS AND DIAGNOSTICS: PERFORMANCE DETAILS, LOG TO FILE (R), L3 + R3 CAPTURE
// The (R) options are the switch files the renderer reads once at boot in sdmc:/switch/MGSTTS/config/ (no_fog, no_indirect,
// gx_inline, xf_cpu, no_log): SAVE creates or removes them. Everything else is stored in config/MGSTTS.toml.
// Fase 120: GRAPHICS also has INTERNAL RESOLUTION (only ORIGINAL), OUTPUT RESOLUTION (R), UPSCALER, UPSCALER SHARPNESS.
// Not listed (no backing feature in this port): GAME TIME, AUDIO DELAY, MUSIC, the DOCK
// overlay, GPU boost, every ReXGlue/nfsmw cvar, CONTROLS, achievements, and the (+)+(-) legend (no detected options screen).
//
// Shortcuts (template, unchanged): + and - together = the menu (tabs, Fase 100), L3 + R3 = capture.
// While a menu is open the game is paused (mgs_menu_guest_checkpoint), its pad reads neutral and the sound is muted.
// All text on screen and in the log is English; the menu text only uses the font charset A-Z 0-9 space . : / ( ) - + > ! , x % ' =

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <switch.h>

#include "mgs_painel.h"   // Fase 117: the CPU-drawn LP3-look panel

extern "C" {
#include "menu_nx.h"
#include "platform/sdl_video.h"
#include "host/mgs_prof.h"
#include "host/mgs_step.h"   /* Fase 8 */
#include "gx/ab.h"                      /* Fase 8: mgs_ab_phase */

struct MgsMmio;
struct MgsMmio* mgs_host_mmio(void);
uint64_t mgs_mmio_field_count(const struct MgsMmio* m);
extern volatile uint32_t mgs_module_last_pc;
extern volatile sig_atomic_t mgs_module_interrupted;
int mgs_video_pump(void);
void mgs_gpu_timing(uint64_t* submit, uint64_t* nsubmit, uint64_t* fence, uint64_t* nfence);
void mgs_gpu_batch_stats(uint64_t* tris, uint64_t* flushes, uint64_t* uploads, uint64_t* hits);
uint64_t mgs_gpu_ring_wait_ns(void);
void mgs_gpu_mem_stats(uint64_t* live_kib, uint64_t* peak_kib, uint64_t* passes, uint64_t* submits);
int __real_mgs_gpu_present_xfb(uint32_t dest);
int __wrap_mgs_gpu_present_xfb(uint32_t dest);
void mgs_gpu_capture_arm(void);   /* Fase 7b, gpu_deko.cpp */
int mgs_gpu_capture_pending(void);
int mgs_gpu_capture_get(unsigned i, const uint32_t** px, unsigned* w, unsigned* h, uint64_t* serial, uint32_t* dest, int* kind, const char** tag);
void mgs_gpu_capture_close(void);   /* Fase 8 */
uint64_t mgs_gpu_holes_stats(unsigned* last, unsigned* max_all, uint64_t* with_holes, uint32_t* dest, int* attribs);   /* Fase 20 */
int mgs_gpu_lock_busy(void);        /* Fase 8: never blocks */
void mgs_log_flush_now(void);   /* port/host/main.c */
}

namespace {

uint64_t NowNs() { return armTicksToNs(armGetSystemTick()); }
void FlushLog() { std::fflush(stderr); mgs_log_flush_now(); }   // Fase 4c: every [menu] state line reaches the file at once
constexpr uint64_t kMs = 1000000ull;

constexpr const char* kSwitchDir = "sdmc:/switch";
constexpr const char* kGameDir = "sdmc:/switch/MGSTTS";
constexpr const char* kConfigDir = "sdmc:/switch/MGSTTS/config";
constexpr const char* kConfigPath = "sdmc:/switch/MGSTTS/config/MGSTTS.toml";
constexpr const char* kDefaultsPath = "sdmc:/switch/MGSTTS/config/mgs_padrao.toml";   // Fase 117: RESTORE DEFAULTS reads it (user defaults, no rebuild)
constexpr const char* kLogDir = "sdmc:/switch/MGSTTS/log";
constexpr const char* kCaptureDir = "sdmc:/switch/MGSTTS/log/capture";

// ==== Settings: the stand-in for the template's cvars ===========================================================================
// The settings are always the truth (template rule). kToml ones live in MGSTTS.toml and apply live; kFile ones are the renderer's
// boot switches in config/: the value shown is the one that will be written, the running game keeps what it read at boot.
enum class Store { kToml, kFile };
struct Setting {
  const char* name;        // key in MGSTTS.toml ("cvar" name, prefix mgs_ like the template's game prefix)
  const char* factory;     // value when nothing is stored
  Store store;
  const char* file;        // kFile: switch file in config/
  const char* file_value;  // kFile: the value the file's presence means
  bool quoted;             // TOML string (profiles) or bare bool
  const char* comment;     // the line above it in MGSTTS.toml
  std::string value;
};

std::vector<Setting>& Settings() {
  static std::vector<Setting> s = {
      {"mgs_perfil", "default", Store::kToml, nullptr, nullptr, true, "Profile: default or performance.", {}},
      {"mgs_perfil_default", "", Store::kToml, nullptr, nullptr, true,
       "Values saved by the user over each profile's factory values (\"key=value;key=value\"). Empty = factory values.\n"
       "# Keys: neblina, indireta.",
       {}},
      {"mgs_perfil_performance", "", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_contador_fps", "true", Store::kToml, nullptr, nullptr, false, "FPS counter at the top left. Live.", {}},   // Fase 117: the user plays with it on
      {"mgs_resolucao_saida_tv", "480", Store::kToml, nullptr, nullptr, true,
       "Docked output (swapchain height): 1440 (experimental), 1080, 900, 720, 612, 540, 480, 528 (640x528), 448 (512x448). Restart.", {}},   // Fase 122
      {"mgs_resolucao_saida_portatil", "528", Store::kToml, nullptr, nullptr, true,
       "Handheld output (swapchain height): 1080 (experimental), 720, 612, 540, 480, 528 (640x528), 448 (512x448). Restart.", {}},   // Fase 122
      {"mgs_resolucao_interna", "original", Store::kToml, nullptr, nullptr, true,
       "Internal resolution: original (the game draws its scene at 512x448, as on the GameCube; never above it).", {}},   // Fase 120
      {"mgs_ampliador", "4", Store::kToml, nullptr, nullptr, true, "Upscaler: 0 off, 1 bilinear, 2 bicubic, 3 CAS, 4 FSR1. Live.", {}},   // Fase 122
      {"mgs_nitidez", "50", Store::kToml, nullptr, nullptr, true, "Upscaler sharpness (CAS only): 0, 25, 50, 75, 100. Live.", {}},
      {"mgs_janela_video", "gif", Store::kToml, nullptr, nullptr, true,
       "Mini video window during gameplay: false (OFF), gif (short recording in a loop), low (drawn 1 frame in 6), true (ON, the game's own). Live.", {}},   // Fase 125
      {"mgs_formato_imagem", "16x9", Store::kToml, nullptr, nullptr, true,
       "Image shape: 16x9 (stretched to fill the screen), 4x3 (the console's shape, bars on the sides). Live.", {}},   // FASE 194
      {"mgs_camera_lenta", "true", Store::kToml, nullptr, nullptr, true,
       "Slow motion scenes: true (every image shown, smooth trail), false (the console's own: 1 image in 3). Live.", {}},   // FASE 174
      {"mgs_giroscopio", "off", Store::kToml, nullptr, nullptr, true,
       "Gyro aiming: off, aim (while the first person button is held or a scope is on screen). Live.", {}},   // FASE 187
      {"mgs_giroscopio_sens", "50", Store::kToml, nullptr, nullptr, true, "Gyro sensitivity in percent. Live.", {}},
      {"mgs_giroscopio_inv_x", "false", Store::kToml, nullptr, nullptr, true, "Gyro: horizontal turn reversed. Live.", {}},
      {"mgs_giroscopio_inv_y", "false", Store::kToml, nullptr, nullptr, true, "Gyro: vertical turn reversed. Live.", {}},
      {"mgs_reflexos", "low", Store::kToml, nullptr, nullptr, true,
       "Mirror reflections: true (ON, the game's own), low (models only), false (OFF). Live.", {}},   // FASE 152
      {"mgs_limite_fps", "solto", Store::kToml, nullptr, nullptr, true, "FPS limit: solto (50-60, the region rate), 30, 30full (30 images, game at full speed: 2 logic steps per image). Live.", {}},
      {"mgs_detalhes_desempenho", "false", Store::kToml, nullptr, nullptr, false,
       "Performance details under the FPS counter (the [prof] split, ms per second). Live.", {}},
      {"mgs_diagnostico", "true", Store::kToml, nullptr, nullptr, false,
       "Press both sticks (L3 + R3) to capture the last frame and the performance numbers into log/capture. Live.", {}},
      {"vsync", "true", Store::kToml, nullptr, nullptr, false, "Present in step with the screen. Live.", {}},
      {"audio_mute", "false", Store::kToml, nullptr, nullptr, false, "Turns all sound off. Live.", {}},
      {"update_check", "true", Store::kToml, nullptr, nullptr, false,
       "At the start, with internet, looks for a new version in the port's GitHub releases and offers to install it. Next start.", {}},   // FASE 198
      // Fase 123: the ports' common clock rows (modelo-menu-port "CPU BOOST / GPU BOOST UP TO", LP3 game_menu.cpp). Live.
      {"mgs_gpu_boost_oficial", "true", Store::kToml, nullptr, nullptr, false,
       "Official GPU boost: the system's 460.8 MHz handheld GPU profile (apm). Handheld only. Live.", {}},
      {"mgs_boost_ram1600", "true", Store::kToml, nullptr, nullptr, false,
       "The official GPU boost uses the profile with RAM 1600 (GPU 460 + RAM 1600). Live.", {}},
      {"mgs_cpu_boost", "1785", Store::kToml, nullptr, nullptr, true,
       "CPU boost ceiling (MHz), on demand by load: 0 off, 1224, 1428, 1581, 1785. Live.", {}},
      {"mgs_gpu_boost", "614", Store::kToml, nullptr, nullptr, true,
       "GPU boost ceiling (MHz), on demand by load: 0 off, 614, 768. Live.", {}},
      {"mgs_neblina", "true", Store::kFile, "no_fog", "false", false, nullptr, {}},
      {"mgs_textura_indireta", "true", Store::kFile, "no_indirect", "false", false, nullptr, {}},
      {"mgs_gx_jogo", "false", Store::kFile, "gx_inline", "true", false, nullptr, {}},
      {"mgs_xf_cpu", "false", Store::kFile, "xf_cpu", "true", false, nullptr, {}},
      {"mgs_log_arquivo", "true", Store::kFile, "no_log", "false", false, nullptr, {}},
      // Fase 117: the button mapping (CONTROLS tab). The value is the Switch button that presses the game input; the factory
      // values are the layout used until now. Order = mgs_pad_remap_* indices (input_nx.c). Live.
      {"mgs_pad_a", "A", Store::kToml, nullptr, nullptr, true,
       "Button mapping (CONTROLS tab): the Switch button that presses each GameCube input. Values: none, A, B, X, Y, L, R, ZL, ZR,\n"
       "# L3, R3, Up, Down, Left, Right, Plus, Minus. The menu chord (+ and -) always opens the menu. Live.",
       {}},
      {"mgs_pad_b", "B", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_x", "X", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_y", "Y", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_z", "R", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_pausa", "Plus", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_codec", "Minus", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_cima", "Up", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_baixo", "Down", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_esquerda", "Left", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_direita", "Right", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_gatilho_l", "ZL", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_gatilho_r", "ZR", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_gatilho_l_leve", "L", Store::kToml, nullptr, nullptr, true, nullptr, {}},
      {"mgs_pad_gatilho_r_leve", "L3", Store::kToml, nullptr, nullptr, true, nullptr, {}},
  };
  return s;
}

// The mapping rows, in the order of mgs_pad_remap_* (input_nx.c MGS_PM_*).
constexpr const char* kPadKeys[] = {"mgs_pad_a",       "mgs_pad_b",       "mgs_pad_x",           "mgs_pad_y",
                                    "mgs_pad_z",       "mgs_pad_pausa",   "mgs_pad_codec",       "mgs_pad_cima",
                                    "mgs_pad_baixo",   "mgs_pad_esquerda", "mgs_pad_direita",    "mgs_pad_gatilho_l",
                                    "mgs_pad_gatilho_r", "mgs_pad_gatilho_l_leve", "mgs_pad_gatilho_r_leve"};
constexpr unsigned kPadKeyCount = unsigned(std::size(kPadKeys));

// The Switch buttons a game input can be given (one each; a button may serve several inputs).
struct SwButton {
  const char* token;  // the value in MGSTTS.toml
  const char* label;  // the value in the menu
  uint64_t mask;      // HidNpadButton_* (0 = none)
};
const SwButton kSwButtons[] = {
    {"none", "None", 0},
    {"A", "A", HidNpadButton_A},
    {"B", "B", HidNpadButton_B},
    {"X", "X", HidNpadButton_X},
    {"Y", "Y", HidNpadButton_Y},
    {"L", "L", HidNpadButton_L},
    {"R", "R", HidNpadButton_R},
    {"ZL", "ZL", HidNpadButton_ZL},
    {"ZR", "ZR", HidNpadButton_ZR},
    {"L3", "L3 (left stick click)", HidNpadButton_StickL},
    {"R3", "R3 (right stick click)", HidNpadButton_StickR},
    {"Up", "D-pad up", HidNpadButton_Up},
    {"Down", "D-pad down", HidNpadButton_Down},
    {"Left", "D-pad left", HidNpadButton_Left},
    {"Right", "D-pad right", HidNpadButton_Right},
    {"Plus", "+ (plus)", HidNpadButton_Plus},
    {"Minus", "- (minus)", HidNpadButton_Minus},
};
constexpr int kSwButtonCount = int(std::size(kSwButtons));
int SwButtonIndex(std::string_view token) {
  for (int i = 0; i < kSwButtonCount; ++i)
    if (token == kSwButtons[i].token) return i;
  return -1;
}

Setting* Find(std::string_view name) {
  for (auto& s : Settings())
    if (name == s.name) return &s;
  return nullptr;
}
std::string Get(std::string_view name) {
  const Setting* s = Find(name);
  return s ? s->value : std::string();
}
bool On(std::string_view name) { return Get(name) == "true"; }
// FASE 137: mgs_janela_video -> 0 OFF, 1 GIF, 2 LOW, 3 ON.
int MiniVideoMode() {
  const std::string v = Get("mgs_janela_video");
  return v == "true" ? 3 : v == "gif" ? 1 : v == "low" ? 2 : 0;
}
// FASE 152: mgs_reflexos -> 0 OFF, 1 LOW, 2 ON.
int ReflectionMode() {
  const std::string v = Get("mgs_reflexos");
  return v == "false" ? 0 : v == "low" ? 1 : 2;
}
// Sends the setting's button to the input table (input_nx.c). An unknown token keeps the default button.
void ApplyPad(unsigned i) {
  const Setting* s = Find(kPadKeys[i]);
  const int b = s ? SwButtonIndex(s->value) : -1;
  mgs_pad_remap_set(i, b >= 0 ? kSwButtons[b].mask : mgs_pad_remap_default(i));
}
std::string Opposite(std::string_view value) { return value == "true" ? "false" : "true"; }

std::string FilePath(const char* file) { return std::string(kConfigDir) + "/" + file; }
bool FileExists(const std::string& path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

void ApplyLive(std::string_view name);
bool Set(std::string_view name, std::string value) {
  Setting* s = Find(name);
  if (!s) return false;
  if (s->value == value) return true;
  s->value = std::move(value);
  ApplyLive(name);
  return true;
}

std::string Trim(std::string_view t) {
  while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
  while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r' || t.back() == '\n')) t.remove_suffix(1);
  return std::string(t);
}

bool s_config_found = false;

using KeyValues = std::vector<std::pair<std::string, std::string>>;

// "key = value" lines of a toml-like file (comments with # at the line start; quotes around a value are dropped). false = no file.
bool ReadKeyValues(const char* path, KeyValues* out) {
  FILE* f = std::fopen(path, "r");
  if (!f) return false;
  char line[1024];
  while (std::fgets(line, sizeof line, f)) {
    std::string_view text(line);
    const size_t hash = text.find('#');
    if (hash == 0) continue;
    const size_t eq = text.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string key = Trim(text.substr(0, eq));
    std::string value = Trim(text.substr(eq + 1));
    if (value.size() >= 2 && value.front() == '"') {
      const size_t close = value.find('"', 1);
      value = value.substr(1, close == std::string::npos ? std::string::npos : close - 1);
    } else if (const size_t c = value.find('#'); c != std::string::npos) {
      value = Trim(value.substr(0, c));
    }
    out->emplace_back(key, value);
  }
  std::fclose(f);
  return true;
}

void LoadConfig() {
  for (auto& s : Settings()) s.value = s.factory;
  KeyValues keys;
  if (ReadKeyValues(kConfigPath, &keys)) {
    s_config_found = true;
    for (const auto& [key, value] : keys) {
      Setting* s = Find(key);
      if (s && s->store == Store::kToml) s->value = value;
    }
  }
  // The boot switches: what is on the SD card is what the renderer read.
  for (auto& s : Settings())
    if (s.store == Store::kFile) s.value = FileExists(FilePath(s.file)) ? s.file_value : Opposite(s.file_value);
}

bool SaveConfig() {
  (void)mkdir(kSwitchDir, 0777);
  (void)mkdir(kGameDir, 0777);
  (void)mkdir(kConfigDir, 0777);
  bool ok = true;
  // FASE 201: written beside the file and swapped in, so closing the game in the middle keeps the settings of before.
  const std::string tmp_path = std::string(kConfigPath) + ".tmp";
  if (FILE* f = std::fopen(tmp_path.c_str(), "w")) {
    std::fprintf(f, "# MGSTTS.toml - port menu settings, written by SAVE AND CLOSE / SAVE TO CONFIG.\n");
    std::fprintf(f, "# Format of the standard port menu (modelo-menu-port/codigo/cvars.toml.exemplo).\n\n");
    for (const auto& s : Settings()) {
      if (s.store != Store::kToml) continue;
      if (s.comment) std::fprintf(f, "# %s\n", s.comment);
      if (s.quoted)
        std::fprintf(f, "%s = \"%s\"\n", s.name, s.value.c_str());
      else
        std::fprintf(f, "%s = %s\n", s.name, s.value.c_str());
    }
    std::fprintf(f, "\n# ---- (R) options: switch files in this folder, read once at boot. The files are the truth. ----\n");
    for (const auto& s : Settings()) {
      if (s.store != Store::kFile) continue;
      std::fprintf(f, "# %s = %s   (file %s present = %s)\n", s.name, s.value.c_str(), s.file, s.file_value);
    }
    const bool wrote = !std::ferror(f);
    ok = std::fclose(f) == 0 && wrote;
    if (ok) { std::remove(kConfigPath); ok = std::rename(tmp_path.c_str(), kConfigPath) == 0; }
    else std::remove(tmp_path.c_str());
  } else {
    ok = false;
  }
  for (const auto& s : Settings()) {
    if (s.store != Store::kFile) continue;
    const std::string path = FilePath(s.file);
    if (s.value == s.file_value) {
      if (!FileExists(path)) {
        if (FILE* f = std::fopen(path.c_str(), "wb"))
          std::fclose(f);
        else
          ok = false;
      }
    } else if (FileExists(path) && unlink(path.c_str()) != 0) {
      ok = false;
    }
  }
  std::fprintf(stderr, "[menu] config %s: %s\n", ok ? "saved" : "NOT fully saved", kConfigPath);
  return ok;
}

// ==== Profiles (perfis.h) ======================================================================================================
// Factory values (a constant table) + the user's overrides in one string per profile ("key=value;key=value"); only what differs
// from the factory is stored. No DOCK overlay: this port has no resolution setting for it to drive. No NO OVERCLOCK profile:
// the port changes no clocks (no GPU boost, no internal resolution), so it would only repeat PERFORMANCE.
enum Key { kNeblina, kIndireta, kKeyCount };
struct ProfileKey {
  const char* id;
  const char* cvar;
};
constexpr ProfileKey kKeys[kKeyCount] = {{"neblina", "mgs_neblina"}, {"indireta", "mgs_textura_indireta"}};

struct ProfileDef {
  const char* id;
  const char* name;  // font charset only
  const char* cvar;
  const char* help;
  const char* factory[kKeyCount];
};
//                                                                                                  neblina  indireta
constexpr ProfileDef kProfiles[] = {
    {"default", "DEFAULT", "mgs_perfil_default", "BALANCED: THE ORIGINAL PICTURE, FOG AND INDIRECT TEXTURES ON", {"true", "true"}},
    {"performance", "PERFORMANCE", "mgs_perfil_performance",
     "LIGHTER LOAD: NO FOG AND NO INDIRECT TEXTURES. USE IT IF DEFAULT DROPS FRAMES", {"false", "false"}},
};
constexpr int kProfileCount = int(std::size(kProfiles));

using Overrides = std::vector<std::pair<std::string, std::string>>;

Overrides ParseOverrides(std::string_view text) {
  Overrides result;
  while (!text.empty()) {
    const size_t end = text.find(';');
    const std::string_view item = text.substr(0, end);
    const size_t eq = item.find('=');
    if (eq != std::string_view::npos && eq > 0) result.emplace_back(std::string(item.substr(0, eq)), std::string(item.substr(eq + 1)));
    if (end == std::string_view::npos) break;
    text.remove_prefix(end + 1);
  }
  return result;
}

std::string JoinOverrides(const Overrides& overrides) {
  std::string text;
  for (const auto& [key, value] : overrides) {
    if (!text.empty()) text += ';';
    text += key + "=" + value;
  }
  return text;
}

class Profiles {
 public:
  int Active() const { return active_; }

  // Once, at the first tick. The boot switches already ran, so the profile is NOT re-applied over them (the files win and
  // the menu shows what is running); a config from before the menu existed migrates: files that differ from DEFAULT become
  // DEFAULT's overrides (the template's Source::kConfig migration).
  void Startup() {
    int active = Find(Get("mgs_perfil"));
    if (active < 0) {
      Overrides overrides;
      for (int k = 0; k < kKeyCount; ++k)
        if (Current(k) != kProfiles[0].factory[k]) overrides.emplace_back(kKeys[k].id, Current(k));
      Set(kProfiles[0].cvar, JoinOverrides(overrides));
      active = 0;
      Set("mgs_perfil", kProfiles[0].id);
    }
    active_ = active;
    for (int k = 0; k < kKeyCount; ++k)
      if (Current(k) != Effective(active_, k))
        std::fprintf(stderr, "[menu] profile %s expects %s=%s but the switch file says %s, keeping the file\n",
                     kProfiles[active_].id, kKeys[k].id, Effective(active_, k).c_str(), Current(k).c_str());
    std::fprintf(stderr, "[menu] profile active=%s (config %s)\n", kProfiles[active_].id, s_config_found ? "found" : "new");
  }

  void Select(int index) {
    active_ = index;
    Set("mgs_perfil", kProfiles[index].id);
    for (int k = 0; k < kKeyCount; ++k) SetKey(k, Effective(index, k));
    std::fprintf(stderr, "[menu] profile selected=%s\n", kProfiles[index].id);
  }

  std::string Current(int key) const { return Get(kKeys[key].cvar); }
  void SetKey(int key, const std::string& value) { Set(kKeys[key].cvar, value); }

  void SaveActive() {
    Overrides overrides;
    for (int k = 0; k < kKeyCount; ++k)
      if (Current(k) != kProfiles[active_].factory[k]) overrides.emplace_back(kKeys[k].id, Current(k));
    Set(kProfiles[active_].cvar, JoinOverrides(overrides));
    Set("mgs_perfil", kProfiles[active_].id);
    SaveConfig();
  }

  // Fase 117: RESTORE DEFAULTS = the defaults file (config/mgs_padrao.toml, same "key = value" format the menu saves, listing every
  // setting incl. the button mapping) applied and saved. A key missing from the file, or no file at all, uses the compiled
  // default (the user's current config). Profiles: the overrides are cleared, the profile named by mgs_perfil (else DEFAULT) is
  // selected with its factory values, then the file's values (fog, indirect...) go on top and are stored as that profile's overrides.
  void RestoreDefaults() {
    KeyValues file;
    const bool have_file = ReadKeyValues(kDefaultsPath, &file);
    auto from_file = [&](std::string_view key, std::string* out) {
      for (const auto& [k, v] : file)
        if (k == key) {
          *out = v;
          return true;
        }
      return false;
    };
    for (const auto& profile : kProfiles) Set(profile.cvar, "");
    std::string wanted;
    int profile = 0;
    if (from_file("mgs_perfil", &wanted)) {
      const int found = Find(wanted);
      if (found >= 0) profile = found;
    }
    Select(profile);
    unsigned applied = 0;
    for (auto& s : Settings()) {
      if (std::string_view(s.name).substr(0, 10) == "mgs_perfil") continue;  // the profile bookkeeping is handled above
      std::string value = s.factory;
      if (from_file(s.name, &value)) ++applied;
      Set(s.name, value);
    }
    SaveActive();  // stores the overrides of the active profile and writes the config
    std::fprintf(stderr, "[menu] defaults restored from %s (%u keys); profile %s\n",
                 have_file ? kDefaultsPath : "the compiled defaults (no mgs_padrao.toml)", applied, kProfiles[active_].id);
  }

 private:
  static int Find(std::string_view id) {
    for (int i = 0; i < kProfileCount; ++i)
      if (id == kProfiles[i].id) return i;
    return -1;
  }
  std::string Effective(int profile, int key) const {
    for (const auto& [id, value] : ParseOverrides(Get(kProfiles[profile].cvar)))
      if (id == kKeys[key].id) return value;
    return kProfiles[profile].factory[key];
  }
  int active_ = 0;
};

// ==== Overlay state (the superposicion.h stand-in) =============================================================================
constexpr uint32_t kMenuColumnas = 44;  // the dot font's columns: the width of the FPS details block
constexpr uint32_t kContadorCaracteres = 16;
constexpr uint32_t kContadorEscala = 3;
constexpr uint32_t kDetalleLineas = 3;

// Fase 117: what the menu panel shows now. PortMenu::Show() fills it, BuildBox() draws it (mgs_painel, CPU, console font).
struct PanelRow {
  std::string name, value;
  bool restart = false;  // the "*" after the name: needs a restart
  bool action = false;   // a press-A row: no < > arrows
};
struct PanelModel {
  std::vector<std::string> tabs;
  int tab = 0;
  std::vector<PanelRow> rows;
  int sel = 0;
  int max_rows = 1;  // rows of the tallest tab: the window keeps its size across tabs
  std::string help;
  bool note = false;  // the selected row needs a restart
};

std::mutex s_mu;                       // menu + overlay state (presenter thread, and the game thread when it presents)
PanelModel s_panel;                    // the panel ("no tabs" = hidden)
uint64_t s_box_version = 1;            // bumped by every change of the panel
std::string s_counter_text;
std::array<std::string, kDetalleLineas> s_detail;
uint64_t s_hud_version = 1;

std::atomic<bool> s_box_on{false}, s_hud_on{false}, s_mute{false};
std::atomic<bool> s_pause{false}, s_parked{false}, s_release_wait{false}, s_quit{false}, s_capture_req{false};
std::atomic<uint64_t> s_last_tick_ns{0}, s_last_game_present_ns{0};
std::atomic<uint32_t> s_last_dest{0};
std::atomic<bool> s_last_gpu{false};
// Fase 21d: the on-screen notice. s_notice_state = kind (8 bits) | value (24 bits) << 8 | sequence << 32; s_notice_until_ns
// is the end of a timed notice. Written by any thread, read by the presenter.
std::atomic<uint64_t> s_notice_state{0};
std::atomic<uint64_t> s_notice_until_ns{0};
std::atomic<uint64_t> s_presented_token{0};

void SetPanel(PanelModel panel) {  // FijarSuperposicion
  s_panel = std::move(panel);
  ++s_box_version;
  s_box_on.store(!s_panel.tabs.empty());
}
void ClearPanel() { SetPanel({}); }


// ==== The menus (menu_rapido.h / menu_avancado.h) ==============================================================================
int NextIndex(int index, int size, int direction) { return (index + size + direction) % size; }

int WindowStart(int row, int count, int visible) { return std::clamp(row - visible / 2, 0, std::max(0, count - visible)); }

const char* YesNo(bool on) { return on ? "Yes" : "No"; }

// ---- Fase 16b test battery - temporary (delete this block, kTest and its uses to remove) --------------------------------------
struct TestPreset {
  const char* name;
  const char* files[5];  // config files created for the preset, nullptr-terminated
};
// Fase 17: slot 7 (no-fog) did not work - saving the menu removes config/no_fog, which the menu's own fog option owns.
// It now holds a Fase 17 preset, so the numbers of the others stay the same; 22-25 are new.
static const TestPreset kTestPresets[] = {
    {"normal", {nullptr}},
    {"gpu-sync+barriers", {"dbg_gpu_sync", "dbg_safe_barriers", nullptr}},
    {"gpu-sync", {"dbg_gpu_sync", nullptr}},
    {"safe-barriers", {"dbg_safe_barriers", nullptr}},
    {"copy-white", {"dbg_copy_white", nullptr}},
    {"white-tex", {"dbg_white_tex", nullptr}},
    {"no-depth", {"dbg_no_depth", nullptr}},
    {"inval-l2-submit", {"dbg_inval_submit", nullptr}},
    {"no-blend", {"dbg_no_blend", nullptr}},
    {"no-alpha-test", {"dbg_no_alpha_test", nullptr}},
    {"no-lighting", {"no_lighting", nullptr}},
    {"no-texgen", {"no_texgen", nullptr}},
    {"no-tev-spec", {"no_tev_spec", nullptr}},
    {"xf-cpu", {"xf_cpu", nullptr}},
    {"gx-inline", {"gx_inline", nullptr}},
    {"no-depth-frame-clear", {"no_depth_frame_clear", nullptr}},
    {"depth-lequal", {"depth_lequal", nullptr}},
    {"no-depth-copy", {"no_depth_copy", nullptr}},
    {"nx-framebuffer", {"nx_framebuffer", nullptr}},
    {"rtt-readback", {"rtt_readback", nullptr}},
    {"no-gpu-scissor", {"no_gpu_scissor", nullptr}},
    {"no-pe-format", {"no_pe_format", nullptr}},
    {"inval-every-draw", {"dbg_inval_draw", nullptr}},
    {"fresh-mem", {"dbg_fresh_mem", nullptr}},
    {"fresh-mem+inval-draw", {"dbg_fresh_mem", "dbg_inval_draw", nullptr}},
    {"all-safe", {"dbg_fresh_mem", "dbg_inval_draw", "dbg_gpu_sync", "dbg_safe_barriers", nullptr}},
    {"no-color-compress", {"dbg_no_color_compress", nullptr}},
    // Fase 19: the persistent descriptor table is the default. 27 needs the per-draw tables to mean anything, 28 is
    // now the switch back to them; the numbers stay.
    {"desc-barrier", {"dbg_desc_barrier", "no_desc_persist", nullptr}},
    {"no-desc-persist", {"no_desc_persist", nullptr}},
    {"never-free", {"dbg_never_free", nullptr}},
    {"late-read", {"dbg_late_read", nullptr}},
    {"flip-drain", {"gx_flip_drain", nullptr}},
    {"late-read+flip-drain", {"dbg_late_read", "gx_flip_drain", nullptr}},
    {"fix-clear+scissor", {"fix_xfb_clear", "fix_empty_scissor", "fix_scissor_offset", nullptr}},
    {"no-hle-math", {"no_hle_math", nullptr}},
    {"no-compress+persist", {"dbg_no_color_compress", "dbg_desc_persist", nullptr}},
    // Fase 19 (36-40): a render target read next (sampled or copied), and the GPU L2.
    {"rt-read-full", {"fix_rt_read_full", nullptr}},
    {"rt-read-l2", {"fix_rt_read_l2", nullptr}},
    {"desc-l2", {"fix_desc_l2", nullptr}},
    {"rt+desc-l2", {"fix_rt_read_l2", "fix_desc_l2", nullptr}},
    {"rt+desc-l2+inval", {"fix_rt_read_l2", "fix_desc_l2", "dbg_inval_submit", nullptr}},
    // Fase 20 (41-46): real vertex attributes are the default. 41 goes back to vertex pulling; 42/43 run the two
    // alternatives on the new default; 44-46 run the old pulling path with each alternative, which is where they
    // say something about the missing triangles.
    {"vtx-pull", {"vtx_pull", nullptr}},
    {"uam-flags0", {"uam_flags0", nullptr}},
    {"prim-barrier", {"dbg_prim_barrier", nullptr}},
    {"pull+inval-draw", {"vtx_pull", "dbg_inval_draw", nullptr}},
    {"pull+uam-flags0", {"vtx_pull", "uam_flags0", nullptr}},
    {"pull+prim-barrier", {"vtx_pull", "dbg_prim_barrier", nullptr}},
    {"holes", {"holes", nullptr}},
    {"pull+holes", {"vtx_pull", "holes", nullptr}},
    // Fase 21 (49-56): the frame bench. A file may be written with text: "name=text". 49 records the first frame
    // after 20 s (one shot; the RECORD FRAME row records at once). 50 turns the periodic [fase18]/[fase20] 5s lines
    // on. 51-56 only do something in replay mode (the REPLAY MODE row, which this battery does not touch): GPU
    // pipeline counters per batch, alone, in coarse groups of 8 batches, or together with a renderer switch.
    {"rec-frame", {"rec_frame", nullptr}},
    {"dbg-stats", {"dbg_stats", nullptr}},
    {"replay-stats", {"replay_stats", nullptr}},
    {"replay-stats-g8", {"replay_stats=8", nullptr}},
    {"replay-stats+pull", {"replay_stats", "vtx_pull", nullptr}},
    {"replay-stats+no-persist", {"replay_stats", "no_desc_persist", nullptr}},
    {"replay-stats+prim-barrier", {"replay_stats", "dbg_prim_barrier", nullptr}},
    {"replay-stats+gpu-sync", {"replay_stats", "dbg_gpu_sync", nullptr}},
    // Fase 21b (57-59): the vertex-input mode against the descriptor-table mode, and the brute-force invalidation.
    {"pull+no-persist", {"vtx_pull", "no_desc_persist", nullptr}},
    {"no-persist+inval-draw", {"no_desc_persist", "dbg_inval_draw", nullptr}},
    {"pull+no-persist+inval-draw", {"vtx_pull", "no_desc_persist", "dbg_inval_draw", nullptr}},
    // Fase 22 (60-62): config/vtx_audit, replay mode only (batches 58-89, where the bench saw the clipper lose
    // primitives). 60 audits vertex bytes, what the vertex shader consumed and the draw; 61 adds the per-batch
    // counters of those batches (replay_stats "1 58 89 1F": group 1, batches 58-89, mask 0x1F = input-vertices,
    // input-primitives, vs-invocations, clipper-in, clipper-out; Fase 22b) so a varying batch is in the same [vaudit]
    // line; 62 is the same without the debug shader and without any wait of its own (the check runs when the upload
    // ring wraps), for when 61 hides the defect. Fase 22b (63-64): 63 is the CONTROL run, the same counter reports
    // without the audit (does the audit itself change the loss rate?); 64 is 61 without the debug shader.
    {"vtx-audit", {"vtx_audit=58 89", nullptr}},
    {"vtx-audit+stats", {"vtx_audit=58 89", "replay_stats=1 58 89 1F", nullptr}},
    {"vtx-audit-deferred+stats", {"vtx_audit=58 89 deferred", "replay_stats=1 58 89 1F", nullptr}},
    {"audit-control", {"replay_stats=1 58 89 1F", nullptr}},
    {"vtx-audit-noshader+stats", {"vtx_audit=58 89 noshader", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 22c (65): 61 without the command-memory CRC (config/vtx_audit_nocmd), which hid the loss in 61 and 64.
    {"vtx-audit-nocmd+stats", {"vtx_audit=58 89", "vtx_audit_nocmd", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 22d (66-67): 65 showed the same vertex-shader outputs in passes that lose triangles (loss after the shader).
    // 66: the copy/menu pipelines clamp depth like the GX ones; 67: the rasterizer state is never elided.
    {"copy-clamp+stats", {"dbg_copy_clamp", "replay_stats=1 58 89 1F", nullptr}},
    {"rast-rebind+stats", {"dbg_rast_rebind", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 22e (68-70): does the loss come from the previous command list still running on the GPU? 68: full barrier +
    // cache invalidation at the start of every list; 69: the same barrier without invalidation; 70: wait for idle
    // before every draw.
    {"inval-submit+stats", {"dbg_inval_submit", "replay_stats=1 58 89 1F", nullptr}},
    {"wfi-submit+stats", {"dbg_wfi_submit", "replay_stats=1 58 89 1F", nullptr}},
    {"prim-barrier+stats", {"dbg_prim_barrier", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 22f (71-72): the hardware clip-distance path. 71: the GX vertex shader has no clip distance; 72: it writes 1.0.
    {"no-clipdist+stats", {"dbg_no_clipdist", "replay_stats=1 58 89 1F", nullptr}},
    {"clipdist-one+stats", {"dbg_clipdist_one", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 23 (73-74): no clip distance is now the default. 73: the counters only (the fix, measured); 74: the old shader
    // with the clip distance kept, for the A/B (the loss should come back).
    {"fix-check+stats", {"replay_stats=1 58 89 1F", nullptr}},
    {"clipdist-keep+stats", {"dbg_clipdist_keep", "replay_stats=1 58 89 1F", nullptr}},
    // Fase 24 (75): samples the render thread ([hot] slot 1)
    {"hot-host", {"hot_host", nullptr}},
    // Fase 26 (76): old TEV arithmetic and old indirect coords, for A/B
    {"tevcmp-off+ind-old", {"dbg_tev_compare_off", "dbg_ind_oldcoord", nullptr}},
    // Fase 27 (77): position transform in the vertex shader (GPU depth clip and face cull)
    {"xf-gpu", {"xf_gpu", nullptr}},
    // Fase 27 (78): GPU transform with CPU cull/far test (should match the CPU picture)
    {"xf-gpu-exact", {"xf_gpu", "xf_gpu_exact", nullptr}},
    // Fase 27 (79): GPU transform with the face winding inverted
    {"xf-gpu-flip", {"xf_gpu", "xf_gpu_cull_flip", nullptr}},
    // Fase 27i (80): old idle behaviour (no drain of owed time)
    {"idle-old", {"idle_old", nullptr}},
    // Fase 28 (81)
    {"vtx-generic", {"vtx_generic", nullptr}},
    // Fase 28 (82)
    {"vtx-check", {"vtx_check", nullptr}},
    // Fase 29 (83): vertex worker off, single-thread decode
    {"vtx-mt-off", {"vtx_mt_off", nullptr}},
    // Fase 30a (84): idle drain/park without the owed-interrupt checks (A/B)
    {"idle-owed-off", {"idle_owed_off", nullptr}},
    // 85 is now the same as 0 (the path is the default since Fase 30g-2).
    // Fase 30g-1 (85-88): per-primitive GPU path (compact vertex, uint16 indices, position transform in the vertex
    // shader; lighting/texgen still on the CPU). 85 on; 86 on + CPU comparison of 1 in 64 primitives; 87 on with the
    // face winding inverted (Fase 27's); 88 on without GPU face culling (reference: depth hides back faces).
    {"gpuv-prim", {"gpuv_prim", nullptr}},
    {"gpuv-prim+check", {"gpuv_prim", "gpuv_check", nullptr}},
    {"gpuv-prim+cullflip", {"gpuv_prim", "gpuv_cull_flip", nullptr}},
    {"gpuv-prim+nocull", {"gpuv_prim", "gpuv_no_cull", nullptr}},
    // Ritmo 25/50 (89-92): 89 spare (keeps the numbers); 90 cold boot on purpose (no shader prewarm, no DKSH cache);
    // 91 no DKSH cache but prewarm on (proof of the fix); 92 one 80 ms stall on XFB copy #300 (cache and prewarm on).
    {"spare-89", {nullptr}},
    {"prewarm-off+nocache", {"no_shader_prewarm", "no_tev_cache", nullptr}},
    {"nocache", {"no_tev_cache", nullptr}},
    {"stall-once", {"dbg_stall_once", nullptr}},
    // Fase 30g-2 (93-95): lighting and texgen in the vertex shader of the per-primitive GPU path (now the default).
    // 93 = 85 + GPU lighting; 94 = 93 + 1-in-64 comparison of the shader's C form with vtx_finish + position check; 95 gpuv path off.
    {"gpuv-light", {"gpuv_prim", "gpuv_light", nullptr}},
    {"gpuv-light+check", {"gpuv_prim", "gpuv_light", "gpuv_light_check", "gpuv_check", nullptr}},
    {"gpuv-off", {"gpuv_off", nullptr}},
    // Fase 33 (96-97): lines/points and the paletted read of EFB copies are the default. 96 = old behaviour for the
    // lines (A/B of the radar); 97 = old behaviour for the visor (paletted EFB copy reads give zeros).
    {"no-lines", {"no_lines", nullptr}},
    {"no-efb-pal-ram", {"no_efb_pal_ram", nullptr}},
    // 98 spare (keeps the numbers). Fase 33 pace (99-100): 99 = pipeline builds queue behind the uam worker again
    // (inline DKSH pipeline builds are the default; config/no_pipe_inline_dksh turns them off); 100 = hold the VI retrace while the render thread waits for a pipeline,
    // together with no_tev_cache (cold on purpose).
    {"spare-98", {nullptr}},
    {"pipe-queue", {"no_pipe_inline_dksh", nullptr}},
    {"vi-hold+nocache", {"vi_hold_on_stall", "no_tev_cache", nullptr}},
    // Fase 34 (101-103): the game's frame rule (docs/ritmo-25fps.md 7.4; the [pace] game-interval line is always on).
    // 101 = the draw-done token goes to the render thread right after the submit; 102 = a frame the game hid after a
    // race/backlog mark (not late) is shown; 103 = both.
    {"pace-flush", {"pace_submit_flush", nullptr}},
    {"pace-unlatch", {"pace_unlatch", nullptr}},
    {"pace-flush+unlatch", {"pace_submit_flush", "pace_unlatch", nullptr}},
    // Fase 34 (104-105): the bench. Replays the newest log/replay/rec-*.mgsrec by itself (config/bench_replay, no
    // config/replay needed) and prints "[bench] 5s frames=.. render-ms/frame=.. gpu-ms/frame=.. gxw-busy=.." (no
    // readback). A preset applies one at a time, so 105 = the bench with the GPU lighting path (gpuv_light) on.
    {"bench-replay", {"bench_replay", nullptr}},
    {"bench-replay+light", {"bench_replay", "gpuv_prim", "gpuv_light", nullptr}},
    // Fase 35 (106): paletted reads of GPU-only EFB copies (periscope, submarine monitors) are converted on the GPU by
    // default; 106 = the Fase 33 RAM write-back instead (A/B). 97 still turns both off (zeros).
    {"efbpal-ram", {"efbpal_ram", nullptr}},
    // Fase 30g-3 (107-108): the raw GX vertex stream decoded in the vertex shader (needs the GPU lighting, now the default).
    // 107 = 93 + raw stream; 108 = 107 + 1-in-64 comparison of the shader's C form with decode_fast.
    {"gpuv-raw", {"gpuv_prim", "gpuv_light", "gpuv_raw", nullptr}},
    {"gpuv-raw+check", {"gpuv_prim", "gpuv_light", "gpuv_raw", "gpuv_raw_check", nullptr}},
    // Fase 37 (109-111): hidden frames in gameplay (docs/ritmo-25fps.md 8). 109 = the CP breakpoint on the guest side (the
    // PE finish waits for the post-retrace kick, the frame ring is resynced); 110 = 109 + also show the frames the game
    // hides because they were late; 111 = 110 + the presenter changes picture only on a page flip. All off by default.
    {"pace-gate", {"pace_pe_gate", nullptr}},
    {"pace-gate+late", {"pace_pe_gate", "pace_show_late", nullptr}},
    {"pace-gate+late+flip", {"pace_pe_gate", "pace_show_late", "present_on_flip", nullptr}},
    // Fase 37 (112-113): depth-only shadow casters replayed from a cache of their packed GPUV block (docs/fase37-sombra.md).
    // 113 = no replay: draw normally, record, and compare with the cached block ([shadow] check diff).
    {"shadow-cache", {"shadow_cache", nullptr}},
    {"shadow-cache+check", {"shadow_cache", "shadow_cache_check", nullptr}},
    // Fase 37 (114-115): turn off two defaults that became ON in Fase 36 (GPU lighting for GPUV; the pace unlatch), for A/B.
    {"no-gpuv-light", {"no_gpuv_light", nullptr}},
    {"no-pace-unlatch", {"no_pace_unlatch", nullptr}},
    // Fase 37c (docs/ritmo-25fps.md 9): present at the flip on the render thread, 2 flips in flight. 118 = 116 with the old
    // one-flip-in-flight wait (A/B for flip-wait). 117 = no pe gate (A/B for its cost).
    {"pace-gate+late+mark", {"pace_pe_gate", "pace_show_late", "present_flip_mark", nullptr}},                        // 116
    {"pace-late+mark", {"pace_show_late", "present_flip_mark", nullptr}},                                               // 117
    {"pace-gate+late+mark1", {"pace_pe_gate", "pace_show_late", "present_flip_mark", "flip_one_in_flight", nullptr}},   // 118
    {"old-pace (no-pace-mark)", {"no_pace_mark", nullptr}},                                                           // 119
    {"no-shadow-cache", {"no_shadow_cache", nullptr}},                                                                 // 120
    {"no-pace-mark+no-shadow-cache", {"no_pace_mark", "no_shadow_cache", nullptr}},                                   // 121
    {"cap-25 (pace-cap2)", {"pace_cap2", nullptr}},                                                                    // 122
    {"60hz", {"vi_60hz", nullptr}},                                                                                    // 123
    {"60hz+cap-30", {"vi_60hz", "pace_cap2", nullptr}},                                                                // 124
    {"60hz+cap-20", {"vi_60hz", "pace_cap3", nullptr}},                                                                // 125
    {"no-native-indirect", {"no_native_indirect", nullptr}},                                                           // 126 (Fase 38 A/B)
    {"no-rel-base0", {"no_rel_base0", nullptr}},                                                                       // 127 (Fase 39a B off)
    {"no-ee-retry", {"no_ee_retry", nullptr}},                                                                         // 128 (Fase 39a E off)
    {"pay-cap-4096", {"pay_cap=4096", nullptr}},                                                                       // 129 (Fase 39a C2 on)
    {"native-ret", {"native_ret", nullptr}},                                                                           // 130 (Fase 39c: A on, off by default)
    {"no-patch-inline", {"no_patch_inline", nullptr}},                                                                 // 131 (Fase 39b D1 off)
    {"native-rfi", {"native_rfi", nullptr}},                                                                           // 132 (Fase 39c: D2 on, off by default)
    {"slice-1024", {"slice_cycles=1024", nullptr}},                                                                    // 133 (Fase 39b C1)
    {"slice-1024+pay-cap-4096", {"slice_cycles=1024", "pay_cap=4096", nullptr}},                                       // 134 (Fase 39b C1 + C2)
    {"native-ret+native-rfi", {"native_ret", "native_rfi", nullptr}},                                                  // 135 (Fase 39c: A+D2 on = old 39b default, lost sound)
    {"no-hle-reverb", {"no_hle_reverb", nullptr}},                                                                     // 136 (Fase 40: native AX reverb callback off, runs the guest code)
    {"tex-cache-small", {"tex_cache_small", nullptr}},                                                                 // 137 (Fase 41: back to 256 CPU/GPU texture slots, no byte budget)
    {"no-cpu-boost", {"no_cpu_boost", nullptr}},                                                                       // 138 (Fase 43: on-demand CPU clock boost off, clock_nx.cpp)
    {"no-gpuv-raw", {"no_gpuv_raw", nullptr}},                                                                         // 139 (Fase 30g-3b: raw GX stream on the GPU is the default; this turns it off)
    {"gpuv-raw-direct", {"gpuv_raw_direct", nullptr}},                                                                 // 140 (Fase 30g-3b A/B: raw path for direct formats only, indexed stay on the CPU)
    {"gpuv-raw-check", {"gpuv_raw_check", nullptr}},                                                                   // 141 (Fase 30g-3b: 1-in-64 raw primitive compared with decode_fast)
    // Fase 46: native ret (A) and native rfi (D2) are ON by default now. 130/132/135 only write files the code no longer
    // needs (they equal preset 0); the opt-outs are no_native_ret / no_native_rfi.
    {"no-native-ret-rfi", {"no_native_ret", "no_native_rfi", nullptr}},                                                // 142 (Fase 46: A and D2 off = the 39c default)
    {"no-f46-catchup", {"no_f46_catchup", nullptr}},                                                                   // 143 (Fase 46a: guest-time catch-up and DSP resume re-offer off)
    {"f46-strict", {"f46_strict", nullptr}},                                                                           // 144 (Fase 46 items 3+4: ret/rfi refuse while an interrupt or DSP resume is owed)
    {"no-wgpipe-fast", {"no_wgpipe_fast", nullptr}},                                                                   // 145 (Fase 47 item 2: write-gather-pipe whole-word fast path off = original byte loops)
    {"gpuv-raw-copy", {"no_gpuv_zerocopy", nullptr}},                                                                  // 146 (Fase 48: raw arrays copied into the staging again; zero-copy from guest RAM is the default)
    {"no-async-submit", {"no_async_submit", nullptr}},                                                                 // 147 (Fase 49 B: ejecutar back on the render thread, no core-0 submit worker)
    {"no-rec-dedup", {"no_gpuv_rec_dedup", nullptr}},                                                                  // 148 (Fase 49 A1: one raw record per primitive again)
    {"no-tex-memo-state", {"no_tex_memo_state", nullptr}},                                                             // 149 (Fase 49 A2: texture memo per primitive + BP revision again)
    {"no-zc-merge", {"no_zc_merge_eager", nullptr}},                                                                   // 150 (Fase 49 A3: zero-copy ranges sorted and merged at the flush again)
    {"no-lock-chunk", {"no_gpu_lock_chunk", nullptr}},                                                                 // 151 (Fase 49 A4: s_lock per primitive / batch again, not per ring chunk)
    {"logic2x", {"logic2x", nullptr}},                                                                                 // 152 (Fase 51: one extra logic tick without drawers when the last frame was late)
};
constexpr int kTestPresetCount = int(sizeof kTestPresets / sizeof kTestPresets[0]);
constexpr const char* kTestDir = "sdmc:/switch/MGSTTS/config/";

extern "C" void mgs_log_flush_now(void);
extern "C" volatile unsigned mgs_pad_port;   // runtime/platform/mmio.c: GameCube port of the controller (0..3 = ports 1..4)
extern "C" __attribute__((weak)) void mgs_debris_limit_set(int) {}   // Fase 126: real one in host/hle_native.c
extern "C" __attribute__((weak)) void mgs_codec_window_mode_set(int) {}   // FASE 137: 0 OFF, 1 GIF, 2 LOW, 3 ON
extern "C" __attribute__((weak)) void mgs_logic2x_mode_set(int) {}   // FASE 163: 30full
extern "C" __attribute__((weak)) int mgs_logic2x_fs_new_image(void) { return 1; }   // FASE 170
extern "C" void mgs_gyro_set(int on, int sens, int inv_x, int inv_y);   // FASE 187, input_nx.c
extern "C" void mgs_gpu_set_image_shape(int);   // FASE 194, gpu_deko.cpp
extern "C" __attribute__((weak)) void mgs_slow_motion_set(int) {}   // FASE 174
extern "C" __attribute__((weak)) void mgs_return_to_title(void) {}   // FASE 174
extern "C" __attribute__((weak)) void mgs_reflection_mode_set(int) {}   // FASE 152: 0 OFF, 1 LOW, 2 ON
extern "C" __attribute__((weak)) void mgs_codec_window_set(int) {}   // Fase 125: the real one is in host/hle_native.c (native build only)
extern "C" void mgs_present_set_user_cap(unsigned fps);   // Fase 78: host/main.c, quick menu FPS LIMIT (0 = unlocked)
extern "C" void mgs_gpu_set_upscaler(int mode, int sharp);   // Fase 120: gpu_deko.cpp
extern "C" void mgs_clock_config(int cpu_mhz, int gpu_mhz, int official_gpu_boost, int ram1600);  // Fase 123: clock_nx.cpp
extern "C" void mgs_update_note_present(void);   // FASE 198, mgs_update.cpp
extern "C" void mgs_clock_note_present(void);   // Fase 43: clock_nx.cpp, on-demand CPU boost fed with the presented-frame interval

// Index of the preset recorded in config/test_preset, or 0 when absent.
int TestPresetFromDisk() {
  FILE* f = std::fopen((std::string(kTestDir) + "test_preset").c_str(), "rb");
  if (!f) return 0;
  char buf[96] = {0};
  const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
  std::fclose(f);
  buf[n] = 0;
  const int index = std::atoi(buf);
  return (index >= 0 && index < kTestPresetCount) ? index : 0;
}

void ApplyTestPreset(int index) {
  // Remove every managed file (the union of all presets), then create the selected preset's files.
  // Fase 21: an entry "name=text" is the file `name` holding `text`.
  auto name_of = [](const char* entry) {
    const std::string e(entry);
    return e.substr(0, e.find('='));
  };
  for (const auto& preset : kTestPresets)
    for (int k = 0; preset.files[k]; ++k) std::remove((std::string(kTestDir) + name_of(preset.files[k])).c_str());
  std::string list;
  for (int k = 0; kTestPresets[index].files[k]; ++k) {
    const std::string entry(kTestPresets[index].files[k]);
    FILE* f = std::fopen((std::string(kTestDir) + name_of(kTestPresets[index].files[k])).c_str(), "wb");
    if (f) {
      if (const size_t eq = entry.find('='); eq != std::string::npos) std::fputs(entry.c_str() + eq + 1, f);
      std::fclose(f);
    }
    if (!list.empty()) list += ", ";
    list += kTestPresets[index].files[k];
  }
  if (FILE* f = std::fopen((std::string(kTestDir) + "test_preset").c_str(), "wb")) {
    std::fprintf(f, "%d %s", index, kTestPresets[index].name);
    std::fclose(f);
  }
  std::fprintf(stderr, "[test] preset applied: %d %s (files: %s) - restart to take effect\n", index, kTestPresets[index].name,
               list.empty() ? "none" : list.c_str());
  mgs_log_flush_now();
}
// ---- end Fase 16b test battery - temporary -----------------------------------------------------------------------------------

// ---- Fase 21 frame bench (port/host/replay.c) - temporary, like the battery --------------------------------------------------
extern "C" int mgs_rec_request(unsigned frames);
extern "C" int mgs_replay_running(void);
constexpr const char* kReplayModeName[] = {"OFF", "ON", "ON, NO READBACK"};
// 0 off, 1 config/replay, 2 config/replay + config/replay_no_readback.
int ReplayModeFromDisk() {
  auto exists = [](const char* name) {
    FILE* f = std::fopen((std::string(kTestDir) + name).c_str(), "rb");
    if (f) std::fclose(f);
    return f != nullptr;
  };
  return exists("replay") ? (exists("replay_no_readback") ? 2 : 1) : 0;
}
// config/replay is only ever written empty here (= the newest recording); a file that names a recording is left alone.
void SetReplayMode(int mode) {
  const std::string dir(kTestDir);
  std::remove((dir + "replay_no_readback").c_str());
  std::remove((dir + "replay_boot").c_str());
  if (mode == 0) std::remove((dir + "replay").c_str());
  else if (FILE* f = std::fopen((dir + "replay").c_str(), "ab")) std::fclose(f);
  if (mode == 2)
    if (FILE* f = std::fopen((dir + "replay_no_readback").c_str(), "wb")) std::fclose(f);
  std::fprintf(stderr, "[replay] quick menu: replay mode set to %s - restart to take effect\n", kReplayModeName[mode]);
  mgs_log_flush_now();
}
// ---- end Fase 21 frame bench ---------------------------------------------------------------------------------------------------

struct SettingChoice {
  std::string_view value;
  std::string_view label;
};
constexpr SettingChoice kBoolean[] = {{"false", "NO"}, {"true", "YES"}};

struct AdvancedOption {
  const char* label;
  const char* cvar;
  const char* help;
  std::span<const SettingChoice> choices = kBoolean;
  bool restart = false;
};

// Fase 100: one menu with tabs (modelo-menu-port 1.1). Fase 117: the Lost Planet 3 look, drawn on the CPU by mgs_painel into a
// menu layer; the tabs follow the ports' common organisation. Only rows with a real backing feature.
// Fase 120: OUTPUT / INTERNAL RESOLUTION, UPSCALER (modelo-menu-port 6.1, B3 values).
// Fase 122: the ports' common lists (X-Men Origins Wolverine xmow_menu_tabelas.h / gow2_menu.cpp kSalidas*).
constexpr SettingChoice kOutResTv[] = {{"1440", "2560X1440 (EXPERIMENTAL)"}, {"1080", "1920X1080"}, {"900", "1600X900"},
                                       {"720", "1280X720"}, {"612", "1088X612"}, {"540", "960X540"}, {"480", "854X480"},
                                       {"528", "640X528"}, {"448", "512X448 (GAME ORIGINAL)"}};
constexpr SettingChoice kOutResPort[] = {{"1080", "1920X1080 (EXPERIMENTAL)"}, {"720", "1280X720"}, {"612", "1088X612"},
                                         {"540", "960X540"}, {"480", "854X480"}, {"528", "640X528"}, {"448", "512X448 (GAME ORIGINAL)"}};
constexpr SettingChoice kInRes[] = {{"original", "ORIGINAL 512X448"}};
constexpr SettingChoice kUpscalers[] = {{"0", "OFF"}, {"1", "BILINEAR"}, {"2", "BICUBIC"}, {"3", "CAS"}, {"4", "FSR1"}};
constexpr SettingChoice kSharpness[] = {{"0", "0%"}, {"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}};
constexpr AdvancedOption kOptInRes = {"Internal resolution", "mgs_resolucao_interna",
                                      "The size the game draws its scene at: 512x448, as on the GameCube. Higher would only cost speed.", kInRes};
constexpr AdvancedOption kOptOutResTv = {"Docked output res", "mgs_resolucao_saida_tv",
                                         "Size of the image sent to the TV. 1920X1080 looks best. 2560X1440 is experimental: the system scales it "
                                         "down (supersampling); it falls back to 1920X1080 if memory is short or a start with it fails. Restart.",
                                         kOutResTv, true};
constexpr AdvancedOption kOptOutResPort = {"Handheld output res", "mgs_resolucao_saida_portatil",
                                           "Size of the image sent to the handheld screen. 1280X720 is native. 1920X1080 is experimental: the "
                                           "system scales it down; it falls back to 1280X720 if refused. Restart.",
                                           kOutResPort, true};
constexpr AdvancedOption kOptUpscaler = {"Upscaler", "mgs_ampliador",
                                         "OFF / BILINEAR: smooth resize, no extra work (the same here). BICUBIC: sharper resize. CAS: sharpens. FSR1: edge-aware upscale. Applies at once.",
                                         kUpscalers};
constexpr SettingChoice kMiniVideo[] = {{"false", "OFF"}, {"gif", "GIF"}, {"low", "LOW"}, {"true", "ON"}};   // FASE 137
constexpr AdvancedOption kOptMiniVideo = {"Mini video window", "mgs_janela_video",
                                         "The small video window some scenes open during gameplay. ON draws the scene a second time every frame (slow). "
                                         "GIF records a short clip when it opens and plays it in a loop (lightest). LOW draws it 1 frame in 6 and repeats it. "
                                         "OFF hides it. Applies at once.", kMiniVideo};   // Fase 125
constexpr SettingChoice kGyro[] = {{"off", "OFF"}, {"aim", "WHEN AIMING"}};   // FASE 187
constexpr SettingChoice kGyroSens[] = {{"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}, {"150", "150%"}, {"200", "200%"}, {"250", "250%"}, {"300", "300%"}, {"400", "400%"}, {"500", "500%"}};
constexpr AdvancedOption kOptGyro = {"Gyro aiming", "mgs_giroscopio",
                                     "Turning the controller moves the aim while the first person button is held or a scope (Stinger, PSG1) is on screen. Applies at once.", kGyro};
constexpr AdvancedOption kOptGyroSens = {"Gyro sensitivity", "mgs_giroscopio_sens", "How much the aim turns with the controller. Applies at once.", kGyroSens};
constexpr AdvancedOption kOptGyroX = {"Gyro invert X", "mgs_giroscopio_inv_x", "Reverses the horizontal turn. Applies at once."};
constexpr AdvancedOption kOptGyroY = {"Gyro invert Y", "mgs_giroscopio_inv_y", "Reverses the vertical turn. Applies at once."};
constexpr SettingChoice kImageShape[] = {{"16x9", "16:9 STRETCHED"}, {"4x3", "4:3 ORIGINAL"}};   // FASE 194
constexpr AdvancedOption kOptImageShape = {"Image shape", "mgs_formato_imagem",
                                         "16:9 STRETCHED fills the screen. 4:3 ORIGINAL keeps the console's proportions, with bars on the sides. Applies at once.", kImageShape};
constexpr SettingChoice kSlowMotion[] = {{"true", "SMOOTH"}, {"false", "ORIGINAL"}};   // FASE 174
constexpr AdvancedOption kOptSlowMotion = {"Slow motion", "mgs_camera_lenta",
                                         "Slow motion scenes. SMOOTH shows every image the game draws, so the trail moves without jumps. "
                                         "ORIGINAL shows 1 in 3, as on the console. Same cost. Applies at once.", kSlowMotion};
constexpr SettingChoice kReflections[] = {{"false", "OFF"}, {"low", "LOW"}, {"true", "ON"}};   // FASE 152
constexpr AdvancedOption kOptReflections = {"Reflections", "mgs_reflexos",
                                         "Mirrors and other reflecting surfaces, which draw the scene a second time. ON is the full reflection. "
                                         "LOW reflects only the characters, not the room (much lighter). OFF removes it. Applies at once.", kReflections};
constexpr AdvancedOption kOptSharpness = {"Upscaler sharpness", "mgs_nitidez", "Strength of the CAS upscaler. No effect on BILINEAR, BICUBIC or FSR1.",
                                          kSharpness};
// Fase 123: the clock rows (LP3 game_menu.cpp / XMOW order: OFFICIAL GPU BOOST, BOOST WITH RAM 1600, CPU BOOST, GPU BOOST).
constexpr SettingChoice kCpuBoost[] = {{"0", "OFF"}, {"1224", "UP TO 1224"}, {"1428", "UP TO 1428"}, {"1581", "UP TO 1581"},
                                       {"1785", "UP TO 1785"}};
constexpr SettingChoice kGpuBoost[] = {{"0", "OFF"}, {"614", "UP TO 614"}, {"768", "UP TO 768"}};
constexpr AdvancedOption kOptGpuOfficial = {"Official GPU boost", "mgs_gpu_boost_oficial",
                                            "Handheld only. Asks the system for its official 460 MHz GPU mode: more speed, more battery and "
                                            "heat. Does nothing docked. No overclock. Applies at once."};
constexpr AdvancedOption kOptRam1600 = {"Boost with RAM 1600", "mgs_boost_ram1600",
                                        "Official handheld mode GPU 460 + RAM 1600 (used by commercial games). Applies at once."};
constexpr AdvancedOption kOptCpuBoost = {"CPU boost", "mgs_cpu_boost",
                                         "Raises the CPU up to this clock only while the game needs it (a core at 90% for 1 s, or under "
                                         "24 FPS), then gives the normal clock back. OFF = the system's clock. Applies at once.",
                                         kCpuBoost};
constexpr AdvancedOption kOptGpuBoost = {"GPU boost", "mgs_gpu_boost",
                                         "Raises the GPU up to this clock only while it is full (99% for 1 s, or under 24 FPS), then gives "
                                         "the normal clock back. OFF = the system's clock. Applies at once.",
                                         kGpuBoost};
constexpr AdvancedOption kOptVsync = {"VSync", "vsync", "Syncs presentation with the screen. Off can tear but may reduce latency. Keep it on."};
constexpr AdvancedOption kOptGxGame = {"GX on game thread", "mgs_gx_jogo",
                                       "Parses the game's GX commands on its own thread instead of the worker on core 2. Slower, only for tests.",
                                       kBoolean, true};
constexpr AdvancedOption kOptXfCpu = {"XF on CPU", "mgs_xf_cpu",
                                      "Transforms and lights vertices on the CPU instead of the vertex shader. Slower, only for tests.",
                                      kBoolean, true};
constexpr AdvancedOption kOptMute = {"Mute audio", "audio_mute", "Turns all sound off."};
constexpr AdvancedOption kOptUpdate = {"Auto update", "update_check",
                                       "When the game is opened with internet, looks for a new version and asks before installing it.",
                                       kBoolean, true};   // FASE 198
constexpr AdvancedOption kOptDetails = {"Performance details", "mgs_detalhes_desempenho",
                                        "Shows under the FPS counter where each second goes: game code, GX on the CPU, waits, GPU submit and "
                                        "readback, present. The same numbers as the prof lines of the log."};
constexpr AdvancedOption kOptLog = {"Log to file", "mgs_log_arquivo", "Writes the log to a file on the SD card. Useful for bug reports.",
                                    kBoolean, true};
constexpr AdvancedOption kOptCapture = {"L3 + R3 capture", "mgs_diagnostico",
                                        "Press both sticks to save the last frame and the performance numbers in log/capture for diagnosis."};

class PortMenu {
 public:
  explicit PortMenu(Profiles& profiles) : profiles_(profiles) {}

  void Open() {
    confirm_ = -1;
    saved_note_ = false;
    Show();
  }

  // `buttons` = newly pressed. Returns false when the menu should close.
  // Fase 123: SAVE AND CLOSE, the + button and the + - chord all store every option (modelo-menu-port: + saves and closes).
  void SaveAll() {
    profiles_.SaveActive();
    if (test_index_ != TestPresetFromDisk()) ApplyTestPreset(test_index_);  // Fase 16b test battery - temporary
  }

  bool Press(uint64_t buttons) {
    const Item cur = Items()[size_t(row_)];
    const bool confirmed = confirm_ == cur.kind && buttons == HidNpadButton_A;  // exactly A, nothing else
    confirm_ = -1;                                                               // any press cancels a pending confirm
    test_note_.clear();                                                          // Fase 16b test battery - temporary
    bench_note_.clear();                                                         // Fase 21 frame bench - temporary
    saved_note_ = false;
    if (buttons & (HidNpadButton_L | HidNpadButton_R)) {
      tab_ = NextIndex(tab_, kTabCount, buttons & HidNpadButton_L ? -1 : 1);
      row_ = 0;
      Show();
      return true;
    }
    const int count = int(Items().size());
    if (buttons & HidNpadButton_Up) row_ = NextIndex(row_, count, -1);
    if (buttons & HidNpadButton_Down) row_ = NextIndex(row_, count, 1);
    if (buttons & (HidNpadButton_A | HidNpadButton_Left | HidNpadButton_Right)) {
      const Item it = Items()[size_t(row_)];
      const int dir = buttons & HidNpadButton_Left ? -1 : 1;
      switch (it.kind) {
        case kTest:  // Fase 16b test battery - temporary
          // Applied on every change (left/right) and on A, so SAVE AND CLOSE or closing with + - keeps the choice.
          if (!(buttons & HidNpadButton_A)) test_index_ = NextIndex(test_index_, kTestPresetCount, dir);
          ApplyTestPreset(test_index_);
          test_note_ = std::string("Preset ") + kTestPresets[test_index_].name + " applied. Restart the game to apply it.";
          break;
        case kRecord:  // Fase 21 frame bench - temporary
          if (buttons & HidNpadButton_A)
            bench_note_ = mgs_replay_running() ? "Not available in replay mode: there is no game frame to record."
                          : mgs_rec_request(4)  // Fase 21b: the game alternates its full-screen copy destination frame by frame
                                ? "Armed. Close the menu: the next 4 complete frames go to log/replay. The game stops a few seconds while they are written."
                                : "A recording is already under way.";
          break;
        case kReplay:  // Fase 21 frame bench - temporary
          replay_mode_ = NextIndex(replay_mode_, 3, dir);
          SetReplayMode(replay_mode_);
          bench_note_ = std::string("Replay mode ") + kReplayModeName[replay_mode_] + ". Restart the game to apply it.";
          break;
        case kSave:
          if (buttons & HidNpadButton_A) {
            SaveAll();
            return false;
          }
          break;
        case kRestore:
        case kTitle:
        case kQuit:
          if (buttons & HidNpadButton_A) {
            if (!confirmed) {
              confirm_ = it.kind;
            } else if (it.kind == kRestore) {
              profiles_.RestoreDefaults();
            } else if (it.kind == kTitle) {   // FASE 174: menu closes, the game goes to its title screen
              mgs_return_to_title();
              return false;
            } else {
              std::fprintf(stderr, "[menu] quit requested from the menu\n");
              s_quit.store(true);
              return false;
            }
          }
          break;
        default: Change(it, dir); break;
      }
    }
    Show();
    return true;
  }

 private:
  // Fase 117: the ports' common organisation. SETTINGS = what the player changes often (and RESTORE DEFAULTS at its end); then
  // CONTROLS (button mapping), the subject tabs with the finer options, TESTS last. The controller port stays in SETTINGS. No
  // ACHIEVEMENTS tab (the game has none). AUDIO is gone: its only row (MUTE AUDIO) is in SETTINGS.
  enum Tab { kTabSettings, kTabControls, kTabGraphics, kTabLogs, kTabTests, kTabCount };
  static constexpr const char* kTabNames[kTabCount] = {"SETTINGS", "CONTROLS", "GRAPHICS", "LOGS AND DIAGNOSTICS", "TESTS"};
  enum Kind { kPadPort, kPadMap, kFpsLimit, kFps, kProfile, kFog, kIndirect, kOption, kTest, kRecord, kReplay, kSave, kRestore, kQuit, kTitle };
  struct Item {
    Kind kind;
    const AdvancedOption* opt;
    int idx = 0;  // kPadMap: the game input (mgs_pad_remap_* index)
  };

  static const std::vector<Item>& ItemsOf(int tab) {
    static std::vector<Item> controls;  // one row per game input, filled once
    if (controls.empty()) {
      for (unsigned i = 0; i < kPadKeyCount; ++i) controls.push_back({kPadMap, nullptr, int(i)});
      for (const AdvancedOption* o : {&kOptGyro, &kOptGyroSens, &kOptGyroX, &kOptGyroY}) controls.push_back({kOption, o});   // FASE 187
    }
    static const std::vector<Item> base[kTabCount] = {
        {{kPadPort, nullptr}, {kFpsLimit, nullptr}, {kFps, nullptr}, {kProfile, nullptr}, {kOption, &kOptMute},
         {kOption, &kOptGpuOfficial}, {kOption, &kOptRam1600}, {kOption, &kOptCpuBoost}, {kOption, &kOptGpuBoost}, {kOption, &kOptUpdate}},
        controls,
        {{kOption, &kOptInRes}, {kOption, &kOptOutResTv}, {kOption, &kOptOutResPort}, {kOption, &kOptImageShape}, {kOption, &kOptUpscaler}, {kOption, &kOptSharpness},
         {kOption, &kOptMiniVideo}, {kOption, &kOptReflections}, {kOption, &kOptSlowMotion}, {kFog, nullptr}, {kIndirect, nullptr}, {kOption, &kOptVsync}, {kOption, &kOptXfCpu}, {kOption, &kOptGxGame}},
        {{kOption, &kOptDetails}, {kOption, &kOptCapture}, {kOption, &kOptLog}},
        {{kTest, nullptr}, {kRecord, nullptr}, {kReplay, nullptr}},
    };
    static std::vector<Item> with_tail[kTabCount];
    std::vector<Item>& v = with_tail[tab];
    if (v.empty()) {
      v = base[tab];
      v.push_back({kSave, nullptr});
      if (tab == kTabSettings) v.push_back({kTitle, nullptr});   // FASE 174
      v.push_back({kQuit, nullptr});
      if (tab == kTabSettings) v.push_back({kRestore, nullptr});  // RESTORE DEFAULTS at the very end of SETTINGS
    }
    return v;
  }
  const std::vector<Item>& Items() const { return ItemsOf(tab_); }

  static int ChoiceIndex(const AdvancedOption& option, std::string_view value) {
    for (size_t i = 0; i < option.choices.size(); ++i)
      if (option.choices[i].value == value) return int(i);
    return -1;
  }

  static bool IsAction(Kind kind) { return kind == kRecord || kind == kSave || kind == kRestore || kind == kQuit || kind == kTitle; }

  // The "*" after the name: the row only takes effect after a restart.
  static bool Restart(const Item& it) {
    switch (it.kind) {
      case kProfile:
      case kFog:
      case kIndirect:
      case kTest:
      case kReplay: return true;
      case kOption: return it.opt->restart;
      default: return false;
    }
  }

  std::string Name(const Item& it) const {
    switch (it.kind) {
      case kPadPort: return "Controller port";
      case kPadMap: return mgs_pad_remap_name(unsigned(it.idx));
      case kFpsLimit: return "FPS limit";
      case kFps: return "FPS counter";
      case kProfile: return "Profile";
      case kFog: return "Fog";
      case kIndirect: return "Indirect textures";
      case kOption: return it.opt->label;
      case kTest: return "Test battery";  // Fase 16b test battery - temporary
      case kRecord: return "Record frame (bench)";  // Fase 21 - temporary
      case kReplay: return "Replay mode";           // Fase 21 - temporary
      case kSave: return "Save and close";
      case kRestore: return "Restore defaults";
      case kTitle: return "Return to title";
      default: return "Quit game";
    }
  }

  std::string Value(const Item& it) const {
    switch (it.kind) {
      case kPadPort: return std::to_string((mgs_pad_port & 3u) + 1u);
      case kPadMap: {
        const int b = SwButtonIndex(Get(kPadKeys[it.idx]));
        return b < 0 ? Get(kPadKeys[it.idx]) : kSwButtons[b].label;
      }
      case kFpsLimit: return Get("mgs_limite_fps") == "30" ? "30" : Get("mgs_limite_fps") == "30full" ? "30 full speed" : Get("mgs_limite_fps") == "pulo" ? "Unlocked + frame skip" : "Unlocked (50-60)";
      case kFps: return YesNo(On("mgs_contador_fps"));
      case kProfile: return kProfiles[profiles_.Active()].name;
      case kFog: return YesNo(profiles_.Current(kNeblina) == "true");
      case kIndirect: return YesNo(profiles_.Current(kIndireta) == "true");
      case kOption: {
        const std::string value = Get(it.opt->cvar);
        const int sel = ChoiceIndex(*it.opt, value);
        return sel < 0 ? value : std::string(it.opt->choices[size_t(sel)].label);
      }
      case kTest:  // Fase 16b test battery - temporary
        return std::to_string(test_index_) + "/" + std::to_string(kTestPresetCount) + " " + kTestPresets[test_index_].name;
      case kRecord: return "Press A";                       // Fase 21 - temporary
      case kReplay: return kReplayModeName[replay_mode_];  // Fase 21 - temporary
      case kSave: return "";
      case kRestore: return confirm_ == kRestore ? "Press A again to confirm" : "";
      case kTitle: return confirm_ == kTitle ? "Press A again to confirm" : "";
      default: return confirm_ == kQuit ? "Press A again to quit" : "";
    }
  }

  std::string Help(const Item& it) const {
    if (saved_note_) return "Saved to the config file. Options marked * apply after a restart.";
    switch (it.kind) {
      case kPadPort:
        return "Which GameCube port the controller uses. Psycho Mantis reads your mind on port 1 and learns 2 and 3 after about 50 s each; he never learns 4. Not saved: every start uses 1.";
      case kPadMap: {
        const uint64_t def = mgs_pad_remap_default(unsigned(it.idx));
        const char* def_label = "None";
        for (const SwButton& b : kSwButtons)
          if (b.mask == def) def_label = b.label;
        return std::string("The Switch button that presses this GameCube input. Left/Right changes it at once; Save and close keeps it. "
                           "Default: ") + def_label + ". The menu chord (+ and -) always opens the menu, whatever the mapping.";
      }
      case kFpsLimit:
        return "30 shows at most 30 frames a second, each for two screen refreshes: steadier when the game drops. 30 full speed draws 1 image every 2 game steps, so the game keeps its full speed when it would drop (experimental). Unlocked shows every frame (50-60).";
      case kFps: return "Shows the FPS and the worst frame gap at the top left. Handy to test settings, turn off to play.";
      case kProfile: return std::string(kProfiles[profiles_.Active()].help) + ".";
      case kFog: return "Distance fog drawn by the game. Turn off for a little more speed, far areas look flatter.";
      case kIndirect: return "Distortion effects like water and heat haze. Turn off if they glitch or to save GPU time.";
      case kOption: return it.opt->help;
      case kTest:  // Fase 16b test battery - temporary
        return test_note_.empty() ? "Temporary test. Left/Right picks a debug preset, A applies it to the config files." : test_note_;
      case kRecord:  // Fase 21 frame bench - temporary
        return bench_note_.empty() ? "Temporary test. A records 4 consecutive game frames (FIFO, GX state, guest memory) to log/replay for replay mode."
                                   : bench_note_;
      case kReplay:  // Fase 21 frame bench - temporary
        return bench_note_.empty()
                   ? "Temporary test. Instead of the game, draws the newest recorded frames again and again and counts distinct pictures in the log."
                   : bench_note_;
      case kSave: return "Stores all options of all tabs in the active profile and in the config file, then closes. Options marked * need a restart.";
      case kTitle:
        return confirm_ == kTitle ? "Press A again to go to the title screen. Any other key cancels."
                                  : "Leaves this game and opens the title screen, to load another save. Progress since the last save is lost.";
      case kRestore:
        return confirm_ == kRestore ? "Press A again to confirm. Any other key cancels."
                                    : "Resets all profiles to factory values and selects Default. Needs a second press of A.";
      default:
        return confirm_ == kQuit ? "Press A again to quit. Any other key cancels."
                                 : "Closes the game. Progress not saved in the game is lost. Needs a second press of A.";
    }
  }

  // Hands the panel the tab names, the rows of this tab, the selected row, its help and the restart note.
  void Show() const {
    const auto& items = Items();
    PanelModel m;
    for (const char* name : kTabNames) m.tabs.emplace_back(name);
    m.tab = tab_;
    for (int t = 0; t < kTabCount; ++t) m.max_rows = std::max(m.max_rows, int(ItemsOf(t).size()));
    for (const Item& it : items) m.rows.push_back(PanelRow{Name(it), Value(it), Restart(it), IsAction(it.kind)});
    m.sel = row_;
    const Item& cur = items[size_t(row_)];
    m.help = Help(cur);
    m.note = Restart(cur) && !saved_note_;
    SetPanel(std::move(m));
  }

  void Change(const Item& it, int direction) {
    auto toggle = [&](int key) { profiles_.SetKey(key, profiles_.Current(key) == "true" ? "false" : "true"); };
    switch (it.kind) {
      case kProfile: profiles_.Select(NextIndex(profiles_.Active(), kProfileCount, direction)); break;
      case kFog: toggle(kNeblina); break;
      case kIndirect: toggle(kIndireta); break;
      case kPadMap: {
        const int cur = SwButtonIndex(Get(kPadKeys[it.idx]));
        const int next = cur < 0 ? 0 : NextIndex(cur, kSwButtonCount, direction);
        if (Set(kPadKeys[it.idx], kSwButtons[next].token))
          std::fprintf(stderr, "[menu] pad: %s <- %s\n", mgs_pad_remap_name(unsigned(it.idx)), kSwButtons[next].token);
        break;
      }
      case kFps: Set("mgs_contador_fps", Opposite(Get("mgs_contador_fps"))); break;
      case kFpsLimit: { const std::string v = Get("mgs_limite_fps");   // FASE 163: solto -> 30 -> 30full
        Set("mgs_limite_fps", v == "30" ? "30full" : v == "30full" ? "solto" : "30"); break; }   // FASE 171: frame skip (fase170) removed from the menu, rejected in the test
      case kPadPort:
        mgs_pad_port = unsigned(NextIndex(int(mgs_pad_port & 3u), 4, direction));
        std::fprintf(stderr, "[menu] controller port %u\n", mgs_pad_port + 1u);
        break;
      case kOption: {
        const AdvancedOption& o = *it.opt;
        const int current = ChoiceIndex(o, Get(o.cvar));
        const int next = current < 0 ? 0 : NextIndex(current, int(o.choices.size()), direction);
        const std::string value(o.choices[size_t(next)].value);
        if (Set(o.cvar, value)) std::fprintf(stderr, "[menu] %s=%s%s\n", o.cvar, value.c_str(), o.restart ? " (restart)" : "");
        break;
      }
      default: break;
    }
  }

  Profiles& profiles_;
  int tab_ = kTabSettings;
  int row_ = 0;
  int confirm_ = -1;
  bool saved_note_ = false;
  int test_index_ = TestPresetFromDisk();  // Fase 16b test battery - temporary
  std::string test_note_;
  int replay_mode_ = ReplayModeFromDisk();  // Fase 21 frame bench - temporary
  std::string bench_note_;
};

// ==== The pad filter (dock.h MenuHost) =========================================================================================
enum class Menu { kClosed, kQuick };
struct MenuShortcut {
  uint64_t chord;
  Menu menu;
};
// + and - together = the menu (Fase 100: the advanced settings are tabs of it now, L + R + Right is gone).
constexpr MenuShortcut kMenuShortcuts[] = {
    {HidNpadButton_Plus | HidNpadButton_Minus, Menu::kQuick},
};
constexpr uint64_t kCaptureChord = HidNpadButton_StickL | HidNpadButton_StickR;  // L3 + R3

Profiles s_profiles;
PortMenu s_quick(s_profiles);
Menu s_menu = Menu::kClosed;
uint64_t s_previous_buttons = 0;

// Fase 6b: step trace for the first 3 menu openings (last line in the file shows where a freeze happened).
std::atomic<int> s_open_n{0}, s_frame_budget{0};
void StepLog(const char* what, bool per_frame = false) {
  const int n = s_open_n.load();
  if (n < 1 || n > 3) return;
  if (per_frame && s_frame_budget.fetch_sub(1) <= 0) return;
  std::fprintf(stderr, "[menu] step: %s (opening %d)\n", what, n);
  FlushLog();
}

void CloseMenu() {
  s_menu = Menu::kClosed;
  s_release_wait.store(true);  // the B that closed it must not reach the game
  ClearPanel();
  s_pause.store(false);
  std::fprintf(stderr, "[menu] closed\n");
  FlushLog();
}

void ToggleMenu(Menu menu) {
  if (s_menu == menu) {
    s_quick.SaveAll();  // Fase 123: closing with + - saves too
    std::fprintf(stderr, "[menu] saved (closed with + -)\n");
    CloseMenu();
    return;
  }
  s_open_n.fetch_add(1);
  s_frame_budget.store(30);
  StepLog("ToggleMenu enter");
  s_menu = menu;
  s_previous_buttons = UINT64_MAX;  // the chord that opened it is not a press inside the menu
  s_release_wait.store(false);
  StepLog("Open()");
  if (menu == Menu::kQuick) s_quick.Open();
  StepLog("Open() returned");
  s_pause.store(true);
  StepLog("pause set");
  std::fprintf(stderr, "[menu] opened (%s), game paused at the next retrace\n", "menu");
  FlushLog();
}

void FilterPad(uint64_t buttons) {
  const uint64_t previous = std::exchange(s_previous_buttons, buttons);
  if ((buttons ^ previous) & (uint64_t)(HidNpadButton_Plus | HidNpadButton_Minus)) {
    std::fprintf(stderr, "[menu] +/- change buttons=0x%016llX previous=0x%016llX release_wait=%d menu=%d pause=%d\n",
                 (unsigned long long)buttons, (unsigned long long)previous, (int)s_release_wait.load(), (int)s_menu, (int)s_pause.load());
    FlushLog();
  }
  if ((buttons & kCaptureChord) == kCaptureChord && (previous & kCaptureChord) != kCaptureChord) s_capture_req.store(true);
  if (s_release_wait.load()) {
    if (buttons == 0) s_release_wait.store(false);
    return;
  }
  for (const auto& shortcut : kMenuShortcuts) {
    if ((buttons & shortcut.chord) == shortcut.chord) {
      if ((previous & shortcut.chord) != shortcut.chord) {  // edge only
        std::fprintf(stderr, "[menu] chord + - detected\n");
        FlushLog();
        ToggleMenu(shortcut.menu);
      }
      return;
    }
  }
  if (s_menu == Menu::kClosed) return;
  constexpr uint64_t controls = HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right |
                                HidNpadButton_A | HidNpadButton_B | HidNpadButton_L | HidNpadButton_R | HidNpadButton_Plus;
  const uint64_t pressed = (buttons & ~previous) & controls;
  if ((pressed & HidNpadButton_Plus) && !(buttons & HidNpadButton_Minus)) {
    s_quick.SaveAll();  // Fase 123: + alone saves and closes (modelo-menu-port)
    std::fprintf(stderr, "[menu] saved (closed with +)\n");
    CloseMenu();
  } else if (pressed & HidNpadButton_B) {
    CloseMenu();
  } else if (pressed) {
    if (!s_quick.Press(pressed)) CloseMenu();
  }
}

// Fase 123: the clock rows to clock_nx.cpp (live; also once at start).
void ApplyClock() {
  mgs_clock_config(std::atoi(Get("mgs_cpu_boost").c_str()), std::atoi(Get("mgs_gpu_boost").c_str()), On("mgs_gpu_boost_oficial") ? 1 : 0,
                   On("mgs_boost_ram1600") ? 1 : 0);
}

void ApplyLive(std::string_view name) {
  if (name == "vsync") mgs_gpu_menu_vsync(On("vsync") ? 1 : 0);
  if (name == "audio_mute") s_mute.store(On("audio_mute"));
  if (name == "mgs_cpu_boost" || name == "mgs_gpu_boost" || name == "mgs_gpu_boost_oficial" || name == "mgs_boost_ram1600")
    ApplyClock();  // Fase 123
  if (name == "mgs_ampliador" || name == "mgs_nitidez")   // Fase 120
    mgs_gpu_set_upscaler(std::atoi(Get("mgs_ampliador").c_str()), std::atoi(Get("mgs_nitidez").c_str()));
  if (name.starts_with("mgs_giroscopio")) mgs_gyro_set(Get("mgs_giroscopio") == "aim", std::atoi(Get("mgs_giroscopio_sens").c_str()), Get("mgs_giroscopio_inv_x") == "true", Get("mgs_giroscopio_inv_y") == "true");   // FASE 187
  if (name == "mgs_formato_imagem") mgs_gpu_set_image_shape(Get("mgs_formato_imagem") == "4x3" ? 1 : 0);   // FASE 194
  if (name == "mgs_camera_lenta") mgs_slow_motion_set(Get("mgs_camera_lenta") != "false");   // FASE 174
  if (name == "mgs_reflexos") mgs_reflection_mode_set(ReflectionMode());   // FASE 152
  if (name == "mgs_janela_video") mgs_codec_window_mode_set(MiniVideoMode());   // FASE 137
  if (name == "mgs_limite_fps") { mgs_present_set_user_cap(Get("mgs_limite_fps") == "30" ? 30u : 0u); mgs_logic2x_mode_set(Get("mgs_limite_fps") == "30full" ? 1 : Get("mgs_limite_fps") == "pulo" ? 2 : 0); }
  for (unsigned i = 0; i < kPadKeyCount; ++i)  // Fase 117: the button mapping is live
    if (name == kPadKeys[i]) ApplyPad(i);
  if (name == "mgs_contador_fps" || name == "mgs_detalhes_desempenho") {
    s_hud_on.store(On("mgs_contador_fps") || On("mgs_detalhes_desempenho"));
    ++s_hud_version;
  }
}

// ==== Painting (presentador.cpp: GlifoMenu / PintarLineaMenu / the FPS counter) ================================================
const uint8_t* GlifoContador(char c) {
  static const uint8_t kDigitos[10][7] = {
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
      {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E},
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}};
  static const uint8_t kPunto[7] = {0, 0, 0, 0, 0, 0x0C, 0x0C};
  static const uint8_t kF[7] = {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10};
  static const uint8_t kP[7] = {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
  static const uint8_t kS[7] = {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E};
  static const uint8_t kR[7] = {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11};
  static const uint8_t kM[7] = {0, 0, 0x1A, 0x15, 0x15, 0x11, 0x11};
  static const uint8_t kSMinuscula[7] = {0, 0, 0x0E, 0x10, 0x0E, 0x01, 0x1E};
  static const uint8_t kEspacio[7] = {};
  if (c >= '0' && c <= '9') return kDigitos[c - '0'];
  switch (c) {
    case '.': return kPunto;
    case 'F': return kF;
    case 'P': return kP;
    case 'S': return kS;
    case 'R': return kR;
    case 'm': return kM;
    case 's': return kSMinuscula;
    default: return kEspacio;
  }
}

const uint8_t* GlifoMenu(char c) {
  static const uint8_t kLetras[26][7] = {
      {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
      {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},
      {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
      {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
      {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
      {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
      {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
      {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
      {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
      {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
      {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
      {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
      {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}};
  static const uint8_t kMayor[7] = {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08};
  static const uint8_t kDosPuntos[7] = {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0};
  static const uint8_t kBarra[7] = {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10};
  static const uint8_t kAbre[7] = {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02};
  static const uint8_t kCierra[7] = {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08};
  static const uint8_t kGuion[7] = {0, 0, 0, 0x1F, 0, 0, 0};
  static const uint8_t kMas[7] = {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0};
  static const uint8_t kExclamacion[7] = {0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04};
  static const uint8_t kComa[7] = {0, 0, 0, 0, 0x0C, 0x04, 0x08};
  static const uint8_t kPor[7] = {0, 0, 0x11, 0x0A, 0x04, 0x0A, 0x11};
  static const uint8_t kPorcentaje[7] = {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03};
  static const uint8_t kApostrofo[7] = {0x04, 0x04, 0x08, 0, 0, 0, 0};
  static const uint8_t kIgual[7] = {0, 0, 0x1F, 0, 0x1F, 0, 0};
  if (c >= 'a' && c <= 'z' && c != 'x') c = char(c - 'a' + 'A');
  if (c >= 'A' && c <= 'Z') return kLetras[c - 'A'];
  switch (c) {
    case '%': return kPorcentaje;
    case '\'': return kApostrofo;
    case '=': return kIgual;
    case '>': return kMayor;
    case ':': return kDosPuntos;
    case '/': return kBarra;
    case '(': return kAbre;
    case ')': return kCierra;
    case '-': return kGuion;
    case '+': return kMas;
    case '!': return kExclamacion;
    case ',': return kComa;
    case 'x': return kPor;
    default: return GlifoContador(c);
  }
}

constexpr uint32_t kMenuBlanco = 0xFFFFFFFFu;
constexpr uint32_t kNegro = 0xFF000000u;

struct Lienzo {
  std::vector<uint32_t> px;
  unsigned w = 0, h = 0;
  void Reset(unsigned width, unsigned height, uint32_t fill) {
    w = width;
    h = height;
    px.assign(size_t(w) * h, fill);
  }
  void Rect(unsigned x, unsigned y, unsigned rw, unsigned rh, uint32_t color) {
    for (unsigned py = y; py < y + rh && py < h; ++py)
      for (unsigned pxx = x; pxx < x + rw && pxx < w; ++pxx) px[size_t(py) * w + pxx] = color;
  }
  // A 5x7 glyph whose top left is (x, y), `dot` pixels per dot.
  void Glyph(const uint8_t* glifo, unsigned x, unsigned y, unsigned dot, uint32_t color) {
    for (unsigned fila = 0; fila < 7; ++fila)
      for (unsigned columna = 0; columna < 5; ++columna) {
        if (!((glifo[fila] >> (4 - columna)) & 1)) continue;
        for (unsigned dy = 0; dy < dot; ++dy) {
          const unsigned py = y + fila * dot + dy;
          if (py >= h) continue;
          for (unsigned dx = 0; dx < dot; ++dx) {
            const unsigned pxx = x + columna * dot + dx;
            if (pxx < w) px[size_t(py) * w + pxx] = color;
          }
        }
      }
  }
};

Lienzo s_counter, s_details;
std::vector<uint32_t> s_box_px;   // Fase 117: the panel, 0xAARRGGBB
unsigned s_box_w = 0, s_box_h = 0, s_box_screen_w = 0, s_box_screen_h = 0;
uint64_t s_box_built = 0, s_box_gen = 0, s_hud_built = 0, s_hud_gen = 0;
Lienzo s_notice;
uint64_t s_notice_gen = 0;
std::string s_notice_text_built;

// ---- Fase 117: the menu panel (Lost Planet 3 look, modelo-menu-port 1.1), drawn on the CPU by mgs_painel at the screen size. --------
// Layout and colours of gears2-nx's gow2_menu.cpp (Dibujar): tab bar with L / R boxes (active tab on green), the rows (name left,
// value centred; the selected row has a green bar, a dark green background, < > arrows and a green value), a help line, the restart
// note, the footer at the right, a rounded green frame over an 80 % black background. Rebuilt only when the panel changes.
namespace painel = mgs::painel;
constexpr painel::Color kPBlack{0.012f, 0.020f, 0.014f, 1.0f};
constexpr painel::Color kPText{0.88f, 1.0f, 0.90f, 1.0f};
constexpr painel::Color kPTextDim{0.50f, 0.66f, 0.54f, 1.0f};
constexpr painel::Color kPAccent{0.200f, 0.930f, 0.420f, 1.0f};
constexpr painel::Color kPDim{0.090f, 0.420f, 0.190f, 1.0f};
constexpr painel::Color kPDark{0.050f, 0.230f, 0.105f, 1.0f};
constexpr float kPOpacity = 0.80f;  // the black background

painel::Color WithAlpha(painel::Color c, float a) {
  c.a = a;
  return c;
}

// Words wrapped to `width` pixels.
std::vector<std::string> WrapText(std::string_view text, float px, float width) {
  std::vector<std::string> lines;
  std::string line;
  size_t i = 0;
  while (i < text.size()) {
    const size_t space = text.find(' ', i);
    const std::string word(text.substr(i, space == std::string_view::npos ? std::string_view::npos : space - i));
    i = space == std::string_view::npos ? text.size() : space + 1;
    const std::string test = line.empty() ? word : line + " " + word;
    if (!line.empty() && painel::AnchoTexto(test, px) > width) {
      lines.push_back(std::move(line));
      line = word;
    } else {
      line = test;
    }
  }
  if (!line.empty()) lines.push_back(std::move(line));
  return lines;
}

// Text cut to `width` pixels with "..." when it does not fit.
std::string CutText(const std::string& text, float px, float width) {
  if (painel::AnchoTexto(text, px) <= width) return text;
  std::string s = text;
  while (!s.empty()) {
    s.pop_back();
    if (painel::AnchoTexto(s + "...", px) <= width) return s + "...";
  }
  return {};
}

void BuildBox(unsigned W, unsigned H) {
  const PanelModel& m = s_panel;
  if (!painel::FuenteLista()) std::fprintf(stderr, "[menu] no font: the menu has no text\n");
  const float s = float(H) / 720.0f;
  const float font = std::round(22.0f * s), small = std::round(18.0f * s);
  const float padx = 22.0f * s, pady = 12.0f * s;
  const float win_w = std::floor(float(W) * 0.88f);
  const float cw = win_w - 2.0f * padx;
  const float row_h = font * 1.75f;
  const float tabs_h = font * 2.4f + 6.0f * s;
  const float line_h = small * 1.3f;
  const float help_h = line_h * 3.0f + small * 0.3f;  // room for 3 wrapped help lines: the window keeps its size
  const float footer = font * 0.55f + help_h + line_h * 2.0f;
  const float room = float(H) * 0.92f - 2.0f * pady - tabs_h - footer;
  const int fit = std::max(1, int(std::floor(room / row_h)));
  const int visible = std::max(1, std::min(m.max_rows, fit));
  const float list_h = float(visible) * row_h;
  const float win_h = std::floor(2.0f * pady + tabs_h + list_h + footer + 2.0f);

  painel::Lienzo l{uint32_t(win_w), uint32_t(win_h)};
  l.Caja(0, 0, win_w, win_h, WithAlpha(kPBlack, kPOpacity), 10.0f * s);
  l.Borde(0, 0, win_w, win_h, kPAccent, 2.0f * s, 10.0f * s);
  const float ox = padx, oy = pady;

  // ---- The tabs: L and R at the ends, the names between them split by bars, the thick line under them ----
  {
    const float th = font * 1.9f;
    const float hint_w = font * 1.6f;
    auto hint = [&](float x, const char* t) {
      l.Borde(x, oy + th * 0.14f, hint_w, th * 0.72f, kPDim, 2.0f * s, 5.0f * s);
      l.Texto(x + (hint_w - painel::AnchoTexto(t, font)) * 0.5f, oy + (th - font) * 0.5f, t, font, kPTextDim);
    };
    hint(ox, "L");
    hint(ox + cw - hint_w, "R");
    const float sep = font * 1.1f, tpad = font * 0.45f;
    float total = 0;
    for (size_t i = 0; i < m.tabs.size(); ++i) total += painel::AnchoTexto(m.tabs[i], font) + (i ? sep : 0.0f);
    const float gap = cw - 2.0f * (hint_w + font * 0.6f);
    float x = ox + hint_w + font * 0.6f + std::max(0.0f, (gap - total) * 0.5f);
    for (size_t i = 0; i < m.tabs.size(); ++i) {
      if (i) {
        l.Caja(x + sep * 0.5f - 1.0f * s, oy + th * 0.22f, 2.0f * s, th * 0.56f, kPDim);
        x += sep;
      }
      const float tw = painel::AnchoTexto(m.tabs[i], font);
      const bool active = int(i) == m.tab;
      if (active) l.Caja(x - tpad, oy + th * 0.1f, tw + 2.0f * tpad, th * 0.8f, kPAccent, 6.0f * s);
      l.Texto(x, oy + (th - font) * 0.5f, m.tabs[i], font, active ? kPBlack : kPText);
      x += tw;
    }
    l.Caja(ox - 4.0f * s, oy + th + 2.0f * s, cw + 8.0f * s, 4.0f * s, kPAccent);
  }
  const float list_y = oy + tabs_h;
  const float rpad = font * 0.7f;

  // ---- The rows: whole ones, the selected one in the middle where the list allows ----
  {
    const int count = int(m.rows.size());
    const int first = std::clamp(m.sel - visible / 2, 0, std::max(0, count - visible));
    const float value_x = cw * 0.52f, value_w = cw - value_x - rpad, arrow_w = font * 1.6f;
    for (int i = first; i < count && i < first + visible; ++i) {
      const PanelRow& r = m.rows[size_t(i)];
      const bool sel = i == m.sel;
      const float y = list_y + float(i - first) * row_h;
      if (sel) {
        l.Caja(ox, y + 2.0f * s, cw, row_h - 4.0f * s, kPDark, 6.0f * s);
        l.Caja(ox, y + 2.0f * s, 5.0f * s, row_h - 4.0f * s, kPAccent, 2.0f * s);
      } else {
        l.Caja(ox + rpad, y + row_h - 1.0f * s, cw - 2.0f * rpad, 1.0f * s, WithAlpha(kPDim, 0.35f));
      }
      const float ty = y + (row_h - font) * 0.5f;
      const float name_w = l.Texto(ox + rpad * 1.6f, ty, r.name, font, sel ? kPText : kPTextDim);
      if (r.restart) l.Texto(ox + rpad * 1.6f + name_w + font * 0.15f, ty, "*", font, kPAccent);
      const std::string value = CutText(r.value, font, value_w - 2.0f * arrow_w);
      const float vw = painel::AnchoTexto(value, font);
      l.Texto(ox + value_x + (value_w - vw) * 0.5f, ty, value, font, sel ? kPAccent : kPText);
      if (sel && !r.action) {
        const float cy = y + row_h * 0.5f, h = font * 0.32f;
        const float lx = ox + value_x + arrow_w * 0.35f, rx = ox + value_x + value_w - arrow_w * 0.35f;
        l.Triangulo(lx, cy, lx + h * 1.3f, cy - h, lx + h * 1.3f, cy + h, kPAccent);
        l.Triangulo(rx, cy, rx - h * 1.3f, cy + h, rx - h * 1.3f, cy - h, kPAccent);
      }
    }
  }

  // ---- The footer: the selected row's help, the * note and the codec frequency, the buttons at the right ----
  {
    const float fy = oy + tabs_h + list_h;  // top of the footer block
    l.Caja(ox - 4.0f * s, fy + font * 0.2f - 1.0f * s, cw + 8.0f * s, 2.0f * s, kPDim);
    float y = fy + font * 0.45f;
    const std::vector<std::string> help = WrapText(m.help, small, cw - font * 0.6f);
    for (size_t i = 0; i < help.size() && i < 3; ++i) {
      l.Texto(ox + font * 0.3f, y, i == 2 && help.size() > 3 ? CutText(help[i] + " " + help[3], small, cw - font * 0.6f) : help[i], small,
              kPTextDim);
      y += line_h;
    }
    const float note_y = fy + font * 0.55f + help_h;
    if (m.note) l.Texto(ox + font * 0.3f, note_y, "* Must restart the game to change these settings", small, kPAccent);
    const char* meryl = "Meryl codec: 140.15";  // the frequency the player needs, always on screen
    l.Texto(ox + cw - painel::AnchoTexto(meryl, small) - font * 0.3f, note_y, meryl, small, kPAccent);
    const char* keys = "Up/Down: choose   Left/Right: change   L/R: tabs   +: save and close   B: close";
    l.Texto(ox + cw - painel::AnchoTexto(keys, small) - font * 0.3f, note_y + line_h, keys, small, kPTextDim);
  }

  l.Argb(s_box_px);
  s_box_w = unsigned(win_w);
  s_box_h = unsigned(win_h);
}

void BuildHud() {
  s_counter.Reset(kContadorCaracteres * 6 * kContadorEscala, 9 * kContadorEscala, kNegro);
  for (uint32_t i = 0; i < kContadorCaracteres && i < s_counter_text.size(); ++i)
    s_counter.Glyph(GlifoContador(s_counter_text[i]), i * 6 * kContadorEscala, kContadorEscala, kContadorEscala, kMenuBlanco);
  constexpr unsigned kDot = 2;
  s_details.Reset((kMenuColumnas * 6 + 2) * kDot, (kDetalleLineas * 9 + 2) * kDot, kNegro);
  for (uint32_t n = 0; n < kDetalleLineas; ++n)
    for (uint32_t i = 0; i < kMenuColumnas && i < s_detail[n].size(); ++i)
      if (s_detail[n][i] != ' ') s_details.Glyph(GlifoMenu(s_detail[n][i]), (i * 6 + 1) * kDot, (n * 9 + 2) * kDot, kDot, kMenuBlanco);
}

// Fase 21d: what the notice says now ("" = none). Events that wait for another event stay up; the others last 3 s.
std::string NoticeText(uint64_t st, bool* active) {
  const unsigned kind = unsigned(st & 0xFF), value = unsigned((st >> 8) & 0xFFFFFF);
  bool timed = true;
  std::string text;
  switch (kind) {
    case 1: text = "CAPTURING..."; timed = false; break;
    case 2: text = value ? "CAPTURE FAILED" : "CAPTURE SAVED"; break;
    case 3: text = "CAPTURE FAILED"; break;
    case 4: text = "RECORDING FRAME..."; timed = false; break;
    case 5: text = "RECORDING SAVED (" + std::to_string(value) + (value == 1 ? " FRAME)" : " FRAMES)"); break;
    case 6: text = "RECORDING FAILED"; break;
    default: break;
  }
  if (!text.empty() && NowNs() >= s_notice_until_ns.load()) text.clear();  // open-ended notices also expire (120 s), so none can stay forever
  *active = !text.empty();
  return text;
}
bool NoticeActive() {
  bool a = false;
  (void)NoticeText(s_notice_state.load(), &a);
  return a;
}

uint64_t Token() {
  uint64_t t = 0;
  if (NoticeActive()) t ^= ((s_notice_state.load() >> 32) << 48) | 4u;
  if (s_box_on.load()) t ^= (s_box_version << 1) | 1u;
  if (s_hud_on.load()) t ^= (s_hud_version << 33) | 2u;
  return t;
}

// ==== FPS counter and performance numbers ======================================================================================
std::mutex s_stat_mu;
std::array<uint64_t, 256> s_present_ns{};
size_t s_present_count = 0;

void NotePresent() {
  mgs_clock_note_present();
  mgs_update_note_present();   // FASE 198: every presented image, with or without the overlay (the FPS counter is one)
  const uint64_t now = NowNs();
  s_last_game_present_ns.store(now);
  std::lock_guard<std::mutex> g(s_stat_mu);
  s_present_ns[s_present_count++ % s_present_ns.size()] = now;
}

// FPS over the last second, worst gap over the last half second (the B3 counter's definition).
void CounterNumbers(uint64_t now, double* fps, double* gap_ms) {
  std::lock_guard<std::mutex> g(s_stat_mu);
  const size_t n = std::min(s_present_count, s_present_ns.size());
  unsigned in_second = 0;
  uint64_t worst = 0, newest = 0;
  for (size_t k = 0; k < n; ++k) {
    const uint64_t t = s_present_ns[(s_present_count - 1 - k) % s_present_ns.size()];
    if (now - t > 1000 * kMs) break;
    ++in_second;
    if (newest && now - t <= 500 * kMs) worst = std::max(worst, newest - t);
    newest = t;
  }
  *fps = in_second;
  *gap_ms = double(worst) / 1e6;
}

struct PerfSample {
  uint64_t t = 0, gx = 0, wait = 0, present = 0, sub = 0, fen = 0, nfen = 0, ring = 0, vi = 0, draws = 0, tris = 0;
};
PerfSample s_perf_prev;
std::string s_perf_line[kDetalleLineas];

// The [prof] split of host/main.c, over a 1 s window: guest-code, gx-cpu, wait, gpu-submit, gpu-readback, present, VI, draws.
void UpdatePerf(uint64_t now) {
  PerfSample s;
  uint64_t nsub = 0, uploads = 0, hits = 0, live = 0, peak = 0, passes = 0, submits = 0;
  s.t = now;
  s.gx = mgs_prof_ns[MGS_PROF_GX];
  s.wait = mgs_prof_ns[MGS_PROF_WAIT];
  s.present = mgs_prof_ns[MGS_PROF_PRESENT];
  mgs_gpu_timing(&s.sub, &nsub, &s.fen, &s.nfen);
  mgs_gpu_batch_stats(&s.tris, &s.draws, &uploads, &hits);
  s.ring = mgs_gpu_ring_wait_ns();
  s.vi = mgs_mmio_field_count(mgs_host_mmio());
  mgs_gpu_mem_stats(&live, &peak, &passes, &submits);
  const PerfSample p = std::exchange(s_perf_prev, s);
  if (!p.t) return;
  const uint64_t wall = s.t - p.t;
  const uint64_t gx = s.gx - p.gx, wt = s.wait - p.wait, pr = s.present - p.present;
  const uint64_t gpu = (s.sub - p.sub) + (s.fen - p.fen) + (s.ring - p.ring);
  const uint64_t gxcpu = gx > gpu ? gx - gpu : 0;
  const uint64_t code = wall > gx + wt ? wall - gx - wt : 0;
  const double k = wall ? 1e9 / double(wall) : 0.0;  // per second
  auto ms = [&](uint64_t ns) { return (unsigned long long)(double(ns) * k / 1e6); };
  char line[96];
  std::snprintf(line, sizeof line, "GAME %lluMS  GX-CPU %lluMS  WAIT %lluMS", ms(code), ms(gxcpu), ms(wt));
  s_perf_line[0] = line;
  std::snprintf(line, sizeof line, "SUBMIT %lluMS  READBACK %lluMS/%llu  PRESENT %lluMS", ms(s.sub - p.sub), ms(s.fen - p.fen),
                (unsigned long long)(s.nfen - p.nfen), ms(pr));
  s_perf_line[1] = line;
  std::snprintf(line, sizeof line, "VI %llu  DRAWS %llu  TRIS %llu  MEM %lluMB", (unsigned long long)(s.vi - p.vi),
                (unsigned long long)(s.draws - p.draws), (unsigned long long)(s.tris - p.tris), (unsigned long long)(live >> 10));
  s_perf_line[2] = line;
}

// ==== L3 + R3 capture ===========================================================================================================
// Fase 20: the whole file is built in memory and handed over with ONE unbuffered write (it used to be a write per row
// through stdio, about 450 small SD writes a picture, and a game closed meanwhile left it cut). False when it could not
// be written whole.
bool WritePpm(const char* path, const uint32_t* argb, unsigned w, unsigned h, unsigned stride) {
  if (!argb || !w || !h) return false;
  char head[40];
  const int hn = std::snprintf(head, sizeof head, "P6\n%u %u\n255\n", w, h);
  if (hn <= 0) return false;
  std::vector<uint8_t> out(size_t(hn) + size_t(w) * h * 3);
  std::memcpy(out.data(), head, size_t(hn));
  uint8_t* o = out.data() + hn;
  for (unsigned y = 0; y < h; ++y) {
    const uint32_t* row = argb + size_t(y) * stride;
    for (unsigned x = 0; x < w; ++x) {
      const uint32_t c = row[x];
      *o++ = uint8_t(c >> 16);
      *o++ = uint8_t(c >> 8);
      *o++ = uint8_t(c);
    }
  }
  FILE* f = std::fopen(path, "wb");
  if (!f) return false;
  std::setvbuf(f, nullptr, _IOFBF, out.size());  // one write() for the whole image
  const bool whole = std::fwrite(out.data(), 1, out.size(), f) == out.size();
  return std::fclose(f) == 0 && whole;
}

// Fase 8: the capture in progress (set by Capture() on the presenter, finished by FinishCapture() on the watchdog thread).
struct CaptureState {
  std::string stamp, base, image;
  bool burst = false, last_gpu = false;
  double fps = 0, gap = 0;
  unsigned pc = 0, last_dest = 0;
  int ab_phase = 0;
  std::vector<std::string> perf, settings;
  uint64_t deadline_ns = 0;
  // Fase 17: the main picture, written by FinishCapture (the SD write held the presenter ~2.7 s, so the burst's
  // presented pictures came long after the capture, and in game none arrived before the deadline).
  std::vector<uint32_t> main_px;
  unsigned main_w = 0, main_h = 0;
};
CaptureState s_cap;
std::atomic<bool> s_cap_pending{false};
bool s_ab_on = false;   // config/ab_flicker, read once at Init

void Capture() {
  if (!On("mgs_diagnostico")) {
    std::fprintf(stderr, "[menu] L3 + R3 capture ignored: it is off in the settings\n");
    return;
  }
  if (s_cap_pending.load(std::memory_order_acquire)) {
    std::fprintf(stderr, "[menu] L3 + R3 capture ignored: the previous one is still being written\n");
    return;
  }
  (void)mkdir(kSwitchDir, 0777);
  (void)mkdir(kGameDir, 0777);
  (void)mkdir(kLogDir, 0777);
  (void)mkdir(kCaptureDir, 0777);
  char stamp[32] = "unknown";
  const std::time_t now_time = std::time(nullptr);
  if (const std::tm* tm = std::localtime(&now_time)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", tm);
  char base[128];
  std::snprintf(base, sizeof base, "%s/capture-%s", kCaptureDir, stamp);
  std::string image = "none";
  const bool burst = s_last_gpu.load();
  if (burst) mgs_gpu_capture_arm();   // Fase 7b: ring slots now, next 8 presented textures as they go by
  unsigned main_w = 0, main_h = 0;
  std::vector<uint32_t> pixels(1024u * 1024u);
  {
    const char* from = nullptr;
    if (s_last_gpu.load() && mgs_gpu_menu_read_xfb(s_last_dest.load(), pixels.data(), unsigned(pixels.size()), &main_w, &main_h)) {
      from = "gpu frame";
    } else if (uint32_t* fb = mgs_video_framebuffer()) {
      main_w = MGS_XFB_WIDTH;
      main_h = MGS_XFB_HEIGHT;
      std::memcpy(pixels.data(), fb, size_t(main_w) * main_h * 4);
      from = "cpu framebuffer";
    }
    if (from) {
      // Fase 17: written later by FinishCapture, off the presenter.
      image = std::string(base) + ".ppm (" + from + ")";
      pixels.resize(size_t(main_w) * main_h);
    } else {
      main_w = main_h = 0;
      pixels.clear();
    }
  }
  // Fase 8: no waiting here (this runs on the presenter, which is the thread that presents the burst frames). The ring-slot
  // readbacks and the main image are done; everything else is left to FinishCapture(), run by the watchdog thread once the 8
  // presented textures have been collected by mgs_gpu_present_xfb, or after 3 s with what arrived.
  double fps = 0, gap = 0;
  CounterNumbers(NowNs(), &fps, &gap);
  {
    std::lock_guard<std::mutex> g(s_mu);   // the tick released it before calling us; the settings snapshot wants it
    s_cap.stamp = stamp;
    s_cap.base = base;
    s_cap.image = image;
    s_cap.burst = burst;
    s_cap.fps = fps;
    s_cap.gap = gap;
    s_cap.pc = (unsigned)mgs_module_last_pc;
    s_cap.last_gpu = s_last_gpu.load();
    s_cap.last_dest = (unsigned)s_last_dest.load();
    s_cap.perf.clear();
    for (const auto& line : s_perf_line) s_cap.perf.push_back(line);
    s_cap.settings.clear();
    for (const auto& s : Settings()) s_cap.settings.push_back(std::string(s.name) + " = " + s.value);
    s_cap.ab_phase = mgs_ab_phase;
    s_cap.deadline_ns = NowNs() + 5000 * kMs;   // Fase 17: 5 s (was 3)
    s_cap.main_px = std::move(pixels);
    s_cap.main_w = main_w;
    s_cap.main_h = main_h;
  }
  s_cap_pending.store(true, std::memory_order_release);
  mgs_menu_notice(1, 0);   // Fase 21d (the burst textures are read from the game's own textures, never from the composed screen)
  std::fprintf(stderr, "[menu] capture armed: %s (image %s), the burst is written when 8 textures arrived or after 5 s\n", base, image.c_str());
  FlushLog();
}

// Runs on the watchdog thread (never on the presenter / guest): writes the burst PPMs and the .txt.
void FinishCapture() {
  if (!s_cap_pending.load(std::memory_order_acquire)) return;
  const bool timeout = NowNs() >= s_cap.deadline_ns;
  if (s_cap.burst && mgs_gpu_capture_pending() > 0 && !timeout) return;
  const int missing = s_cap.burst ? mgs_gpu_capture_pending() : 0;
  if (s_cap.burst) mgs_gpu_capture_close();
  // Fase 20: the .txt FIRST (it is small and names every picture), then the pictures, the small ones before the big
  // ones, each with one write (WritePpm), then a closing line appended to the .txt. A game closed while this runs
  // leaves the text and every picture already written whole; the missing closing line says the set is incomplete.
  struct BurstItem { const uint32_t* px; unsigned w, h; std::string path; };
  std::vector<BurstItem> items;
  std::string burst_text;
  if (s_cap.burst) {
    for (unsigned i = 0;; ++i) {
      const uint32_t* px = nullptr; unsigned w = 0, h = 0; uint64_t serial = 0; uint32_t dest = 0; int kind = 0;
      const char* tag = "";
      if (!mgs_gpu_capture_get(i, &px, &w, &h, &serial, &dest, &kind, &tag)) break;
      char path[160], line[300];
      std::snprintf(path, sizeof path, "%s-%s.ppm", s_cap.base.c_str(), tag);
      items.push_back(BurstItem{px, w, h, path});
      std::snprintf(line, sizeof line, "burst %s: %ux%u serial=%llu dest=0x%08X kind=%s file=%s\n", tag, w, h,
                    (unsigned long long)serial, (unsigned)dest,
                    kind == 1 ? "new" : kind == 2 ? "repeat" : kind == 3 ? "backwards" : kind == 4 ? "presented-via-hud" : "ring", path);
      burst_text += line;
    }
    if (missing > 0) burst_text += "burst: only " + std::to_string(8 - missing) + " of 8 presented textures arrived within 5 s\n";
  }
  const bool has_main = s_cap.main_w && s_cap.main_h && !s_cap.main_px.empty();
  {   // Fase 20: the [holes] detector's numbers (gpu_deko.cpp), so a capture carries them too
    unsigned last = 0, max_all = 0; uint64_t bad = 0; uint32_t dest = 0; int attribs = 0;
    const uint64_t samples = mgs_gpu_holes_stats(&last, &max_all, &bad, &dest, &attribs);
    char line[300];
    std::snprintf(line, sizeof line, "vertex input: %s\nholes: samples=%llu last=%u max=%u samples-with-holes=%llu dest=0x%08X "
                  "(non-black pixels of the constant-black EFB copy; 0 expected)\n", attribs ? "attributes" : "pulling",
                  (unsigned long long)samples, last, max_all, (unsigned long long)bad, (unsigned)dest);
    burst_text += line;
  }
  burst_text += "pictures: " + std::to_string(items.size() + (has_main ? 1u : 0u)) +
                " are written after this file; without a final \"capture complete\" line the set is incomplete\n";
  const std::string text_path = s_cap.base + ".txt";
  if (FILE* f = std::fopen(text_path.c_str(), "w")) {
    std::fprintf(f, "MGS: The Twin Snakes Switch port - L3 + R3 capture %s\n", s_cap.stamp.c_str());
    std::fprintf(f, "image: %s\n", s_cap.image.c_str());
    std::fprintf(f, "guest pc: 0x%08X\n", s_cap.pc);
    std::fprintf(f, "fps: %.1f  worst gap: %.1f ms\n", s_cap.fps, s_cap.gap);
    std::fprintf(f, "ab phase: %d (%s)  config/ab_flicker: %s\n", s_cap.ab_phase, mgs_ab_phase_name(s_cap.ab_phase), s_ab_on ? "on" : "off");
    for (const auto& line : s_cap.perf) std::fprintf(f, "perf: %s\n", line.c_str());
    std::fprintf(f, "last frame: %s xfb=0x%08X\n", s_cap.last_gpu ? "gpu" : "cpu", s_cap.last_dest);
    std::fputs(burst_text.c_str(), f);
    for (const auto& s : s_cap.settings) std::fprintf(f, "setting %s\n", s.c_str());
    std::fclose(f);
  }
  std::fprintf(stderr, "[menu] capture text written: %s.txt; writing %zu pictures\n", s_cap.base.c_str(),
               items.size() + (has_main ? 1u : 0u));
  FlushLog();
  unsigned written = 0, failed = 0;
  for (int pass = 0; pass < 2; ++pass)   // the 64x64 copy dumps first, then the frames
    for (const auto& it : items) {
      const bool small = uint64_t(it.w) * it.h <= 256u * 256u;
      if (small != (pass == 0)) continue;
      if (WritePpm(it.path.c_str(), it.px, it.w, it.h, it.w)) ++written; else ++failed;
    }
  if (has_main) {   // Fase 17: the main picture, off the presenter
    if (WritePpm((s_cap.base + ".ppm").c_str(), s_cap.main_px.data(), s_cap.main_w, s_cap.main_h, s_cap.main_w)) ++written; else ++failed;
  }
  std::vector<uint32_t>().swap(s_cap.main_px);
  if (FILE* f = std::fopen(text_path.c_str(), "a")) {
    std::fprintf(f, "capture complete: %u pictures written, %u failed\n", written, failed);
    std::fclose(f);
  }
  std::fprintf(stderr, "[menu] capture written: %s.txt, image %s (%u pictures, %u failed)\n", s_cap.base.c_str(),
               s_cap.image.c_str(), written, failed);
  FlushLog();
  mgs_menu_notice(2, int(failed));   // Fase 21d
  s_cap_pending.store(false, std::memory_order_release);
}

// ==== Fase 8: watchdog thread ======================================================================================================
// One low-priority thread (any core) that never takes a lock it could wait on for long:
//   - while a menu is open (s_pause) it logs every 2 s where the presenter, the guest thread and the GX worker last said they were
//     (MGS_STEP in main.c / display.c / video_nx.c / gpu_deko.cpp), whether s_mu and the GPU s_lock are held right now (try_lock
//     only), and flushes the log, so a hang names its own place;
//   - it finishes the L3 + R3 burst capture (FinishCapture) so nothing waits on the presenter's own thread;
//   - with config/ab_flicker it steps the A/B phase every 20 s ("[ab] phase N: name").
Thread s_wd_thread;
std::atomic<bool> s_wd_stop{false};

void LogSteps() {
  static const char* const names[MGS_SLOT_N] = {"presenter", "guest", "gx-worker", "other"};
  const uint64_t now = NowNs();
  char line[1000];
  size_t n = 0;
  line[0] = 0;
  for (int i = 0; i < MGS_SLOT_N; ++i) {
    const char* what = mgs_step_what[i];
    const uint64_t t = armTicksToNs(mgs_step_tick[i]);
    const unsigned long long age = (what && t && now >= t) ? (unsigned long long)((now - t) / kMs) : 0ull;
    if (n + 160 < sizeof line)
      n += size_t(std::snprintf(line + n, sizeof line - n, " %s=\"%s\"(%llu ms ago)", names[i], what ? what : "-", age));
  }
  bool mu_free = false;
  if (s_mu.try_lock()) { mu_free = true; s_mu.unlock(); }
  const uint64_t tk = s_last_tick_ns.load();
  std::fprintf(stderr, "[wd] menu open: parked=%d tick-ms-ago=%llu menu-lock=%s gpu-lock=%s |%s\n", (int)s_parked.load(),
               tk ? (unsigned long long)((now - tk) / kMs) : 0ull, mu_free ? "free" : "HELD", mgs_gpu_lock_busy() ? "HELD" : "free", line);
  FlushLog();
}

void WatchdogMain(void*) {
  const uint64_t t0 = NowNs();
  uint64_t last_log = 0;
  if (s_ab_on) {
    mgs_ab_phase = 0;
    std::fprintf(stderr, "[ab] config/ab_flicker is on: 20 s per phase, 0 control / 1 hle-math-off / 2 tev-spec-off / 3 texture-memo-off, looping\n");
    std::fprintf(stderr, "[ab] phase 0: %s\n", mgs_ab_phase_name(0));
    FlushLog();
  }
  while (!s_wd_stop.load()) {
    svcSleepThread(100 * kMs);
    const uint64_t now = NowNs();
    if (s_ab_on) {
      const int p = int(((now - t0) / (20000 * kMs)) % MGS_AB_PHASES);
      if (p != mgs_ab_phase) {
        mgs_ab_phase = p;
        std::fprintf(stderr, "[ab] phase %d: %s\n", p, mgs_ab_phase_name(p));
        FlushLog();
      }
    }
    if (s_pause.load()) {
      if (now - last_log >= 2000 * kMs) {
        last_log = now;
        LogSteps();
      }
    } else {
      last_log = 0;
    }
    try {
      FinishCapture();
    } catch (...) {
      s_cap_pending.store(false);
      mgs_menu_notice(3, 0);   // capture abandoned: clear "CAPTURING..."
    }
  }
}

void StartWatchdog() {
  s_ab_on = ::access("sdmc:/switch/MGSTTS/config/ab_flicker", F_OK) == 0 || std::getenv("MGS_AB_FLICKER") != nullptr;
  if (R_SUCCEEDED(threadCreate(&s_wd_thread, WatchdogMain, nullptr, nullptr, 0x10000, 0x3B, -2)) && R_SUCCEEDED(threadStart(&s_wd_thread))) {
    std::fprintf(stderr, "[menu] watchdog thread running (menu-open step log every 2 s; config/ab_flicker %s)\n", s_ab_on ? "ON" : "off");
  } else {
    std::fprintf(stderr, "[menu] watchdog thread could not start\n");
  }
  FlushLog();
}

bool s_ready = false;

void Init() {
  LoadConfig();
  for (unsigned i = 0; i < kPadKeyCount; ++i) ApplyPad(i);  // Fase 117: the saved button mapping
  StartWatchdog();
  s_profiles.Startup();
  if (!On("vsync")) mgs_gpu_menu_vsync(0);
  s_hud_on.store(On("mgs_contador_fps") || On("mgs_detalhes_desempenho"));
  s_mute.store(On("audio_mute"));
  mgs_present_set_user_cap(Get("mgs_limite_fps") == "30" ? 30u : 0u);   // Fase 78
  mgs_logic2x_mode_set(Get("mgs_limite_fps") == "30full" ? 1 : Get("mgs_limite_fps") == "pulo" ? 2 : 0);   // FASE 163, 170 (pulo only by hand in the toml)
  mgs_gpu_set_upscaler(std::atoi(Get("mgs_ampliador").c_str()), std::atoi(Get("mgs_nitidez").c_str()));   // Fase 120
  ApplyClock();   // Fase 123
  mgs_codec_window_mode_set(MiniVideoMode());   // FASE 137
  mgs_gyro_set(Get("mgs_giroscopio") == "aim", std::atoi(Get("mgs_giroscopio_sens").c_str()), Get("mgs_giroscopio_inv_x") == "true", Get("mgs_giroscopio_inv_y") == "true");   // FASE 187
  mgs_gpu_set_image_shape(Get("mgs_formato_imagem") == "4x3" ? 1 : 0);   // FASE 194
  mgs_slow_motion_set(Get("mgs_camera_lenta") != "false");   // FASE 174
  mgs_reflection_mode_set(ReflectionMode());   // FASE 152
  std::fprintf(stderr, "[menu] port menu ready: + and - together = menu (L/R tabs), L3 + R3 = capture\n");
  s_ready = true;
}

}  // namespace

// ==== C entry points ============================================================================================================
// Fase 4c: every entry point is C-callable, so no C++ exception may leave it. A failure is logged (and flushed) as
// "[menu] error ..." and the menu is closed / no layers are returned; the game goes on.
namespace {
void ReportError(const char* where) {
  std::fprintf(stderr, "[menu] error in %s: exception, closing the menu\n", where);
  FlushLog();
}
void ForceClose() {  // s_mu must be held by the caller (or by nobody else)
  try {
    s_menu = Menu::kClosed;
    s_box_on.store(false);
    s_pause.store(false);
    s_release_wait.store(true);
  } catch (...) {
  }
}
}  // namespace

extern "C" {

// Throttle for mgs_video_pump (video_nx.c): 1 when >= 4 ms passed since the last accepted poll. The timestamp is guarded by
// s_mu; try_lock so the caller never waits behind a long overlay present.
int mgs_menu_poll_due(void) {
  static uint64_t last_poll_ns = 0;
  const uint64_t now = NowNs();
  if (!s_mu.try_lock()) return 0;
  int due = 0;
  if (!last_poll_ns || now - last_poll_ns >= 4 * kMs) {
    last_poll_ns = now;
    due = 1;
  }
  s_mu.unlock();
  return due;
}

void mgs_menu_tick(void) {
  try {
    const uint64_t now = NowNs();
    s_last_tick_ns.store(now);
    MGS_STEP("menu tick: reading the pad (mgs_input_buttons)");
    const uint64_t held = mgs_input_buttons();
    // Fase 8: when the GUEST thread is the one pumping (the presenter has been silent), it must never wait behind a lock the
    // presenter holds: s_mu is only try-locked and, if busy, this poll is skipped.
    const bool from_guest = mgs_step_slot_now() == MGS_SLOT_GUEST;
    {
      const uint64_t lock_t0 = NowNs();
      std::unique_lock<std::mutex> g(s_mu, std::defer_lock);
      MGS_STEP("menu tick: waiting for the menu lock (s_mu)");
      if (from_guest) {
        if (!g.try_lock()) return;
      } else {
        g.lock();
      }
      MGS_STEP("menu tick: in s_mu");
      {
        static uint64_t last_slow_log = 0;
        const uint64_t waited = NowNs() - lock_t0;
        if (waited > 50 * kMs && NowNs() - last_slow_log >= 1000 * kMs) {
          last_slow_log = NowNs();
          std::fprintf(stderr, "[menu] tick waited %llu ms for s_mu\n", (unsigned long long)(waited / kMs));
          FlushLog();
        }
      }
      if (!s_ready) Init();
      FilterPad(held);
      static uint64_t last_counter = 0, last_perf = 0;
      if (s_hud_on.load() && now - last_counter >= 500 * kMs) {
        last_counter = now;
        double fps = 0, gap = 0;
        CounterNumbers(now, &fps, &gap);
        char text[32];
        std::snprintf(text, sizeof text, "%4.1f FPS %4.1fms", std::min(fps, 999.9), std::min(gap, 999.9));
        std::string details[kDetalleLineas];
        if (On("mgs_detalhes_desempenho"))
          for (uint32_t n = 0; n < kDetalleLineas; ++n) details[n] = s_perf_line[n];
        bool changed = s_counter_text != text;
        for (uint32_t n = 0; n < kDetalleLineas; ++n) changed |= s_detail[n] != details[n];
        if (changed) {
          s_counter_text = text;
          for (uint32_t n = 0; n < kDetalleLineas; ++n) s_detail[n] = details[n];
          ++s_hud_version;
        }
      }
      if (now - last_perf >= 1000 * kMs) {
        last_perf = now;
        UpdatePerf(now);
      }
    }
    if (!from_guest && s_capture_req.exchange(false)) {
      MGS_STEP("menu tick: capture (arm + main image, no waiting)");
      Capture();
    }
    // Who puts the box on screen: the game's own presents while it runs (the wrap below and mgs_video_present), this tick when
    // the game is parked or has not presented for a while (a static screen), and once more after closing to clear the box.
    const uint64_t token = Token();
    if (token != s_presented_token.load() &&
        (s_parked.load() || now - s_last_game_present_ns.load() > 100 * kMs)) {
      // The guest-thread fallback presents only when both locks it would need (GPU s_lock, menu s_mu) are free right now.
      bool go = true;
      if (from_guest) {
        if (mgs_gpu_lock_busy()) go = false;
        else if (s_mu.try_lock()) s_mu.unlock();
        else go = false;
      }
      if (go) {
        MGS_STEP("menu tick: presenting the menu box over the last frame");
        if (mgs_video_menu_present(s_last_gpu.load() ? s_last_dest.load() : 0u, 0)) s_presented_token.store(token);
      }
    }
    MGS_STEP("menu tick: done");
  } catch (...) {
    ReportError("tick");
    try {
      std::lock_guard<std::mutex> g(s_mu);
      ForceClose();
    } catch (...) {
    }
  }
}

int mgs_menu_swallow_pad(uint64_t held) {
  if (s_pause.load() || s_release_wait.load()) return 1;
  for (const auto& shortcut : kMenuShortcuts)
    if ((held & shortcut.chord) == shortcut.chord) return 1;  // a chord held never leaks to the game
  return 0;
}

void mgs_menu_guest_checkpoint(void) {
  if (!s_pause.load()) return;
  const uint64_t t0 = NowNs();
  std::fprintf(stderr, "[menu] guest parked\n");
  FlushLog();
  StepLog("guest parked");
  s_parked.store(true);
  bool taken_over = false;
  while (s_pause.load() && !s_quit.load() && !mgs_module_interrupted) {
    // The presenter thread ticks the menu. Only when it has been silent for more than 500 ms (no presenter thread at all, or
    // it is stuck) does the guest thread pump instead, and from then on every 50 ms, as before.
    const uint64_t silent = NowNs() - s_last_tick_ns.load();
    if (!taken_over && silent > 500 * kMs) {
      taken_over = true;
      std::fprintf(stderr, "[menu] presenter silent for %llu ms: the guest thread pumps the menu\n", (unsigned long long)(silent / kMs));
      FlushLog();
    }
    if (taken_over && silent > 50 * kMs) {
      MGS_STEP("guest checkpoint: fallback mgs_video_pump (try-locks only)");
      if (!mgs_video_pump()) break;
    }
    MGS_STEP("guest parked in the menu checkpoint (8 ms sleeps, holds no lock)");
    svcSleepThread(8 * kMs);
  }
  MGS_STEP("guest checkpoint: resuming");
  s_parked.store(false);
  std::fprintf(stderr, "[menu] game resumed after %llu ms\n", (unsigned long long)((NowNs() - t0) / kMs));
  FlushLog();
}

int mgs_menu_quit_requested(void) { return s_quit.load() ? 1 : 0; }
int mgs_menu_overlay_active(void) { return s_box_on.load() || s_hud_on.load() || NoticeActive(); }

// Fase 21d: any thread; atomics only (no lock). The text is built by the presenter in mgs_menu_layers_begin.
void mgs_menu_notice(int kind, int value) {
  if (kind < 1 || kind > 6) return;
  if (value < 0) value = 0;
  if (value > 0xFFFFFF) value = 0xFFFFFF;
  const bool timed = kind == 2 || kind == 3 || kind == 5 || kind == 6;
  s_notice_until_ns.store(NowNs() + (timed ? 3000 : 120000) * kMs);
  const uint64_t seq = (s_notice_state.load() >> 32) + 1;
  s_notice_state.store(uint64_t(kind) | (uint64_t(value) << 8) | (seq << 32));
  std::fprintf(stderr, "[menu] notice: kind %d value %d\n", kind, value);
}
int mgs_menu_audio_muted(void) { return s_pause.load() || s_mute.load() ? 1 : 0; }
void mgs_menu_note_cpu_frame(void) { s_last_gpu.store(false); }
void mgs_menu_note_present(void) {
  try {
    if (mgs_logic2x_fs_new_image()) NotePresent();   // FASE 170: frame skip counts 3D images
    if (!mgs_menu_overlay_active()) s_presented_token.store(Token());
  } catch (...) {
    ReportError("note_present");
  }
}

// Returns with s_mu HELD in every case (the caller always calls mgs_menu_layers_end), also after an error (then 0 layers).
unsigned mgs_menu_layers_begin(MgsMenuLayer* out, unsigned max, unsigned w, unsigned h) {
  StepLog("layers_begin (waiting for s_mu)", true);
  s_mu.lock();
  StepLog("layers_begin (s_mu held)", true);
  unsigned n = 0;
  try {
    if (s_box_on.load() && n < max) {
      // Fase 117: the panel is drawn at the screen size (CPU, console font); rebuilt only when it changed or the screen did.
      if (s_box_version != s_box_built || w != s_box_screen_w || h != s_box_screen_h) {
        s_box_built = s_box_version;
        s_box_screen_w = w;
        s_box_screen_h = h;
        BuildBox(w, h);
        ++s_box_gen;
      }
      if (s_box_w && s_box_w <= w && s_box_h <= h && s_box_px.size() >= size_t(s_box_w) * s_box_h)
        out[n++] = MgsMenuLayer{s_box_px.data(), s_box_w, s_box_h, (w - s_box_w) / 2, (h - s_box_h) / 2, s_box_gen};
    }
    if (s_hud_on.load()) {
      if (s_hud_version != s_hud_built) {
        s_hud_built = s_hud_version;
        BuildHud();
        ++s_hud_gen;
      }
      if (On("mgs_contador_fps") && n < max) out[n++] = MgsMenuLayer{s_counter.px.data(), s_counter.w, s_counter.h, 16, 16, s_hud_gen};
      if (On("mgs_detalhes_desempenho") && n < max)
        out[n++] = MgsMenuLayer{s_details.px.data(), s_details.w, s_details.h, 16, 16 + s_counter.h + 6, s_hud_gen};
    }
    {   // Fase 21d: the notice, top centre (the counter and its details are top left); same glyphs and scale as the counter
      bool active = false;
      const std::string text = NoticeText(s_notice_state.load(), &active);
      if (active && n < max) {
        if (text != s_notice_text_built) {
          s_notice_text_built = text;
          s_notice.Reset(unsigned(text.size()) * 6 * kContadorEscala, 9 * kContadorEscala, kNegro);
          for (size_t i = 0; i < text.size(); ++i)
            s_notice.Glyph(GlifoMenu(text[i]), unsigned(i) * 6 * kContadorEscala, kContadorEscala, kContadorEscala, kMenuBlanco);
          ++s_notice_gen;
        }
        if (s_notice.w <= w && s_notice.h <= h)
          out[n++] = MgsMenuLayer{s_notice.px.data(), s_notice.w, s_notice.h, (w - s_notice.w) / 2, 16, (1ull << 62) | s_notice_gen};
      }
    }
    s_presented_token.store(Token());
    StepLog("layers_begin done", true);
    static bool first = true;
    if (first && n) {
      first = false;
      std::fprintf(stderr, "[menu] opened: first overlay layers built (%u)\n", n);
      FlushLog();
    }
    return n;
  } catch (...) {
    ReportError("layers_begin");
    ForceClose();  // s_mu is ours
    return 0;
  }
}

void mgs_menu_layers_end(void) { s_mu.unlock(); StepLog("layers_end", true); }

void mgs_menu_step(const char* what) { StepLog(what, true); }

// Fase 6b: state for the [watch] thread (no locks; atomics only).
void mgs_menu_debug_state(int* menu, int* pause, int* parked, unsigned long long* last_tick_ms_ago) {
  const uint64_t t = s_last_tick_ns.load();
  *menu = (int)s_menu;
  *pause = s_pause.load() ? 1 : 0;
  *parked = s_parked.load() ? 1 : 0;
  *last_tick_ms_ago = t ? (NowNs() - t) / kMs : 0;
}

// Linked with -Wl,--wrap=mgs_gpu_present_xfb: display.c's GPU frames pass here, so the box / counter ride on them.
int __wrap_mgs_gpu_present_xfb(uint32_t dest) {
  s_last_dest.store(dest);
  s_last_gpu.store(true);
  MGS_STEP("wrapped present_xfb: game frame to the screen");
  try {
    if (mgs_menu_overlay_active() && mgs_video_menu_present(dest, 1)) {
      NotePresent();
      return 1;
    }
  } catch (...) {
    ReportError("present_xfb");
  }
  const int shown = __real_mgs_gpu_present_xfb(dest);
  if (shown) mgs_menu_note_present();
  return shown;
}

}  // extern "C"
