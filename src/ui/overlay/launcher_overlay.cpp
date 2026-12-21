/**
 * @file        ui/overlay/launcher_overlay.cpp
 *
 * @brief       Pre-runtime launcher: game disc image, display settings dropdowns, Play.
 */

#include <rex/ui/overlay/launcher_overlay.h>

#include <rex/input/sdl/dualsense_haptics.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>

#include <SDL3/SDL.h>
#include <toml++/toml.hpp>
#include <fmt/format.h>
#include <imgui.h>

#include <rex/cvar.h>
#include <rex/input/active_device.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/presenter.h>
#include <rex/ui/window_sdl.h>
#include <rex/ui/windowed_app_context.h>

REXCVAR_DEFINE_BOOL(launcher_autobuild_shaders, false, "UI",
                    "Testing: press the launcher's Build shaders button once its tab is shown")
    .debug_only();
REXCVAR_DEFINE_INT32(launcher_autoplay_ms, 0, "UI",
                     "Testing: press the launcher's Play by itself this many ms after it first "
                     "shows (0 = off)")
    .range(0, 600000);

REXCVAR_DEFINE_INT32(options_menu_focus_row, -1, "UI",
                     "Testing: the row of the open tab that has the focus when the menu opens "
                     "(-1 = the Play / Back to game button)")
    .range(-1, 16)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(game_has_1080p_mode, true, "UI",
                    "The game draws more pixels in the console's 1080p video mode. Off for games "
                    "that draw 1280 x 720 in both (the console's scaler did the rest; Top Spin 3): "
                    "the resolution list then offers only 1280 x 720 times the render scale.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(game_frame_rate_choice, true, "UI",
                    "The game keeps its normal speed at any guest refresh rate, so the Frame rate "
                    "row is offered. Off for games whose speed follows the refresh rate (Knights "
                    "Contract): the row is hidden and the rate stays at video_mode_refresh_rate.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(options_menu_tab, 0, "UI",
                     "Options menu tab shown when it opens: 0 Display, 1 Graphics, 2 Controls, "
                     "3 Updates (follows the last tab used)")
    .range(0, 3)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::ui {

namespace {

// Game resolution: the video mode the game is told about (720p or 1080p, both modes of the console
// game). Render scale: the GPU emulation draws every target that many times larger
// (draw_resolution_scale), so the picture is rendered at the product.
struct ResolutionPreset {
  const char* label;
  const char* tooltip;
  const char* resolution;  // the `resolution` cvar
  int width;
  int height;
  int render_height;  // the game's render_height cvar (0 = its own); only for games that have it
};
constexpr ResolutionPreset kResolutions[] = {
    {"1280 x 720 (720p, original)", "The game's 720p mode, as on the console.", "720p", 1280, 720,
     0},
    {"1920 x 1080 (1080p)", "The game's own 1080p mode.", "1080p", 1920, 1080, 0},
    // Low-end sizes last, so the list is the first two for games without render_height.
    {"960 x 540 (weak GPUs)",
     "Draws fewer pixels and scales the picture up: about 1.7x faster on integrated graphics.",
     "720p", 960, 540, 540},
    {"640 x 360 (very weak GPUs)",
     "Draws a quarter of the pixels and scales the picture up: about 3x faster on integrated "
     "graphics, softer picture.",
     "720p", 640, 360, 360},
};
constexpr int kFirstLowEndResolution = 2;
constexpr int kMaxRenderScale = 4;
constexpr int kAutomaticFrameRate = -1;
constexpr int kUnlockedFrameRate = 100000;  // sorts last
// video_mode_refresh_rate for a Frame rate choice (Unlocked: raised to 240 when it is applied).
constexpr int FixedFrameRate(int choice) {
  return choice > 0 && choice != kUnlockedFrameRate ? choice : 60;
}

// The game's render size for a resolution preset at a picture shape, as the game's aspect hook
// computes it (FIFA Street 3: the width follows a wider shape, the height a taller one), times the
// render scale. The game has no memory for more pixels than 1920 x 1080, so a 1080p size above that
// is drawn as 720 or 540 lines at a larger scale (the same rule as the game's PlanRenderSize).
void DrawnSizeFor(const ResolutionPreset& p, double aspect, int scale, int& w, int& h) {
  w = p.width;
  h = p.height;
  if (aspect <= 0.0 || std::abs(aspect - 16.0 / 9.0) < 0.01) {
    w *= scale;
    h *= scale;
    return;
  }
  const double a = std::clamp(aspect, 1.2, 4.0);
  auto shape = [a, &w, &h]() {
    if (a > 16.0 / 9.0) {
      w = int(std::lround(h * a / 8.0)) * 8;
    } else {
      h = int(std::lround(w / a / 8.0)) * 8;
    }
  };
  shape();
  if (double(w) * double(h) > 1920.0 * 1080.0) {
    const int lines = p.height * scale;
    h = lines % 720 == 0 ? 720 : 540;
    w = h * 16 / 9;
    scale = lines / h;
    shape();
  }
  w *= scale;
  h *= scale;
}

// A short name for an output height: 1440p, 4K and so on.
std::string HeightName(int h) {
  switch (h) {
    case 720: return "720p";
    case 1080: return "1080p";
    case 1440: return "1440p";
    case 2160: return "4K";
    case 2880: return "5K";
    case 4320: return "8K";
    default: return "";
  }
}

const char* const kScreenModes[] = {"Windowed", "Borderless fullscreen", "Exclusive fullscreen"};

// Picture shapes for games that define the aspect_ratio cvar (their render size and UI follow it).
struct AspectChoice {
  const char* value;
  const char* label;
  const char* tooltip;
};
const AspectChoice kAspects[] = {
    {"16:9", "16:9 (original)", "The console's picture."},
    {"auto", "Auto (your display)", "The shape of the display the game is on."},
    {"16:10", "16:10", "Taller picture (Steam Deck, many laptops); the menus keep 16:9."},
    {"21:9", "21:9 (ultrawide)", "Wider view of the pitch; the menus and HUD keep 16:9."},
    {"32:9", "32:9 (super ultrawide)", "Widest view; the menus and HUD keep 16:9."},
};

// Button pictures for games that define the button_pictures cvar.
const AspectChoice kButtonPictures[] = {
    {"auto", "Auto (your controller)",
     "The buttons of the first connected controller; Xbox ones with none."},
    {"xbox", "Xbox (original)", "A, B, X, Y, LB, RB, LT, RT."},
    {"playstation", "PlayStation", "Cross, circle, square, triangle, L1, R1, L2, R2."},
    {"nintendo", "Nintendo",
     "Switch letters for the same buttons (see Nintendo buttons), L, R, ZL, ZR, + and -."},
};

// Upscaling filter: how the game's picture is fitted to the window (present_effect). Bilinear is
// what the SDK always did, so it stays the default.
struct Upscaler {
  const char* label;
  const char* tooltip;
  const char* cvar;  // present_effect
};
constexpr Upscaler kUpscalers[] = {
    {"Bilinear (original)", "A plain stretch to the window, as before.", "bilinear"},
    {"AMD FSR 1", "Edge-aware upscaling (EASU) plus sharpening (RCAS). Best when the window is "
                  "larger than the render resolution.", "fsr"},
    {"AMD CAS", "Contrast-adaptive sharpening, with light upscaling.", "cas"},
};

// Sharpening for FSR 1 (RCAS reduction in stops, lower = sharper) and CAS (additional sharpness).
// Level 4 is FSR's own default (0.2), level 1 CAS's (0).
struct SharpnessLevel {
  const char* label;
  double fsr_reduction;
  double cas_additional;
};
constexpr SharpnessLevel kSharpness[] = {
    {"1 (softest)", 2.0, 0.0},
    {"2", 1.0, 0.25},
    {"3", 0.5, 0.5},
    {"4", 0.2, 0.75},
    {"5 (sharpest)", 0.0, 1.0},
};
constexpr int kFsrDefaultSharpness = 3;
constexpr int kCasDefaultSharpness = 0;

// Texture filtering: anisotropic_override (-1 = the game's own sampler setting).
struct AnisoLevel {
  const char* label;
  int value;
};
constexpr AnisoLevel kAniso[] = {
    {"Game default (original)", -1}, {"2x anisotropic", 2}, {"4x anisotropic", 3},
    {"8x anisotropic", 4},           {"16x anisotropic", 5},
};

const char* const kFxaa[] = {"none", "fxaa", "fxaa_extreme"};

const char* const kTabs[] = {"Display", "Graphics", "Performance", "Audio", "Controls", "Updates"};
constexpr int kUpdatesTab = 5;

// Controls tab choices.
struct VibrationLevel {
  const char* label;
  int strength;  // hid_rumble_strength; 0 = hid_rumble_enabled off
};
constexpr VibrationLevel kVibration[] = {
    {"Off", 0},   {"25%", 25},   {"50%", 50}, {"75%", 75}, {"100% (original)", 100},
    {"150%", 150}, {"200%", 200},
};
constexpr int kVibrationDefault = 4;
struct NamedValue {
  const char* label;
  const char* tooltip;
  const char* value;
};
constexpr NamedValue kTriggerEffects[] = {
    {"Off (original)", "The triggers feel as on the console.", "off"},
    {"Resistance (DualSense)", "The DualSense's triggers push back a little, like a real pedal.",
     "resistance"},
    {"Vibrate with the game",
     "The triggers buzz with the game's rumble: DualSense trigger motors, Xbox One / Series "
     "impulse triggers.",
     "rumble"},
};
constexpr NamedValue kLightBars[] = {
    {"Controller default", "Left as the controller sets it.", "default"},
    {"Off", "No light.", "off"},
    {"White", "", "FFFFFF"},
    {"Red", "", "FF1010"},
    {"Blue", "", "1030FF"},
    {"Green", "", "10C030"},
    {"Yellow", "", "FFC000"},
    {"Purple", "", "8020FF"},
};
constexpr int kDeadzones[] = {0, 5, 10, 15, 20, 25, 30};

// The cvars LauncherDialog::ApplyLive sets; saved with the rest.
const std::vector<std::string_view> kLiveCvars = {
    "present_effect",       "present_fsr_sharpness_reduction", "present_cas_additional_sharpness",
    "anisotropic_override", "swap_post_effect",                "show_fps_counter",
    "show_fps_counter_detail", "hid_rumble_enabled",            "hid_rumble_strength",
    "hid_trigger_effect",     "hid_light_bar",                   "hid_nintendo_button_labels",
    "hid_stick_deadzone",     "audio_volume",                    "present_variable_refresh",
    "smooth_frame_pacing",
    // Input: prompts, back paddles, keyboard and mouse (Controls tab).
    "input_prompts", "hid_paddle_right1", "hid_paddle_left1", "hid_paddle_right2", "hid_paddle_left2",
    "mnk_sensitivity", "mnk_invert_y", "keybind_a", "keybind_b", "keybind_x", "keybind_y",
    "keybind_left_trigger", "keybind_right_trigger", "keybind_left_shoulder", "keybind_right_shoulder",
    "keybind_lstick_up", "keybind_lstick_down", "keybind_lstick_left", "keybind_lstick_right",
    "keybind_lstick_press", "keybind_rstick_up", "keybind_rstick_down", "keybind_rstick_left",
    "keybind_rstick_right", "keybind_rstick_press", "keybind_dpad_up", "keybind_dpad_down",
    "keybind_dpad_left", "keybind_dpad_right", "keybind_back", "keybind_start"};

// Colours (0-1 RGBA), after FIFA Street 3's own menus: a parchment panel with ragged paint edges,
// dark ink, the selected row in a red pill. Drawn with shapes only (no game art).
constexpr ImVec4 kBackdropTop{0.17f, 0.12f, 0.08f, 1.0f};
constexpr ImVec4 kBackdropBottom{0.06f, 0.045f, 0.035f, 1.0f};
constexpr ImVec4 kPanelTop{0.91f, 0.86f, 0.73f, 1.0f};
constexpr ImVec4 kPanelBottom{0.83f, 0.76f, 0.61f, 1.0f};
constexpr ImVec4 kText{0.17f, 0.13f, 0.10f, 1.0f};
constexpr ImVec4 kTextDim{0.40f, 0.33f, 0.26f, 1.0f};
constexpr ImVec4 kTextLight{0.99f, 0.97f, 0.93f, 1.0f};
constexpr ImVec4 kAccent{0.79f, 0.11f, 0.11f, 1.0f};
constexpr ImVec4 kAccentHover{0.90f, 0.20f, 0.17f, 1.0f};
constexpr ImVec4 kGood{0.12f, 0.43f, 0.17f, 1.0f};
constexpr ImVec4 kBad{0.72f, 0.10f, 0.08f, 1.0f};
constexpr ImVec4 kWarn{0.66f, 0.38f, 0.02f, 1.0f};
constexpr ImVec4 kField{0.36f, 0.26f, 0.16f, 0.14f};
constexpr ImVec4 kFieldHover{0.36f, 0.26f, 0.16f, 0.26f};
constexpr ImVec4 kInk{0.24f, 0.18f, 0.13f, 0.92f};  // dark tabs and the title outline

constexpr double kOpenSeconds = 0.20;
constexpr double kCloseSeconds = 0.14;

bool strcasecmp_ascii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

ImVec4 Lerp(const ImVec4& a, const ImVec4& b, float t) {
  return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t,
                a.w + (b.w - a.w) * t);
}

// A parchment panel with ragged paint edges, a few stains and splatter around it. Deterministic,
// so it doesn't flicker. Colours go through GetColorU32, so the open / close fade applies.
void DrawParchment(ImDrawList* dl, ImVec2 a, ImVec2 b, float s) {
  uint32_t seed = 0x2F6E2B1u;
  auto rnd = [&seed](float lo, float hi) {
    seed = seed * 1664525u + 1013904223u;
    return lo + (hi - lo) * float(seed >> 8) / float(1u << 24);
  };
  const float h = std::max(1.0f, b.y - a.y);
  auto col_at = [&](float y, float alpha = 1.0f) {
    ImVec4 c = Lerp(kPanelTop, kPanelBottom, std::clamp((y - a.y) / h, 0.0f, 1.0f));
    c.w *= alpha;
    return ImGui::GetColorU32(c);
  };
  dl->PushClipRectFullScreen();
  // Soft shadow.
  for (int i = 0; i < 3; ++i) {
    const float g = (6.0f + 7.0f * i) * s;
    dl->AddRectFilled(ImVec2(a.x - g * 0.4f, a.y + g * 0.6f), ImVec2(b.x + g * 0.4f, b.y + g),
                      ImGui::GetColorU32(ImVec4(0, 0, 0, 0.10f)), 18.0f * s);
  }
  dl->AddRectFilledMultiColor(a, b, col_at(a.y), col_at(a.y), col_at(b.y), col_at(b.y));
  // Ragged edges: small, uneven dabs of paint along each side, now and then a bigger one.
  auto dab = [&]() { return (rnd(0.0f, 1.0f) < 0.15f ? rnd(7.0f, 11.0f) : rnd(2.0f, 6.0f)) * s; };
  const float step = 7.0f * s;
  for (float x = a.x; x <= b.x; x += step * rnd(0.5f, 1.4f)) {
    dl->AddCircleFilled(ImVec2(x, a.y + rnd(-1.0f, 2.0f) * s), dab(), col_at(a.y), 10);
    dl->AddCircleFilled(ImVec2(x, b.y + rnd(-2.0f, 1.0f) * s), dab(), col_at(b.y), 10);
  }
  for (float y = a.y; y <= b.y; y += step * rnd(0.5f, 1.4f)) {
    dl->AddCircleFilled(ImVec2(a.x + rnd(-1.0f, 2.0f) * s, y), dab(), col_at(y), 10);
    dl->AddCircleFilled(ImVec2(b.x + rnd(-2.0f, 1.0f) * s, y), dab(), col_at(y), 10);
  }
  // Splatter off the top-left and bottom-right corners, and a few drips.
  for (int i = 0; i < 14; ++i) {
    const bool tl = i < 8;
    const ImVec2 c = tl ? a : b;
    const float dx = rnd(10.0f, 70.0f) * s * (tl ? -1.0f : 1.0f);
    const float dy = rnd(-50.0f, 60.0f) * s * (tl ? -0.6f : 0.6f);
    const float y = c.y + dy;
    dl->AddCircleFilled(ImVec2(c.x + dx * 0.6f, y), rnd(2.5f, 11.0f) * s, col_at(y));
  }
  for (int i = 0; i < 5; ++i) {
    const float x = rnd(a.x + 40.0f * s, b.x - 40.0f * s);
    const float len = rnd(8.0f, 26.0f) * s;
    const float w = rnd(3.0f, 6.0f) * s;
    dl->AddRectFilled(ImVec2(x - w * 0.5f, b.y), ImVec2(x + w * 0.5f, b.y + len), col_at(b.y),
                      w * 0.5f);
    dl->AddCircleFilled(ImVec2(x, b.y + len), w * 0.8f, col_at(b.y));
  }
  // Aged paper: the edges a little darker than the middle.
  const float band = 34.0f * s;
  const ImU32 shade = ImGui::GetColorU32(ImVec4(0.50f, 0.37f, 0.22f, 0.16f));
  const ImU32 clear = ImGui::GetColorU32(ImVec4(0.50f, 0.37f, 0.22f, 0.0f));
  dl->AddRectFilledMultiColor(a, ImVec2(b.x, a.y + band), shade, shade, clear, clear);
  dl->AddRectFilledMultiColor(ImVec2(a.x, b.y - band), b, clear, clear, shade, shade);
  dl->AddRectFilledMultiColor(a, ImVec2(a.x + band, b.y), shade, clear, clear, shade);
  dl->AddRectFilledMultiColor(ImVec2(b.x - band, a.y), b, clear, shade, shade, clear);
  dl->PopClipRect();
}

// Text with a dark outline, like the game's menu titles.
void OutlinedText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, const char* text,
                  float thickness) {
  const ImU32 outline = ImGui::GetColorU32(kInk);
  for (int i = 0; i < 12; ++i) {
    const float a = float(i) * 6.2831853f / 12.0f;
    dl->AddText(font, size, ImVec2(pos.x + std::cos(a) * thickness, pos.y + std::sin(a) * thickness),
                outline, text);
  }
  dl->AddText(font, size, pos, ImGui::GetColorU32(kTextLight), text);
}

std::string Upper(std::string text) {
  for (char& c : text) {
    c = char(std::toupper(static_cast<unsigned char>(c)));
  }
  return text;
}

std::string FormatHz(float hz) {
  // 59.94 stays 59.94; 60.00 prints as 60.
  const float rounded = std::round(hz);
  if (std::abs(hz - rounded) < 0.02f) {
    return fmt::format("{} Hz", int(rounded));
  }
  return fmt::format("{:.2f} Hz", hz);
}

}  // namespace

SettingsModel::SettingsModel(Window* window, Config config)
    : window_(window), config_(std::move(config)) {
  displays_ = EnumerateDisplays();
  if (displays_.empty()) {
    displays_.push_back({"Default display", 0, 0, 0.0f, {}});
  }
  LoadFromSettings();
}

// Shared with SDL's file dialog callback, which may run on another thread and after the dialog
// is gone.
struct LauncherDialog::PickerState {
  std::mutex mutex;
  bool open = false;
  bool done = false;
  std::filesystem::path result;
  std::string error;
};

struct LauncherDialog::ShaderBuild {
  SDL_Process* process = nullptr;  // while it runs
  std::filesystem::path progress_file;
  int done = 0;
  int total = 0;
  bool ok = false;
  std::string message;  // once it has ended
};

int SettingsModel::AspectRow() const {
  const auto it = std::find(aspect_rows_.begin(), aspect_rows_.end(), aspect_index_);
  return it == aspect_rows_.end() ? 0 : int(it - aspect_rows_.begin());
}

LauncherDialog::LauncherDialog(ImGuiDrawer* drawer, Window* window, Options options,
                               CheckGameCallback check_game, PlayCallback play, QuitCallback quit)
    : ImGuiDialog(drawer),
      SettingsModel(window, Config{options.settings_path, options.defaults_path,
                                   options.update_check_cvar, options.in_game,
                                   options.reset_gpu_context, {}, options.aspect_values,
                                   options.aspect_label, options.aspect_help}),
      options_(std::move(options)),
      check_game_(std::move(check_game)),
      play_(std::move(play)),
      quit_(std::move(quit)),
      picker_(std::make_shared<PickerState>()) {
  if (!options_.display_font_path.empty() && drawer) {
    display_font_ = drawer->LoadFontFile(options_.display_font_path);
  }
  tab_ = std::clamp(rex::cvar::Query<int32_t>("options_menu_tab"), 0, TabCount() - 1);
  SetGame(options_.game_path);
  if (SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
    pad_opened_ = true;
  }
  // In game, changes wait for Apply.
  HoldChanges(options_.in_game);
}

// The owner destroys the dialog (outside the UI drawer) once Play or Quit has run; Close() isn't
// used, because a closed ImGuiDialog deletes itself.
LauncherDialog::~LauncherDialog() {
  StopShaderBuild();
  OnClose();
  if (pad_opened_) {
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
  }
}

void LauncherDialog::AnswerConfirm(bool yes) {
  const Confirm question = confirm_;
  confirm_ = Confirm::kNone;
  confirm_open_ = false;
  REXLOG_INFO("Options: {} -> {}",
              question == Confirm::kDefaults ? "restore defaults"
              : question == Confirm::kApply  ? "apply"
              : question == Confirm::kQuit   ? "quit with changes"
                                             : "leave with changes",
              yes ? "yes" : "no");
  switch (question) {
    case Confirm::kApply:
      if (yes) {
        ApplyChanges();
      }
      break;
    case Confirm::kDefaults:
      if (yes) {
        if (options_.in_game) {
          LoadDefaults();
          ApplyChanges();
        } else {
          RestoreDefaults();
        }
      }
      break;
    case Confirm::kLeave:
    case Confirm::kQuit:
      if (yes) {
        ApplyChanges();
      } else {
        RevertChanges();  // unapply: the old choices, as they still are in the game
      }
      played_ = true;
      pending_action_ = question == Confirm::kQuit ? 2 : 1;
      closing_since_ = ImGui::GetTime();
      break;
    case Confirm::kNone:
      break;
  }
}

void LauncherDialog::OnClose() {
  if (first_frame_) {
    return;  // never drawn: nothing to restore
  }
  ImGuiIO& io = GetIO();
  io.ConfigFlags = saved_config_flags_;
  io.BackendFlags = saved_backend_flags_;
  first_frame_ = true;
}

void SettingsModel::LoadFromSettings() {
  const int monitor = Setting<int32_t>("monitor");
  display_index_ = std::clamp(monitor > 0 ? monitor - 1 : 0, 0, int(displays_.size()) - 1);

  const bool fullscreen = Setting<bool>("fullscreen");
  const std::string mode = Setting<std::string>("fullscreen_mode");
  screen_mode_index_ = !fullscreen ? 0 : (mode == "exclusive" ? 2 : 1);

  refresh_index_ = 0;
  const double refresh = Setting<double>("fullscreen_refresh_rate");
  if (refresh > 0.0) {
    const auto& rates = displays_[display_index_].refresh_rates;
    for (size_t i = 0; i < rates.size(); ++i) {
      if (std::abs(rates[i] - float(refresh)) < 0.5f) {
        refresh_index_ = int(i) + 1;
      }
    }
  }

  vsync_index_ = Setting<bool>("vulkan_allow_present_mode_immediate") ? 0 : 1;

  has_button_pictures_ = rex::cvar::GetFlagInfo("button_pictures") != nullptr;
  if (has_button_pictures_) {
    const std::string pictures = Setting<std::string>("button_pictures");
    button_pictures_index_ = 0;
    for (int i = 0; i < int(std::size(kButtonPictures)); ++i) {
      if (pictures == kButtonPictures[i].value) {
        button_pictures_index_ = i;
      }
    }
  }
  has_aspect_ = rex::cvar::GetFlagInfo("aspect_ratio") != nullptr;
  aspect_index_ = 0;
  if (has_aspect_) {
    std::string aspect = Setting<std::string>("aspect_ratio");
    std::transform(aspect.begin(), aspect.end(), aspect.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    for (size_t i = 0; i < std::size(kAspects); ++i) {
      if (aspect == kAspects[i].value) {
        aspect_index_ = int(i);
      }
    }
  }
  for (size_t i = 0; i < std::size(kAspects); ++i) {
    const auto& offered = config_.aspect_values;
    if (offered.empty() || std::find(offered.begin(), offered.end(), kAspects[i].value) != offered.end()) {
      aspect_rows_.push_back(int(i));
    }
  }
  if (aspect_rows_.empty()) {
    aspect_rows_.push_back(0);
  }
  if (std::find(aspect_rows_.begin(), aspect_rows_.end(), aspect_index_) == aspect_rows_.end()) {
    aspect_index_ = aspect_rows_[0];
  }

  frame_rate_ = Setting<bool>("frame_rate_match_display")
                    ? 0
                    : int(std::lround(Setting<double>("video_mode_refresh_rate")));
  if (frame_rate_ != 0 &&
      (defaults_.empty() ? FrameRateIsAutomatic()
                         : frame_rate_ == 60 && Setting<bool>("frame_rate_even"))) {
    frame_rate_ = kAutomaticFrameRate;
  }
  if (Setting<bool>("frame_rate_unlocked")) {
    frame_rate_ = kUnlockedFrameRate;
  }
  has_smooth_pacing_ = rex::cvar::GetFlagInfo("smooth_frame_pacing") != nullptr;
  if (has_smooth_pacing_) {
    smooth_pacing_index_ = Setting<bool>("smooth_frame_pacing") ? 1 : 0;
  }
  variable_refresh_index_ = Setting<bool>("present_variable_refresh") ? 1 : 0;
  async_shaders_index_ = Setting<bool>("async_shader_compilation") ? 1 : 0;

  const std::string resolution = Setting<std::string>("resolution");
  has_render_height_ = rex::cvar::GetFlagInfo("render_height") != nullptr;
  const int render_height = has_render_height_ ? Setting<int32_t>("render_height") : 0;
  resolution_index_ = 0;
  for (size_t i = 0; i < std::size(kResolutions); ++i) {
    if (resolution == kResolutions[i].resolution &&
        render_height == kResolutions[i].render_height) {
      resolution_index_ = int(i);
    }
  }
  scale_index_ =
      std::clamp(Setting<int32_t>("draw_resolution_scale_x"), 1, kMaxRenderScale) - 1;

  const int aniso = Setting<int32_t>("anisotropic_override");
  aniso_index_ = 0;
  for (size_t i = 0; i < std::size(kAniso); ++i) {
    if (aniso == kAniso[i].value) {
      aniso_index_ = int(i);
    }
  }

  // No upscaling filter, sharpening or FXAA is offered: the plain picture, always (ApplyLive sets
  // it, so values saved by older builds don't stay in effect).
  upscale_index_ = 0;
  fxaa_index_ = 0;

  // Performance overlay: 0 off, 1 Basic (show_fps_counter_detail 0), 2 Advanced (1 or 2).
  fps_index_ = !Setting<bool>("show_fps_counter")
                   ? 0
                   : 1 + std::clamp(Setting<int32_t>("show_fps_counter_detail"), 0, 1);

  has_controls_ = rex::cvar::GetFlagInfo("hid_trigger_effect") != nullptr;
  if (has_controls_) {
    const bool rumble = Setting<bool>("hid_rumble_enabled");
    const int strength = Setting<int32_t>("hid_rumble_strength");
    vibration_index_ = 0;
    if (rumble) {
      vibration_index_ = kVibrationDefault;
      for (size_t i = 1; i < std::size(kVibration); ++i) {
        if (kVibration[i].strength == strength) {
          vibration_index_ = int(i);
        }
      }
    }
    auto find = [](const auto& table, const std::string& value) {
      for (size_t i = 0; i < std::size(table); ++i) {
        if (strcasecmp_ascii(table[i].value, value)) {
          return int(i);
        }
      }
      return 0;
    };
    trigger_index_ = find(kTriggerEffects, Setting<std::string>("hid_trigger_effect"));
    light_index_ = find(kLightBars, Setting<std::string>("hid_light_bar"));
    nintendo_index_ = Setting<bool>("hid_nintendo_button_labels") ? 1 : 0;
    hd_haptics_index_ = Setting<bool>("hid_dualsense_hd_haptics") ? 1 : 0;
    deadzone_index_ = 0;
    const int dz = Setting<int32_t>("hid_stick_deadzone");
    for (size_t i = 0; i < std::size(kDeadzones); ++i) {
      if (kDeadzones[i] == dz) {
        deadzone_index_ = int(i);
      }
    }
  }

  has_audio_volume_ = rex::cvar::GetFlagInfo("audio_volume") != nullptr;
  if (has_audio_volume_) {
    volume_index_ = std::clamp(Setting<int32_t>("audio_volume") / 10, 0, 10);
  }
  speakers_index_ = Setting<bool>("audio_force_stereo") ? 0 : 1;


  if (!config_.update_check_cvar.empty()) {
    update_check_index_ = Setting<bool>(config_.update_check_cvar) ? 1 : 0;
  }
}

template <typename T>
T SettingsModel::Setting(std::string_view name) const {
  const auto it = defaults_.find(name);
  if (it == defaults_.end()) {
    return rex::cvar::Query<T>(name);
  }
  const std::string& v = it->second;
  if constexpr (std::is_same_v<T, bool>) {
    return v == "true" || v == "1";
  } else if constexpr (std::is_same_v<T, std::string>) {
    return v;
  } else if constexpr (std::is_floating_point_v<T>) {
    return T(std::strtod(v.c_str(), nullptr));
  } else {
    return T(std::strtoll(v.c_str(), nullptr, 10));
  }
}

void SettingsModel::RestoreDefaults() {
  LoadDefaults();
  ApplyLive();
  ApplyDisplay();
  REXLOG_INFO("Options: settings restored to their defaults");
}

std::vector<SettingsModel::Row> SettingsModel::DefaultRows() const {
  SettingsModel copy(*this);
  copy.LoadDefaults();
  return copy.Rows();
}

void SettingsModel::LoadDefaults() {
  // The shipped file's values (any table), else the built-in default.
  toml::table shipped;
  try {
    if (!config_.defaults_path.empty() && std::filesystem::exists(config_.defaults_path)) {
      shipped = toml::parse_file(config_.defaults_path.string());
    }
  } catch (const toml::parse_error& e) {
    REXLOG_WARN("Options: {} unreadable ({})", config_.defaults_path.string(), e.description());
  }
  auto from_file = [&](std::string_view name) -> std::optional<std::string> {
    std::optional<std::string> found;
    auto look = [&](const toml::table& table, auto& self) -> void {
      for (const auto& [key, node] : table) {
        if (const auto* sub = node.as_table()) {
          self(*sub, self);
        } else if (!found && key.str() == name) {
          if (const auto* b = node.as_boolean()) {
            found = b->get() ? "true" : "false";
          } else if (const auto* str = node.as_string()) {
            found = str->get();
          } else if (const auto* i = node.as_integer()) {
            found = std::to_string(i->get());
          } else if (const auto* f = node.as_floating_point()) {
            found = fmt::format("{}", f->get());
          }
        }
      }
    };
    look(shipped, look);
    return found;
  };
  defaults_.clear();
  std::vector<std::string_view> names = {
      "fullscreen", "fullscreen_mode", "fullscreen_refresh_rate",
      "vulkan_allow_present_mode_immediate", "button_pictures", "aspect_ratio",
      "video_mode_refresh_rate", "frame_rate_match_display", "frame_rate_even",
      "frame_rate_unlocked", "async_shader_compilation", "resolution", "render_height", "draw_resolution_scale_x",
      "hid_dualsense_hd_haptics", "audio_force_stereo"};
  names.insert(names.end(), kLiveCvars.begin(), kLiveCvars.end());
  for (std::string_view name : names) {
    if (const rex::cvar::FlagEntry* flag = rex::cvar::GetFlagInfo(name)) {
      defaults_[std::string(name)] = from_file(name).value_or(flag->default_value);
    }
  }
  defaults_["monitor"] = std::to_string(display_index_ + 1);  // stays
  LoadFromSettings();
  defaults_.clear();
}

void SettingsModel::ApplyLive() {
  if (hold_) {
    return;
  }
  const auto& level = kSharpness[std::clamp(sharpness_index_, 0, int(std::size(kSharpness)) - 1)];
  const std::string_view effect = kUpscalers[upscale_index_].cvar;
  // Sharpening first, so the filter switch below already paints with it. Only the active
  // filter's value changes; the other keeps its own setting.
  if (effect == "fsr") {
    rex::cvar::SetFlagByName("present_fsr_sharpness_reduction",
                             fmt::format("{}", level.fsr_reduction));
  } else if (effect == "cas") {
    rex::cvar::SetFlagByName("present_cas_additional_sharpness",
                             fmt::format("{}", level.cas_additional));
  }
  rex::cvar::SetFlagByName("present_effect", effect);
  rex::cvar::SetFlagByName("anisotropic_override", std::to_string(kAniso[aniso_index_].value));
  rex::cvar::SetFlagByName("swap_post_effect", kFxaa[fxaa_index_]);
  if (fps_index_ > 0) {
    rex::cvar::SetFlagByName("show_fps_counter_detail", std::to_string(fps_index_ - 1));
  }
  rex::cvar::SetFlagByName("show_fps_counter", fps_index_ > 0 ? "true" : "false");
  if (has_controls_) {
    const auto& v = kVibration[vibration_index_];
    rex::cvar::SetFlagByName("hid_rumble_enabled", v.strength > 0 ? "true" : "false");
    if (v.strength > 0) {
      rex::cvar::SetFlagByName("hid_rumble_strength", std::to_string(v.strength));
    }
    rex::cvar::SetFlagByName("hid_trigger_effect", kTriggerEffects[trigger_index_].value);
    rex::cvar::SetFlagByName("hid_light_bar", kLightBars[light_index_].value);
    rex::cvar::SetFlagByName("hid_nintendo_button_labels", nintendo_index_ ? "true" : "false");
    rex::cvar::SetFlagByName("hid_stick_deadzone", std::to_string(kDeadzones[deadzone_index_]));
  }
  if (has_audio_volume_) {
    rex::cvar::SetFlagByName("audio_volume", std::to_string(volume_index_ * 10));
  }
  rex::cvar::SetFlagByName("present_variable_refresh", variable_refresh_index_ ? "true" : "false");
  if (has_smooth_pacing_) {
    rex::cvar::SetFlagByName("smooth_frame_pacing", smooth_pacing_index_ ? "true" : "false");
  }
}

void LauncherDialog::StartShaderBuild() {
  if (shader_build_ && shader_build_->process) {
    return;
  }
  // The shaders depend on the settings (render scale, GPU): the other copy reads them.
  SaveAll();
  shader_build_ = std::make_unique<ShaderBuild>();
  std::error_code ec;
  auto dir = std::filesystem::temp_directory_path(ec);
  if (ec) {
    dir = rex::filesystem::GetExecutableFolder();
  }
  shader_build_->progress_file =
      dir / fmt::format("rex_shader_build_{}.txt",
                        std::chrono::steady_clock::now().time_since_epoch().count());
  std::vector<std::string> args = options_.build_shaders_args(game_path_);
  args.insert(args.begin(), rex::path_to_utf8(rex::filesystem::GetExecutablePath()));
  args.push_back("--shader_build_progress_file=" +
                 rex::path_to_utf8(shader_build_->progress_file));
  std::vector<const char*> argv;
  for (const auto& a : args) {
    argv.push_back(a.c_str());
  }
  argv.push_back(nullptr);
  // No console: a program started from the desktop has no output handles to pass on.
  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
  for (const char* stream :
       {SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER,
        SDL_PROP_PROCESS_CREATE_STDERR_NUMBER}) {
    SDL_SetNumberProperty(props, stream, SDL_PROCESS_STDIO_NULL);
  }
  shader_build_->process = SDL_CreateProcessWithProperties(props);
  SDL_DestroyProperties(props);
  if (!shader_build_->process) {
    shader_build_->message = "Couldn't start the build";
    REXLOG_WARN("Launcher: cannot start the shader build: {}", SDL_GetError());
  } else {
    REXLOG_INFO("Launcher: building the shaders");
  }
}

void LauncherDialog::PollShaderBuild() {
  if (!shader_build_ || !shader_build_->process) {
    return;
  }
  auto& build = *shader_build_;
  if (FILE* f = rex::filesystem::OpenFile(build.progress_file, "rb")) {
    int done = 0, total = 0;
    if (std::fscanf(f, "%d %d", &done, &total) == 2 && total > 0) {
      build.done = done;
      build.total = total;
    }
    fclose(f);
  }
  int exit_code = -1;
  if (!SDL_WaitProcess(build.process, false, &exit_code)) {
    return;
  }
  SDL_DestroyProcess(build.process);
  build.process = nullptr;
  std::error_code ec;
  std::filesystem::remove(build.progress_file, ec);
  build.ok = exit_code == 0;
  if (build.ok && options_.shaders_built) {
    options_.shaders_built(game_path_);
  }
  build.message = !build.ok        ? std::string("The build failed (see the logs folder)")
                  : build.total > 0 ? fmt::format("Ready: {} built for this PC", build.total)
                                    : std::string("Ready");
  REXLOG_INFO("Launcher: shader build ended, exit code {}, {} of {}", exit_code, build.done,
              build.total);
}

void LauncherDialog::StopShaderBuild() {
  if (shader_build_ && shader_build_->process) {
    // What it has built so far is in the driver's cache; the cache files are written whole.
    SDL_KillProcess(shader_build_->process, true);
    SDL_WaitProcess(shader_build_->process, true, nullptr);
    SDL_DestroyProcess(shader_build_->process);
    shader_build_->process = nullptr;
    std::error_code ec;
    std::filesystem::remove(shader_build_->progress_file, ec);
  }
}

std::string LauncherDialog::ConnectedPads() const {
  int count = 0;
  std::string out;
  if (SDL_WasInit(SDL_INIT_GAMEPAD)) {
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
      for (int i = 0; i < count; ++i) {
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        if (!out.empty()) {
          out += ", ";
        }
        out += name ? name : "Controller";
      }
      SDL_free(ids);
    }
  }
  return out.empty() ? std::string("None found (keyboard: see the readme)") : out;
}

void LauncherDialog::SetGame(const std::filesystem::path& path) {
  game_path_ = path;
  if (path.empty()) {
    game_check_ = {false, options_.picker_hint};
  } else if (check_game_) {
    game_check_ = check_game_(path);
  } else {
    game_check_ = {std::filesystem::exists(path), ""};
  }
}

void LauncherDialog::OpenPicker(bool folder) {
  {
    std::lock_guard lock(picker_->mutex);
    if (picker_->open) {
      return;
    }
    picker_->open = true;
    picker_->done = false;
    picker_->error.clear();
  }
  static const SDL_DialogFileFilter kFilters[] = {
      {"Xbox 360 disc image (*.iso)", "iso"},
      {"All files", "*"},
  };
  auto* sdl_window = dynamic_cast<WindowSDL*>(window_);
  // SDL owns a copy of nothing: the userdata must outlive the dialog, hence a heap shared_ptr.
  auto* holder = new std::shared_ptr<PickerState>(picker_);
  // Start in the game's folder, or the nearest one that exists: SDL's Windows dialog fails on a
  // folder that doesn't exist (then falls back to the old-style dialog; issue #6).
  std::string start;
  if (!game_path_.empty()) {
    std::error_code ec;
    std::filesystem::path folder =
        std::filesystem::is_directory(game_path_, ec) ? game_path_ : game_path_.parent_path();
    while (!folder.empty() && !std::filesystem::is_directory(folder, ec)) {
      const std::filesystem::path up = folder.parent_path();
      folder = up == folder ? std::filesystem::path() : up;
    }
    if (folder.is_absolute()) {
      const auto u8 = folder.u8string();
      start.assign(u8.begin(), u8.end());
    }
  }
  // Called once with the choice (or none, or an error), on whichever thread SDL uses.
  const SDL_DialogFileCallback done =
      [](void* userdata, const char* const* files, int) {
        auto* state_holder = static_cast<std::shared_ptr<PickerState>*>(userdata);
        auto& state = **state_holder;
        {
          std::lock_guard lock(state.mutex);
          if (!files) {
            state.error = SDL_GetError();
          } else if (files[0]) {
            state.result = std::filesystem::u8path(files[0]);
            state.error.clear();
          }
          state.open = false;
          state.done = true;
        }
        // On Windows SDL calls this a second time after a failure: when the modern dialog can't
        // open it reports "no file" (files == NULL), then shows the old-style dialog and reports
        // again. Freeing the holder on the first call crashed on the second (issue #6), so it is
        // freed only on an answer (a choice or a cancel, files != NULL); after a failure it stays
        // (a few bytes, once per failed dialog).
        if (files) {
          delete state_holder;
        }
      };
  SDL_Window* parent = sdl_window ? sdl_window->sdl_window() : nullptr;
  const char* start_at = start.empty() ? nullptr : start.c_str();
  if (folder) {
    SDL_ShowOpenFolderDialog(done, holder, parent, start_at, false);
  } else {
    SDL_ShowOpenFileDialog(done, holder, parent, kFilters, int(std::size(kFilters)), start_at,
                           false);
  }
}

void LauncherDialog::PollPicker() {
  std::filesystem::path picked;
  std::string error;
  {
    std::lock_guard lock(picker_->mutex);
    if (!picker_->done) {
      return;
    }
    picker_->done = false;
    picked = std::move(picker_->result);
    picker_->result.clear();
    error = std::move(picker_->error);
  }
  // The modal picker swallows the release of whatever activated it.
  ImGuiIO& io = GetIO();
  io.AddMouseButtonEvent(0, false);
  io.AddKeyEvent(ImGuiKey_Enter, false);
  io.AddKeyEvent(ImGuiKey_Space, false);
  if (!picked.empty()) {
    SetGame(picked);
  } else if (!error.empty()) {
    REXLOG_WARN("Launcher: file picker unavailable: {}", error);
    game_check_ = {false,
                   "The file picker isn't available here. Put the .iso next to the game and "
                   "start it again."};
  }
}

void SettingsModel::DisplayValues(std::string& monitor, std::string& mode, std::string& refresh,
                                  std::string& fullscreen) const {
  monitor = std::to_string(display_index_ + 1);
  mode = screen_mode_index_ == 2 ? "exclusive" : "borderless";
  refresh = "0";
  const auto& rates = displays_[display_index_].refresh_rates;
  if (screen_mode_index_ == 2 && refresh_index_ > 0 && refresh_index_ <= int(rates.size())) {
    refresh = fmt::format("{:.3f}", rates[refresh_index_ - 1]);
  }
  fullscreen = screen_mode_index_ != 0 ? "true" : "false";
}

void SettingsModel::ApplyDisplay() {
  if (hold_) {
    return;
  }
  std::string monitor, mode, refresh, fullscreen;
  DisplayValues(monitor, mode, refresh, fullscreen);
  auto apply = [monitor, mode, refresh, fullscreen, window = window_]() {
    rex::cvar::SetFlagByName("monitor", monitor);
    rex::cvar::SetFlagByName("fullscreen_mode", mode);
    rex::cvar::SetFlagByName("fullscreen_refresh_rate", refresh);
    // The fullscreen change callback resizes the window.
    rex::cvar::SetFlagByName("fullscreen", fullscreen);
    if (window) {
      window->ApplyDisplaySettings();
    }
  };
  // Not from inside the UI drawer: moving and resizing the window reconnects the presenter.
  if (window_) {
    window_->app_context().CallInUIThreadDeferred(std::move(apply));
  } else {
    apply();
  }
}

// In-game: what the running game reads only at start goes straight to the settings file; the
// display settings (applied live already) are saved from their current values.
void SettingsModel::SaveForNextStart() {
  if (config_.settings_path.empty()) {
    return;
  }
  std::vector<std::string_view> live = {"monitor", "fullscreen", "fullscreen_mode",
                                        "fullscreen_refresh_rate"};
  live.insert(live.end(), kLiveCvars.begin(), kLiveCvars.end());
  if (!config_.update_check_cvar.empty()) {
    live.push_back(config_.update_check_cvar);
  }
  live.insert(live.end(), config_.extra_cvars.begin(), config_.extra_cvars.end());
  rex::cvar::SaveConfigValues(config_.settings_path, live);
  toml::table table;
  try {
    if (std::filesystem::exists(config_.settings_path)) {
      table = toml::parse_file(config_.settings_path.string());
    }
  } catch (const toml::parse_error& e) {
    REXLOG_WARN("Options: {} unreadable ({}), rewriting the settings it holds",
                config_.settings_path.string(), e.description());
  }
  const bool vsync = vsync_index_ == 1;
  const int scale = scale_index_ + 1;
  // The display as chosen: ApplyDisplay sets those cvars a moment later, on the UI thread, so their
  // values here may still be the old ones (a new screen mode was applied but not kept).
  {
    std::string monitor, mode, refresh, fullscreen;
    DisplayValues(monitor, mode, refresh, fullscreen);
    // monitor 0 (the primary display) stays 0 while the first display is chosen.
    if (!(rex::cvar::Query<int32_t>("monitor") <= 0 && display_index_ == 0)) {
      table.insert_or_assign("monitor", int64_t(std::atoi(monitor.c_str())));
    }
    table.insert_or_assign("fullscreen", fullscreen == "true");
    table.insert_or_assign("fullscreen_mode", mode);
    table.insert_or_assign("fullscreen_refresh_rate", std::strtod(refresh.c_str(), nullptr));
  }
  table.insert_or_assign("vulkan_allow_present_mode_immediate", !vsync);
  table.insert_or_assign("vulkan_allow_present_mode_mailbox", !vsync);
  table.insert_or_assign("resolution", std::string(kResolutions[resolution_index_].resolution));
  if (has_render_height_) {
    table.insert_or_assign("render_height", int64_t(kResolutions[resolution_index_].render_height));
  }
  table.insert_or_assign("draw_resolution_scale_x", int64_t(scale));
  table.insert_or_assign("draw_resolution_scale_y", int64_t(scale));
  table.insert_or_assign("frame_rate_match_display", frame_rate_ == 0);
  table.insert_or_assign("frame_rate_even", frame_rate_ == kAutomaticFrameRate);
  table.insert_or_assign("frame_rate_unlocked", frame_rate_ == kUnlockedFrameRate);
  table.insert_or_assign("video_mode_refresh_rate", double(FixedFrameRate(frame_rate_)));
  table.insert_or_assign("async_shader_compilation", async_shaders_index_ == 1);
  if (has_controls_) {
    table.insert_or_assign("hid_dualsense_hd_haptics", hd_haptics_index_ == 1);
  }
  if (has_button_pictures_) {
    table.insert_or_assign("button_pictures",
                           std::string(kButtonPictures[button_pictures_index_].value));
  }
  if (has_aspect_) {
    table.insert_or_assign("aspect_ratio", std::string(kAspects[aspect_index_].value));
  }
  table.insert_or_assign("audio_force_stereo", speakers_index_ == 0);
  // The display as chosen: ApplyDisplay sets those cvars a moment later, on the UI thread, so their
  // values here may still be the old ones (a new screen mode was applied but not kept).
  {
    std::string monitor, mode, refresh, fullscreen;
    DisplayValues(monitor, mode, refresh, fullscreen);
    // monitor 0 (the primary display) stays 0 while the first display is chosen.
    if (!(rex::cvar::Query<int32_t>("monitor") <= 0 && display_index_ == 0)) {
      table.insert_or_assign("monitor", int64_t(std::atoi(monitor.c_str())));
    }
    table.insert_or_assign("fullscreen", fullscreen == "true");
    table.insert_or_assign("fullscreen_mode", mode);
    table.insert_or_assign("fullscreen_refresh_rate", std::strtod(refresh.c_str(), nullptr));
  }
  std::error_code ec;
  const auto temp = config_.settings_path.string() + ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "# Auto-generated cvar configuration\n" << table << "\n";
    if (!out) {
      REXLOG_ERROR("Options: cannot write {}", temp);
      return;
    }
  }
  std::filesystem::rename(temp, config_.settings_path, ec);
  if (ec) {
    REXLOG_ERROR("Options: cannot replace {}: {}", config_.settings_path.string(), ec.message());
  }
}

void SettingsModel::SaveAll() {
  if (config_.in_game) {
    SaveForNextStart();
    ApplyNow();
    return;
  }
  const bool vsync = vsync_index_ == 1;
  const bool vsync_changed = rex::cvar::Query<bool>("vulkan_allow_present_mode_immediate") == vsync;
  rex::cvar::SetFlagByName("vulkan_allow_present_mode_immediate", vsync ? "false" : "true");
  rex::cvar::SetFlagByName("vulkan_allow_present_mode_mailbox", vsync ? "false" : "true");
  const auto& preset = kResolutions[resolution_index_];
  rex::cvar::SetFlagByName("resolution", preset.resolution);
  if (has_render_height_) {
    rex::cvar::SetFlagByName("render_height", std::to_string(preset.render_height));
  }
  rex::cvar::SetFlagByName("draw_resolution_scale_x", std::to_string(scale_index_ + 1));
  rex::cvar::SetFlagByName("draw_resolution_scale_y", std::to_string(scale_index_ + 1));
  if (has_controls_) {
    rex::cvar::SetFlagByName("hid_dualsense_hd_haptics", hd_haptics_index_ ? "true" : "false");
  }
  rex::cvar::SetFlagByName("frame_rate_match_display", frame_rate_ == 0 ? "true" : "false");
  rex::cvar::SetFlagByName("frame_rate_even",
                           frame_rate_ == kAutomaticFrameRate ? "true" : "false");
  rex::cvar::SetFlagByName("frame_rate_unlocked",
                           frame_rate_ == kUnlockedFrameRate ? "true" : "false");
  rex::cvar::SetFlagByName("video_mode_refresh_rate", std::to_string(FixedFrameRate(frame_rate_)));
  rex::cvar::SetFlagByName("async_shader_compilation", async_shaders_index_ ? "true" : "false");
  if (has_button_pictures_) {
    rex::cvar::SetFlagByName("button_pictures", kButtonPictures[button_pictures_index_].value);
  }
  if (has_aspect_) {
    rex::cvar::SetFlagByName("aspect_ratio", kAspects[aspect_index_].value);
  }
  rex::cvar::SetFlagByName("audio_force_stereo", speakers_index_ == 0 ? "true" : "false");
  if (!game_path_.empty()) {
    rex::cvar::SetFlagByName("game_data_root", game_path_.string());
  }
  if (!config_.settings_path.empty()) {
    std::vector<std::string_view> names = {"monitor",
                                           "fullscreen",
                                           "fullscreen_mode",
                                           "fullscreen_refresh_rate",
                                           "vulkan_allow_present_mode_immediate",
                                           "vulkan_allow_present_mode_mailbox",
                                           "resolution",
                                           "draw_resolution_scale_x",
                                           "draw_resolution_scale_y",
                                           "video_mode_refresh_rate",
                                           "frame_rate_match_display",
                                           "frame_rate_even",
                                           "frame_rate_unlocked",
                                           "async_shader_compilation",
                                           "audio_force_stereo"};
    if (has_controls_) {
      names.push_back("hid_dualsense_hd_haptics");
    }
    if (!game_path_.empty()) {
      names.push_back("game_data_root");
    }
    if (has_button_pictures_) {
      names.push_back("button_pictures");
    }
    if (has_aspect_) {
      names.push_back("aspect_ratio");
    }
    if (has_render_height_) {
      names.push_back("render_height");
    }
    names.insert(names.end(), kLiveCvars.begin(), kLiveCvars.end());
    if (!config_.update_check_cvar.empty()) {
      names.push_back(config_.update_check_cvar);
    }
    names.insert(names.end(), config_.extra_cvars.begin(), config_.extra_cvars.end());
    rex::cvar::SaveConfigValues(config_.settings_path, names);
  }
  if (vsync_changed && window_) {
    Window* window = window_;
    window->app_context().CallInUIThreadDeferred([window]() { window->ReconnectPresenter(); });
  }
}

void LauncherDialog::PollGamepad(ImGuiIO& io) {
  if (!pad_opened_) {
    return;
  }
  // The first connected pad drives the menu.
  SDL_Gamepad* pad = nullptr;
  int count = 0;
  if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
    if (count > 0) {
      pad = SDL_GetGamepadFromID(ids[0]);
      if (!pad) {
        pad = SDL_OpenGamepad(ids[0]);
      }
    }
    SDL_free(ids);
  }
  if (!pad) {
    return;
  }
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  switch (SDL_GetGamepadType(pad)) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
      pad_family_ = PadFamily::kPlayStation;
      break;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      pad_family_ = PadFamily::kNintendo;
      break;
    default:
      pad_family_ = PadFamily::kXbox;
      break;
  }
  // As the game gets it (hid_nintendo_button_labels): on a Nintendo pad by label, A (right)
  // confirms and B (bottom) goes back.
  pad_swap_ab_ = rex::cvar::Query<bool>("hid_nintendo_button_labels") &&
                 SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_SOUTH) ==
                     SDL_GAMEPAD_BUTTON_LABEL_B;
  const SDL_GamepadButton confirm =
      pad_swap_ab_ ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH;
  const SDL_GamepadButton back = pad_swap_ab_ ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST;
  auto button = [&](ImGuiKey key, SDL_GamepadButton b) {
    io.AddKeyEvent(key, SDL_GetGamepadButton(pad, b));
  };
  button(ImGuiKey_GamepadFaceDown, confirm);
  button(ImGuiKey_GamepadFaceRight, back);
  button(ImGuiKey_GamepadFaceUp, SDL_GAMEPAD_BUTTON_NORTH);
  button(ImGuiKey_GamepadDpadUp, SDL_GAMEPAD_BUTTON_DPAD_UP);
  button(ImGuiKey_GamepadDpadDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  button(ImGuiKey_GamepadDpadLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  button(ImGuiKey_GamepadDpadRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  button(ImGuiKey_GamepadStart, SDL_GAMEPAD_BUTTON_START);
  const bool b_down = SDL_GetGamepadButton(pad, back);
  if (options_.in_game && b_down && !pad_b_was_down_ &&
      !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
    close_requested_ = true;
  }
  pad_b_was_down_ = b_down;
  // X (the left face button): Apply, in game. Not passed to ImGui (its X holds for window
  // switching).
  const bool x_down = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST);
  if (options_.in_game && x_down && !pad_x_was_down_ &&
      !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
    apply_requested_ = true;
  }
  pad_x_was_down_ = x_down;
  // Start + Back closes the in-game menu here too: while the game is paused it doesn't poll the
  // controller, so the input system's own chord detection is idle.
  const bool chord_down = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START) &&
                          SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK);
  if (options_.in_game && chord_down && !pad_chord_was_down_) {
    close_requested_ = true;
  }
  pad_chord_was_down_ = chord_down;
  // LB / RB switch tabs.
  const bool lb_down = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
  const bool rb_down = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
  if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
    if (lb_down && !pad_lb_was_down_) {
      tab_request_ = (tab_ + TabCount() - 1) % TabCount();
    } else if (rb_down && !pad_rb_was_down_) {
      tab_request_ = (tab_ + 1) % TabCount();
    }
  }
  pad_lb_was_down_ = lb_down;
  pad_rb_was_down_ = rb_down;
  auto axis = [&](ImGuiKey negative, ImGuiKey positive, SDL_GamepadAxis a) {
    const float v = SDL_GetGamepadAxis(pad, a) / 32767.0f;
    constexpr float kDead = 0.35f;
    const float n = v < -kDead ? std::min(1.0f, (-v - kDead) / (1.0f - kDead)) : 0.0f;
    const float p = v > kDead ? std::min(1.0f, (v - kDead) / (1.0f - kDead)) : 0.0f;
    io.AddKeyAnalogEvent(negative, n > 0.0f, n);
    io.AddKeyAnalogEvent(positive, p > 0.0f, p);
  };
  axis(ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown, SDL_GAMEPAD_AXIS_LEFTY);
  axis(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, SDL_GAMEPAD_AXIS_LEFTX);
}

bool LauncherDialog::DrawCombo(const char* id, int& index, const std::vector<Choice>& choices,
                               bool enabled, float width) {
  bool changed = false;
  index = std::clamp(index, 0, std::max(0, int(choices.size()) - 1));
  ImGui::SetNextItemWidth(width);
  ImGui::BeginDisabled(!enabled || choices.size() < 2);
  const char* preview = choices.empty() ? "" : choices[index].label.c_str();
  // The list gets its own, tighter padding (the panel's would leave a gap and a scrollbar).
  const float s = ImGui::GetStyle().FramePadding.y / 9.0f;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * s, 6.0f * s));
  if (focus_frames_ > 0 && current_row_ >= 0 &&
      current_row_ - first_tab_row_ == REXCVAR_GET(options_menu_focus_row)) {
    ImGui::SetKeyboardFocusHere();
  }
  const bool open = ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLarge);
  ImGui::PopStyleVar();
  // The row's label shows the game's red pill while its field is hovered or focused.
  // One highlight at a time: the focused row while the keyboard / controller is in use, the row
  // under the mouse while the mouse is (a resting pointer no longer competes with the focus).
  if (current_row_ >= 0 && (ImGui::GetIO().NavVisible
                                ? ImGui::IsItemFocused()
                                : ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))) {
    hot_row_next_ = current_row_;
  }
  // Left / right change the value at once, as in the game's own menus (A opens the list). Any focused
  // row: a first d-pad press, before ImGui shows its focus highlight, counts too.
  if (!open && enabled && choices.size() > 1 && ImGui::IsItemFocused()) {
    const bool left = ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, true);
    const bool right = ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) ||
                       ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ||
                       ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, true);
    const int step = right ? 1 : (left ? -1 : 0);
    const int next = std::clamp(index + step, 0, int(choices.size()) - 1);
    if (next != index) {
      index = next;
      changed = true;
    }
  }
  if (open) {
    for (int i = 0; i < int(choices.size()); ++i) {
      const bool selected = i == index;
      if (ImGui::Selectable(choices[i].label.c_str(), selected)) {
        changed = i != index;
        index = i;
      }
      if (selected) {
        ImGui::SetItemDefaultFocus();
      }
      if (!choices[i].tooltip.empty() && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", choices[i].tooltip.c_str());
      }
    }
    ImGui::EndCombo();
  }
  ImGui::EndDisabled();
  return changed;
}

std::vector<SettingsModel::ResolutionOption> SettingsModel::ResolutionOptions() const {
  double aspect = 16.0 / 9.0;
  if (has_aspect_) {
    const std::string_view value = kAspects[aspect_index_].value;
    if (value == "auto") {
      if (display_index_ >= 0 && display_index_ < int(displays_.size()) &&
          displays_[display_index_].height > 0) {
        aspect = double(displays_[display_index_].width) / displays_[display_index_].height;
      }
    } else if (value == "21:9") {
      aspect = 64.0 / 27.0;  // as the game reads it: 2560 x 1080 displays
    } else {
      const auto colon = value.find(':');
      const double x = std::atof(std::string(value.substr(0, colon)).c_str());
      const double y = std::atof(std::string(value.substr(colon + 1)).c_str());
      if (x > 0.0 && y > 0.0) {
        aspect = x / y;
      }
    }
  }
  const int presets = has_render_height_ ? int(std::size(kResolutions)) : kFirstLowEndResolution;
  // In game with a GPU state rebuild: only the sizes of the mode the game runs in. A render scale
  // applies at once; another mode can't (the game sets up its buffers for its mode at start).
  const bool running_mode_only = config_.in_game && bool(config_.reset_gpu_context);
  const std::string running_resolution =
      running_mode_only ? rex::cvar::Query<std::string>("resolution") : std::string();
  const int running_height =
      running_mode_only && has_render_height_ ? rex::cvar::Query<int32_t>("render_height") : 0;
  std::vector<ResolutionOption> out;
  for (int p = 0; p < presets; ++p) {
    if (running_mode_only && (running_resolution != kResolutions[p].resolution ||
                              (has_render_height_ && running_height != kResolutions[p].render_height))) {
      continue;
    }
    if (p == 1 && !REXCVAR_GET(game_has_1080p_mode) && resolution_index_ != 1) {
      continue;  // the game's 1080p mode draws no more pixels than its 720p one
    }
    // Low-end sizes only at 1x: scaled up they are just a slower way to an existing size.
    const int max_scale = p >= kFirstLowEndResolution ? 1 : kMaxRenderScale;
    for (int scale = 1; scale <= max_scale; ++scale) {
      if (running_mode_only &&
          (running_resolution != kResolutions[p].resolution ||
           (has_render_height_ && running_height != kResolutions[p].render_height))) {
        break;  // not the running mode
      }
      int w = 0, h = 0;
      DrawnSizeFor(kResolutions[p], aspect, scale, w, h);
      ResolutionOption o;
      o.preset = p;
      o.scale = scale;
      o.width = w;
      o.height = h;
      const bool current = p == resolution_index_ && scale == scale_index_ + 1;
      bool duplicate = false;
      for (auto& e : out) {
        if (e.width == o.width && e.height == o.height) {
          duplicate = true;
          // Keep the one in use, so opening the menu never changes the setting.
          if (current) {
            e = o;
          }
        }
      }
      if (!duplicate) {
        out.push_back(o);
      }
    }
  }
  std::sort(out.begin(), out.end(), [](const ResolutionOption& a, const ResolutionOption& b) {
    return double(a.width) * a.height < double(b.width) * b.height;
  });
  const double base_pixels = 1280.0 * 720.0;
  for (auto& o : out) {
    const auto& preset = kResolutions[o.preset];
    std::string name = HeightName(o.height);
    if (o.preset >= kFirstLowEndResolution) {
      name = o.height <= 360 ? "very weak GPUs" : "weak GPUs";
    }
    if (o.preset == 0 && o.scale == 1) {
      name = name.empty() ? "original" : name + ", original";
    }
    o.label = fmt::format("{} x {}{}", o.width, o.height, name.empty() ? "" : "  (" + name + ")");
    const double cost = double(o.width) * o.height / base_pixels;
    if (o.preset >= kFirstLowEndResolution) {
      o.tooltip = preset.tooltip;
    } else if (o.scale == 1) {
      o.tooltip = fmt::format("{} Draws {} x {} directly.", preset.tooltip, o.width, o.height);
    } else {
      o.tooltip = fmt::format(
          "The game's {} mode drawn {}x larger, so the picture, HUD and menus are all sharper; "
          "about {:.0f}x the GPU work of 720p.",
          preset.resolution, o.scale, cost);
    }
  }
  return out;
}

std::vector<int> SettingsModel::FrameRates() const {
  std::vector<int> rates = {kAutomaticFrameRate, 0, 60, 120, 144, 165, 240, kUnlockedFrameRate};
  // The display's own rate and its whole fractions: every frame stays up for the same number of
  // refreshes (60 FPS on a 144 Hz display alternates between 2 and 3).
  const float hz = displays_.empty() ? 0.0f : displays_[display_index_].refresh_hz;
  for (int n = 1; hz / float(n) > 60.5f; ++n) {
    if (hz / float(n) < 240.5f) {
      rates.push_back(int(std::lround(hz / float(n))));
    }
  }
  if (frame_rate_ >= 24 && frame_rate_ <= 240) {
    rates.push_back(frame_rate_);  // set by hand in the settings file
  }
  std::sort(rates.begin(), rates.end());
  rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
  return rates;
}

int SettingsModel::FrameRateIndex() const {
  const auto rates = FrameRates();
  const auto it = std::find(rates.begin(), rates.end(), frame_rate_);
  return it == rates.end() ? 0 : int(it - rates.begin());
}

int SettingsModel::DisplayHz() const {
  return displays_.empty() ? 0 : int(std::lround(displays_[display_index_].refresh_hz));
}

std::string SettingsModel::FrameRateLabel(int rate) const {
  if (rate == 60) {
    return "60 FPS (Recommended)";  // the console's rate (games where 60 isn't right hide the row)
  }
  if (rate == kUnlockedFrameRate) {
    return "Unlocked";
  }
  if (rate > 0) {
    return fmt::format("{} FPS", rate);
  }
  if (rate == kAutomaticFrameRate) {
    const double hz = displays_.empty() ? 0.0 : displays_[display_index_].refresh_hz;
    return fmt::format("Automatic ({:.4g})",
                       variable_refresh_index_ ? 60.0 : EvenFrameRateNear60(hz));
  }
  return DisplayHz() ? fmt::format("Match display ({})",
                                   std::lround(EvenFrameRateFor(displays_[display_index_].refresh_hz)))
                     : std::string("Match display");
}

std::vector<SettingsModel::Choice> SettingsModel::RefreshChoices() const {
  const auto& display = displays_[display_index_];
  std::vector<Choice> choices;
  const std::string current =
      display.refresh_hz > 0.0f ? FormatHz(display.refresh_hz) : std::string("current");
  if (screen_mode_index_ != 2) {
    choices.push_back({fmt::format("Desktop ({})", current),
                       "Windowed and borderless use the desktop's refresh rate."});
    return choices;
  }
  choices.push_back({fmt::format("Current ({})", current), ""});
  for (float hz : display.refresh_rates) {
    choices.push_back({FormatHz(hz), ""});
  }
  return choices;
}

std::vector<SettingsModel::Row> SettingsModel::Rows() const {
  std::vector<Row> rows;
  auto add = [&](const char* page, const char* key, const char* label, std::string help,
                 bool restart, std::vector<std::string> choices, int index) {
    rows.push_back({key, page, label, std::move(help), restart, std::move(choices), index});
    rows.back().index = std::clamp(index, 0, std::max(0, int(rows.back().choices.size()) - 1));
  };
  auto labels = [](const auto& table) {
    std::vector<std::string> out;
    for (const auto& e : table) {
      out.push_back(e.label);
    }
    return out;
  };

  // Display.
  add("Display", "screen_mode", "Screen mode",
      "Borderless covers the screen; exclusive also lets you pick the refresh rate.", false,
      {"Windowed", "Borderless", "Exclusive"}, screen_mode_index_);
  {
    std::vector<std::string> names;
    for (size_t i = 0; i < displays_.size(); ++i) {
      std::string name = displays_[i].name;
      if (name.size() > 14) {
        name = name.substr(0, 14);
      }
      names.push_back(fmt::format("{}: {}", i + 1, name));
    }
    add("Display", "display", "Display", "The monitor the game is shown on.", false,
        std::move(names), display_index_);
  }
  {
    const auto& display = displays_[display_index_];
    std::vector<std::string> rates = {
        display.refresh_hz > 0.0f ? fmt::format("Current ({})", FormatHz(display.refresh_hz))
                                  : std::string("Current")};
    for (float hz : display.refresh_rates) {
      rates.push_back(FormatHz(hz));
    }
    refresh_rows_ = int(rates.size());
    add("Display", "refresh_rate", "Refresh rate",
        "Exclusive fullscreen only; windowed and borderless use the desktop's rate.", false,
        std::move(rates), refresh_index_);
  }
  add("Display", "vsync", "Vsync", "On: no tearing, slightly more latency.", false, {"Off", "On"},
      vsync_index_);
  if (has_aspect_) {
    std::vector<std::string> aspects;
    for (int row : aspect_rows_) {
      const auto& a = kAspects[row];
      aspects.push_back(std::string_view(a.value) == "auto" ? std::string("Auto") : a.value);
    }
    add("Display", "aspect_ratio",
        config_.aspect_label.empty() ? "Aspect ratio" : config_.aspect_label.c_str(),
        !config_.aspect_help.empty()
            ? config_.aspect_help
            : "Wider shapes show more of the pitch; the menus stay 16:9. Auto: your display's shape.",
        true, std::move(aspects), AspectRow());
  }
  add("Display", "fps_counter", "Performance overlay",
      "Basic: frame rate. Advanced: also frame time, CPU, GPU, memory, temperatures and power.",
      false, {"Off", "Basic", "Advanced"}, fps_index_);

  // Graphics.
  {
    resolution_rows_ = ResolutionOptions();
    std::vector<std::string> sizes;
    int selected = 0;
    for (size_t i = 0; i < resolution_rows_.size(); ++i) {
      const auto& o = resolution_rows_[i];
      sizes.push_back(fmt::format("{} x {}", o.width, o.height));
      if (o.preset == resolution_index_ && o.scale == scale_index_ + 1) {
        selected = int(i);
      }
    }
    add("Graphics", "resolution", "Resolution",
        "The size everything is drawn at, menus too. 1280 x 720 as on the console; the smallest "
        "sizes are for weak GPUs.",
        !(config_.in_game && config_.reset_gpu_context), std::move(sizes), selected);
  }
  if (REXCVAR_GET(game_frame_rate_choice)) {
    frame_rate_rows_ = FrameRates();
    std::vector<std::string> rates;
    for (int rate : frame_rate_rows_) {
      rates.push_back(FrameRateLabel(rate));
    }
    add("Performance", "frame_rate", "Frame rate",
        DisplayHz() > 60
            ? fmt::format("Automatic: 60 as on the console, or the nearest rate above it that your "
                          "{} Hz display shows evenly. The game keeps its normal speed.",
                          DisplayHz())
            : std::string("Automatic: 60 as on the console. Higher rates need a display that runs "
                          "at them; the game keeps its normal speed."),
        true, std::move(rates), FrameRateIndex());
  }
  if (has_smooth_pacing_) {
    add("Performance", "frame_pacing", "Frame pacing",
        "Smooth: even motion at any frame rate, and a late frame is shown at once. Console: a "
        "late frame waits for the next refresh.",
        false, {"Console", "Smooth"}, smooth_pacing_index_);
  }
  add("Performance", "display_sync", "Display type",
      "Variable: for G-Sync, FreeSync and VRR displays, which refresh when the game has a new "
      "frame.",
      false, {"Fixed refresh", "Variable refresh"}, variable_refresh_index_);
  add("Performance", "new_shaders", "New shaders",
      "At once: built when first seen, a short hitch if it takes long. Background: no hitch, but "
      "the object can appear a moment late.",
      false, {"At once", "In background"}, async_shaders_index_);
  add("Graphics", "texture_filtering", "Texture filtering",
      "Anisotropic filtering: sharper ground and walls at shallow angles.", false,
      {"Game default", "2x", "4x", "8x", "16x"}, aniso_index_);

  // Audio.
  if (has_audio_volume_) {
    std::vector<std::string> volumes = {"Off"};
    for (int v = 1; v <= 10; ++v) {
      volumes.push_back(fmt::format("{}%", v * 10));
    }
    add("Audio", "volume", "Volume",
        "Everything the game plays. Music, effects and speech also have their own levels in "
        "GAME SETTINGS.",
        false, std::move(volumes), volume_index_);
  }
  add("Audio", "speakers", "Speakers",
      "Stereo: the game's 5.1 mix folded to two channels. Surround: its own 5.1 mix.", false,
      {"Stereo", "Surround 5.1"}, speakers_index_);
  if (has_controls_) {
    add("Audio", "hd_haptics", "DualSense haptics",
        "HD haptics on the DualSense's voice coils; needs renhdrum.dll beside the game "
        "(Windows, Steam Input off).",
        false, {"Off", "On"}, hd_haptics_index_);
  }

  // Controller.
  if (has_controls_) {
    std::vector<std::string> vibration;
    for (const auto& v : kVibration) {
      vibration.push_back(v.strength == 0 ? std::string("Off") : fmt::format("{}%", v.strength));
    }
    add("Controller", "vibration", "Vibration", "Rumble strength; 100% as on the console.", false,
        std::move(vibration), vibration_index_);
    add("Controller", "trigger_effects", "Trigger effects",
        "Resistance: the DualSense's triggers push back. Vibrate: the triggers buzz with the "
        "rumble.",
        false, {"Off", "Resistance", "Vibrate"}, trigger_index_);
    std::vector<std::string> lights = labels(kLightBars);
    lights[0] = "Default";
    add("Controller", "light_bar", "Light bar", "DualSense and DualShock 4 light bar colour.",
        false, std::move(lights), light_index_);
    std::vector<std::string> deadzones;
    for (int d : kDeadzones) {
      deadzones.push_back(d == 0 ? std::string("Game default") : fmt::format("{}%", d));
    }
    add("Controller", "stick_deadzone", "Stick deadzone",
        "Ignores small stick movements: for worn sticks that drift.", false,
        std::move(deadzones), deadzone_index_);
    if (has_button_pictures_) {
      add("Controller", "button_pictures", "Button pictures",
          "The buttons the game shows. Auto: the first controller connected.", true,
          {"Auto", "Xbox", "PlayStation", "Nintendo"}, button_pictures_index_);
    }
    add("Controller", "nintendo_buttons", "Nintendo buttons",
        "Switch pads. By position: the bottom button confirms, as on an Xbox pad. By label: A "
        "confirms.",
        false, {"By position", "By label"}, nintendo_index_);
  }

  // Updates.
  if (!config_.update_check_cvar.empty()) {
    add("Updates", "update_check", "Check at start",
        "Asks GitHub once at start whether a newer version is out.", false, {"Off", "On"},
        update_check_index_);
  }
  for (Row& row : rows) {
    row.restart = RestartInGame(row.key, row.restart);
  }
  return rows;
}

bool SettingsModel::Choose(std::string_view key, int index) {
  auto pick = [&](int& field, int count) {
    field = std::clamp(index, 0, std::max(0, count - 1));
  };
  if (key == "screen_mode") {
    pick(screen_mode_index_, 3);
    ApplyDisplay();
  } else if (key == "display") {
    pick(display_index_, int(displays_.size()));
    refresh_index_ = 0;
    ApplyDisplay();
  } else if (key == "refresh_rate") {
    pick(refresh_index_, refresh_rows_);
    ApplyDisplay();
  } else if (key == "vsync") {
    pick(vsync_index_, 2);
  } else if (key == "aspect_ratio") {
    int row = 0;
    pick(row, int(aspect_rows_.size()));
    aspect_index_ = aspect_rows_[row];
  } else if (key == "fps_counter") {
    pick(fps_index_, 3);
    ApplyLive();
  } else if (key == "resolution") {
    if (index < 0 || index >= int(resolution_rows_.size())) {
      return false;
    }
    resolution_index_ = resolution_rows_[index].preset;
    scale_index_ = resolution_rows_[index].scale - 1;
  } else if (key == "frame_rate") {
    if (index < 0 || index >= int(frame_rate_rows_.size())) {
      return false;
    }
    frame_rate_ = frame_rate_rows_[index];
  } else if (key == "frame_pacing") {
    pick(smooth_pacing_index_, 2);
    ApplyLive();
  } else if (key == "display_sync") {
    pick(variable_refresh_index_, 2);
    ApplyLive();
  } else if (key == "new_shaders") {
    pick(async_shaders_index_, 2);
  } else if (key == "texture_filtering") {
    pick(aniso_index_, int(std::size(kAniso)));
    ApplyLive();
  } else if (key == "volume") {
    pick(volume_index_, 11);
    ApplyLive();
  } else if (key == "speakers") {
    pick(speakers_index_, 2);
  } else if (key == "hd_haptics") {
    pick(hd_haptics_index_, 2);
  } else if (key == "vibration") {
    pick(vibration_index_, int(std::size(kVibration)));
    ApplyLive();
    if (kVibration[vibration_index_].strength > 0) {
      rex::cvar::InvokeCommand("hid_test_rumble", "");  // feel the new strength
    }
  } else if (key == "trigger_effects") {
    pick(trigger_index_, int(std::size(kTriggerEffects)));
    ApplyLive();
  } else if (key == "light_bar") {
    pick(light_index_, int(std::size(kLightBars)));
    ApplyLive();
  } else if (key == "stick_deadzone") {
    pick(deadzone_index_, int(std::size(kDeadzones)));
    ApplyLive();
  } else if (key == "button_pictures") {
    pick(button_pictures_index_, int(std::size(kButtonPictures)));
  } else if (key == "nintendo_buttons") {
    pick(nintendo_index_, 2);
    ApplyLive();
  } else if (key == "update_check" && !config_.update_check_cvar.empty()) {
    pick(update_check_index_, 2);
    rex::cvar::SetFlagByName(config_.update_check_cvar, update_check_index_ ? "true" : "false");
  } else {
    return false;
  }
  return true;
}

bool SettingsModel::RestartInGame(std::string_view key, bool restart) const {
  if (!config_.in_game) {
    return restart;
  }
  if (key == "vsync" || key == "frame_rate" || key == "new_shaders" || key == "speakers" ||
      key == "hd_haptics") {
    return false;
  }
  if (key == "resolution") {
    return !config_.reset_gpu_context;
  }
  if (key == "aspect_ratio") {
    return !config_.apply_aspect_ratio;
  }
  return restart;
}

void SettingsModel::ApplyNow() {
  const int scale = scale_index_ + 1;
  // A new render scale at the resolution preset the game runs at: the GPU's host state is rebuilt
  // with it after the current frame (the game's own resolution still needs a restart).
  const auto& running_preset = kResolutions[resolution_index_];
  if (config_.reset_gpu_context &&
      rex::cvar::Query<std::string>("resolution") == running_preset.resolution &&
      (!has_render_height_ ||
       rex::cvar::Query<int32_t>("render_height") == running_preset.render_height) &&
      (rex::cvar::Query<int32_t>("draw_resolution_scale_x") != scale ||
       rex::cvar::Query<int32_t>("draw_resolution_scale_y") != scale)) {
    const std::string old_x = rex::cvar::GetFlagByName("draw_resolution_scale_x");
    const std::string old_y = rex::cvar::GetFlagByName("draw_resolution_scale_y");
    rex::cvar::SetFlagByName("draw_resolution_scale_x", std::to_string(scale));
    rex::cvar::SetFlagByName("draw_resolution_scale_y", std::to_string(scale));
    if (config_.reset_gpu_context()) {
      REXLOG_INFO("Options: render scale {} applied now", scale);
    } else {
      rex::cvar::SetFlagByName("draw_resolution_scale_x", old_x);
      rex::cvar::SetFlagByName("draw_resolution_scale_y", old_y);
    }
  }
  // The frame rate: the guest vblank follows video_mode_refresh_rate.
  {
    const bool match = frame_rate_ == 0;
    const bool even = frame_rate_ == kAutomaticFrameRate;
    const bool unlocked = frame_rate_ == kUnlockedFrameRate;
    const double rate = unlocked ? 240.0 : double(FixedFrameRate(frame_rate_));
    if (rex::cvar::Query<bool>("frame_rate_match_display") != match ||
        rex::cvar::Query<bool>("frame_rate_even") != even ||
        rex::cvar::Query<bool>("frame_rate_unlocked") != unlocked ||
        (!match && !even &&
         std::abs(rex::cvar::Query<double>("video_mode_refresh_rate") - rate) > 0.01)) {
      rex::cvar::SetFlagByName("frame_rate_match_display", match ? "true" : "false");
      rex::cvar::SetFlagByName("frame_rate_even", even ? "true" : "false");
      rex::cvar::SetFlagByName("frame_rate_unlocked", unlocked ? "true" : "false");
      rex::cvar::SetFlagByName("video_mode_refresh_rate", fmt::format("{}", rate));
      ResolveFrameRateForDisplay();
      REXLOG_INFO("Options: frame rate {:.2f} FPS applied now",
                  rex::cvar::Query<double>("video_mode_refresh_rate"));
    }
  }
  // The picture shape, when the game can apply it now.
  if (has_aspect_ && config_.apply_aspect_ratio &&
      rex::cvar::Query<std::string>("aspect_ratio") != kAspects[aspect_index_].value) {
    rex::cvar::SetFlagByName("aspect_ratio", kAspects[aspect_index_].value);
    config_.apply_aspect_ratio();
    REXLOG_INFO("Options: picture shape {} applied now", kAspects[aspect_index_].value);
  }
  // New pipelines read async_shader_compilation as they are made; the present mode is picked when
  // the presenter reconnects to the window (a new swapchain).
  rex::cvar::SetFlagByName("async_shader_compilation", async_shaders_index_ == 1 ? "true" : "false");
  const bool vsync = vsync_index_ == 1;
  if (rex::cvar::Query<bool>("vulkan_allow_present_mode_immediate") == vsync) {
    rex::cvar::SetFlagByName("vulkan_allow_present_mode_immediate", vsync ? "false" : "true");
    rex::cvar::SetFlagByName("vulkan_allow_present_mode_mailbox", vsync ? "false" : "true");
    if (window_) {
      Window* window = window_;
      window->app_context().CallInUIThreadDeferred([window]() { window->ReconnectPresenter(); });
    }
  }
  // Speakers and DualSense haptics: their change callbacks reopen the sound output
  // (sdl_audio_driver) and attach or detach the pad's haptics (dualsense_haptics).
  if (rex::cvar::Query<bool>("audio_force_stereo") != (speakers_index_ == 0)) {
    rex::cvar::SetFlagByName("audio_force_stereo", speakers_index_ == 0 ? "true" : "false");
    REXLOG_INFO("Options: speakers {} applied now", speakers_index_ == 0 ? "stereo" : "5.1");
  }
  if (has_controls_ && rex::cvar::GetFlagInfo("hid_dualsense_hd_haptics") &&
      rex::cvar::Query<bool>("hid_dualsense_hd_haptics") != (hd_haptics_index_ == 1)) {
    rex::cvar::SetFlagByName("hid_dualsense_hd_haptics", hd_haptics_index_ == 1 ? "true" : "false");
  }
}

SettingsModel::Snapshot SettingsModel::TakeSnapshot() const {
  Snapshot snapshot;
  for (const Row& row : Rows()) {
    snapshot.emplace_back(row.key, row.index);
  }
  return snapshot;
}

void SettingsModel::RestoreSnapshot(const Snapshot& snapshot) {
  // Twice: some lists depend on other rows (refresh rates on the display, resolution sizes on the
  // picture shape), so a row put back before the one it depends on is set again with its own list.
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& [key, index] : snapshot) {
      for (const Row& row : Rows()) {
        if (row.key == key) {
          if (row.index != index) {
            Choose(key, index);
          }
          break;
        }
      }
    }
  }
}

void SettingsModel::HoldChanges(bool hold) {
  hold_ = hold;
  applied_ = hold ? TakeSnapshot() : Snapshot();
}

bool SettingsModel::HasPendingChanges() const {
  return hold_ && TakeSnapshot() != applied_;
}

void SettingsModel::ApplyChanges() {
  const Snapshot now = TakeSnapshot();
  auto changed = [&](std::string_view key) {
    auto find = [&](const Snapshot& s) {
      for (const auto& [k, index] : s) {
        if (k == key) {
          return index;
        }
      }
      return -1;
    };
    return applied_.empty() || find(now) != find(applied_);
  };
  const bool held = hold_;
  hold_ = false;
  if (changed("screen_mode") || changed("display") || changed("refresh_rate")) {
    ApplyDisplay();
  }
  ApplyLive();
  if (!config_.update_check_cvar.empty()) {
    rex::cvar::SetFlagByName(config_.update_check_cvar, update_check_index_ ? "true" : "false");
  }
  SaveAll();
  hold_ = held;
  applied_ = held ? now : Snapshot();
  REXLOG_INFO("Options: changes applied");
}

void SettingsModel::RevertChanges() {
  if (!hold_ || applied_.empty()) {
    return;
  }
  RestoreSnapshot(applied_);
  REXLOG_INFO("Options: changes put back");
}

bool SettingsModel::NeedsRestart(std::string_view key) const {
  for (const Row& row : Rows()) {
    if (row.key == key) {
      return row.restart;
    }
  }
  return false;
}

void LauncherDialog::OnDraw(ImGuiIO& io) {
  // This menu sizes everything, text included, from the window's height (laid out for 1080p,
  // scaled with the screen). The drawer's FontScaleDpi (the OS display scale, for dialogs authored
  // in logical units) would enlarge the text a second time: at 4K and 175% Windows scaling it no
  // longer fit its rows and buttons (issue #7). Off while this menu draws.
  struct FontDpiOff {
    float saved = ImGui::GetStyle().FontScaleDpi;
    FontDpiOff() { ImGui::GetStyle().FontScaleDpi = 1.0f; }
    ~FontDpiOff() { ImGui::GetStyle().FontScaleDpi = saved; }
  } font_dpi_off;
  if (first_frame_) {
    saved_config_flags_ = io.ConfigFlags;
    saved_backend_flags_ = io.BackendFlags;
  }
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  PollGamepad(io);
  PollPicker();

  // Slide and fade in; on Play / Back / Quit, slide out first, then act.
  const double now = ImGui::GetTime();
  if (open_time_ < 0.0) {
    open_time_ = now;
  }
  if (pending_action_ && now - closing_since_ >= kCloseSeconds) {
    const int action = pending_action_;
    pending_action_ = 0;
    if (action == 1) {
      if (!options_.in_game) {
        SaveAll();  // in game the choices were applied (or put back) when leaving was asked
      }
      PlayCallback play_callback = play_;
      std::filesystem::path game = game_path_;
      if (play_callback) {
        play_callback(game);
      }
    } else if (action == 2 && quit_) {
      quit_();
    }
  }
  float anim = float(std::clamp((now - open_time_) / kOpenSeconds, 0.0, 1.0));
  anim = 1.0f - (1.0f - anim) * (1.0f - anim) * (1.0f - anim);  // ease out
  float slide = 1.0f - anim;
  if (closing_since_ >= 0.0) {
    const float c = float(std::clamp((now - closing_since_) / kCloseSeconds, 0.0, 1.0));
    anim = std::min(anim, 1.0f - c * c);
    slide = -c;
  }
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::max(anim, 0.0f));
  row_counter_ = 0;
  current_row_ = -1;

  const ImVec2 display = io.DisplaySize;
  // Laid out for 1080p; scaled with the window, kept readable on the Deck's 800p panel.
  // At 720 lines the launcher's page only fits a little smaller.
  const float s = std::clamp(display.y / 1080.0f, display.y < 760.0f ? 0.70f : 0.75f, 3.0f);
  ImGuiDrawer* drawer = imgui_drawer();
  ImFont* font = drawer->ui_font();
  ImFont* font_semibold = drawer->ui_font_semibold() ? drawer->ui_font_semibold() : font;
  ImFont* font_bold = drawer->ui_font_bold() ? drawer->ui_font_bold() : font_semibold;
  // The condensed display face for headings, tabs, row labels and buttons (upper case, as the
  // game sets them); the bold UI font without it.
  ImFont* font_display = display_font_ ? display_font_ : font_bold;
  const bool condensed = display_font_ != nullptr;
  auto caps = [condensed](const char* text) {
    return condensed ? Upper(text) : std::string(text);
  };

  // Backdrop.
  ImDrawList* bg = ImGui::GetBackgroundDrawList();
  // The launcher covers the screen; in the game, the game stays visible behind a dim scrim.
  const float backdrop_alpha = options_.in_game ? 0.55f : 1.0f;
  ImVec4 top = kBackdropTop, bottom = kBackdropBottom;
  top.w = bottom.w = backdrop_alpha;
  bg->AddRectFilledMultiColor(ImVec2(0, 0), display, ImGui::GetColorU32(top),
                              ImGui::GetColorU32(top), ImGui::GetColorU32(bottom),
                              ImGui::GetColorU32(bottom));
  bg->AddRectFilled(ImVec2(0, 0), ImVec2(display.x, 4.0f * s), ImGui::GetColorU32(kAccent));

  const float panel_w = std::min(display.x - 32.0f * s, 860.0f * s);
  ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f - slide * 70.0f * s, display.y * 0.5f),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(panel_w, 0.0f), ImGuiCond_Always);

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(40.0f * s, 34.0f * s));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * s);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * s);
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f * s);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f * s, 9.0f * s));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f * s, 12.0f * s));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.93f, 0.89f, 0.78f, 0.99f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.36f, 0.26f, 0.16f, 0.35f));
  ImGui::PushStyleColor(ImGuiCol_Text, kText);
  ImGui::PushStyleColor(ImGuiCol_TextDisabled, kTextDim);
  ImGui::PushStyleColor(ImGuiCol_FrameBg, kField);
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, kFieldHover);
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, kFieldHover);
  ImGui::PushStyleColor(ImGuiCol_Button, kField);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kFieldHover);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, kFieldHover);
  ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.30f));
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.40f));
  ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.55f));
  ImGui::PushStyleColor(ImGuiCol_NavCursor, kAccent);
  ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.36f, 0.26f, 0.16f, 0.30f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.36f, 0.26f, 0.16f, 0.30f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.36f, 0.26f, 0.16f, 0.45f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, kAccent);
  ImGui::PushFont(font, 19.0f * s);

  ImGui::Begin("##launcher", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);

  // The parchment, behind everything in the window (its size is last frame's).
  {
    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    if (size.y > 1.0f) {
      DrawParchment(ImGui::GetWindowDrawList(), pos, ImVec2(pos.x + size.x, pos.y + size.y), s);
    }
  }

  // Heading: big, outlined, upper case, like the game's "GAME PAUSED".
  {
    const std::string title = Upper(options_.title);
    const float size = (condensed ? 96.0f : 62.0f) * s;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 extent = font_display->CalcTextSizeA(size, FLT_MAX, 0.0f, title.c_str());
    // Over the panel's top-left edge, as the game sets its menu titles.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRectFullScreen();
    const float lift = (condensed ? 74.0f : 56.0f) * s;
    OutlinedText(dl, font_display, size, ImVec2(at.x - 18.0f * s, at.y - lift), title.c_str(),
                 3.2f * s);
    dl->PopClipRect();
    ImGui::Dummy(ImVec2(extent.x, std::max(1.0f, extent.y - 54.0f * s)));
  }
  ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
  ImGui::TextUnformatted(options_.subtitle.c_str());
  ImGui::PopStyleColor();
  // A newer release (launcher only): one line and a button that opens its page in the browser.
  if (!options_.in_game && options_.update_notice) {
    std::string version, url;
    {
      std::lock_guard lock(options_.update_notice->mutex);
      version = options_.update_notice->version;
      url = options_.update_notice->url;
    }
    if (!version.empty()) {
      ImGui::Dummy(ImVec2(0, 2.0f * s));
      ImGui::PushStyleColor(ImGuiCol_Text, kGood);
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted(fmt::format("Version {} is available.", version).c_str());
      ImGui::PopStyleColor();
      ImGui::SameLine();
      if (ImGui::SmallButton("Updates")) {
        tab_request_ = kUpdatesTab;
      }
    }
  }
  ImGui::Dummy(ImVec2(0, 8.0f * s));

  const float content_w = ImGui::GetContentRegionAvail().x;
  const float label_w = 290.0f * s;
  // SameLine / SetCursorPosX positions count from the window edge, padding included.
  const float field_x = ImGui::GetCursorStartPos().x + label_w;
  const float field_w = content_w - label_w;

  auto section = [&](const char* name) {
    ImGui::Dummy(ImVec2(0, 6.0f * s));
    ImGui::PushFont(font_display, (condensed ? 20.0f : 14.0f) * s);
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    ImGui::TextUnformatted(name);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::Separator();
  };
  // In the game every row says when it takes effect: NOW (at once) or RESTART (the next time the
  // game starts). The launcher applies everything at Play, so it shows no tags.
  enum class Applies { kNow, kRestart, kNone };
  auto row_label = [&](const char* label, Applies applies = Applies::kNone) {
    const float row_y = ImGui::GetCursorPosY();
    current_row_ = row_counter_++;
    const bool hot = current_row_ == hot_row_;
    if (hot) {
      // The game's selection: a red pill with the (A) button glyph.
      ImDrawList* dl = ImGui::GetWindowDrawList();
      const ImVec2 p0 = ImGui::GetCursorScreenPos();
      const float hgt = ImGui::GetFrameHeight();
      const float pill_w = (options_.in_game ? 184.0f : 270.0f) * s;
      dl->AddRectFilled(p0, ImVec2(p0.x + pill_w, p0.y + hgt), ImGui::GetColorU32(kAccent),
                        hgt * 0.5f);
      const ImVec2 c(p0.x + hgt * 0.5f, p0.y + hgt * 0.5f);
      dl->AddCircleFilled(c, 9.0f * s, ImGui::GetColorU32(kTextLight));
      if (pad_family_ == PadFamily::kPlayStation) {
        // The cross button.
        const float r = 4.2f * s;
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r),
                    ImGui::GetColorU32(kAccent), 2.2f * s);
        dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r),
                    ImGui::GetColorU32(kAccent), 2.2f * s);
      } else {
        // Xbox A; on a Nintendo pad the confirm button's own label.
        const char* glyph =
            pad_family_ == PadFamily::kNintendo && !pad_swap_ab_ ? "B" : "A";
        const float gs = 13.0f * s;
        const ImVec2 gsz = font_bold->CalcTextSizeA(gs, FLT_MAX, 0.0f, glyph);
        dl->AddText(font_bold, gs, ImVec2(c.x - gsz.x * 0.5f, c.y - gsz.y * 0.5f),
                    ImGui::GetColorU32(kAccent), glyph);
      }
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + hgt * 0.5f + 16.0f * s);
      ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
    }
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(condensed ? font_display : font_semibold, condensed ? 27.0f * s : 0.0f);
    ImGui::TextUnformatted(caps(label).c_str());
    ImGui::PopFont();
    if (hot) {
      ImGui::PopStyleColor();
    }
    // In game every change waits for Apply: only rows that still need a restart are tagged.
    if (options_.in_game && applies == Applies::kRestart) {
      ImGui::SameLine(ImGui::GetCursorStartPos().x + 192.0f * s);
      ImGui::PushFont(font_display, (condensed ? 17.0f : 12.0f) * s);
      const bool now = applies == Applies::kNow;
      ImGui::PushStyleColor(ImGuiCol_Text, hot ? kTextLight
                                           : now ? ImVec4(kGood.x, kGood.y, kGood.z, 0.9f)
                                                 : ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.9f));
      // Centred on the row's text (the tag font is smaller).
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetStyle().FramePadding.y + 1.0f * s);
      ImGui::TextUnformatted(now ? "NOW" : "RESTART");
      ImGui::PopStyleColor();
      ImGui::PopFont();
    }
    // From this window's own start: inside the tab body (a child with no padding) field_x, which
    // counts the panel's padding, would push the field past the edge and scroll the child.
    ImGui::SameLine(ImGui::GetCursorStartPos().x + label_w);
    ImGui::SetCursorPosY(row_y);  // the field lines up with the label, not the tag
  };
  auto note = [&](const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + content_w);
    ImGui::PushFont(nullptr, 16.0f * s);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
  };

  // Game (the launcher only: the running game keeps its disc).
  if (!options_.in_game) {
  section("GAME");
  row_label("Game");
  {
    const float button_w = 170.0f * s;
    const float folder_w = 120.0f * s;
    std::string shown = game_path_.empty() ? std::string("Not selected")
                                           : game_path_.filename().string();
    if (shown.empty()) {
      shown = game_path_.string();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, game_path_.empty() ? kTextDim : kText);
    ImGui::SetNextItemWidth(field_w - button_w - folder_w - 2 * ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginDisabled();
    ImGui::InputText("##game", shown.data(), shown.size() + 1, ImGuiInputTextFlags_ReadOnly);
    ImGui::EndDisabled();
    ImGui::PopStyleColor();
    if (!game_path_.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip("%s", game_path_.string().c_str());
    }
    ImGui::SameLine();
    bool picker_open;
    {
      std::lock_guard lock(picker_->mutex);
      picker_open = picker_->open;
    }
    ImGui::BeginDisabled(picker_open);
    if (ImGui::Button(picker_open ? "Selecting..." : "Select ISO...", ImVec2(button_w, 0))) {
      OpenPicker(false);
    }
    ImGui::SameLine();
    if (ImGui::Button("Folder...", ImVec2(folder_w, 0))) {
      OpenPicker(true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip("A folder the game was extracted to (the one with default.xex)");
    }
    ImGui::EndDisabled();
  }
  ImGui::SetCursorPosX(field_x);
  ImGui::PushStyleColor(ImGuiCol_Text, game_check_.ok   ? (game_check_.warning ? kWarn : kGood)
                                       : game_path_.empty() ? kTextDim
                                                            : kBad);
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + field_w);
  ImGui::PushFont(nullptr, 16.0f * s);
  ImGui::TextUnformatted(game_check_.message.c_str());
  ImGui::PopFont();
  ImGui::PopTextWrapPos();
  ImGui::PopStyleColor();
  // Setup flow: the shaders, prepared as soon as the game checks out.
  if (options_.shaders_ready && options_.build_shaders_args && game_check_.ok) {
    PollShaderBuild();
    if (!shader_build_ && !played_ && !options_.shaders_ready(game_path_)) {
      StartShaderBuild();
    }
    row_label("Shaders");
    const bool running = shader_build_ && shader_build_->process;
    if (running) {
      const float part = shader_build_->total
                             ? float(shader_build_->done) / float(shader_build_->total)
                             : 0.0f;
      const std::string text =
          shader_build_->total
              ? fmt::format("Preparing every shader for this PC: {} of {}", shader_build_->done,
                            shader_build_->total)
              : std::string("Reading the game's files");
      ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kAccent);
      ImGui::ProgressBar(part, ImVec2(field_w, ImGui::GetFrameHeight()), text.c_str());
      ImGui::PopStyleColor();
    } else {
      const bool ok = !shader_build_ || shader_build_->ok;
      const std::string text = !shader_build_ ? std::string("Prepared for this PC")
                               : shader_build_->ok
                                   ? shader_build_->message
                                   : shader_build_->message +
                                         ". You can still play: shaders are then built as the "
                                         "game first needs them.";
      ImGui::AlignTextToFramePadding();
      ImGui::PushStyleColor(ImGuiCol_Text, ok ? kGood : kBad);
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + field_w);
      ImGui::TextUnformatted(text.c_str());
      ImGui::PopTextWrapPos();
      ImGui::PopStyleColor();
    }
  }
  }

  // Settings, one tab per area. The body has a fixed height so the panel doesn't jump between tabs.
  if (ImGui::IsKeyPressed(ImGuiKey_PageUp, false)) {
    tab_request_ = (tab_ + TabCount() - 1) % TabCount();
  } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown, false)) {
    tab_request_ = (tab_ + 1) % TabCount();
  }
  ImGui::Dummy(ImVec2(0, 4.0f * s));
  ImGui::PushStyleColor(ImGuiCol_Tab, kInk);
  ImGui::PushStyleColor(ImGuiCol_TabHovered, kAccentHover);
  ImGui::PushStyleColor(ImGuiCol_TabSelected, kAccent);
  ImGui::PushStyleColor(ImGuiCol_TabSelectedOverline, kAccent);
  ImGui::PushStyleColor(ImGuiCol_TabDimmed, kInk);
  ImGui::PushStyleColor(ImGuiCol_TabDimmedSelected, kAccent);
  ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(22.0f * s, 9.0f * s));
  ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 16.0f * s);
  ImGui::PushStyleVar(ImGuiStyleVar_TabBarBorderSize, 0.0f);
  ImGui::PushFont(font_display, (condensed ? 27.0f : 18.0f) * s);
  // The first frame opens on the remembered tab. A requested tab (first frame, LB / RB, PgUp /
  // PgDn) is shown at once and kept requested until ImGui reports it selected (it shows the first
  // tab on its first frame); otherwise tab_ follows ImGui (mouse clicks).
  const int request = first_frame_ ? tab_ : tab_request_;
  int imgui_selected = -1;
  if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_FittingPolicyShrink)) {
    for (int t = 0; t < TabCount(); ++t) {
      const ImGuiTabItemFlags flags = request == t ? ImGuiTabItemFlags_SetSelected : 0;
      const std::string tab_label = Upper(kTabs[t]) + "###tab" + std::to_string(t);
      if (ImGui::BeginTabItem(tab_label.c_str(), nullptr, flags)) {
        imgui_selected = t;
        ImGui::EndTabItem();
      }
    }
    ImGui::EndTabBar();
  }
  const int shown = request >= 0 ? request : (imgui_selected >= 0 ? imgui_selected : tab_);
  tab_request_ = request >= 0 && imgui_selected != request ? request : -1;
  if (shown != tab_) {
    tab_ = shown;
    REXCVAR_SET(options_menu_tab, shown);
  }
  ImGui::PopFont();
  ImGui::PopStyleVar(3);
  ImGui::PopStyleColor(7);

  const float row_h = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;
  ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
  ImGui::BeginChild("##tabbody", ImVec2(content_w, row_h * 8.0f + 8.0f * s),
                    ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
  ImGui::Dummy(ImVec2(0, 4.0f * s));
  first_tab_row_ = row_counter_;
  // A button in a row's field: the row shows the game's red pill while it is focused / hovered.
  auto row_button = [&](const char* label, bool primary, float width) {
    if (primary) {
      ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
    }
    const bool pressed = ImGui::Button(label, ImVec2(width, 0));
    if (primary) {
      ImGui::PopStyleColor(4);
    }
    if (ImGui::GetIO().NavVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered()) {
      hot_row_next_ = current_row_;
    }
    return pressed;
  };
  if (tab_ == 0) {
    // Display.
    std::vector<Choice> displays;
    for (size_t i = 0; i < displays_.size(); ++i) {
      const auto& d = displays_[i];
      std::string label = fmt::format("{}: {}", i + 1, d.name);
      if (d.width > 0) {
        label += fmt::format("  ({} x {})", d.width, d.height);
      }
      displays.push_back({std::move(label), ""});
    }
    row_label("Display", Applies::kNow);
    if (DrawCombo("##display", display_index_, displays, true, field_w)) {
      refresh_index_ = 0;
      ApplyDisplay();
    }

    std::vector<Choice> modes;
    for (const char* m : kScreenModes) {
      modes.push_back({m, ""});
    }
    modes[0].tooltip = "A window on the desktop. On Windows the desktop compositor can hold it below 60 FPS; fullscreen is smoother.";
    modes[1].tooltip = "Covers the screen without changing the display mode. Quick to switch.";
    modes[2].tooltip = "The game takes over the display; lets you pick the refresh rate.";
    row_label("Screen mode", Applies::kNow);
    if (DrawCombo("##screenmode", screen_mode_index_, modes, true, field_w)) {
      if (screen_mode_index_ != 2) {
        refresh_index_ = 0;
      }
      ApplyDisplay();
    }

    row_label("Refresh rate", Applies::kNow);
    if (DrawCombo("##refresh", refresh_index_, RefreshChoices(), screen_mode_index_ == 2,
                  field_w)) {
      ApplyDisplay();
    }

    row_label("Vsync", Applies::kNow);
    DrawCombo("##vsync", vsync_index_,
              {{"Off", "Lowest latency; the picture may tear."},
               {"On", "No tearing; slightly more latency."}},
              true, field_w);

    if (has_aspect_) {
      std::vector<Choice> aspects;
      for (int row : aspect_rows_) {
        const auto& a = kAspects[row];
        aspects.push_back({a.label, a.tooltip});
        if (std::string_view(a.value) == "auto" && !displays_.empty() &&
            displays_[display_index_].height > 0) {
          const auto& d = displays_[display_index_];
          aspects.back().label = fmt::format("Auto (your display, {:.2f}:1)",
                                             double(d.width) / double(d.height));
        }
      }
      if (!config_.aspect_help.empty()) {
        for (auto& choice : aspects) {
          choice.tooltip = config_.aspect_help;
        }
      }
      row_label(config_.aspect_label.empty() ? "Aspect ratio" : config_.aspect_label.c_str(),
                Applies::kRestart);
      int row = AspectRow();
      if (DrawCombo("##aspect", row, aspects, true, field_w)) {
        aspect_index_ = aspect_rows_[std::clamp(row, 0, int(aspect_rows_.size()) - 1)];
      }
    }

    row_label("Performance overlay", Applies::kNow);
    if (DrawCombo("##fps", fps_index_,
                  {{"Off (original)", "No overlay (F2 toggles it too)."},
                   {"Basic", "Frames per second, in a corner the game's HUD doesn't use."},
                   {"Advanced", "Also frame time and its graph, CPU and GPU use, temperature and "
                                "power, RAM and VRAM."}},
                  true, field_w)) {
      ApplyLive();
    }

  } else if (tab_ == 1) {
    // Graphics.
    // One list of the sizes the game draws at: the game's 720p / 1080p mode (or a low-end size)
    // times the render scale, sorted by size, each size once (the lower scale wins). The HUD and
    // menus are drawn at this size too, so they stay sharp.
    const auto options = ResolutionOptions();
    std::vector<Choice> resolutions;
    int selected = -1;
    for (size_t i = 0; i < options.size(); ++i) {
      resolutions.push_back({options[i].label, options[i].tooltip});
      if (options[i].preset == resolution_index_ && options[i].scale == scale_index_ + 1) {
        selected = int(i);
      }
    }
    int pick = std::max(selected, 0);
    row_label("Resolution",
              config_.reset_gpu_context ? Applies::kNow : Applies::kRestart);
    if (DrawCombo("##resolution", pick, resolutions, true, field_w)) {
      resolution_index_ = options[pick].preset;
      scale_index_ = options[pick].scale - 1;
    }

    std::vector<Choice> aniso;
    for (const auto& a : kAniso) {
      aniso.push_back({a.label, a.value < 0 ? "Each texture filtered as the game asks."
                                            : "Sharper ground and walls at shallow angles."});
    }
    row_label("Texture filtering", Applies::kNow);
    if (DrawCombo("##aniso", aniso_index_, aniso, true, field_w)) {
      ApplyLive();
    }

  } else if (tab_ == 2) {
    // Performance. The game runs at the video mode's refresh rate and keeps its speed (match clock
    // checked at 60, 120, 144 and 240).
    const auto rates = FrameRates();
    const float display_hz = displays_.empty() ? 0.0f : displays_[display_index_].refresh_hz;
    std::vector<Choice> frame_rates;
    for (const int rate : rates) {
      const float refreshes = rate > 0 ? display_hz / float(rate) : 0.0f;
      const bool even = refreshes > 0.97f && std::abs(refreshes - std::round(refreshes)) < 0.03f;
      std::string label = FrameRateLabel(rate);
      std::string tip;
      if (rate == kAutomaticFrameRate) {
        tip = "60 as on the console if your display can show that evenly. If not, the nearest rate "
              "above it that it can: 72 on a 144 Hz display, 82.5 on 165 Hz. The game keeps its "
              "normal speed.";
      } else if (rate == kUnlockedFrameRate) {
        tip = "As many frames as the PC can draw, with no limit. The game keeps its normal speed.";
      } else if (rate == 0) {
        tip = "Your display's own rate, found at each start (up to 240). Smoothest when the PC "
              "keeps up; when it can't, the frame rate drops and the motion stays even.";
      } else {
        tip = rate == 60 ? std::string("The console's frame rate.")
                         : fmt::format("The game draws {} times a second at its normal speed.", rate);
        if (display_hz > 0.0f) {
          if (even) {
            label += "  - even on your display";
            tip += fmt::format(" Each frame stays up for {} refresh{} of your {} display.",
                               std::lround(refreshes), std::lround(refreshes) == 1 ? "" : "es",
                               FormatHz(display_hz));
          } else {
            tip += fmt::format(" It doesn't divide your display's {} evenly, so frames stay up for "
                               "different times (a variable refresh display avoids that).",
                               FormatHz(display_hz));
          }
        }
      }
      frame_rates.push_back({std::move(label), std::move(tip)});
    }
    int rate_index = FrameRateIndex();
    if (REXCVAR_GET(game_frame_rate_choice)) {
      row_label("Frame rate", Applies::kRestart);
      if (DrawCombo("##framerate", rate_index, frame_rates, true, field_w)) {
        frame_rate_ = rates[rate_index];
      }
    }
    if (has_smooth_pacing_) {
      row_label("Frame pacing", Applies::kNow);
      if (DrawCombo("##pacing", smooth_pacing_index_,
                    {{"As on the console", "A frame that is late by any amount waits for the next "
                                           "refresh, and motion follows the time measured for each "
                                           "frame."},
                     {"Smooth (recommended)",
                      "A late frame is shown at once, and players, ball and camera move by an even "
                      "time per frame, at any frame rate."}},
                    true, field_w)) {
        ApplyLive();
      }
    }
    row_label("Display type", Applies::kNow);
    if (DrawCombo("##displaysync", variable_refresh_index_,
                  {{"Fixed refresh rate", "Each frame is held for its share of refreshes."},
                   {"Variable (G-Sync / FreeSync / VRR)",
                    "The display refreshes when the game has a new frame, so any frame rate below "
                    "its top rate is even. Needs a VRR display with it switched on in the graphics "
                    "driver (for borderless windows too, or use exclusive fullscreen)."}},
                  true, field_w)) {
      ApplyLive();
    }
    row_label("New shaders", Applies::kNow);
    DrawCombo("##newshaders", async_shaders_index_,
              {{"Build at once", "A shader the game hasn't used before is built before its frame is "
                                 "shown: nothing is ever missing, but a slow driver can hitch."},
               {"Build in the background",
                "No hitch: an object whose shader isn't ready is left out for a moment."}},
              true, field_w);
    if (options_.build_shaders_args) {
      row_label("Build shaders");
      const bool running = shader_build_ && shader_build_->process;
      const float build_w = 170.0f * s;
      ImGui::BeginDisabled(running || !game_check_.ok || played_);
      if (row_button(running ? "Building...###build" : "Build now###build", false, build_w) ||
          (REXCVAR_GET(launcher_autobuild_shaders) && !shader_build_ && !first_frame_)) {
        StartShaderBuild();
      }
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (running) {
        const float part = shader_build_->total
                               ? float(shader_build_->done) / float(shader_build_->total)
                               : 0.0f;
        const std::string text = shader_build_->total ? fmt::format("{} of {}", shader_build_->done,
                                                                    shader_build_->total)
                                                      : std::string("Reading the game's files");
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kAccent);
        ImGui::ProgressBar(part, ImVec2(field_w - build_w - ImGui::GetStyle().ItemSpacing.x,
                                        ImGui::GetFrameHeight()),
                           text.c_str());
        ImGui::PopStyleColor();
      } else {
        const std::string text = !shader_build_ ? std::string("Before you play, for this PC")
                                                : shader_build_->message;
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, !shader_build_      ? kTextDim
                                             : shader_build_->ok ? kGood
                                                                 : kBad);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
      }
    }
    ImGui::Dummy(ImVec2(0, 4.0f * s));
    if (REXCVAR_GET(game_frame_rate_choice)) {
      note("Not smooth? Match the frame rate to your display. If the PC can't hold it, pick a lower "
           "rate here or a smaller Resolution under Graphics.");
    } else {
      note("Not smooth? Pick a smaller Resolution under Graphics.");
    }
  } else if (tab_ == 3) {
    // Audio: the port's own output; the game's music and effects levels are its own settings.
    if (has_audio_volume_) {
      std::vector<Choice> volumes;
      for (int v = 0; v <= 10; ++v) {
        volumes.push_back({v == 10 ? std::string("100% (original)")
                                   : v == 0 ? std::string("Off") : fmt::format("{}%", v * 10),
                           "Everything the game plays, through this PC's sound output."});
      }
      row_label("Volume", Applies::kNow);
      if (DrawCombo("##volume", volume_index_, volumes, true, field_w)) {
        ApplyLive();
      }
    }
    row_label("Speakers", Applies::kNow);
    DrawCombo("##speakers", speakers_index_,
              {{"Stereo (original)", "Two channels: the game's 5.1 mix folded down, for speakers "
                                     "and headphones."},
               {"Surround 5.1", "The game's own 5.1 mix, when the sound device has six "
                                "channels (else stereo)."}},
              true, field_w);
    ImGui::Dummy(ImVec2(0, 4.0f * s));
    note("Music, effects and player speech have their own levels in the game: GAME SETTINGS "
         "(pause menu, or MY FIFA STREET in the main menu).");
  } else if (tab_ == 4) {
    // Controls: vibration and the extras of PlayStation / Nintendo / Xbox One pads (SDL input).
    std::vector<Choice> vibration;
    for (const auto& v : kVibration) {
      vibration.push_back(
          {v.label, v.strength == 0 ? "No vibration."
                                    : v.strength == 100
                                          ? "The game's own vibration, as on the console."
                                          : "The game's vibration, weaker or stronger."});
    }
    row_label("Vibration", Applies::kNow);
    const float test_w = 92.0f * s;
    if (DrawCombo("##vibration", vibration_index_, vibration, true,
                  field_w - test_w - ImGui::GetStyle().ItemSpacing.x)) {
      ApplyLive();
    }
    ImGui::SameLine();
    if (ImGui::Button("Test##rumble", ImVec2(test_w, 0))) {
      // Through the game's own rumble path, so strength and trigger effects apply.
      rex::cvar::InvokeCommand("hid_test_rumble", "");
    }
    if (ImGui::GetIO().NavVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered()) {
      hot_row_next_ = current_row_;
    }
    std::vector<Choice> triggers;
    for (const auto& t : kTriggerEffects) {
      triggers.push_back({t.label, t.tooltip});
    }
    row_label("Trigger effects", Applies::kNow);
    if (DrawCombo("##triggers", trigger_index_, triggers, true, field_w)) {
      ApplyLive();
    }
    std::vector<Choice> lights;
    for (const auto& l : kLightBars) {
      lights.push_back({l.label, *l.tooltip ? l.tooltip : "DualSense and DualShock 4 light bar."});
    }
    row_label("Light bar", Applies::kNow);
    if (DrawCombo("##lightbar", light_index_, lights, true, field_w)) {
      ApplyLive();
    }
    if (has_button_pictures_) {
      std::vector<Choice> pictures;
      for (const AspectChoice& p : kButtonPictures) {
        pictures.push_back({p.label, p.tooltip});
      }
      row_label("Button pictures", Applies::kRestart);
      DrawCombo("##buttonpictures", button_pictures_index_, pictures, true, field_w);
    }
    row_label("Nintendo buttons", Applies::kNow);
    if (DrawCombo("##nintendo", nintendo_index_,
                  {{"By position (original)",
                    "Switch Pro / Joy-Con: the bottom button confirms, as on an Xbox pad."},
                   {"By label", "Switch Pro / Joy-Con: A confirms and B goes back, as on a "
                                "Switch (also in this menu)."}},
                  true, field_w)) {
      ApplyLive();
    }
    std::vector<Choice> deadzones;
    for (const int d : kDeadzones) {
      deadzones.push_back(
          {d == 0 ? std::string("Game's own (original)") : fmt::format("{}%", d),
           d == 0 ? "Only the game's own deadzone."
                  : "Ignores small stick movements: for worn sticks that drift."});
    }
    row_label("Stick deadzone", Applies::kNow);
    if (DrawCombo("##deadzone", deadzone_index_, deadzones, true, field_w)) {
      ApplyLive();
    }

    // ---- Input: prompts, back paddles, keyboard and mouse ----
    // A combo over a string setting: the index of its value in `values`, written back on change.
    auto string_combo = [&](const char* id, const char* cvar, const std::vector<Choice>& choices,
                            const std::vector<const char*>& values) {
      const std::string now = rex::cvar::GetFlagByName(cvar);
      int index = 0;
      for (size_t i = 0; i < values.size(); ++i) {
        if (now == values[i]) index = int(i);
      }
      if (DrawCombo(id, index, choices, true, field_w)) {
        rex::cvar::SetFlagByName(cvar, values[size_t(index)]);
      }
    };
    row_label("Prompts", Applies::kNow);
    string_combo("##prompts", "input_prompts",
                 {{"Automatic", "The buttons of the controller used last, or the keys after a key "
                                "press or mouse use. Touching a controller also hides the mouse "
                                "cursor."},
                  {"Keyboard", "Always the keys."},
                  {"Xbox", "Always Xbox buttons."},
                  {"PlayStation", "Always PlayStation buttons."},
                  {"Nintendo", "Always Nintendo buttons."}},
                 {"auto", "keyboard", "xbox", "playstation", "nintendo"});
    {
      static const std::vector<const char*> kPaddleValues = {
          "none", "a", "b", "x", "y", "lb", "rb", "lt", "rt", "ls", "rs", "back", "start",
          "up", "down", "left", "right"};
      std::vector<Choice> targets;
      for (const char* v : kPaddleValues) {
        static const std::pair<const char*, const char*> kNames[] = {
            {"none", "Nothing"}, {"a", "A"}, {"b", "B"}, {"x", "X"}, {"y", "Y"},
            {"lb", "Left bumper"}, {"rb", "Right bumper"}, {"lt", "Left trigger"},
            {"rt", "Right trigger"}, {"ls", "Left stick press"}, {"rs", "Right stick press"},
            {"back", "Back"}, {"start", "Start"}, {"up", "D-pad up"}, {"down", "D-pad down"},
            {"left", "D-pad left"}, {"right", "D-pad right"}};
        for (const auto& [value, name] : kNames) {
          if (std::string_view(value) == v) {
            targets.push_back({name, "The button this paddle presses (Xbox names)."});
          }
        }
      }
      row_label("Paddle upper right", Applies::kNow);
      string_combo("##paddle_r1", "hid_paddle_right1", targets, kPaddleValues);
      row_label("Paddle upper left", Applies::kNow);
      string_combo("##paddle_l1", "hid_paddle_left1", targets, kPaddleValues);
      row_label("Paddle lower right", Applies::kNow);
      string_combo("##paddle_r2", "hid_paddle_right2", targets, kPaddleValues);
      row_label("Paddle lower left", Applies::kNow);
      string_combo("##paddle_l2", "hid_paddle_left2", targets, kPaddleValues);
      note("Back paddles and grips: Xbox Elite P1-P4, DualSense Edge, Steam Deck R4 / L4 / R5 / L5, "
           "Steam Controller grips.");
    }
    if (rex::cvar::GetFlagByName("mnk_mode") == "true") {
      row_label("Mouse sensitivity", Applies::kNow);
      string_combo("##mousesens", "mnk_sensitivity",
                   {{"0.25", ""}, {"0.5", ""}, {"0.75", ""}, {"1 (default)", ""}, {"1.25", ""},
                    {"1.5", ""}, {"2", ""}, {"3", ""}},
                   {"0.250000", "0.500000", "0.750000", "1.000000", "1.250000", "1.500000",
                    "2.000000", "3.000000"});
      row_label("Invert mouse", Applies::kNow);
      string_combo("##mouseinvert", "mnk_invert_y",
                   {{"Off", "Mouse forward looks up."}, {"On", "Mouse forward looks down."}},
                   {"false", "true"});
      // Bindings: the game's actions, or the pad's buttons.
      std::vector<LauncherDialog::Options::KeyBinding> bindings = options_.key_bindings;
      if (bindings.empty()) {
        bindings = {{"A", "keybind_a"},
                    {"B", "keybind_b"},
                    {"X", "keybind_x"},
                    {"Y", "keybind_y"},
                    {"Left trigger", "keybind_left_trigger"},
                    {"Right trigger", "keybind_right_trigger"},
                    {"Left bumper", "keybind_left_shoulder"},
                    {"Right bumper", "keybind_right_shoulder"},
                    {"Move forward", "keybind_lstick_up"},
                    {"Move back", "keybind_lstick_down"},
                    {"Move left", "keybind_lstick_left"},
                    {"Move right", "keybind_lstick_right"},
                    {"Back", "keybind_back"},
                    {"Start", "keybind_start"}};
      }
      // Keys the capture knows, by the names binds use.
      static const std::pair<ImGuiKey, const char*> kCaptureKeys[] = {
          {ImGuiKey_A, "A"}, {ImGuiKey_B, "B"}, {ImGuiKey_C, "C"}, {ImGuiKey_D, "D"},
          {ImGuiKey_E, "E"}, {ImGuiKey_F, "F"}, {ImGuiKey_G, "G"}, {ImGuiKey_H, "H"},
          {ImGuiKey_I, "I"}, {ImGuiKey_J, "J"}, {ImGuiKey_K, "K"}, {ImGuiKey_L, "L"},
          {ImGuiKey_M, "M"}, {ImGuiKey_N, "N"}, {ImGuiKey_O, "O"}, {ImGuiKey_P, "P"},
          {ImGuiKey_Q, "Q"}, {ImGuiKey_R, "R"}, {ImGuiKey_S, "S"}, {ImGuiKey_T, "T"},
          {ImGuiKey_U, "U"}, {ImGuiKey_V, "V"}, {ImGuiKey_W, "W"}, {ImGuiKey_X, "X"},
          {ImGuiKey_Y, "Y"}, {ImGuiKey_Z, "Z"}, {ImGuiKey_0, "0"}, {ImGuiKey_1, "1"},
          {ImGuiKey_2, "2"}, {ImGuiKey_3, "3"}, {ImGuiKey_4, "4"}, {ImGuiKey_5, "5"},
          {ImGuiKey_6, "6"}, {ImGuiKey_7, "7"}, {ImGuiKey_8, "8"}, {ImGuiKey_9, "9"},
          {ImGuiKey_F1, "F1"}, {ImGuiKey_F2, "F2"}, {ImGuiKey_F3, "F3"}, {ImGuiKey_F4, "F4"},
          {ImGuiKey_F5, "F5"}, {ImGuiKey_F6, "F6"}, {ImGuiKey_F7, "F7"}, {ImGuiKey_F8, "F8"},
          {ImGuiKey_F9, "F9"}, {ImGuiKey_F10, "F10"}, {ImGuiKey_F11, "F11"}, {ImGuiKey_F12, "F12"},
          {ImGuiKey_Space, "Space"}, {ImGuiKey_Tab, "Tab"}, {ImGuiKey_Enter, "Return"},
          {ImGuiKey_Backspace, "Backspace"}, {ImGuiKey_LeftShift, "Shift"},
          {ImGuiKey_RightShift, "Shift"}, {ImGuiKey_LeftCtrl, "Control"},
          {ImGuiKey_RightCtrl, "Control"}, {ImGuiKey_LeftAlt, "Alt"}, {ImGuiKey_RightAlt, "Alt"},
          {ImGuiKey_UpArrow, "Up"}, {ImGuiKey_DownArrow, "Down"}, {ImGuiKey_LeftArrow, "Left"},
          {ImGuiKey_RightArrow, "Right"}, {ImGuiKey_Insert, "Insert"}, {ImGuiKey_Home, "Home"},
          {ImGuiKey_End, "End"}, {ImGuiKey_PageUp, "PageUp"}, {ImGuiKey_PageDown, "PageDown"},
          {ImGuiKey_Semicolon, "Semicolon"}, {ImGuiKey_Apostrophe, "Quote"},
          {ImGuiKey_Comma, "Comma"}, {ImGuiKey_Period, "Period"}, {ImGuiKey_Slash, "Slash"},
          {ImGuiKey_Backslash, "Backslash"}, {ImGuiKey_LeftBracket, "LBracket"},
          {ImGuiKey_RightBracket, "RBracket"}, {ImGuiKey_Minus, "Minus"},
          {ImGuiKey_Equal, "Plus"}, {ImGuiKey_GraveAccent, "Backtick"},
          {ImGuiKey_CapsLock, "CapsLock"}, {ImGuiKey_Keypad0, "Numpad0"},
          {ImGuiKey_Keypad1, "Numpad1"}, {ImGuiKey_Keypad2, "Numpad2"},
          {ImGuiKey_Keypad3, "Numpad3"}, {ImGuiKey_Keypad4, "Numpad4"},
          {ImGuiKey_Keypad5, "Numpad5"}, {ImGuiKey_Keypad6, "Numpad6"},
          {ImGuiKey_Keypad7, "Numpad7"}, {ImGuiKey_Keypad8, "Numpad8"},
          {ImGuiKey_Keypad9, "Numpad9"}};
      const double now = ImGui::GetTime();
      if (binding_capture_ >= int(bindings.size())) {
        binding_capture_ = -1;
      }
      if (binding_capture_ >= 0 && now - binding_capture_since_ > 0.15) {
        const std::string& cvar = bindings[size_t(binding_capture_)].cvar;
        std::string picked;
        bool done = false;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
          done = true;  // keeps the old key
        } else if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) {
          done = true;
          rex::cvar::SetFlagByName(cvar, "");
        } else {
          for (const auto& [key, name] : kCaptureKeys) {
            if (ImGui::IsKeyPressed(key, false)) {
              picked = name;
              break;
            }
          }
          if (picked.empty()) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) picked = "LMB";
            else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) picked = "RMB";
            else if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) picked = "MMB";
            else if (ImGui::GetIO().MouseWheel > 0.0f) picked = "WheelUp";
            else if (ImGui::GetIO().MouseWheel < 0.0f) picked = "WheelDown";
          }
          if (!picked.empty()) {
            rex::cvar::SetFlagByName(cvar, picked);
            REXLOG_INFO("Settings: {} = {}", cvar, picked);
            done = true;
          }
        }
        if (done) {
          binding_capture_ = -1;
        }
      }
      ImGui::Dummy(ImVec2(0, 4.0f * s));
      note("Keyboard and mouse: click a key, then press the new key or mouse button. Esc keeps "
           "the old one, Delete clears it.");
      for (size_t i = 0; i < bindings.size(); ++i) {
        row_label(bindings[i].action.c_str(), Applies::kNow);
        const std::string value = rex::cvar::GetFlagByName(bindings[i].cvar);
        const bool capturing = binding_capture_ == int(i);
        // The first key, then the others the setting also has ("R  (+ Z)"); a new key replaces them all.
        std::string label;
        if (capturing) {
          label = "Press a key...";
        } else if (value.empty()) {
          label = "(none)";
        } else {
          size_t start = 0;
          std::string extra;
          while (true) {
            const size_t comma = value.find(',', start);
            const std::string key =
                value.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!key.empty()) {
              const std::string pretty = rex::input::KeyLabel(key);
              if (label.empty()) {
                label = pretty;
              } else {
                extra += (extra.empty() ? "" : ", ") + pretty;
              }
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
          }
          if (!extra.empty()) {
            label += "  (+ " + extra + ")";
          }
        }
        label += "##bind" + std::to_string(i);
        if (ImGui::Button(label.c_str(), ImVec2(field_w, 0)) && !capturing) {
          binding_capture_ = int(i);
          binding_capture_since_ = now;
        }
        if (ImGui::GetIO().NavVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered()) {
          hot_row_next_ = current_row_;
        }
      }
    }
    const std::string haptics_now = "Now: " + rex::input::sdl::HapticsStatus();
    row_label("HD haptics", Applies::kNow);
    DrawCombo("##hdhaptics", hd_haptics_index_,
              {{"Off", "DualSense HD haptics off: standard rumble on every controller.\n" + haptics_now},
               {"DualSense (needs renhdrum.dll)",
                "A DualSense plays the rumble on its voice coils, like a PS5 game: a low thump "
                "on the left, a fast buzz on the right. Needs renhdrum.dll (RenHDrum 0.7.2) "
                "beside the game; Windows; Steam Input off for this game.\n" +
                    haptics_now}},
              true, field_w);
    row_label("Controllers");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ConnectedPads().c_str());
  } else if (tab_ == kUpdatesTab && options_.update_notice) {
    // Updates: what this is, what's newest, and the choice to install it.
    using UpdateState = UpdateNotice::State;
    UpdateState state;
    std::string current, latest, url, message;
    float progress;
    bool can_install;
    std::function<void()> do_check, do_install, do_restart;
    {
      std::lock_guard lock(options_.update_notice->mutex);
      state = options_.update_notice->state;
      current = options_.update_notice->current;
      latest = options_.update_notice->version;
      url = options_.update_notice->url;
      message = options_.update_notice->message;
      progress = options_.update_notice->progress;
      can_install = options_.update_notice->can_install;
      do_check = options_.update_notice->check;
      do_install = options_.update_notice->install;
      do_restart = options_.update_notice->restart;
    }

    row_label("Version");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(current.empty() ? "Development build" : current.c_str());

    row_label("Status");
    ImGui::AlignTextToFramePadding();
    ImVec4 status_color = kText;
    std::string status;
    switch (state) {
      case UpdateState::kIdle:
        status = "Not checked yet.";
        break;
      case UpdateState::kChecking:
        status = "Checking...";
        break;
      case UpdateState::kLatest:
        status = "Up to date.";
        status_color = kGood;
        break;
      case UpdateState::kAvailable:
        status = fmt::format("Version {} is available.", latest);
        status_color = kGood;
        break;
      case UpdateState::kDownloading:
        status = fmt::format("Downloading and installing {}: {}%", latest, int(progress * 100.0f));
        break;
      case UpdateState::kReady:
        status = fmt::format("Version {} is installed. Restart to use it.", latest);
        status_color = kGood;
        break;
      case UpdateState::kFailed:
        status = message.empty() ? std::string("The update failed.") : message;
        status_color = kBad;
        break;
      case UpdateState::kManaged:
        status = message;
        break;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, status_color);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + field_w);
    ImGui::TextUnformatted(status.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();

    if (state != UpdateState::kManaged) {
      if (!options_.update_check_cvar.empty()) {
        row_label("Check at start");
        if (DrawCombo("##updatecheck", update_check_index_,
                      {{"Off", "Checks only when you press Check now."},
                       {"On", "Asks GitHub once at each start whether a newer version is out. "
                              "Nothing is downloaded until you press Update."}},
                      true, field_w) &&
            !options_.in_game) {  // in game: with Apply
          rex::cvar::SetFlagByName(options_.update_check_cvar,
                                   update_check_index_ ? "true" : "false");
        }
      }
      const float button_w = (field_w - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
      row_label("Update");
      if (state == UpdateState::kReady) {
        if (row_button("Restart now", true, field_w) && do_restart) {
          do_restart();
        }
      } else {
        const bool busy = state == UpdateState::kChecking || state == UpdateState::kDownloading;
        ImGui::BeginDisabled(busy || !do_check);
        if (row_button("Check now", false, button_w) && do_check) {
          do_check();
        }
        ImGui::EndDisabled();
        const bool offer = (state == UpdateState::kAvailable || state == UpdateState::kFailed) &&
                           can_install && !latest.empty();
        if (offer) {
          ImGui::SameLine();
          if (row_button(fmt::format("Update to {}", latest).c_str(), true, button_w) &&
              do_install) {
            do_install();
          }
        } else if (state == UpdateState::kAvailable && !url.empty()) {
          ImGui::SameLine();
          if (row_button("Open the release page", false, button_w)) {
            if (!SDL_OpenURL(url.c_str())) {
              REXLOG_WARN("Launcher: cannot open {}: {}", url, SDL_GetError());
            }
          }
        }
      }
      ImGui::Dummy(ImVec2(0, 4.0f * s));
      note("Update downloads the new version from GitHub and installs it over the program. Your "
           "settings, saves and the game files are kept.");
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleColor();

  // Buttons.
  ImGui::Dummy(ImVec2(0, 16.0f * s));
  const float play_w = (options_.in_game ? 210.0f : 220.0f) * s;
  const float quit_w = (options_.in_game ? 150.0f : 140.0f) * s;
  const float button_h = 54.0f * s;
  const bool in_game = options_.in_game;
  const bool pending = HasPendingChanges();
  // Restore defaults, on the left (asks first); in game APPLY beside it (asks first; X or F too).
  {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(kInk.x, kInk.y, kInk.z, 0.18f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(kInk.x, kInk.y, kInk.z, 0.28f));
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_h * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f * s);
    ImGui::PushStyleColor(ImGuiCol_Border, kInk);
    ImGui::PushFont(font_display, (condensed ? (in_game ? 22.0f : 24.0f) : 16.0f) * s);
    const float defaults_w = (in_game ? 196.0f : 230.0f) * s;
    if (ImGui::Button("RESTORE DEFAULTS###defaults", ImVec2(defaults_w, button_h)) && !played_) {
      confirm_ = Confirm::kDefaults;
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Every setting back to how the port ships. Asks first.");
    }
    ImGui::PopFont();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    ImGui::SameLine();
    if (in_game) {
      ImGui::BeginDisabled(!pending);
      ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
      ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_h * 0.5f);
      ImGui::PushFont(font_display, (condensed ? 28.0f : 19.0f) * s);
      if (ImGui::Button("APPLY (X)###apply", ImVec2(140.0f * s, button_h)) && !played_) {
        apply_requested_ = true;
      }
      ImGui::PopFont();
      ImGui::PopStyleVar();
      ImGui::PopStyleColor(4);
      ImGui::EndDisabled();
      ImGui::SameLine();
    }
  }
  if (in_game && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) {
      apply_requested_ = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
      close_requested_ = true;
    }
  }
  if (apply_requested_) {
    apply_requested_ = false;
    if (pending && confirm_ == Confirm::kNone && !played_) {
      confirm_ = Confirm::kApply;
    }
  }
  ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x + content_w - play_w - quit_w -
                       ImGui::GetStyle().ItemSpacing.x);
  ImGui::PushStyleColor(ImGuiCol_Button, kInk);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.34f, 0.26f, 0.19f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.34f, 0.26f, 0.19f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_h * 0.5f);
  ImGui::PushFont(font_display, (condensed ? (options_.in_game ? 25.0f : 28.0f) : 19.0f) * s);
  if (ImGui::Button(options_.in_game ? "QUIT GAME" : "QUIT", ImVec2(quit_w, button_h)) &&
      !played_) {
    if (pending) {
      confirm_ = Confirm::kQuit;
    } else {
      played_ = true;
      pending_action_ = 2;
      closing_since_ = ImGui::GetTime();
    }
  }
  ImGui::PopFont();
  ImGui::PopStyleVar();
  ImGui::PopStyleColor(4);
  ImGui::SameLine();
  // Not while the shaders are being built: both would write the cache.
  PollShaderBuild();
  const bool play_enabled =
      options_.in_game || (game_check_.ok && !(shader_build_ && shader_build_->process));
  ImGui::BeginDisabled(!play_enabled);
  ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentHover);
  ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_h * 0.5f);
  ImGui::PushFont(font_display, (condensed ? 33.0f : 22.0f) * s);
  bool play =
      ImGui::Button(options_.in_game                 ? "BACK TO GAME"
                    : options_.play_label.empty() ? "PLAY"
                                                  : options_.play_label.c_str(),
                    ImVec2(play_w, button_h));
  if (const int autoplay_ms = REXCVAR_GET(launcher_autoplay_ms); autoplay_ms > 0) {
    if (first_frame_) {
      shown_time_ = ImGui::GetTime();
    } else if ((ImGui::GetTime() - shown_time_) * 1000.0 >= autoplay_ms) {
      play = true;
    }
  }
  if (first_frame_ && play_enabled && REXCVAR_GET(options_menu_focus_row) < 0) {
    ImGui::SetItemDefaultFocus();
    ImGui::SetKeyboardFocusHere(-1);
  }
  if (focus_frames_ > 0) {
    --focus_frames_;
  }
  ImGui::PopFont();
  ImGui::PopStyleVar();
  ImGui::PopStyleColor(4);
  ImGui::EndDisabled();

  // Footer.
  ImGui::Dummy(ImVec2(0, 4.0f * s));
  ImGui::PushFont(nullptr, 15.0f * s);
  ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + content_w);
  if (options_.in_game) {
    const std::string footer = fmt::format(
        "{}Changes apply with APPLY: X, F or the button. RESTART: the next time the game starts. "
        "Tabs: LB / RB or PgUp / PgDn. Close: B, Esc or Start + Back.",
        options_.in_game_note.empty() ? std::string() : options_.in_game_note + " ");
    ImGui::TextUnformatted(footer.c_str());
  } else {
    const std::string footer = fmt::format(
        "Mouse, keyboard (arrows, Enter, Esc, PgUp / PgDn for tabs) or controller (D-pad, A, B, "
        "LB / RB for tabs). Settings are saved for next time.{}{}",
        options_.game_menus_note.empty() ? "" : " ", options_.game_menus_note);
    ImGui::TextUnformatted(footer.c_str());
  }
  ImGui::PopTextWrapPos();
  ImGui::PopStyleColor();
  ImGui::PopFont();

  // Leaving (B, Esc, Start + Back, BACK TO GAME) with changes not applied asks first.
  if (close_requested_) {
    close_requested_ = false;
    play = true;
  }
  if (play && play_enabled && !played_ && pending) {
    play = false;
    if (confirm_ == Confirm::kNone) {
      confirm_ = Confirm::kLeave;
    }
  }

  // The question: YES / NO (A on the focused one, Y / N keys); B or Esc closes it unanswered.
  if (confirm_ != Confirm::kNone) {
    if (!confirm_open_) {
      ImGui::OpenPopup("###confirm");
      confirm_open_ = true;
      confirm_armed_ = false;
    }
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(display.x - 32.0f * s, 560.0f * s), 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.45f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32.0f * s, 26.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * s);
    if (ImGui::BeginPopupModal("###confirm", nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
      const bool defaults = confirm_ == Confirm::kDefaults;
      ImGui::PushFont(font_display, (condensed ? 32.0f : 22.0f) * s);
      ImGui::TextUnformatted(caps(defaults ? "Restore the default settings?"
                                           : "Apply these settings?")
                                 .c_str());
      ImGui::PopFont();
      const char* body =
          defaults ? "Every setting goes back to how the port ships."
          : confirm_ == Confirm::kApply
              ? "The changed settings take effect now."
              : "Some changes aren't applied yet. No puts the old settings back.";
      ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
      ImGui::PushTextWrapPos(0.0f);
      ImGui::TextUnformatted(body);
      ImGui::PopTextWrapPos();
      ImGui::PopStyleColor();
      ImGui::Dummy(ImVec2(0, 10.0f * s));
      const float answer_w = 150.0f * s;
      ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_h * 0.5f);
      ImGui::PushFont(font_display, (condensed ? 28.0f : 19.0f) * s);
      ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentHover);
      ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
      // Left / right (d-pad, stick, arrows) pick YES or NO; A / Enter on the picked one answers.
      int focus = ImGui::IsWindowAppearing() ? 0 : -1;
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false) ||
          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, false) ||
          ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false)) {
        focus = 0;
      } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) {
        focus = 1;
      }
      if (focus == 0) {
        ImGui::SetKeyboardFocusHere();
      }
      bool yes = ImGui::Button("YES###yes", ImVec2(answer_w, button_h));
      if (ImGui::IsWindowAppearing()) {
        ImGui::SetItemDefaultFocus();
      }
      ImGui::PopStyleColor(4);
      ImGui::SameLine();
      ImGui::PushStyleColor(ImGuiCol_Button, kInk);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.34f, 0.26f, 0.19f, 0.95f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.34f, 0.26f, 0.19f, 0.95f));
      ImGui::PushStyleColor(ImGuiCol_Text, kTextLight);
      if (focus == 1) {
        ImGui::SetKeyboardFocusHere();
      }
      bool no = ImGui::Button("NO###no", ImVec2(answer_w, button_h));
      ImGui::PopStyleColor(4);
      ImGui::PopFont();
      ImGui::PopStyleVar();
      // Only once every answer key is up again: the B / Esc / A that asked would answer it at once
      // (the pad's presses reach ImGui a frame after this menu sees them).
      if (!confirm_armed_) {
        confirm_armed_ = true;
        for (ImGuiKey key : {ImGuiKey_GamepadFaceDown, ImGuiKey_GamepadFaceRight, ImGuiKey_Escape,
                             ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space, ImGuiKey_Y,
                             ImGuiKey_N}) {
          confirm_armed_ = confirm_armed_ && !ImGui::IsKeyDown(key);
        }
        confirm_armed_ = confirm_armed_ && !pad_b_was_down_;  // the pad's back button, read from SDL
      }
      const bool fresh = confirm_armed_;
      yes = fresh && (yes || ImGui::IsKeyPressed(ImGuiKey_Y, false));
      no = fresh && (no || ImGui::IsKeyPressed(ImGuiKey_N, false));
      const bool cancel = fresh && !yes && !no &&
                          (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                           ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
      if (yes || no || cancel) {
        ImGui::CloseCurrentPopup();
        if (cancel) {
          confirm_ = Confirm::kNone;
          confirm_open_ = false;
        } else {
          AnswerConfirm(yes);
        }
      }
      ImGui::EndPopup();
    } else {
      // Closed some other way (ImGui): as unanswered.
      confirm_ = Confirm::kNone;
      confirm_open_ = false;
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
  }

  ImGui::End();
  ImGui::PopFont();
  ImGui::PopStyleColor(20);
  ImGui::PopStyleVar(8);
  ImGui::PopStyleVar();  // alpha (open / close animation)

  first_frame_ = false;
  hot_row_ = hot_row_next_;
  hot_row_next_ = -1;
  current_row_ = -1;

  if (play && play_enabled && !played_) {
    // Slide out first; the next frames run Play / Back to game (see the top of OnDraw).
    played_ = true;
    pending_action_ = 1;
    closing_since_ = ImGui::GetTime();
  }
}

}  // namespace rex::ui
