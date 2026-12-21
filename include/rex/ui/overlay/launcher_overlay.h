/**
 * @file        rex/ui/overlay/launcher_overlay.h
 *
 * @brief       Pre-runtime launcher: pick the game's disc image, choose display settings from
 *              dropdowns, then play. Mouse, keyboard and controller.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rex/ui/imgui_dialog.h>
#include <rex/ui/window.h>

struct ImFont;

namespace rex::ui {

// The settings the launcher and a game's own settings menu offer: read from the cvars, changed
// by index, applied (now, or saved for the next start) and saved to the player's settings file.
class SettingsModel {
 public:
  struct Config {
    std::filesystem::path settings_path;  // the player's settings file
    std::filesystem::path defaults_path;  // the shipped one (Restore defaults)
    std::string update_check_cvar;        // saved with the rest when set
    bool in_game = false;                 // the game runs: restart settings only go to the file
    // In game: rebuilds the guest GPU's host state (IGraphicsSystem::RequestContextReset). When set
    // and it succeeds, a new render scale at the same resolution preset applies at once
    // (draw_resolution_scale_x / _y set now) instead of at the next start.
    std::function<bool()> reset_gpu_context;
    // In game: applies the aspect_ratio cvar now (the game's own wide-picture setup). When set, a new
    // picture shape applies at once instead of at the next start.
    std::function<void()> apply_aspect_ratio;
    // The aspect_ratio values offered ("16:9", "auto", "16:10", "21:9", "32:9"); empty = all. A saved
    // value not in the list shows as the first one.
    std::vector<std::string> aspect_values;
    // That row's label and help line; empty = the built-in ones.
    std::string aspect_label;
    std::string aspect_help;
    std::vector<std::string> extra_cvars;  // the game's own settings, saved with the rest
  };
  // One setting for a game's own menu: short texts, its choices and the current one.
  struct Row {
    std::string key;    // stable id, e.g. "screen_mode"
    std::string page;   // "Display", "Graphics", "Performance", "Audio" or "Controller"
    std::string label;
    std::string help;   // one line on what it does
    bool restart = false;  // takes effect the next time the game starts
    std::vector<std::string> choices;
    int index = 0;
  };

  SettingsModel(Window* window, Config config);
  virtual ~SettingsModel() = default;

  // Every setting, page by page, with its current choice.
  std::vector<Row> Rows() const;
  // Picks choice `index` of the row `key` and applies it as the launcher's rows do (now, or on
  // the next start). False if there is no such row.
  bool Choose(std::string_view key, int index);
  // Every choice back to its default (the monitor and the game location stay), applied.
  void RestoreDefaults();
  // The rows as RestoreDefaults would leave them, without changing anything (a page's "reset to
  // default" that the player still has to confirm).
  std::vector<Row> DefaultRows() const;
  // Saves the choices to the player's settings file.
  void SaveAll();

  // Pending changes, for a settings page the game draws itself (call from the UI thread):
  //   HoldChanges(true) when the page opens: from then on Choose() and RestoreDefaults() only change
  //   the choices (Rows() shows them); nothing is applied or saved.
  //   HasPendingChanges(): a choice differs from what was applied (ask "Apply these settings?").
  //   ApplyChanges(): applies every pending choice at once, live where it can be, and saves them.
  //   RevertChanges(): puts the applied choices back ("No" on leaving the page).
  //   HoldChanges(false) when the page closes.
  // NeedsRestart(key): the row's setting takes effect only at the next start (Row::restart).
  using Snapshot = std::vector<std::pair<std::string, int>>;  // every row's key and choice
  Snapshot TakeSnapshot() const;
  void RestoreSnapshot(const Snapshot& snapshot);
  void HoldChanges(bool hold);
  bool HasPendingChanges() const;
  void ApplyChanges();
  void RevertChanges();
  bool NeedsRestart(std::string_view key) const;

 protected:
  struct Choice {
    std::string label;
    std::string tooltip;
  };

  void LoadFromSettings();
  // The default choices (shipped file, else built-in), loaded but not applied.
  void LoadDefaults();
  // A setting as LoadFromSettings sees it: the cvar, or its default while RestoreDefaults runs.
  template <typename T>
  T Setting(std::string_view name) const;
  void ApplyDisplay();
  // The display cvars' values for the current choices.
  void DisplayValues(std::string& monitor, std::string& mode, std::string& refresh,
                     std::string& fullscreen) const;
  // In game, after SaveForNextStart: what the running game can take now (render scale, frame rate,
  // picture shape, vsync, new shaders, speakers, DualSense haptics) is set at once.
  void ApplyNow();
  // A row's restart flag as it is in game: false for what ApplyNow (or the live cvars) applies.
  bool RestartInGame(std::string_view key, bool restart) const;
  bool hold_ = false;   // HoldChanges: ApplyDisplay / ApplyLive do nothing
  Snapshot applied_;    // the choices last applied (HoldChanges, ApplyChanges)
  // The options that change while the game runs (upscaling filter, sharpening, texture
  // filtering, FXAA, FPS counter, controller, volume): set their cvars now.
  void ApplyLive();
  void SaveForNextStart();
  std::vector<Choice> RefreshChoices() const;
  // Frame rates offered: 0 (match the display), 60 (the console), the common display rates up to
  // 240, and the current display's own rate and its whole fractions (72 at 144 Hz).
  std::vector<int> FrameRates() const;
  int FrameRateIndex() const;  // frame_rate_ in FrameRates()
  // "Match display (144 FPS)", "72 FPS".
  std::string FrameRateLabel(int rate) const;
  int DisplayHz() const;  // the chosen display's current rate, 0 if unknown
  // The sizes offered in the Resolution list: a game resolution preset times a render scale,
  // sized for the picture shape chosen, smallest first, each size once.
  struct ResolutionOption {
    int preset = 0;  // into kResolutions in the .cpp
    int scale = 1;
    int width = 0;
    int height = 0;
    std::string label;
    std::string tooltip;
  };
  std::vector<ResolutionOption> ResolutionOptions() const;

  Window* window_;
  Config config_;
  std::filesystem::path game_path_;

  std::vector<DisplayInfo> displays_;
  int display_index_ = 0;      // into displays_
  int screen_mode_index_ = 1;  // 0 windowed, 1 borderless, 2 exclusive
  int refresh_index_ = 0;      // 0 = the display's current rate, then displays_[i].refresh_rates
  int vsync_index_ = 0;        // 0 off, 1 on
  int resolution_index_ = 0;   // see kResolutions in the .cpp
  int scale_index_ = 0;        // render scale - 1 (1x..4x)
  int aspect_index_ = 0;       // see kAspects in the .cpp (0 = 16:9, the original)
  bool has_button_pictures_ = false;  // the game defines the button_pictures cvar
  int button_pictures_index_ = 0;     // see kButtonPictures
  bool has_aspect_ = false;    // the game defines the aspect_ratio cvar
  std::vector<int> aspect_rows_;  // the kAspects offered (Config::aspect_values), in order
  int AspectRow() const;          // aspect_index_ in aspect_rows_ (0 if not offered)
  bool has_render_height_ = false;  // the game defines render_height (low-end sizes)
  // Frames per second (60 as on the console); 0 = match the display, -1 = automatic: 60, or the
  // nearest rate above that is even on the display (frame_rate_even)
  int frame_rate_ = 60;
  // Performance.
  bool has_smooth_pacing_ = false;  // the game defines the smooth_frame_pacing cvar
  int smooth_pacing_index_ = 1;     // 0 as on the console, 1 even
  int variable_refresh_index_ = 0;  // present_variable_refresh
  int async_shaders_index_ = 0;     // async_shader_compilation
  int upscale_index_ = 0;      // see kUpscalers in the .cpp (0 = bilinear, the original)
  int sharpness_index_ = 3;    // see kSharpness in the .cpp
  int aniso_index_ = 0;        // 0 = the game's own filtering, then 2x..16x
  int fxaa_index_ = 0;         // 0 off, 1 FXAA, 2 FXAA (extreme)
  int fps_index_ = 0;          // 0 off, 1 FPS, 2 FPS + frame time, 3 detailed
  int update_check_index_ = 1; // 0 off, 1 on (Options::update_check_cvar)
  // Controls tab (SDL input's hid_* settings).
  bool has_controls_ = false;
  int vibration_index_ = 4;    // see kVibration in the .cpp (4 = 100%, the original)
  int trigger_index_ = 0;      // see kTriggerEffects
  int light_index_ = 0;        // see kLightBars
  int nintendo_index_ = 0;     // 0 by position, 1 by label
  int deadzone_index_ = 0;     // see kDeadzones (0 = the game's own)
  int hd_haptics_index_ = 1;   // hid_dualsense_hd_haptics (restart)
  // Audio tab.
  bool has_audio_volume_ = false;
  int volume_index_ = 10;      // audio_volume / 10
  int speakers_index_ = 0;     // 0 stereo, 1 surround (audio_force_stereo off; restart)
  std::map<std::string, std::string, std::less<>> defaults_;  // set while RestoreDefaults runs
  // The lists the last Rows() offered, so Choose's indices mean what the player saw.
  mutable std::vector<ResolutionOption> resolution_rows_;
  mutable std::vector<int> frame_rate_rows_;
  mutable int refresh_rows_ = 1;
};

class LauncherDialog final : public ImGuiDialog, public SettingsModel {
 public:
  // Filled in by the app's update check (any thread, possibly after the dialog is gone): when
  // `version` is set the launcher shows one line with it and a button that opens `url` in the
  // browser. Nothing is downloaded.
  struct UpdateNotice {
    std::mutex mutex;
    std::string version;  // a newer release's version ("" = none found)
    std::string url;      // its page
    // The Updates tab (all optional; set by the app's updater, read under the mutex).
    enum class State { kIdle, kChecking, kLatest, kAvailable, kDownloading, kReady, kFailed, kManaged };
    State state = State::kIdle;
    std::string current;     // this program's version
    float progress = 0.0f;   // kDownloading: 0..1
    std::string message;     // kFailed: what went wrong; kManaged: who updates the game instead
    bool can_install = false;  // the newer release has a download this program can install
    std::function<void()> check, install, restart;  // run by the buttons (never under the mutex)
  };
  struct GameCheck {
    bool ok = false;
    std::string message;  // "Ready: ..." or what is wrong with the file
    bool warning = false;  // playable, but the message is a caution (e.g. an untested version)
  };
  struct Options {
    std::string title;     // big heading
    std::string subtitle;  // version line under it
    std::filesystem::path game_path;      // current game location (disc image or folder), may be empty
    std::filesystem::path settings_path;  // the user's settings file; choices are saved there
    std::string picker_hint;              // shown when no game is set up yet
    // In-game options menu instead of the pre-runtime launcher: no disc image section, "Back to
    // game" instead of Play (PlayCallback), "Quit game" (QuitCallback), B / Esc / Start + Back
    // closes. Settings the running game can't change (game resolution, render scale) only
    // go to the settings file, for the next start; each row says whether it applies now or on
    // restart.
    bool in_game = false;
    // Footer line for the in-game menu (e.g. that the game is paused).
    std::string in_game_note;
    // Launcher footer: where the settings are in the game ("" when the game's menus have no PC rows).
    std::string game_menus_note = "In the game: PC SETTINGS in the main menu and the pause menu.";
    // Launcher only: a newer release, if the app's check found one.
    std::shared_ptr<UpdateNotice> update_notice;
    // A bool cvar that turns the app's update check on / off; shows a "Check for updates" row
    // (Display tab) when set. Empty = no row (e.g. RecompLauncher updates the game itself).
    std::string update_check_cvar;
    // A display face (condensed, like the game's menus) for the title, tabs, row labels and
    // buttons; the built-in UI fonts when empty or missing.
    std::filesystem::path display_font_path;
    // The shipped settings file (under the user's): "Restore defaults" sets its values, and the
    // built-in defaults for what it doesn't set.
    std::filesystem::path defaults_path;
    // "Build shaders now" (Performance tab; none when empty): the arguments that make this
    // program build them and exit, for the game at `game_path`. The launcher adds where the
    // progress goes.
    std::function<std::vector<std::string>(const std::filesystem::path& game_path)>
        build_shaders_args;
    // Setup flow (with build_shaders_args): once the game checks out, its shaders are prepared
    // right away, with the progress under the game, unless this says they already are; Play
    // waits for it. shaders_built is called when a build ends well.
    std::function<bool(const std::filesystem::path& game_path)> shaders_ready;
    std::function<void(const std::filesystem::path& game_path)> shaders_built;
    // The Play button's text ("PLAY" when empty).
    std::string play_label;
    // Controls tab, "Keyboard and mouse" (with mnk_mode on): the game's actions in the order the
    // player reads them, each with the bind setting it uses (keybind_*: the pad button it presses).
    // Click a key, then press the new key or mouse button (Esc keeps it, Delete clears it).
    // Empty = the controller's buttons, generic.
    struct KeyBinding {
      std::string action;  // "Fire"
      std::string cvar;    // "keybind_right_trigger"
    };
    std::vector<KeyBinding> key_bindings;
    // In game, as SettingsModel::Config: rebuild the GPU's host state (a new render scale then
    // applies at once; the Resolution list keeps to the game's running mode). Unset: at the next start.
    std::function<bool()> reset_gpu_context;
    // As SettingsModel::Config: the aspect_ratio values offered (empty = all), that row's label
    // and help.
    std::vector<std::string> aspect_values;
    std::string aspect_label;
    std::string aspect_help;
  };
  using CheckGameCallback = std::function<GameCheck(const std::filesystem::path&)>;
  using PlayCallback = std::function<void(const std::filesystem::path& game_path)>;
  using QuitCallback = std::function<void()>;

  LauncherDialog(ImGuiDrawer* drawer, Window* window, Options options, CheckGameCallback check_game,
                 PlayCallback play, QuitCallback quit);
  ~LauncherDialog() override;

 protected:
  void OnDraw(ImGuiIO& io) override;
  void OnClose() override;

 private:
  struct PickerState;
  // Display, Graphics, Performance, Audio, Controls, and Updates when the app has an updater.
  int TabCount() const { return options_.update_notice ? 6 : 5; }
  // "Build shaders now": a second copy of the program builds them, without a window.
  struct ShaderBuild;
  void StartShaderBuild();
  void PollShaderBuild();
  void StopShaderBuild();
  // The controllers SDL sees, by name, for the Controls tab.
  std::string ConnectedPads() const;
  void SetGame(const std::filesystem::path& path);
  void OpenPicker(bool folder);  // a disc image file, or an extracted game folder
  void PollPicker();
  void PollGamepad(ImGuiIO& io);
  bool DrawCombo(const char* id, int& index, const std::vector<Choice>& choices, bool enabled,
                 float width);
  Options options_;
  CheckGameCallback check_game_;
  PlayCallback play_;
  QuitCallback quit_;

  GameCheck game_check_;
  std::shared_ptr<PickerState> picker_;
  std::unique_ptr<ShaderBuild> shader_build_;

  int tab_ = 0;                // Display, Graphics, Performance, Audio, Controls, Updates
  int tab_request_ = -1;       // tab to select on the next frame (LB / RB, PgUp / PgDn)
  // The controller driving the menu: its family picks the confirm glyph.
  enum class PadFamily { kXbox, kPlayStation, kNintendo };
  PadFamily pad_family_ = PadFamily::kXbox;
  bool pad_swap_ab_ = false;   // Nintendo pad by label: A (right) confirms

  bool pad_opened_ = false;
  bool first_frame_ = true;
  int saved_config_flags_ = 0;
  int saved_backend_flags_ = 0;
  bool played_ = false;
  double shown_time_ = 0.0;
  bool pad_b_was_down_ = true;  // a B already held when the menu opens doesn't close it
  bool pad_chord_was_down_ = true;  // same for Start + Back
  bool pad_lb_was_down_ = true;
  bool pad_rb_was_down_ = true;
  bool close_requested_ = false;
  // In game: changes wait for Apply (X, F or the APPLY button), which asks first. Leaving with
  // changes asks the same question (No puts the old choices back); Restore defaults asks too.
  enum class Confirm { kNone, kApply, kLeave, kQuit, kDefaults };
  Confirm confirm_ = Confirm::kNone;
  bool confirm_open_ = false;  // the popup for confirm_ has been opened
  bool confirm_armed_ = false;  // every answer key was up since it opened
  bool apply_requested_ = false;  // X pressed
  bool pad_x_was_down_ = true;
  // Runs once the question is answered: Yes / No.
  void AnswerConfirm(bool yes);

  // Look: open / close animation and the highlighted row (the game's red pill).
  double open_time_ = -1.0;
  double closing_since_ = -1.0;
  int pending_action_ = 0;  // 1 play / back to game, 2 quit: run once the close animation ends
  int hot_row_ = -1;        // row hovered or focused last frame
  int hot_row_next_ = -1;
  int row_counter_ = 0;
  int current_row_ = -1;
  int first_tab_row_ = 0;
  ImFont* display_font_ = nullptr;
  int focus_frames_ = 3;  // options_menu_focus_row (testing) is applied over the first frames
  // Key binding being changed (Controls tab): its index, and when the capture started.
  int binding_capture_ = -1;
  double binding_capture_since_ = 0.0;
};

}  // namespace rex::ui
