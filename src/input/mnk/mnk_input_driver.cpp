/**
 * @file        input/mnk/mnk_input_driver.cpp
 * @brief       Keyboard/mouse input driver implementation.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/input/mnk/mnk_input_driver.h>

#include <rex/cvar.h>
#include <rex/input/active_device.h>
#include <rex/input/input.h>
#include <rex/logging.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/virtual_key.h>
#include <rex/ui/window.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>

REXCVAR_DEFINE_BOOL(mnk_mode, false, "Input", "Enable keyboard/mouse controller emulation");
REXCVAR_DEFINE_BOOL(mnk_mouse, false, "Input",
                    "Use the mouse for the right stick. Off means the right stick comes "
                    "from the keybind_rstick_* keys only");
REXCVAR_DEFINE_DOUBLE(mnk_sensitivity, 1.0, "Input", "Mouse sensitivity for right stick")
    .range(0.01, 10.0);
REXCVAR_DEFINE_BOOL(mnk_invert_y, false, "Input",
                    "Invert the mouse's up / down (mouse forward looks down); the stick and native mouse aim both")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(mnk_mouse_to_stick, true, "Input",
                    "Mouse look moves the right stick. Off for games whose camera takes the mouse "
                    "movement itself (native mouse aim through rex::input::mnk::TakeMouseLook)");
REXCVAR_DEFINE_BOOL(mnk_click_aim, true, "Input",
                    "Direct mouse aim: the frame a left click is played in turns only as far as the mouse had "
                    "moved when the button went down; the rest of the movement goes to the next frame");
REXCVAR_DEFINE_BOOL(input_hide_cursor_with_pad, true, "Input",
                    "Hide the mouse cursor while a controller is in use; moving the mouse or pressing a "
                    "key brings it back");
REXCVAR_DEFINE_BOOL(mnk_modifiers_exact, true, "Input",
                    "Binds match Shift / Ctrl / Alt exactly (\"Up\" stays silent while Shift is held, so "
                    "\"Shift+Up\" can be another bind). Off for PC-style layouts where Shift and Ctrl are keys "
                    "of their own (run, crouch) and must not block the other keys held with them");

REXCVAR_DEFINE_STRING(keybind_a, "Semicolon,Space", "Input/Keybinds/Controller", "A button");
REXCVAR_DEFINE_STRING(keybind_b, "Quote,Backspace", "Input/Keybinds/Controller", "B button");
REXCVAR_DEFINE_STRING(keybind_x, "L", "Input/Keybinds/Controller", "X button");
REXCVAR_DEFINE_STRING(keybind_y, "P", "Input/Keybinds/Controller", "Y button");
REXCVAR_DEFINE_STRING(keybind_left_trigger, "Q,I", "Input/Keybinds/Controller", "Left trigger");
REXCVAR_DEFINE_STRING(keybind_right_trigger, "E,O", "Input/Keybinds/Controller", "Right trigger");
REXCVAR_DEFINE_STRING(keybind_left_shoulder, "1", "Input/Keybinds/Controller", "Left shoulder");
REXCVAR_DEFINE_STRING(keybind_right_shoulder, "3", "Input/Keybinds/Controller", "Right shoulder");
REXCVAR_DEFINE_STRING(keybind_lstick_up, "W", "Input/Keybinds/Controller", "Left stick up");
REXCVAR_DEFINE_STRING(keybind_lstick_down, "S", "Input/Keybinds/Controller", "Left stick down");
REXCVAR_DEFINE_STRING(keybind_lstick_left, "A", "Input/Keybinds/Controller", "Left stick left");
REXCVAR_DEFINE_STRING(keybind_lstick_right, "D", "Input/Keybinds/Controller", "Left stick right");
REXCVAR_DEFINE_STRING(keybind_lstick_press, "F", "Input/Keybinds/Controller", "Left stick press");
REXCVAR_DEFINE_STRING(keybind_rstick_up, "Up", "Input/Keybinds/Controller", "Right stick up");
REXCVAR_DEFINE_STRING(keybind_rstick_down, "Down", "Input/Keybinds/Controller", "Right stick down");
REXCVAR_DEFINE_STRING(keybind_rstick_left, "Left", "Input/Keybinds/Controller", "Right stick left");
REXCVAR_DEFINE_STRING(keybind_rstick_right, "Right", "Input/Keybinds/Controller",
                      "Right stick right");
REXCVAR_DEFINE_STRING(keybind_rstick_press, "K", "Input/Keybinds/Controller", "Right stick press");
REXCVAR_DEFINE_STRING(keybind_dpad_up, "Shift+Up", "Input/Keybinds/Controller", "D-pad up");
REXCVAR_DEFINE_STRING(keybind_dpad_down, "Shift+Down", "Input/Keybinds/Controller", "D-pad down");
REXCVAR_DEFINE_STRING(keybind_dpad_left, "Shift+Left", "Input/Keybinds/Controller", "D-pad left");
REXCVAR_DEFINE_STRING(keybind_dpad_right, "Shift+Right", "Input/Keybinds/Controller",
                      "D-pad right");
REXCVAR_DEFINE_STRING(keybind_back, "Z,Tab", "Input/Keybinds/Controller", "Back button");
REXCVAR_DEFINE_STRING(keybind_start, "X,Return", "Input/Keybinds/Controller", "Start button");
REXCVAR_DEFINE_STRING(keybind_guide, "", "Input/Keybinds/Controller", "Guide button");

namespace rex::input::mnk {

namespace {

// A single device, so its handle is a constant.
constexpr rex::input::DeviceId kMnkDevice = static_cast<rex::input::DeviceId>(0x4D4E4B00);

// Bind values are a comma-separated list of alternatives, each optionally
// carrying modifier prefixes: "Q,I" or "Shift+W". Modifier matching is exact,
// so "Up" stays silent while Shift is held and "Shift+Up" stays silent without
// it. That is what lets the D-pad share the arrow keys. A consequence is
// that binding a bare modifier name ("Shift") can never fire, since holding it
// makes the live mask non-zero while the bind wants zero.
constexpr uint8_t kModShift = 1u << 0;
constexpr uint8_t kModCtrl = 1u << 1;
constexpr uint8_t kModAlt = 1u << 2;

uint8_t LiveModifiers(const bool (&key_down)[256]) {
  uint8_t mods = 0;
  if (key_down[static_cast<uint16_t>(rex::ui::VirtualKey::kShift)])
    mods |= kModShift;
  if (key_down[static_cast<uint16_t>(rex::ui::VirtualKey::kControl)])
    mods |= kModCtrl;
  if (key_down[static_cast<uint16_t>(rex::ui::VirtualKey::kMenu)])
    mods |= kModAlt;
  return mods;
}

// Strips leading modifier prefixes off 'token', advancing it to the bare key
// name and returning the mask they require.
uint8_t TakeModifiers(std::string_view& token) {
  uint8_t mods = 0;
  for (;;) {
    size_t plus = token.find('+');
    if (plus == std::string_view::npos || plus == 0) {
      break;
    }
    std::string_view head = token.substr(0, plus);
    uint8_t bit = 0;
    if (head == "Shift") {
      bit = kModShift;
    } else if (head == "Ctrl" || head == "Control") {
      bit = kModCtrl;
    } else if (head == "Alt") {
      bit = kModAlt;
    } else {
      break;
    }
    mods |= bit;
    token.remove_prefix(plus + 1);
  }
  return mods;
}

std::string_view TrimSpaces(std::string_view s) {
  while (!s.empty() && s.front() == ' ') {
    s.remove_prefix(1);
  }
  while (!s.empty() && s.back() == ' ') {
    s.remove_suffix(1);
  }
  return s;
}

// The wheel as two pseudo keys (unused Windows virtual-key codes).
constexpr uint16_t kWheelUpVk = 0x0E;
constexpr uint16_t kWheelDownVk = 0x0F;
constexpr uint64_t kWheelPressMs = 50;

bool TokenPressed(const bool (&key_down)[256], std::string_view token, uint8_t live_mods) {
  uint8_t want = TakeModifiers(token);
  if (REXCVAR_GET(mnk_modifiers_exact) ? want != live_mods : (want & live_mods) != want) {
    return false;
  }
  if (token == "WheelUp") {
    return key_down[kWheelUpVk];
  }
  if (token == "WheelDown") {
    return key_down[kWheelDownVk];
  }
  rex::ui::VirtualKey vk = rex::ui::ParseVirtualKey(token);
  if (vk == rex::ui::VirtualKey::kNone) {
    return false;
  }
  uint16_t idx = static_cast<uint16_t>(vk);
  return idx < 256 && key_down[idx];
}

std::atomic<bool> mouse_look_active{true};

// Native mouse aim (TakeMouseLook): filled on the UI thread while captured, drained by the game.
std::mutex g_look_mutex;
float g_look_dx = 0.0f;
float g_look_dy = 0.0f;
std::atomic<bool> g_mouse_captured{false};
// Direct mouse aim (TakeMouseLookDirect): until when the game's camera has the mouse, and where the look stood
// at the last left click (guarded by g_look_mutex).
constexpr uint64_t kLookClaimMs = 250;
std::atomic<uint64_t> g_look_claimed_until{0};
enum class ClickMark { kNone, kDown, kPlayed };  // kPlayed: a pad state with the click has been read
ClickMark g_click_mark = ClickMark::kNone;
float g_click_dx = 0.0f;
float g_click_dy = 0.0f;

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

// Keys held by InjectKey (tests), merged into the typed ones.
std::atomic<bool> injected_keys[256];
std::atomic<int> injected_count{0};
// The game's own: held pad buttons, keys it has taken, keys down, the pointer (HoldButtons ...).
std::atomic<uint16_t> held_buttons{0};
std::atomic<bool> taken_keys[256];
std::atomic<bool> keys_down[256];
std::atomic<bool> pointer_valid{false};
std::atomic<float> pointer_x{0.0f}, pointer_y{0.0f}, pointer_aspect{16.0f / 9.0f};

uint16_t KeyIndex(std::string_view name) {
  const uint16_t idx = static_cast<uint16_t>(rex::ui::ParseVirtualKey(name));
  return idx < 256 ? idx : 0;
}

}  // namespace

// Motion from InjectMouseLook (tests), given out even while the pointer isn't captured.
static float g_injected_look_dx = 0.0f;
static float g_injected_look_dy = 0.0f;

bool TakeMouseLook(float* dx, float* dy) {
  std::lock_guard lock(g_look_mutex);
  const bool captured = g_mouse_captured.load(std::memory_order_relaxed);
  const bool injected = g_injected_look_dx != 0.0f || g_injected_look_dy != 0.0f;
  *dx = (captured ? g_look_dx : 0.0f) + g_injected_look_dx;
  *dy = (captured ? g_look_dy : 0.0f) + g_injected_look_dy;
  g_look_dx = g_look_dy = 0.0f;
  g_injected_look_dx = g_injected_look_dy = 0.0f;
  return captured || injected;
}

bool TakeMouseLookDirect(float* dx, float* dy) {
  const uint64_t now = NowMs();
  const bool resumed = g_look_claimed_until.exchange(now + kLookClaimMs, std::memory_order_relaxed) < now;
  {
    std::lock_guard lock(g_look_mutex);
    if (resumed) {
      // Movement from before the camera had the mouse (a menu, a cutscene) must not turn it now.
      g_look_dx = g_look_dy = 0.0f;
      g_click_mark = ClickMark::kNone;
    }
    if (g_click_mark != ClickMark::kNone && REXCVAR_GET(mnk_click_aim) &&
        g_mouse_captured.load(std::memory_order_relaxed)) {
      *dx = g_click_dx + g_injected_look_dx;
      *dy = g_click_dy + g_injected_look_dy;
      g_look_dx -= g_click_dx;
      g_look_dy -= g_click_dy;
      g_click_dx = g_click_dy = 0.0f;
      g_injected_look_dx = g_injected_look_dy = 0.0f;
      if (g_click_mark == ClickMark::kPlayed) {
        g_click_mark = ClickMark::kNone;
      }
      return true;
    }
    g_click_mark = ClickMark::kNone;
  }
  return TakeMouseLook(dx, dy);
}

bool IsMouseLookDirect() { return NowMs() <= g_look_claimed_until.load(std::memory_order_relaxed); }

void InjectMouseLook(float dx, float dy) {
  std::lock_guard lock(g_look_mutex);
  g_injected_look_dx += dx;
  g_injected_look_dy += REXCVAR_GET(mnk_invert_y) ? -dy : dy;
}

bool IsMouseCaptured() { return g_mouse_captured.load(std::memory_order_relaxed); }


// Scripted keys a capture took: their release is not given to the game either.
static std::atomic<bool> captured_injected[256];

void HoldButtons(uint16_t buttons) {
  held_buttons.store(buttons, std::memory_order_relaxed);
}

bool TakeKey(std::string_view name, bool taken) {
  const uint16_t idx = KeyIndex(name);
  if (idx) {
    taken_keys[idx].store(taken, std::memory_order_relaxed);
  }
  return idx != 0;
}

bool KeyDown(std::string_view name) {
  const uint16_t idx = KeyIndex(name);
  return idx && keys_down[idx].load(std::memory_order_relaxed);
}

void InjectPointer(float x, float y) {
  pointer_x.store(x, std::memory_order_relaxed);
  pointer_y.store(y, std::memory_order_relaxed);
  pointer_valid.store(true, std::memory_order_relaxed);
}

bool PointerInWindow(float* x, float* y, float* aspect) {
  if (!pointer_valid.load(std::memory_order_relaxed)) {
    return false;
  }
  *x = pointer_x.load(std::memory_order_relaxed);
  *y = pointer_y.load(std::memory_order_relaxed);
  if (aspect) {
    *aspect = pointer_aspect.load(std::memory_order_relaxed);
  }
  return true;
}

bool InjectKey(std::string_view name, bool down) {
  const rex::ui::VirtualKey vk = rex::ui::ParseVirtualKey(name);
  const uint16_t idx = static_cast<uint16_t>(vk);
  if (vk == rex::ui::VirtualKey::kNone || idx >= 256) {
    return false;
  }
  // A key capture waiting (rex::input::CaptureNextKey) takes a scripted key press as it takes a real one
  // (OnKeyDown), so input scripts can test bindings pages. Its release goes nowhere.
  if (down && rex::input::IsCapturingKey()) {
    if (auto done = rex::input::TakeKeyCapture()) {
      const std::string bind = vk == rex::ui::VirtualKey::kEscape   ? std::string()
                               : vk == rex::ui::VirtualKey::kReturn ? std::string("Return")
                                                                    : rex::ui::VirtualKeyToString(vk);
      REXLOG_INFO("Input: key capture (script): '{}'", bind);
      done(bind);
      captured_injected[idx].store(true);
      return true;
    }
  }
  if (!down && captured_injected[idx].exchange(false)) {
    return true;
  }
  if (injected_keys[idx].exchange(down) != down) {
    injected_count += down ? 1 : -1;
  }
  return true;
}

void SetMouseLookActive(bool active) {
  mouse_look_active.store(active, std::memory_order_relaxed);
}

bool IsMouseLookActive() {
  return mouse_look_active.load(std::memory_order_relaxed);
}

using rex::ui::VirtualKey;

MnkInputDriver::MnkInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {}

MnkInputDriver::~MnkInputDriver() {
  // Detach handled by OnClosing; if window outlives the driver, clean up here.
  DetachFromWindow();
}

X_STATUS MnkInputDriver::Setup() {
  return X_STATUS_SUCCESS;
}

void MnkInputDriver::OnWindowAvailable(rex::ui::Window* window) {
  if (window) {
    {
      std::lock_guard lock(state_mutex_);
      attached_window_ = window;
    }
    window->AddInputListener(this, window_z_order());
    window->AddListener(this);
    if (!family_listener_id_) {
      family_listener_id_ = AddInputFamilyListener([this](InputFamily family) {
        if (!IsController(family) || !REXCVAR_GET(input_hide_cursor_with_pad)) {
          return;
        }
        std::lock_guard lock(state_mutex_);
        if (attached_window_) {
          attached_window_->app_context().CallInUIThreadDeferred(
              [this] { HideCursorForPadFromUIThread(); });
        }
      });
    }
  }
}

void MnkInputDriver::HideCursorForPadFromUIThread() {
  rex::ui::Window* window = attached_window_;
  if (!window || mouse_captured_ || pad_hid_cursor_ || !IsController(LastUsedInput())) {
    return;
  }
  pad_saved_visibility_ = window->GetCursorVisibility();
  window->SetCursorVisibility(rex::ui::Window::CursorVisibility::kHidden);
  pad_hid_cursor_ = true;
  REXLOG_INFO("Input: cursor hidden (controller in use)");
}

void MnkInputDriver::RestoreCursorAfterPadFromUIThread() {
  if (!pad_hid_cursor_) {
    return;
  }
  pad_hid_cursor_ = false;
  REXLOG_INFO("Input: cursor back (mouse or keyboard used)");
  if (mouse_captured_) {
    precapture_cursor_visibility_ = pad_saved_visibility_;  // shown again when the capture ends
    return;
  }
  if (rex::ui::Window* window = attached_window_) {
    window->SetCursorVisibility(pad_saved_visibility_);
  }
}

void MnkInputDriver::NoteMouseOrKeyFromUIThread(bool enabled) {
  if (enabled) {
    NoteInputUsed(InputFamily::kKeyboardMouse);
  }
  RestoreCursorAfterPadFromUIThread();
}

void MnkInputDriver::OnClosing(rex::ui::UIEvent&) {
  DetachFromWindow();
}

void MnkInputDriver::DetachFromWindow() {
  rex::ui::Window* window = attached_window_;
  if (!window) {
    return;
  }
  window->app_context().CallInUIThreadSynchronous([this, window] {
    // Detach first so nothing new is queued, then run out what already was.
    {
      std::lock_guard lock(state_mutex_);
      attached_window_ = nullptr;
    }
    if (mouse_capture_update_queued_.load(std::memory_order_relaxed)) {
      window->app_context().ExecutePendingFunctionsFromUIThread();
    }
    if (family_listener_id_) {
      RemoveInputFamilyListener(family_listener_id_);
      family_listener_id_ = 0;
    }
    if (pad_hid_cursor_) {
      pad_hid_cursor_ = false;
      window->SetCursorVisibility(pad_saved_visibility_);
    }
    ReleaseMouseCaptureFromUIThread(window);
    window->RemoveInputListener(this);
    window->RemoveListener(this);
  });
}

bool MnkInputDriver::IsEnabled() const {
  return REXCVAR_GET(mnk_mode);
}

static bool IsBindPressed(const bool (&key_down)[256], const std::string& cvar_val) {
  const uint8_t live_mods = LiveModifiers(key_down);
  std::string_view rest(cvar_val);
  while (!rest.empty()) {
    size_t comma = rest.find(',');
    std::string_view token = rest.substr(0, comma);
    if (comma == std::string_view::npos) {
      rest = std::string_view();
    } else {
      rest.remove_prefix(comma + 1);
    }
    token = TrimSpaces(token);
    if (!token.empty() && TokenPressed(key_down, token, live_mods)) {
      return true;
    }
  }
  return false;
}

void MnkInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  // Disabled means no device at all, so it never occupies a guest user slot.
  if (!IsEnabled()) {
    return;
  }
  DeviceInfo info;
  info.id = kMnkDevice;
  info.name = "Keyboard and Mouse";
  info.synthetic = true;
  info.family = InputFamily::kKeyboardMouse;
  out.push_back(info);
}

X_RESULT MnkInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                               X_INPUT_CAPABILITIES* out_caps) {
  if (!IsEnabled() || id != kMnkDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (out_caps) {
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;
    out_caps->sub_type = 0x01;
    out_caps->flags = 0;
    out_caps->gamepad.buttons = 0xFFFF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT MnkInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  if (!IsEnabled() || id != kMnkDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Mouse look is opt in. Without this gate, keyboard input alone would hide
  // and lock the cursor, breaking the ImGui overlays.
  QueueMouseCaptureUpdate(IsEnabled() && REXCVAR_GET(mnk_mouse) && IsMouseLookActive() &&
                          has_focus_ && is_active());

  const bool injected = injected_count.load(std::memory_order_relaxed) > 0 ||
                        held_buttons.load(std::memory_order_relaxed) != 0;
  if ((!is_active() || !has_focus_) && !injected) {
    if (out_state) {
      std::memset(out_state, 0, sizeof(*out_state));
      out_state->packet_number = packet_number_;
    }
    return X_ERROR_SUCCESS;
  }

  std::lock_guard lock(state_mutex_);
  UpdateWheelLocked();
  // Typed keys (wheel notches included) plus any a test holds (InjectKey).
  bool keys[256];
  for (int i = 0; i < 256; ++i) {
    keys[i] = key_down_[i] || injected_keys[i].load(std::memory_order_relaxed);
    keys_down[i].store(keys[i], std::memory_order_relaxed);
    if (taken_keys[i].load(std::memory_order_relaxed)) {
      keys[i] = false;
    }
  }

  uint16_t buttons = held_buttons.load(std::memory_order_relaxed);
  if (IsBindPressed(keys, REXCVAR_GET(keybind_a)))
    buttons |= X_INPUT_GAMEPAD_A;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_b)))
    buttons |= X_INPUT_GAMEPAD_B;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_x)))
    buttons |= X_INPUT_GAMEPAD_X;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_y)))
    buttons |= X_INPUT_GAMEPAD_Y;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_left_shoulder)))
    buttons |= X_INPUT_GAMEPAD_LEFT_SHOULDER;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_right_shoulder)))
    buttons |= X_INPUT_GAMEPAD_RIGHT_SHOULDER;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_lstick_press)))
    buttons |= X_INPUT_GAMEPAD_LEFT_THUMB;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_rstick_press)))
    buttons |= X_INPUT_GAMEPAD_RIGHT_THUMB;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_back)))
    buttons |= X_INPUT_GAMEPAD_BACK;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_start)))
    buttons |= X_INPUT_GAMEPAD_START;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_guide)))
    buttons |= X_INPUT_GAMEPAD_GUIDE;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_dpad_up)))
    buttons |= X_INPUT_GAMEPAD_DPAD_UP;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_dpad_down)))
    buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_dpad_left)))
    buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_dpad_right)))
    buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;

  uint8_t lt = IsBindPressed(keys, REXCVAR_GET(keybind_left_trigger)) ? 0xFF : 0;
  uint8_t rt = IsBindPressed(keys, REXCVAR_GET(keybind_right_trigger)) ? 0xFF : 0;

  int32_t lx = 0;
  int32_t ly = 0;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_lstick_left)))
    lx -= INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_lstick_right)))
    lx += INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_lstick_up)))
    ly += INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_lstick_down)))
    ly -= INT16_MAX;

  int32_t rx = 0;
  int32_t ry = 0;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_rstick_left)))
    rx -= INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_rstick_right)))
    rx += INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_rstick_up)))
    ry += INT16_MAX;
  if (IsBindPressed(keys, REXCVAR_GET(keybind_rstick_down)))
    ry -= INT16_MAX;

  if (REXCVAR_GET(mnk_mouse) && REXCVAR_GET(mnk_mouse_to_stick) && IsMouseLookActive() &&
      !IsMouseLookDirect()) {
    double sensitivity = REXCVAR_GET(mnk_sensitivity);
    constexpr double kBaseScale = 200.0;
    rx += static_cast<int32_t>(double(mouse_dx_) * sensitivity * kBaseScale);
    ry += static_cast<int32_t>(double(-mouse_dy_) * sensitivity * kBaseScale);
  }
  // Drained unconditionally: deltas keep accumulating in OnMouseMove while the
  // mouse is off, and toggling it on would otherwise dump the whole backlog
  // into one frame as a camera snap.
  mouse_dx_ = 0.0f;
  mouse_dy_ = 0.0f;
  {
    std::lock_guard look_lock(g_look_mutex);
    if (g_click_mark == ClickMark::kDown) {
      g_click_mark = ClickMark::kPlayed;
    }
  }

  auto clamp16 = [](int32_t v) -> int16_t {
    return static_cast<int16_t>(std::clamp(v, (int32_t)INT16_MIN, (int32_t)INT16_MAX));
  };

  packet_number_++;

  if (out_state) {
    out_state->packet_number = packet_number_;
    out_state->gamepad.buttons = buttons;
    out_state->gamepad.left_trigger = lt;
    out_state->gamepad.right_trigger = rt;
    out_state->gamepad.thumb_lx = clamp16(lx);
    out_state->gamepad.thumb_ly = clamp16(ly);
    out_state->gamepad.thumb_rx = clamp16(rx);
    out_state->gamepad.thumb_ry = clamp16(ry);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT MnkInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  if (!IsEnabled() || id != kMnkDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT MnkInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                            X_INPUT_KEYSTROKE* out_keystroke) {
  if (!IsEnabled() || id != kMnkDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  std::lock_guard lock(state_mutex_);
  if (keystroke_queue_.empty()) {
    return X_ERROR_EMPTY;
  }
  if (out_keystroke) {
    *out_keystroke = keystroke_queue_.front();
  }
  keystroke_queue_.pop();
  return X_ERROR_SUCCESS;
}

void MnkInputDriver::EnqueueKeystroke(uint16_t vk_pad, bool down) {
  X_INPUT_KEYSTROKE ks = {};
  ks.virtual_key = vk_pad;
  ks.unicode = 0;
  ks.flags = down ? X_INPUT_KEYSTROKE_KEYDOWN : X_INPUT_KEYSTROKE_KEYUP;
  // InputSystem stamps the guest user this device is assigned to.
  ks.user_index = 0;
  ks.hid_code = 0;
  keystroke_queue_.push(ks);
}

void MnkInputDriver::QueueMouseCaptureUpdate(bool should_capture) {
  mouse_capture_requested_.store(should_capture, std::memory_order_relaxed);
  bool already_queued = false;
  if (!mouse_capture_update_queued_.compare_exchange_strong(already_queued, true)) {
    return;
  }
  std::lock_guard lock(state_mutex_);
  if (!attached_window_) {
    mouse_capture_update_queued_.store(false, std::memory_order_relaxed);
    return;
  }
  // Deferred, not CallInUIThread: running inline would re-enter state_mutex_.
  attached_window_->app_context().CallInUIThreadDeferred([this] {
    mouse_capture_update_queued_.store(false, std::memory_order_relaxed);
    ApplyMouseCaptureFromUIThread();
  });
}

void MnkInputDriver::ApplyMouseCaptureFromUIThread() {
  rex::ui::Window* window = attached_window_;
  if (!window) {
    return;
  }
  bool should_capture = mouse_capture_requested_.load(std::memory_order_relaxed);
  if (should_capture == mouse_captured_) {
    return;
  }
  if (!should_capture) {
    ReleaseMouseCaptureFromUIThread(window);
    return;
  }
  mouse_captured_ = true;
  // The capture hides the cursor from here on; when it ends, the cursor goes back to what it was
  // before a controller hid it.
  const bool pad_hidden = pad_hid_cursor_;
  pad_hid_cursor_ = false;
  {
    std::lock_guard look_lock(g_look_mutex);
    g_look_dx = g_look_dy = 0.0f;
    g_mouse_captured.store(true, std::memory_order_relaxed);
  }
  precapture_cursor_visibility_ = pad_hidden ? pad_saved_visibility_ : window->GetCursorVisibility();
  window->SetCursorVisibility(rex::ui::Window::CursorVisibility::kHidden);
  window->CaptureMouse();
  relative_mouse_mode_ = window->SetRelativeMouseMode(true);
  if (!relative_mouse_mode_) {
    REXLOG_WARN("Pointer lock unavailable, mouse look falls back to recentering the cursor");
  }
  // Reset deltas to avoid a spike on capture start
  std::lock_guard lock(state_mutex_);
  mouse_dx_ = 0.0f;
  mouse_dy_ = 0.0f;
}

void MnkInputDriver::ReleaseMouseCaptureFromUIThread(rex::ui::Window* window) {
  if (!mouse_captured_) {
    return;
  }
  mouse_captured_ = false;
  g_mouse_captured.store(false, std::memory_order_relaxed);
  window->SetCursorVisibility(precapture_cursor_visibility_);
  window->SetRelativeMouseMode(false);
  relative_mouse_mode_ = false;
  window->ReleaseMouse();
}

void MnkInputDriver::RecenterCursorFromUIThread(int32_t x, int32_t y) {
  rex::ui::Window* window = attached_window_;
  if (!window) {
    return;
  }
  int32_t width = int32_t(window->GetActualPhysicalWidth());
  int32_t height = int32_t(window->GetActualPhysicalHeight());
  if (width <= 0 || height <= 0) {
    return;
  }
  // Only once the pointer has drifted well off the middle, to keep warps rare.
  if (std::abs(x - width / 2) < width / 4 && std::abs(y - height / 2) < height / 4) {
    return;
  }
  int32_t center_x = 0;
  int32_t center_y = 0;
  if (window->WarpMouseToCenter(center_x, center_y)) {
    prev_mouse_x_ = center_x;
    prev_mouse_y_ = center_y;
  }
}

void MnkInputDriver::UpdateWheelLocked() {
  const uint64_t now = NowMs();
  const uint16_t vks[2] = {kWheelUpVk, kWheelDownVk};
  for (int i = 0; i < 2; ++i) {
    if (now < wheel_phase_until_ms_[i]) {
      continue;
    }
    if (wheel_down_[i]) {
      wheel_down_[i] = false;  // released for one phase between notches
      wheel_phase_until_ms_[i] = now + kWheelPressMs;
    } else if (wheel_pending_[i] > 0) {
      --wheel_pending_[i];
      wheel_down_[i] = true;
      wheel_phase_until_ms_[i] = now + kWheelPressMs;
    }
    key_down_[vks[i]] = wheel_down_[i];
  }
}

void MnkInputDriver::SetKeyState(uint16_t vk, bool down) {
  if (vk < 256) {
    key_down_[vk] = down;
  }
}

// A bindings page waits for a key (rex::input::CaptureNextKey): the press is its, not the game's.
bool MnkInputDriver::DeliverCapture(const std::string& bind) {
  auto done = rex::input::TakeKeyCapture();
  if (!done) {
    return false;
  }
  REXLOG_INFO("Input: key capture: '{}'", bind);
  done(bind);
  return true;
}

void MnkInputDriver::OnKeyDown(rex::ui::KeyEvent& e) {
  if (has_focus_ && !e.prev_state() && rex::input::IsCapturingKey()) {
    const VirtualKey vk = e.virtual_key();
    std::string name = vk == VirtualKey::kEscape   ? std::string()
                       : vk == VirtualKey::kReturn ? std::string("Return")
                                                   : rex::ui::VirtualKeyToString(vk);
    if (vk == VirtualKey::kEscape || !name.empty()) {
      DeliverCapture(name);
      e.set_handled(true);
      return;
    }
  }
  NoteMouseOrKeyFromUIThread(IsEnabled() && has_focus_);
  if (!IsEnabled() || !has_focus_)
    return;
  std::lock_guard lock(state_mutex_);
  uint16_t vk = static_cast<uint16_t>(e.virtual_key());
  SetKeyState(vk, true);
}

void MnkInputDriver::OnKeyUp(rex::ui::KeyEvent& e) {
  if (!IsEnabled())
    return;
  std::lock_guard lock(state_mutex_);
  uint16_t vk = static_cast<uint16_t>(e.virtual_key());
  SetKeyState(vk, false);
}

void MnkInputDriver::OnMouseDown(rex::ui::MouseEvent& e) {
  if (has_focus_ && rex::input::IsCapturingKey()) {
    const char* name = e.button() == rex::ui::MouseEvent::Button::kLeft     ? "LMB"
                       : e.button() == rex::ui::MouseEvent::Button::kRight  ? "RMB"
                       : e.button() == rex::ui::MouseEvent::Button::kMiddle ? "MMB"
                                                                            : nullptr;
    if (name && DeliverCapture(name)) {
      return;
    }
  }
  NoteMouseOrKeyFromUIThread(IsEnabled() && has_focus_);
  if (!IsEnabled() || !has_focus_)
    return;
  std::lock_guard lock(state_mutex_);
  switch (e.button()) {
    case rex::ui::MouseEvent::Button::kLeft:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kLButton), true);
      if (mouse_captured_) {
        std::lock_guard look_lock(g_look_mutex);
        if (g_click_mark == ClickMark::kNone) {
          g_click_mark = ClickMark::kDown;
          g_click_dx = g_look_dx;
          g_click_dy = g_look_dy;
        }
      }
      break;
    case rex::ui::MouseEvent::Button::kRight:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kRButton), true);
      break;
    case rex::ui::MouseEvent::Button::kMiddle:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kMButton), true);
      break;
    case rex::ui::MouseEvent::Button::kX1:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kXButton1), true);
      break;
    case rex::ui::MouseEvent::Button::kX2:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kXButton2), true);
      break;
    default:
      break;
  }
}

void MnkInputDriver::OnMouseUp(rex::ui::MouseEvent& e) {
  if (!IsEnabled())
    return;
  std::lock_guard lock(state_mutex_);
  switch (e.button()) {
    case rex::ui::MouseEvent::Button::kLeft:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kLButton), false);
      break;
    case rex::ui::MouseEvent::Button::kRight:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kRButton), false);
      break;
    case rex::ui::MouseEvent::Button::kMiddle:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kMButton), false);
      break;
    case rex::ui::MouseEvent::Button::kX1:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kXButton1), false);
      break;
    case rex::ui::MouseEvent::Button::kX2:
      SetKeyState(static_cast<uint16_t>(VirtualKey::kXButton2), false);
      break;
    default:
      break;
  }
}

void MnkInputDriver::OnMouseMove(rex::ui::MouseEvent& e) {
  int32_t x = e.x();
  int32_t y = e.y();
  if (!IsEnabled() || !has_focus_) {
    // Keyboard and mouse aren't played with, but a moved mouse still gets its cursor back.
    if (std::abs(x - noted_mouse_x_) + std::abs(y - noted_mouse_y_) >= 8) {
      noted_mouse_x_ = x;
      noted_mouse_y_ = y;
      NoteMouseOrKeyFromUIThread(false);
    }
    return;
  }
  float dx, dy;
  {
    std::lock_guard lock(state_mutex_);
    if (relative_mouse_mode_) {
      // The pointer is locked, so the absolute position no longer moves.
      dx = e.dx();
      dy = e.dy();
    } else {
      dx = float(x - prev_mouse_x_);
      dy = float(y - prev_mouse_y_);
    }
    if (REXCVAR_GET(mnk_invert_y)) {
      dy = -dy;  // mouse forward looks down
    }
    mouse_dx_ += dx;
    mouse_dy_ += dy;
  }
  if (mouse_captured_) {
    std::lock_guard look_lock(g_look_mutex);
    g_look_dx += dx;
    g_look_dy += dy;
  }
  // Moving the mouse switches to keyboard/mouse prompts: any motion while captured, else a few
  // pixels away from where it was last noted (a bumped desk doesn't count).
  if (mouse_captured_ ? (dx != 0.0f || dy != 0.0f)
                      : std::abs(x - noted_mouse_x_) + std::abs(y - noted_mouse_y_) >= 8) {
    noted_mouse_x_ = x;
    noted_mouse_y_ = y;
    NoteMouseOrKeyFromUIThread(true);
  }
  prev_mouse_x_ = x;
  prev_mouse_y_ = y;
  if (attached_window_ && !relative_mouse_mode_) {
    const uint32_t w = attached_window_->GetActualPhysicalWidth();
    const uint32_t h = attached_window_->GetActualPhysicalHeight();
    if (w && h) {
      pointer_x.store(float(x) / float(w), std::memory_order_relaxed);
      pointer_y.store(float(y) / float(h), std::memory_order_relaxed);
      pointer_aspect.store(float(w) / float(h), std::memory_order_relaxed);
      pointer_valid.store(true, std::memory_order_relaxed);
    }
  }
  // Without a pointer lock the cursor still has to be kept off the edges.
  if (mouse_captured_ && !relative_mouse_mode_) {
    RecenterCursorFromUIThread(x, y);
  }
}

void MnkInputDriver::OnMouseWheel(rex::ui::MouseEvent& e) {
  if (has_focus_ && e.scroll_y() != 0 && rex::input::IsCapturingKey() &&
      DeliverCapture(e.scroll_y() > 0 ? "WheelUp" : "WheelDown")) {
    return;
  }
  if (!IsEnabled() || !has_focus_ || e.scroll_y() == 0)
    return;
  NoteMouseOrKeyFromUIThread(true);
  std::lock_guard lock(state_mutex_);
  // scroll_y is in kScrollPerDetent units per notch; one press per notch (a smooth-scroll step counts as
  // one), a few at most.
  const int notches = std::abs(e.scroll_y()) / int(rex::ui::MouseEvent::kScrollPerDetent);
  int& pending = wheel_pending_[e.scroll_y() > 0 ? 0 : 1];
  pending = std::min(pending + std::max(notches, 1), 4);
}

void MnkInputDriver::OnLostFocus(rex::ui::UISetupEvent&) {
  has_focus_ = false;
  pointer_valid.store(false, std::memory_order_relaxed);
  for (auto& down : keys_down) {
    down.store(false, std::memory_order_relaxed);
  }
  // Withdraw the request too, or an update queued before the focus loss grabs
  // the cursor straight back.
  mouse_capture_requested_.store(false, std::memory_order_relaxed);
  {
    std::lock_guard lock(state_mutex_);
    std::memset(key_down_, 0, sizeof(key_down_));
    mouse_dx_ = 0.0f;
    mouse_dy_ = 0.0f;
  }
  if (attached_window_) {
    ReleaseMouseCaptureFromUIThread(attached_window_);
  }
}

void MnkInputDriver::OnGotFocus(rex::ui::UISetupEvent&) {
  has_focus_ = true;
}

}  // namespace rex::input::mnk
