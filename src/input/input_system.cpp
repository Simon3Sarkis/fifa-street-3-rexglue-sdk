/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/dbg.h>
#include <rex/input/active_device.h>
#include <rex/input/device_assignment.h>
#include <rex/input/flags.h>
#include <rex/input/input_driver.h>
#include <rex/input/input_system.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/input/nop/nop_input_driver.h>
#include <rex/input/sdl/sdl_input_driver.h>
#include <rex/input/sdl/virtual_pad.h>
#include <rex/input/state_merge.h>
#include <rex/input/xinput/xinput_input_driver.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/window_listener.h>

namespace {

constexpr const char* kDefaultInputBackend =
#if REX_PLATFORM_WIN32
    "xinput";
#else
    "sdl";
#endif

}  // namespace

REXCVAR_DEFINE_STRING(input_record, "", "Input",
                      "Record player 1's real controller to this file as an input script (hold / "
                      "stick / trigger lines, ms since start) that --input_script can replay. "
                      "Relative paths resolve next to the exe. Empty = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::input {
namespace {

// --input_record: writes one script line per held component each time player 1's pad changes.
class InputRecorder {
 public:
  static InputRecorder* Get() {
    static InputRecorder* recorder = [] () -> InputRecorder* {
      const std::string& text = REXCVAR_GET(input_record);
      if (text.empty()) return nullptr;
      std::filesystem::path path(text);
      if (path.is_relative()) path = rex::filesystem::GetExecutableFolder() / path;
      FILE* f = std::fopen(path.string().c_str(), "w");
      if (!f) {
        REXSYS_ERROR("input_record: cannot write {}", path.string());
        return nullptr;
      }
      std::fprintf(f, "# Recorded by --input_record: player 1's controller, ms since start.\n");
      std::fflush(f);
      REXSYS_INFO("input_record: recording player 1 to {}", path.string());
      return new InputRecorder(f);
    }();
    return recorder;
  }

  void Observe(const X_INPUT_GAMEPAD& pad) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int64_t now = NowMs();
    const State state = Quantize(pad);
    if (have_ && state == last_) return;
    if (have_) Write(last_, since_, now);
    last_ = state;
    since_ = now;
    have_ = true;
  }

 private:
  struct State {
    uint16_t buttons = 0;
    int lx = 0, ly = 0, rx = 0, ry = 0;  // stick in 1/100
    int lt = 0, rt = 0;                  // trigger 0..255
    bool operator==(const State& o) const {
      return buttons == o.buttons && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry &&
             lt == o.lt && rt == o.rt;
    }
  };

  explicit InputRecorder(FILE* f) : file_(f), epoch_(std::chrono::steady_clock::now()) {}

  int64_t NowMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 epoch_)
        .count();
  }

  static int Axis(int16_t v) { return int(std::lround(double(v) / 32767.0 * 100.0)); }

  static State Quantize(const X_INPUT_GAMEPAD& pad) {
    State s;
    s.buttons = static_cast<uint16_t>(pad.buttons);
    s.lx = Axis(pad.thumb_lx);
    s.ly = Axis(pad.thumb_ly);
    s.rx = Axis(pad.thumb_rx);
    s.ry = Axis(pad.thumb_ry);
    s.lt = pad.left_trigger;
    s.rt = pad.right_trigger;
    return s;
  }

  void Write(const State& s, int64_t from, int64_t to) {
    const int64_t ms = std::max<int64_t>(1, to - from);
    if (s.buttons) {
      static const struct {
        const char* name;
        uint16_t mask;
      } kNames[] = {{"A", X_INPUT_GAMEPAD_A},          {"B", X_INPUT_GAMEPAD_B},
                    {"X", X_INPUT_GAMEPAD_X},          {"Y", X_INPUT_GAMEPAD_Y},
                    {"START", X_INPUT_GAMEPAD_START},  {"BACK", X_INPUT_GAMEPAD_BACK},
                    {"LB", X_INPUT_GAMEPAD_LEFT_SHOULDER}, {"RB", X_INPUT_GAMEPAD_RIGHT_SHOULDER},
                    {"LS", X_INPUT_GAMEPAD_LEFT_THUMB}, {"RS", X_INPUT_GAMEPAD_RIGHT_THUMB},
                    {"UP", X_INPUT_GAMEPAD_DPAD_UP},   {"DOWN", X_INPUT_GAMEPAD_DPAD_DOWN},
                    {"LEFT", X_INPUT_GAMEPAD_DPAD_LEFT}, {"RIGHT", X_INPUT_GAMEPAD_DPAD_RIGHT}};
      std::string spec;
      for (const auto& n : kNames) {
        if (s.buttons & n.mask) {
          if (!spec.empty()) spec += '+';
          spec += n.name;
        }
      }
      if (!spec.empty()) std::fprintf(file_, "%lld hold %s %lld\n", (long long)from, spec.c_str(), (long long)ms);
    }
    if (s.lx || s.ly)
      std::fprintf(file_, "%lld stick L %.2f %.2f %lld\n", (long long)from, s.lx / 100.0, s.ly / 100.0, (long long)ms);
    if (s.rx || s.ry)
      std::fprintf(file_, "%lld stick R %.2f %.2f %lld\n", (long long)from, s.rx / 100.0, s.ry / 100.0, (long long)ms);
    if (s.lt) std::fprintf(file_, "%lld trigger L %.3f %lld\n", (long long)from, s.lt / 255.0, (long long)ms);
    if (s.rt) std::fprintf(file_, "%lld trigger R %.3f %lld\n", (long long)from, s.rt / 255.0, (long long)ms);
    std::fflush(file_);
  }

  FILE* file_;
  std::chrono::steady_clock::time_point epoch_;
  std::mutex mutex_;
  State last_;
  int64_t since_ = 0;
  bool have_ = false;
};

}  // namespace
}  // namespace rex::input

REXCVAR_DEFINE_STRING(input_backend, kDefaultInputBackend, "Input", "Input backend: sdl, xinput")
    .allowed({"sdl", "xinput"});

REXCVAR_DEFINE_STRING(input_script, "", "Input",
                      "Test input script: timed pad events from a text file (see input_script.h); "
                      "relative paths resolve next to the exe. Empty = off");

REXCVAR_DEFINE_BOOL(guide_button, false, "Input", "Enable guide button pass-through");
REXCVAR_DEFINE_UINT32(input_device_refresh_ms, 0, "Input",
                      "Re-enumerate input devices at most this often (ms) instead of on every "
                      "guest input call, and reuse device capabilities in between. 0 = every "
                      "call. Under Wine each enumeration is a device I/O round trip per pad slot")
    .range(0, 10000);
// Back+Start is deliberately not the default: Steam Input uses View+Menu
// (Back+Start) as its Guide-button chord on pads without a Guide button, so
// opening our settings would also pop the Steam overlay.
REXCVAR_DEFINE_STRING(menu_chord, "rb+start", "Input",
                      "Controller chord that toggles the settings menu. Buttons joined by '+': "
                      "a, b, x, y, lb, rb, l3, r3, back, start, dpad_up, dpad_down, dpad_left, "
                      "dpad_right. Empty disables the chord.");

REXCVAR_DEFINE_INT32(menu_chord_hold_ms, 80, "Input",
                     "A menu-chord button pressed alone reaches the guest this many ms late, so a "
                     "chord's buttons never reach it (Start would pause the game behind the "
                     "menu). A tap shorter than this is still delivered. 0 = no hold-back")
    .range(0, 500)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(input_ignore_held_after_menu, true, "Input",
                    "After a host menu closes, buttons still held reach the guest only once "
                    "released and pressed again")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
namespace rex::input {

namespace {
std::atomic<bool> keyboard_last_used[kMaxGuestUsers];
}  // namespace

bool KeyboardLastUsed(uint32_t user_index) {
  return user_index < kMaxGuestUsers && keyboard_last_used[user_index].load(std::memory_order_relaxed);
}

void TestRumbleCommand();
}  // namespace rex::input
REXCVAR_DEFINE_BOOL(hid_rumble_enabled, true, "Input", "Enable controller vibration");
REXCVAR_DEFINE_UINT32(hid_rumble_min_motor_speed, 0x1000, "Input",
                      "Minimum XInput motor speed forwarded to host controllers")
    .range(0, 0xFFFF);
REXCVAR_DEFINE_INT32(hid_rumble_strength, 100, "Input",
                     "Controller vibration strength in percent of the game's request")
    .range(0, 200)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_COMMAND(hid_test_rumble, []() { rex::input::TestRumbleCommand(); }, "Input",
                       "Rumble player 1's controllers briefly, as the game does on a hit");
REXCVAR_DEFINE_BOOL(hid_log_rumble, false, "Input",
                    "Log every change of the game's vibration request (for testing)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
namespace rex::input {
namespace {
InputSystem* g_input_system = nullptr;
std::atomic<bool> g_test_rumble_running{false};

// A short rumble on player 1's controllers, shaped like the game's own (a hit that fades over
// ~0.4 s), through the same path as the game's: strength, trigger effects, logging.
void TestRumble() {
  if (!g_input_system || g_test_rumble_running.exchange(true)) {
    return;
  }
  std::thread([]() {
    for (int i = 0; i <= 26; ++i) {
      X_INPUT_VIBRATION v = {};
      const uint16_t level = i == 26 ? 0 : uint16_t(0xFFFF * std::pow(0.885, i));
      v.left_motor_speed = level;
      v.right_motor_speed = level;
      if (g_input_system) {
        g_input_system->SetState(0, &v);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    g_test_rumble_running = false;
  }).detach();
}
}  // namespace

namespace {

uint16_t ChordButtonFromToken(std::string_view token) {
  if (token == "a") return X_INPUT_GAMEPAD_A;
  if (token == "b") return X_INPUT_GAMEPAD_B;
  if (token == "x") return X_INPUT_GAMEPAD_X;
  if (token == "y") return X_INPUT_GAMEPAD_Y;
  if (token == "lb") return X_INPUT_GAMEPAD_LEFT_SHOULDER;
  if (token == "rb") return X_INPUT_GAMEPAD_RIGHT_SHOULDER;
  if (token == "l3") return X_INPUT_GAMEPAD_LEFT_THUMB;
  if (token == "r3") return X_INPUT_GAMEPAD_RIGHT_THUMB;
  if (token == "back" || token == "select" || token == "view") return X_INPUT_GAMEPAD_BACK;
  if (token == "start" || token == "menu") return X_INPUT_GAMEPAD_START;
  if (token == "dpad_up") return X_INPUT_GAMEPAD_DPAD_UP;
  if (token == "dpad_down") return X_INPUT_GAMEPAD_DPAD_DOWN;
  if (token == "dpad_left") return X_INPUT_GAMEPAD_DPAD_LEFT;
  if (token == "dpad_right") return X_INPUT_GAMEPAD_DPAD_RIGHT;
  return 0;
}

// "lb+rb+start" -> button mask; 0 when empty or no token parses (chord off).
uint16_t ChordMaskFromSpec(std::string_view spec) {
  uint16_t mask = 0;
  std::string token;
  for (size_t i = 0; i <= spec.size(); ++i) {
    char c = i < spec.size() ? spec[i] : '+';
    if (c == '+' || c == ',' || c == ' ') {
      if (!token.empty()) {
        mask |= ChordButtonFromToken(token);
        token.clear();
      }
      continue;
    }
    token.push_back(char(std::tolower(static_cast<unsigned char>(c))));
  }
  return mask;
}

// Synthetic devices are parked past every physical ordinal so they cannot push
// a real pad off guest user 0. SlotAssignment routes them by their synthetic
// flag and never reads this value.
constexpr uint32_t kSyntheticOrdinal = UINT32_MAX;

}  // namespace

InputSystem::InputSystem(rex::ui::Window* window) : window_(window) { g_input_system = this; }

void TestRumbleCommand() { TestRumble(); }

InputSystem::~InputSystem() {
  if (g_input_system == this) {
    g_input_system = nullptr;
  }
  virtual_pad_pump_stop_ = true;
  if (virtual_pad_pump_.joinable()) {
    virtual_pad_pump_.join();
  }
}

X_STATUS InputSystem::Setup() {
  return X_STATUS_SUCCESS;
}

void InputSystem::Shutdown() {
  if (window_) {
    rex::ui::UIEvent closing_event(window_);
    for (auto& driver : drivers_) {
      if (auto* window_listener = dynamic_cast<rex::ui::WindowListener*>(driver.get())) {
        window_listener->OnClosing(closing_event);
      }
    }
    window_ = nullptr;
  }
  // device_owners_ holds raw driver pointers.
  devices_.clear();
  device_owners_.clear();
  drivers_.clear();
}

void InputSystem::AddDriver(std::unique_ptr<InputDriver> driver) {
  drivers_.push_back(std::move(driver));
}

void InputSystem::AttachWindow(rex::ui::Window* window) {
  window_ = window;
  for (auto& driver : drivers_) {
    driver->OnWindowAvailable(window);
  }
}

void InputSystem::SetActiveCallback(std::function<bool()> callback) {
  active_callback_ = callback;
  for (auto& driver : drivers_) {
    driver->set_is_active_callback(callback);
  }
}

void InputSystem::IgnoreButtonsHeldNow() {
  for (auto& requested : ignore_held_requested_) {
    requested.store(true, std::memory_order_release);
  }
}

uint16_t InputSystem::FilterGuestButtons(uint32_t user_index, uint16_t physical,
                                         uint16_t delivered, uint16_t chord_mask, bool active) {
  if (user_index >= std::size(button_filters_)) {
    return delivered;
  }
  ButtonFilter& f = button_filters_[user_index];
  const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
  const uint16_t in = delivered;
  auto Finish = [](ButtonFilter& f, uint16_t in, uint16_t out) {
    if (out != f.last_out && in == f.last_in) {
      ++f.packet_bias;
    }
    f.last_in = in;
    f.last_out = out;
    return out;
  };
  // What the player (or script) holds, whether or not a menu keeps it from the guest.
  const uint16_t held = physical | delivered;

  // Held when a menu closed: hidden until released.
  if (REXCVAR_GET(input_ignore_held_after_menu)) {
    if (ignore_held_requested_[user_index].exchange(false, std::memory_order_acq_rel) ||
        (active && !f.was_active)) {
      f.ignore_until_released |= held;
    }
    f.ignore_until_released &= held;
    delivered &= ~f.ignore_until_released;
  } else {
    ignore_held_requested_[user_index].store(false, std::memory_order_relaxed);
    f.ignore_until_released = 0;
  }
  f.was_active = active;

  // The menu chord: its buttons never reach the guest. One pressed alone is held back for
  // menu_chord_hold_ms in case the others join; a tap released meanwhile is delivered late.
  const int32_t hold_ms = REXCVAR_GET(menu_chord_hold_ms);
  if (!chord_mask || hold_ms <= 0) {
    f.chord_suppress = false;
    f.hold_start_ms = 0;
    f.held_back = 0;
    f.tap = 0;
    return Finish(f, in, delivered);
  }
  const uint16_t chord_held = held & chord_mask;
  if (f.chord_suppress) {
    if (!chord_held) {
      f.chord_suppress = false;
    }
    delivered &= ~chord_mask;
  } else if (chord_held == chord_mask) {
    f.chord_suppress = true;
    f.hold_start_ms = 0;
    f.held_back = 0;
    f.tap = 0;
    delivered &= ~chord_mask;
  } else if (chord_held) {
    if (!f.hold_start_ms) {
      f.hold_start_ms = now;
    }
    if (now - f.hold_start_ms < uint64_t(hold_ms)) {
      f.held_back |= chord_held & delivered;
      delivered &= ~chord_mask;
    }
  } else {
    if (f.hold_start_ms && now - f.hold_start_ms < uint64_t(hold_ms) && f.held_back) {
      // Released before the hold ended: deliver the tap for a couple of frames.
      f.tap = f.held_back;
      f.tap_until_ms = now + 34;
    }
    f.hold_start_ms = 0;
    f.held_back = 0;
  }
  if (f.tap) {
    if (now < f.tap_until_ms && !f.chord_suppress) {
      delivered |= f.tap;
    } else {
      f.tap = 0;
    }
  }
  return Finish(f, in, delivered);
}

void InputSystem::SetMenuChordCallback(std::function<void()> callback) {
  menu_chord_callback_ = std::move(callback);
}

void InputSystem::SetDeviceAssignment(std::unique_ptr<DeviceAssignment> assignment) {
  assignment_ = std::move(assignment);
  if (assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

void InputSystem::RefreshDevices() {
  const uint32_t refresh_ms = REXCVAR_GET(input_device_refresh_ms);
  if (refresh_ms) {
    const uint64_t now_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    if (refreshed_once_ && now_ms - last_refresh_ms_ < refresh_ms) {
      return;
    }
    refreshed_once_ = true;
    last_refresh_ms_ = now_ms;
  }
  cached_capabilities_.clear();
  std::vector<DeviceInfo> seen;
  std::vector<InputDriver*> owners;
  std::vector<DeviceInfo> enumerated;
  for (auto& driver : drivers_) {
    enumerated.clear();
    driver->EnumerateDevices(enumerated);
    for (auto& info : enumerated) {
      seen.push_back(info);
      owners.push_back(driver.get());
    }
  }

  // Carry forward ordinals already handed out, so a device keeps its guest user
  // when another pad is unplugged.
  bool changed = seen.size() != devices_.size();
  std::vector<bool> fresh(seen.size(), false);
  for (size_t i = 0; i < seen.size(); i++) {
    auto existing = std::find_if(devices_.begin(), devices_.end(),
                                 [&](const DeviceInfo& d) { return d.id == seen[i].id; });
    if (existing != devices_.end()) {
      seen[i].ordinal = existing->ordinal;
      continue;
    }
    fresh[i] = true;
    changed = true;
  }

  // Runs after the carry-forward pass so a new device cannot take an ordinal a
  // live one is still holding. Lowest free rather than a growing counter,
  // because a reconnected pad arrives as a new device and would otherwise walk
  // off the end of the guest users.
  for (size_t i = 0; i < seen.size(); i++) {
    if (!fresh[i]) {
      continue;
    }
    // Only physical devices consume an ordinal, so the first pad to connect is
    // guest user 0 however many synthetic devices enumerated ahead of it.
    if (seen[i].synthetic) {
      seen[i].ordinal = kSyntheticOrdinal;
      fresh[i] = false;
      continue;
    }
    auto taken = [&](uint32_t candidate) {
      for (size_t j = 0; j < seen.size(); j++) {
        if (!fresh[j] && !seen[j].synthetic && seen[j].ordinal == candidate) {
          return true;
        }
      }
      return false;
    };
    uint32_t ordinal = 0;
    while (taken(ordinal)) {
      ordinal++;
    }
    seen[i].ordinal = ordinal;
    fresh[i] = false;
  }

  for (const auto& old : devices_) {
    if (std::none_of(seen.begin(), seen.end(),
                     [&](const DeviceInfo& d) { return d.id == old.id; })) {
      active_devices_.Forget(old.id);
      changed = true;
    }
  }

  std::vector<size_t> order(seen.size());
  for (size_t i = 0; i < order.size(); i++) {
    order[i] = i;
  }
  // Stable: synthetic devices share one ordinal, and their relative order
  // decides which answers GetCapabilities when no pad is attached.
  std::stable_sort(order.begin(), order.end(),
                   [&](size_t a, size_t b) { return seen[a].ordinal < seen[b].ordinal; });

  devices_.clear();
  device_owners_.clear();
  for (size_t i : order) {
    devices_.push_back(seen[i]);
    device_owners_.push_back(owners[i]);
  }

  if (changed && assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

InputDriver* InputSystem::DriverForDevice(DeviceId id) {
  for (size_t i = 0; i < devices_.size(); i++) {
    if (devices_[i].id == id) {
      return device_owners_[i];
    }
  }
  return nullptr;
}

const DeviceInfo* InputSystem::DeviceInfoFor(DeviceId id) const {
  for (const auto& device : devices_) {
    if (device.id == id) {
      return &device;
    }
  }
  return nullptr;
}

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  SCOPE_profile_cpu_f("hid");
  if (!out_caps || !assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);
  if (ids.empty()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Prefer the pad in hand, so button glyphs follow it rather than whichever
  // device enumerated first.
  DeviceId chosen = active_devices_.Active(user_index);
  if (std::find(ids.begin(), ids.end(), chosen) == ids.end()) {
    chosen = ids.front();
  }

  auto* driver = DriverForDevice(chosen);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (!REXCVAR_GET(input_device_refresh_ms)) {
    return driver->GetDeviceCapabilities(chosen, flags, out_caps);
  }
  for (const CachedCapabilities& cached : cached_capabilities_) {
    if (cached.id == chosen && cached.flags == flags) {
      *out_caps = cached.caps;
      return cached.result;
    }
  }
  X_INPUT_CAPABILITIES caps = {};
  X_RESULT result = driver->GetDeviceCapabilities(chosen, flags, &caps);
  cached_capabilities_.push_back({chosen, flags, result, caps});
  *out_caps = caps;
  return result;
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  X_INPUT_STATE merged = {};
  bool any = false;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    X_INPUT_STATE state = {};
    if (driver->GetDeviceState(id, &state) != X_ERROR_SUCCESS) {
      continue;
    }
    active_devices_.Observe(user_index, id, state.gamepad);
    // Automatic switching: a controller pressed or moved past its dead zone becomes the device used.
    if (!IsNeutral(state.gamepad)) {
      if (const DeviceInfo* info = DeviceInfoFor(id); info && !info->synthetic) {
        NoteInputUsed(info->family);
      }
    }
    if (!any) {
      merged = state;
      any = true;
    } else {
      MergeInto(merged, state);
    }
  }

  if (!any) {
    if (!script_ || !script_->HasUser(user_index)) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    merged = {};
  }

  if (user_index < kMaxGuestUsers) {
    const DeviceInfo* active = DeviceInfoFor(active_devices_.Active(user_index));
    keyboard_last_used[user_index].store(active && active->synthetic, std::memory_order_relaxed);
  }

  const uint16_t menu_chord_buttons = ChordMaskFromSpec(REXCVAR_GET(menu_chord));
  const uint16_t physical_buttons = static_cast<uint16_t>(merged.gamepad.buttons);
  bool menu_chord_down =
      menu_chord_buttons != 0 &&
      (physical_buttons & menu_chord_buttons) == menu_chord_buttons;

  const bool active = !active_callback_ || active_callback_();
  if (!active) {
    std::memset(&merged.gamepad, 0, sizeof(merged.gamepad));
  }
  // --input_record: player 1's real pad as the game sees it (before scripted input).
  if (user_index == 0) {
    if (InputRecorder* recorder = InputRecorder::Get()) {
      recorder->Observe(merged.gamepad);
    }
  }

  // With a virtual test pad, the script presses its buttons instead (user 0), so the input goes
  // through SDL like a real controller's: menus, detection and rumble see it.
  bool script_to_pad = false;
  if (script_ && user_index == 0 && sdl::VirtualPadActive()) {
    if (!virtual_pad_pump_.joinable()) {
      virtual_pad_pump_ = std::thread([this]() {
        while (!virtual_pad_pump_stop_) {
          X_INPUT_GAMEPAD scripted = {};
          script_->Apply(0, scripted);
          sdl::SetVirtualPadState(scripted);
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        sdl::DetachVirtualPad();
      });
    }
    script_to_pad = true;
  }
  // Scripted test input goes on top, after the focus gate, so background runs still play it.
  if (script_ && !script_to_pad) {
    const uint32_t changes = script_->Apply(user_index, merged.gamepad);
    merged.packet_number = static_cast<uint32_t>(merged.packet_number) + changes;
    // A scripted chord counts too, so test scripts can open the menu.
    menu_chord_down = menu_chord_down ||
                      (menu_chord_buttons != 0 &&
                       (static_cast<uint16_t>(merged.gamepad.buttons) & menu_chord_buttons) ==
                           menu_chord_buttons);
  }
  if (menu_chord_down && !menu_chord_down_ && menu_chord_callback_) {
    menu_chord_callback_();
  }
  menu_chord_down_ = menu_chord_down;

  merged.gamepad.buttons = FilterGuestButtons(
      user_index, physical_buttons, static_cast<uint16_t>(merged.gamepad.buttons),
      menu_chord_callback_ ? menu_chord_buttons : uint16_t(0), active);
  if (user_index < std::size(button_filters_)) {
    merged.packet_number =
        static_cast<uint32_t>(merged.packet_number) + button_filters_[user_index].packet_bias;
  }

  if (out_state) {
    *out_state = merged;
  }
  return X_ERROR_SUCCESS;
}

bool InputSystem::GetUiGamepadState(X_INPUT_GAMEPAD* out_gamepad) {
  X_INPUT_GAMEPAD merged = {};
  bool any = false;

  auto merge_axis = [](int16_t a, int16_t b) -> int16_t {
    return (std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b))) ? a : b;
  };

  // Every device of every driver, regardless of guest user assignment.
  std::vector<DeviceInfo> enumerated;
  for (auto& driver : drivers_) {
    enumerated.clear();
    driver->EnumerateDevices(enumerated);
    for (const DeviceInfo& info : enumerated) {
      X_INPUT_STATE state = {};
      if (driver->GetDeviceStateUi(info.id, &state) != X_ERROR_SUCCESS) {
        continue;
      }
      if (!info.synthetic && !IsNeutral(state.gamepad)) {
        NoteInputUsed(info.family);
      }
      any = true;
      merged.buttons = static_cast<uint16_t>(merged.buttons) |
                       static_cast<uint16_t>(state.gamepad.buttons);
      merged.left_trigger = std::max(merged.left_trigger, state.gamepad.left_trigger);
      merged.right_trigger = std::max(merged.right_trigger, state.gamepad.right_trigger);
      merged.thumb_lx = merge_axis(merged.thumb_lx, state.gamepad.thumb_lx);
      merged.thumb_ly = merge_axis(merged.thumb_ly, state.gamepad.thumb_ly);
      merged.thumb_rx = merge_axis(merged.thumb_rx, state.gamepad.thumb_rx);
      merged.thumb_ry = merge_axis(merged.thumb_ry, state.gamepad.thumb_ry);
    }
  }

  // A test script drives the SDK's own dialogs too (keyboard, quit), as it does the game. With a
  // virtual test pad the script already shows up as a device above.
  if (script_ && !sdl::VirtualPadActive()) {
    X_INPUT_GAMEPAD scripted = {};
    script_->Apply(0, scripted);
    merged.buttons = static_cast<uint16_t>(merged.buttons) | static_cast<uint16_t>(scripted.buttons);
    merged.thumb_lx = merge_axis(merged.thumb_lx, scripted.thumb_lx);
    merged.thumb_ly = merge_axis(merged.thumb_ly, scripted.thumb_ly);
    any = true;
  }

  if (out_gamepad) {
    *out_gamepad = merged;
  }
  return any;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  SCOPE_profile_cpu_f("hid");
  if (!vibration) {
    return X_ERROR_BAD_ARGUMENTS;
  }
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  if (REXCVAR_GET(hid_log_rumble)) {
    static uint32_t last_left = 0xFFFFFFFF, last_right = 0xFFFFFFFF;
    static uint64_t calls = 0;
    ++calls;
    const uint32_t l = static_cast<uint16_t>(vibration->left_motor_speed);
    const uint32_t r = static_cast<uint16_t>(vibration->right_motor_speed);
    if (l != last_left || r != last_right) {
      REXLOG_INFO("[rumble] user {} left {:#06x} right {:#06x} (call {})", user_index, l, r,
                  calls);
      last_left = l;
      last_right = r;
    }
  }

  X_INPUT_VIBRATION filtered_vibration = {};
  if (REXCVAR_GET(hid_rumble_enabled)) {
    const uint32_t min_motor_speed = REXCVAR_GET(hid_rumble_min_motor_speed);
    const int strength = std::clamp(REXCVAR_GET(hid_rumble_strength), 0, 200);
    const auto filter_motor = [min_motor_speed, strength](uint16_t speed) -> uint16_t {
      if (speed < min_motor_speed) {
        return 0;
      }
      return static_cast<uint16_t>(std::min<uint32_t>(0xFFFF, uint32_t(speed) * strength / 100));
    };
    filtered_vibration.left_motor_speed =
        filter_motor(static_cast<uint16_t>(vibration->left_motor_speed));
    filtered_vibration.right_motor_speed =
        filter_motor(static_cast<uint16_t>(vibration->right_motor_speed));
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  // Every pad on this user belongs to the same player, so all of them buzz.
  // Only pads decide the result: synthetic devices accept any vibration and
  // would otherwise report success for a pad that never rumbled.
  bool any_pad = false;
  bool any_synthetic = false;
  bool pad_rumbled = false;
  X_RESULT pad_error = X_ERROR_DEVICE_NOT_CONNECTED;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    const DeviceInfo* info = DeviceInfoFor(id);
    if (!driver || !info) {
      continue;
    }
    X_RESULT result = driver->SetDeviceVibration(id, &filtered_vibration);
    if (info->synthetic) {
      any_synthetic = true;
      continue;
    }
    any_pad = true;
    if (result == X_ERROR_SUCCESS) {
      pad_rumbled = true;
    } else {
      pad_error = result;
    }
  }
  if (any_pad) {
    return pad_rumbled ? X_ERROR_SUCCESS : pad_error;
  }
  return any_synthetic ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  bool any_connected = false;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    X_RESULT result = driver->GetDeviceKeystroke(id, flags, out_keystroke);
    if (result == X_ERROR_SUCCESS) {
      out_keystroke->user_index = static_cast<uint8_t>(user_index);
      return result;
    }
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

std::unique_ptr<InputSystem> CreateDefaultInputSystem(bool tool_mode) {
  auto input = std::make_unique<InputSystem>(nullptr);

  if (!tool_mode) {
#if REX_PLATFORM_WIN32
    if (REXCVAR_GET(input_backend) == "xinput") {
      auto xinput_driver = std::make_unique<xinput::XinputInputDriver>(nullptr, 0);
      if (xinput_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(xinput_driver));
      }
    }
#endif

    if (REXCVAR_GET(input_backend) == "sdl") {
      auto sdl_driver = std::make_unique<sdl::SDLInputDriver>(nullptr, 0);
      if (sdl_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(sdl_driver));
      }
    }

    // MnK driver (keyboard/mouse -> controller emulation)
    auto mnk_driver = std::make_unique<mnk::MnkInputDriver>(nullptr, 0);
    if (mnk_driver->Setup() == X_STATUS_SUCCESS) {
      input->AddDriver(std::move(mnk_driver));
    }
  }

  // NOP driver (primary in tool mode, fallback otherwise)
  uint8_t nop_index = tool_mode ? 0 : 1;
  input->AddDriver(std::make_unique<nop::NopInputDriver>(nullptr, nop_index));
  input->SetDeviceAssignment(std::make_unique<SlotAssignment>());

  if (!tool_mode) {
    InputRecorder::Get();  // start the recording clock with the script clock
  }
  const std::string script_path = REXCVAR_GET(input_script);
  if (!tool_mode && !script_path.empty()) {
    std::filesystem::path path(script_path);
    if (path.is_relative()) {
      path = rex::filesystem::GetExecutableFolder() / path;
    }
    input->SetScript(InputScript::Load(path));
  }
  return input;
}

}  // namespace rex::input
