/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <filesystem>

#include <rex/assert.h>
#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/input/flags.h>
#include <rex/input/sdl/sdl_input_driver.h>
#include <rex/input/sdl/dualsense_haptics.h>
#include <rex/input/sdl/virtual_pad.h>
#include <rex/logging.h>
#include <rex/ui/virtual_key.h>

REXCVAR_DECLARE(std::string, hid_virtual_pad);

REXCVAR_DEFINE_STRING(hid_mappings_file, "gamecontrollerdb.txt", "Input",
                      "Path to SDL gamecontroller mappings file");
REXCVAR_DEFINE_BOOL(hid_hide_steam_input_duplicates, true, "Input",
                    "When Steam Input exposes its virtual gamepad, hide the physical Valve "
                    "controllers it already stands for (Steam Deck, Steam Controller), so one "
                    "pad does not show up as two players");
REXCVAR_DEFINE_UINT32(hid_sdl_rumble_duration_ms, 100, "Input",
                      "SDL rumble pulse duration for nonzero XInput vibration");
REXCVAR_DEFINE_STRING(hid_trigger_effect, "off", "Input",
                      "Trigger effects: off; resistance (DualSense: the triggers push back); "
                      "rumble (DualSense and Xbox One triggers vibrate with the game's rumble)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(hid_light_bar, "default", "Input",
                      "DualSense / DualShock 4 light bar: default (left to the controller), off, "
                      "or a colour as RRGGBB")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(hid_nintendo_button_labels, false, "Input",
                    "Nintendo controllers: buttons by their labels (A confirms, as on a Switch) "
                    "instead of by position (the bottom button confirms, as on an Xbox pad)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
// Back paddles and grips: Xbox Elite P1-P4, DualSense Edge back buttons, Steam Deck L4/L5/R4/R5,
// Steam Controller grips. Each is given to the game as the button named here (none, a, b, x, y, lb,
// rb, lt, rt, ls, rs, back, start, up, down, left, right).
REXCVAR_DEFINE_STRING(hid_paddle_right1, "y", "Input",
                      "Upper right back paddle (Elite P1, Steam Deck R4, Edge right): the button it presses")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(hid_paddle_left1, "b", "Input",
                      "Upper left back paddle (Elite P3, Steam Deck L4, Edge left): the button it presses")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(hid_paddle_right2, "x", "Input",
                      "Lower right back paddle (Elite P2, Steam Deck R5): the button it presses")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(hid_paddle_left2, "a", "Input",
                      "Lower left back paddle (Elite P4, Steam Deck L5): the button it presses")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(hid_stick_deadzone, 0, "Input",
                     "Extra stick deadzone in percent (0 = the game's own only), for worn sticks "
                     "that drift")
    .range(0, 40)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::input::sdl {

namespace {

// DualSense effect report (SDL_SendGamepadEffect), as SDL's PS5 driver lays it out
// (DS5EffectsState_t): byte 0 says what changes, the trigger effects are 11 bytes each.
constexpr size_t kDs5EffectSize = 47;
constexpr size_t kDs5RightTrigger = 10;
constexpr size_t kDs5LeftTrigger = 21;
constexpr uint8_t kDs5EnableTriggers = 0x04 | 0x08;  // right, left

bool IsDualSense(SDL_Gamepad* pad) {
  const auto type = SDL_GetGamepadType(pad);
  return type == SDL_GAMEPAD_TYPE_PS5;
}

// Sends one trigger effect to both triggers: mode byte, then its parameters.
void SendDs5Triggers(SDL_Gamepad* pad, std::initializer_list<uint8_t> effect) {
  uint8_t report[kDs5EffectSize] = {};
  report[0] = kDs5EnableTriggers;
  size_t i = 0;
  for (uint8_t b : effect) {
    report[kDs5RightTrigger + i] = b;
    report[kDs5LeftTrigger + i] = b;
    ++i;
  }
  SDL_SendGamepadEffect(pad, report, int(sizeof(report)));
}

// The resting trigger effect for a setting.
void SendDs5RestingTriggers(SDL_Gamepad* pad, const std::string& mode) {
  if (mode == "resistance") {
    // Continuous resistance from a little way in, light force.
    SendDs5Triggers(pad, {0x01, 0x20, 0x50});
  } else {
    SendDs5Triggers(pad, {0x05});  // no effect
  }
}

bool ParseColour(const std::string& text, uint8_t& r, uint8_t& g, uint8_t& b) {
  if (text.size() != 6) {
    return false;
  }
  char* end = nullptr;
  const unsigned long v = std::strtoul(text.c_str(), &end, 16);
  if (end != text.c_str() + 6) {
    return false;
  }
  r = uint8_t(v >> 16);
  g = uint8_t(v >> 8);
  b = uint8_t(v);
  return true;
}

int16_t Deadzone(int32_t v, int32_t dz) {
  // Axial with rescale, so full deflection still reaches full.
  const int32_t mag = v < 0 ? -v : v;
  if (mag <= dz) {
    return 0;
  }
  const int32_t scaled = (mag - dz) * 32767 / (32767 - dz);
  return int16_t(v < 0 ? -std::min(scaled, 32768) : std::min(scaled, 32767));
}

void ApplyPaddleTarget(const std::string& target, X_INPUT_GAMEPAD& pad) {
  struct Target {
    const char* name;
    uint16_t button;
  };
  static constexpr Target kTargets[] = {
      {"a", X_INPUT_GAMEPAD_A},
      {"b", X_INPUT_GAMEPAD_B},
      {"x", X_INPUT_GAMEPAD_X},
      {"y", X_INPUT_GAMEPAD_Y},
      {"lb", X_INPUT_GAMEPAD_LEFT_SHOULDER},
      {"rb", X_INPUT_GAMEPAD_RIGHT_SHOULDER},
      {"ls", X_INPUT_GAMEPAD_LEFT_THUMB},
      {"rs", X_INPUT_GAMEPAD_RIGHT_THUMB},
      {"back", X_INPUT_GAMEPAD_BACK},
      {"start", X_INPUT_GAMEPAD_START},
      {"up", X_INPUT_GAMEPAD_DPAD_UP},
      {"down", X_INPUT_GAMEPAD_DPAD_DOWN},
      {"left", X_INPUT_GAMEPAD_DPAD_LEFT},
      {"right", X_INPUT_GAMEPAD_DPAD_RIGHT},
  };
  if (target == "lt") {
    pad.left_trigger = 0xFF;
    return;
  }
  if (target == "rt") {
    pad.right_trigger = 0xFF;
    return;
  }
  for (const auto& t : kTargets) {
    if (target == t.name) {
      pad.buttons = uint16_t(pad.buttons | t.button);
      return;
    }
  }
}

}  // namespace

SDLInputDriver::SDLInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order),
      sdl_events_initialized_(false),
      SDL_Gamepad_initialized_(false),
      sdl_events_unflushed_(0),
      sdl_pumpevents_queued_(false),
      controllers_(),
      controllers_mutex_() {}

SDLInputDriver::~SDLInputDriver() {}

X_STATUS SDLInputDriver::Setup() {
  if (!TestSDLVersion()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

void SDLInputDriver::OnWindowAvailable(rex::ui::Window* window) {
  if (window && !attached_window_) {
    attached_window_ = window;
    window->AddListener(this);
    window->app_context().CallInUIThreadSynchronous([this]() {
      // Match Xenia's SDL setup: keep SDL from calling timeBeginPeriod(1) and
      // weakening the process-wide NT timer resolution requested on startup.
      SDL_SetHintWithPriority(SDL_HINT_TIMER_RESOLUTION, "0", SDL_HINT_OVERRIDE);

      // Initialize SDL events subsystem
      if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        REXLOG_ERROR("SDL: Failed to init events subsystem: {}", SDL_GetError());
        return;
      }
      sdl_events_initialized_ = true;
      pending_events_.reserve(64);

      // With an event watch we will always get notified, even if the event queue
      // is full, which can happen if another subsystem does not clear its events.
      SDL_AddEventWatch(
          [](void* userdata, SDL_Event* event) -> bool {
            if (!userdata || !event) {
              assert_always();
              return false;
            }

            const auto type = event->type;
            if (type < SDL_EVENT_JOYSTICK_AXIS_MOTION || type >= SDL_EVENT_FINGER_DOWN) {
              return false;
            }

            // If another part of rex uses another SDL subsystem that generates
            // events, this may seem like a bad idea. They will however not
            // subscribe to controller events so we get away with that.
            const auto driver = static_cast<SDLInputDriver*>(userdata);
            driver->HandleEvent(*event);

            return false;
          },
          this);

      // A test run's virtual pad (hid_virtual_pad) plays in the background too: SDL drops pad events
      // while no window of ours has keyboard focus, and a test started from a script has none. Real
      // pads keep SDL's default (no input while the game is in the background).
      if (!REXCVAR_GET(hid_virtual_pad).empty()) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
      }
      // Initialize game controller subsystem
      if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        REXLOG_ERROR("SDL: Failed to init gamecontroller subsystem: {}", SDL_GetError());
        return;
      }
      SDL_Gamepad_initialized_ = true;

      // Load custom controller mappings if available. A relative path is
      // resolved against the application root rather than the working
      // directory, which is undefined when launched from a bundle/Finder.
      if (!REXCVAR_GET(hid_mappings_file).empty()) {
        std::filesystem::path mappings_path(REXCVAR_GET(hid_mappings_file));
        if (mappings_path.is_relative()) {
          mappings_path = rex::filesystem::GetAppRootFolder() / mappings_path;
        }
        if (!std::filesystem::exists(mappings_path)) {
          REXLOG_WARN("SDL GameControllerDB: file '{}' does not exist.",
                      mappings_path.string());
        } else {
          auto mappings_result =
              SDL_AddGamepadMappingsFromFile(mappings_path.string().c_str());
          if (mappings_result < 0) {
            REXLOG_ERROR("SDL GameControllerDB: error loading file '{}': {}.",
                         mappings_path.string(), mappings_result);
          } else {
            REXLOG_INFO("SDL GameControllerDB: loaded {} mappings.", mappings_result);
          }
        }
      }
      REXLOG_INFO("SDL input driver initialized successfully");
      AttachVirtualPadFromCvar();
    });
  }
}

void SDLInputDriver::OnClosing(rex::ui::UIEvent&) {
  if (attached_window_) {
    attached_window_->RemoveListener(this);
    if (sdl_pumpevents_queued_) {
      attached_window_->app_context().CallInUIThreadSynchronous(
          [this]() { attached_window_->app_context().ExecutePendingFunctionsFromUIThread(); });
    }
    for (auto& controller : controllers_) {
      StopRumbleLocked(controller);
      HapticsPadRemoved(controller.sdl);
      SDL_CloseGamepad(controller.sdl);
    }
    HapticsShutdown();
    controllers_.clear();
    if (SDL_Gamepad_initialized_) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      SDL_Gamepad_initialized_ = false;
    }
    if (sdl_events_initialized_) {
      SDL_QuitSubSystem(SDL_INIT_EVENTS);
      sdl_events_initialized_ = false;
    }
    attached_window_ = nullptr;
  }
}

void SDLInputDriver::OnLostFocus(rex::ui::UISetupEvent&) {}

void SDLInputDriver::OnGotFocus(rex::ui::UISetupEvent&) {}

void SDLInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  // Polling can start before the window exists and the subsystems are up.
  if (!sdl_events_initialized_ || !SDL_Gamepad_initialized_) {
    return;
  }

  auto guard = DrainAndLock();

  // Under Steam (Steam Deck game mode, Big Picture) SDL can see both Steam
  // Input's virtual gamepad and the Valve hardware behind it; both then get a
  // guest user and every press acts twice. Keep the virtual pad, which carries
  // the user's Steam Input configuration.
  constexpr uint16_t kValveVendorId = 0x28DE;
  constexpr uint16_t kSteamVirtualGamepadProductId = 0x11FF;
  bool steam_virtual_present = false;
  if (REXCVAR_GET(hid_hide_steam_input_duplicates)) {
    for (const auto& controller : controllers_) {
      if (SDL_GetGamepadVendor(controller.sdl) == kValveVendorId &&
          SDL_GetGamepadProduct(controller.sdl) == kSteamVirtualGamepadProductId) {
        steam_virtual_present = true;
        break;
      }
    }
  }

  for (const auto& controller : controllers_) {
    if (steam_virtual_present && SDL_GetGamepadVendor(controller.sdl) == kValveVendorId &&
        SDL_GetGamepadProduct(controller.sdl) != kSteamVirtualGamepadProductId) {
      continue;
    }
    DeviceInfo info;
    info.id = controller.id;
    const char* name = SDL_GetGamepadName(controller.sdl);
    info.name = name ? name : "";
    char guid_text[33] = {};
    SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(controller.sdl)), guid_text,
                     static_cast<int>(sizeof(guid_text)));
    info.guid = guid_text;
    info.synthetic = false;
    switch (SDL_GetGamepadType(controller.sdl)) {
      case SDL_GAMEPAD_TYPE_PS3:
      case SDL_GAMEPAD_TYPE_PS4:
      case SDL_GAMEPAD_TYPE_PS5:
        info.family = InputFamily::kPlayStation;
        break;
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        info.family = InputFamily::kNintendo;
        break;
      default:
        // Valve hardware (Steam Controller, Steam Deck); Steam Input's virtual pad plays as Xbox.
        info.family = SDL_GetGamepadVendor(controller.sdl) == kValveVendorId &&
                              SDL_GetGamepadProduct(controller.sdl) != kSteamVirtualGamepadProductId
                          ? InputFamily::kSteam
                          : InputFamily::kXbox;
        break;
    }
    out.push_back(info);
  }
}

X_RESULT SDLInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                               X_INPUT_CAPABILITIES* out_caps) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);
  if (!out_caps) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  QueueControllerUpdate();

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Unfortunately drivers can't present all information immediately (e.g.
  // battery information) so this needs to be refreshed every time.
  UpdateXCapabilities(*controller);

  std::memcpy(out_caps, &controller->caps, sizeof(*out_caps));

  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);

  auto is_active = this->is_active();

  if (is_active) {
    QueueControllerUpdate();
  }

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Make sure packet_number is only incremented by 1, even if there have been
  // multiple updates between GetState calls. Also track `is_active` to
  // increment the packet number if it changed.
  if ((is_active != controller->is_active) || (is_active && controller->state_changed)) {
    controller->state.packet_number++;
    controller->is_active = is_active;
    controller->state_changed = false;
  }
  ApplyPadSettingsLocked(*controller);
  // Keep a held rumble going (see SendRumbleLocked).
  if ((controller->rumble_left || controller->rumble_right) &&
      SDL_GetTicks() - controller->rumble_sent_ms >=
          std::max<uint32_t>(1, REXCVAR_GET(hid_sdl_rumble_duration_ms) / 2)) {
    SendRumbleLocked(*controller, controller->rumble_left, controller->rumble_right);
    if (REXCVAR_GET(hid_trigger_effect) == "rumble" && !IsDualSense(controller->sdl)) {
      SDL_RumbleGamepadTriggers(controller->sdl, uint16_t(controller->rumble_left / 2),
                                uint16_t(controller->rumble_right / 2),
                                REXCVAR_GET(hid_sdl_rumble_duration_ms));
    }
  }
  std::memcpy(out_state, &controller->state, sizeof(*out_state));
  AdjustGuestState(*controller, out_state->gamepad);
  if (!is_active) {
    // Simulate an "untouched" controller. When we become active again the
    // pressed buttons aren't lost and will be visible again.
    std::memset(&out_state->gamepad, 0, sizeof(out_state->gamepad));
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::GetDeviceStateUi(DeviceId id, X_INPUT_STATE* out_state) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);

  QueueControllerUpdate();

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // Raw state, no is_active gating, and no packet/state_changed bookkeeping -
  // that belongs to the guest-facing GetDeviceState path.
  std::memcpy(out_state, &controller->state, sizeof(*out_state));
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);

  QueueControllerUpdate();

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Settings first, so a changed trigger setting's resting effect doesn't land after this rumble.
  ApplyPadSettingsLocked(*controller);

  const uint16_t left = static_cast<uint16_t>(vibration->left_motor_speed);
  const uint16_t right = static_cast<uint16_t>(vibration->right_motor_speed);
  if (!SendRumbleLocked(*controller, left, right)) {
    return X_ERROR_FUNCTION_FAILED;
  }
  // Trigger rumble: the DualSense's trigger motors (an effect report), or the impulse triggers of
  // Xbox One / Series pads. Gentler than the main motors.
  if (REXCVAR_GET(hid_trigger_effect) == "rumble") {
    const uint32_t level =
        std::max<uint32_t>(static_cast<uint16_t>(vibration->left_motor_speed),
                           static_cast<uint16_t>(vibration->right_motor_speed));
    if (IsDualSense(controller->sdl)) {
      if (level) {
        // Vibration mode: frequency (Hz), amplitude, start position.
        SendDs5Triggers(controller->sdl, {0x06, 40, uint8_t(1 + level * 62 / 0xFFFF), 0});
        controller->trigger_rumbling = true;
      } else if (controller->trigger_rumbling) {
        SendDs5Triggers(controller->sdl, {0x05});
        controller->trigger_rumbling = false;
      }
    } else {
      SDL_RumbleGamepadTriggers(controller->sdl, uint16_t(left / 2), uint16_t(right / 2),
                                left || right ? REXCVAR_GET(hid_sdl_rumble_duration_ms) : 0);
    }
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                            X_INPUT_KEYSTROKE* out_keystroke) {
  // TODO(JoelLinn): Figure out the flags
  // https://github.com/evilC/UCR/blob/0489929e2a8e39caa3484c67f3993d3fba39e46f/Libraries/XInput.ahk#L85-L98
  assert(sdl_events_initialized_ && SDL_Gamepad_initialized_);
  if (!out_keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  // The order of this list is also the order in which events are send if
  // multiple buttons change at once.
  static_assert(sizeof(X_INPUT_GAMEPAD::buttons) == 2);
  static constexpr std::array<rex::ui::VirtualKey, 34> kVkLookup = {
      // 00 - True buttons from xinput button field
      rex::ui::VirtualKey::kXInputPadDpadUp,
      rex::ui::VirtualKey::kXInputPadDpadDown,
      rex::ui::VirtualKey::kXInputPadDpadLeft,
      rex::ui::VirtualKey::kXInputPadDpadRight,
      rex::ui::VirtualKey::kXInputPadStart,
      rex::ui::VirtualKey::kXInputPadBack,
      rex::ui::VirtualKey::kXInputPadLThumbPress,
      rex::ui::VirtualKey::kXInputPadRThumbPress,
      rex::ui::VirtualKey::kXInputPadLShoulder,
      rex::ui::VirtualKey::kXInputPadRShoulder,
      rex::ui::VirtualKey::kNone, /* Guide has no VK */
      rex::ui::VirtualKey::kNone, /* Unknown */
      rex::ui::VirtualKey::kXInputPadA,
      rex::ui::VirtualKey::kXInputPadB,
      rex::ui::VirtualKey::kXInputPadX,
      rex::ui::VirtualKey::kXInputPadY,
      // 16 - Fake buttons generated from analog inputs
      rex::ui::VirtualKey::kXInputPadLTrigger,
      rex::ui::VirtualKey::kXInputPadRTrigger,
      // 18
      rex::ui::VirtualKey::kXInputPadLThumbUp,
      rex::ui::VirtualKey::kXInputPadLThumbDown,
      rex::ui::VirtualKey::kXInputPadLThumbRight,
      rex::ui::VirtualKey::kXInputPadLThumbLeft,
      rex::ui::VirtualKey::kXInputPadLThumbUpLeft,
      rex::ui::VirtualKey::kXInputPadLThumbUpRight,
      rex::ui::VirtualKey::kXInputPadLThumbDownRight,
      rex::ui::VirtualKey::kXInputPadLThumbDownLeft,
      // 26
      rex::ui::VirtualKey::kXInputPadRThumbUp,
      rex::ui::VirtualKey::kXInputPadRThumbDown,
      rex::ui::VirtualKey::kXInputPadRThumbRight,
      rex::ui::VirtualKey::kXInputPadRThumbLeft,
      rex::ui::VirtualKey::kXInputPadRThumbUpLeft,
      rex::ui::VirtualKey::kXInputPadRThumbUpRight,
      rex::ui::VirtualKey::kXInputPadRThumbDownRight,
      rex::ui::VirtualKey::kXInputPadRThumbDownLeft,
  };

  auto is_active = this->is_active();

  if (is_active) {
    QueueControllerUpdate();
  }

  auto guard = DrainAndLock();

  auto controller = FindController(id);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // If input is not active (e.g. due to a dialog overlay), force buttons to
  // "unpressed". The algorithm will automatically send UP events when
  // 'is_active()' goes low and DOWN events when it goes high again.
  const uint64_t curr_butts =
      is_active ? (static_cast<uint64_t>(static_cast<uint16_t>(controller->state.gamepad.buttons)) |
                   AnalogToKeyfield(controller->state.gamepad))
                : uint64_t(0);
  KeystrokeState& last = controller->keystroke;

  // Handle repeating
  auto guest_now = rex::chrono::Clock::QueryGuestUptimeMillis();
  static_assert(HID_SDL_REPEAT_DELAY >= HID_SDL_REPEAT_RATE);
  if (last.repeat_state == RepeatState::Waiting &&
      (last.repeat_time + HID_SDL_REPEAT_DELAY < guest_now)) {
    last.repeat_state = RepeatState::Repeating;
  }
  if (last.repeat_state == RepeatState::Repeating &&
      (last.repeat_time + HID_SDL_REPEAT_RATE < guest_now)) {
    last.repeat_time = guest_now;
    rex::ui::VirtualKey vk = kVkLookup.at(last.repeat_butt_idx);
    assert_true(vk != rex::ui::VirtualKey::kNone);
    out_keystroke->virtual_key = uint16_t(vk);
    out_keystroke->unicode = 0;
    // InputSystem stamps the guest user this device is assigned to.
    out_keystroke->user_index = 0;
    out_keystroke->hid_code = 0;
    out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN | X_INPUT_KEYSTROKE_REPEAT;
    return X_ERROR_SUCCESS;
  }

  auto butts_changed = curr_butts ^ last.buttons;
  if (!butts_changed) {
    return X_ERROR_EMPTY;
  }

  // First try to clear buttons with up events. This is to match xinput
  // behavior when transitioning thumb sticks, e.g. so that THUMB_UPLEFT is
  // up before THUMB_LEFT is down.
  for (auto [clear_pass, pass] = std::tuple{true, 0}; pass < 2; clear_pass = false, pass++) {
    for (uint8_t i = 0; i < uint8_t(std::size(kVkLookup)); i++) {
      auto fbutton = uint64_t(1) << i;
      if (!(butts_changed & fbutton)) {
        continue;
      }
      rex::ui::VirtualKey vk = kVkLookup.at(i);
      if (vk == rex::ui::VirtualKey::kNone) {
        continue;
      }

      out_keystroke->virtual_key = uint16_t(vk);
      out_keystroke->unicode = 0;
      out_keystroke->user_index = 0;
      out_keystroke->hid_code = 0;

      bool is_pressed = curr_butts & fbutton;
      if (clear_pass && !is_pressed) {
        // up
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYUP;
        last.buttons &= ~fbutton;
        last.repeat_state = RepeatState::Idle;
        return X_ERROR_SUCCESS;
      }
      if (!clear_pass && is_pressed) {
        // down
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN;
        last.buttons |= fbutton;
        last.repeat_state = RepeatState::Waiting;
        last.repeat_butt_idx = i;
        last.repeat_time = guest_now;
        return X_ERROR_SUCCESS;
      }
    }
  }
  return X_ERROR_EMPTY;
}

void SDLInputDriver::HandleEvent(const SDL_Event& event) {
  // This callback will likely run on the thread that posts the event, which
  // may be a dedicated thread SDL has created for the joystick subsystem.

  // Event queue should never be (this) full
  assert(SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) < 0xFFFF);

  // The queue could grow up to 3.5MB since it is never polled.
  if (++sdl_events_unflushed_ > 64) {
    SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
    sdl_events_unflushed_ = 0;
  }

  // Buffer only - no controllers_mutex_ acquisition here.
  // This breaks the lock ordering inversion between controllers_mutex_ and
  // SDL's internal joystick lock that caused deadlocks.
  std::lock_guard<std::mutex> guard(event_queue_mutex_);
  pending_events_.push_back(event);
}

std::unique_lock<std::mutex> SDLInputDriver::DrainAndLock() {
  std::vector<SDL_Event> events;
  {
    std::lock_guard<std::mutex> guard(event_queue_mutex_);
    events.swap(pending_events_);
  }
  std::unique_lock<std::mutex> guard(controllers_mutex_);
  for (const auto& event : events) {
    ProcessEventLocked(event);
  }
  return guard;
}

void SDLInputDriver::ProcessEventLocked(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
      OnControllerDeviceAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      OnControllerDeviceRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      OnControllerDeviceAxisMotionLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      OnControllerDeviceButtonChangedLocked(event);
      break;
    default:
      break;
  }
}

void SDLInputDriver::StopRumbleLocked(ControllerState& state) {
  if (state.sdl) {
    SDL_RumbleGamepad(state.sdl, 0, 0, 0);
    HapticsVibrate(state.sdl, 0, 0);
  }
  state.rumble_left = state.rumble_right = 0;
}

bool SDLInputDriver::SendRumbleLocked(ControllerState& state, uint16_t left, uint16_t right) {
  state.rumble_left = left;
  state.rumble_right = right;
  state.rumble_sent_ms = SDL_GetTicks();
  // A DualSense with HD haptics plays it on its voice coils instead.
  if (HapticsVibrate(state.sdl, left, right)) {
    return true;
  }
  // Pulse rather than hold: a nonzero request rumbles for hid_sdl_rumble_duration_ms and is
  // renewed while the game runs (GetDeviceState), so it lasts until the game changes it, as on
  // the console, but stops on its own when the game pauses or stops polling. Zero stops at once.
  const bool has_rumble = left || right;
  const uint32_t duration_ms =
      has_rumble ? std::clamp(REXCVAR_GET(hid_sdl_rumble_duration_ms), uint32_t(1),
                              uint32_t(1000))
                 : 0;
  return SDL_RumbleGamepad(state.sdl, left, right, duration_ms);
}

void SDLInputDriver::OnControllerDeviceAddedLocked(const SDL_Event& event) {
  const auto controller = SDL_OpenGamepad(event.gdevice.which);
  if (!controller) {
    assert_always();
    return;
  }
  REXLOG_INFO(
      "SDL OnControllerDeviceAdded: \"{}\", "
      "JoystickType({}), "
      "GameControllerType({}), "
      "VendorID(0x{:04X}), "
      "ProductID(0x{:04X})",
      SDL_GetGamepadName(controller),
      static_cast<int>(SDL_GetJoystickType(SDL_GetGamepadJoystick(controller))),
      static_cast<int>(SDL_GetGamepadType(controller)), SDL_GetGamepadVendor(controller),
      SDL_GetGamepadProduct(controller));

  // SDL_GetGamepadPlayerIndex is deliberately ignored: on Windows it reports
  // the XInput user index the OS assigned, which is unrelated to connection
  // order and leaves non-XInput pads unnumbered.
  ControllerState state = {};
  state.sdl = controller;
  state.id = AllocateDeviceId();
  state.state_changed = true;  // XInput starts with packet_number = 1
  UpdateXCapabilities(state);
  controllers_.push_back(state);
  HapticsPadAdded(controller);

  const int ordinal = static_cast<int>(controllers_.size()) - 1;
  SDL_SetGamepadPlayerIndex(controller, ordinal);

  REXLOG_INFO("SDL OnControllerDeviceAdded: connection order {}, device {}.", ordinal,
              static_cast<uint64_t>(state.id));
}

void SDLInputDriver::OnControllerDeviceRemovedLocked(const SDL_Event& event) {
  auto idx = GetControllerIndexFromInstanceID(event.gdevice.which);
  if (!idx) {
    REXLOG_WARN("SDL OnControllerDeviceRemoved: Ignored. Unknown device.");
    return;
  }
  StopRumbleLocked(controllers_.at(*idx));
  HapticsPadRemoved(controllers_.at(*idx).sdl);
  SDL_CloseGamepad(controllers_.at(*idx).sdl);
  controllers_.erase(controllers_.begin() + static_cast<ptrdiff_t>(*idx));

  // LEDs only. Guest user assignment does not shift, because InputSystem holds
  // each device's ordinal.
  for (size_t i = 0; i < controllers_.size(); i++) {
    SDL_SetGamepadPlayerIndex(controllers_[i].sdl, static_cast<int>(i));
  }
  REXLOG_INFO("SDL OnControllerDeviceRemoved: {} device(s) remain.", controllers_.size());
}

void SDLInputDriver::OnControllerDeviceAxisMotionLocked(const SDL_Event& event) {
  auto idx = GetControllerIndexFromInstanceID(event.gaxis.which);
  if (!idx) {
    // The pad can be removed between the event being posted and drained.
    return;
  }
  auto& pad = controllers_.at(*idx).state.gamepad;
  switch (event.gaxis.axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
      pad.thumb_lx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFTY:
      pad.thumb_ly = ~event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTX:
      pad.thumb_rx = event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTY:
      pad.thumb_ry = ~event.gaxis.value;
      break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
      pad.left_trigger = static_cast<uint8_t>(event.gaxis.value >> 7);
      break;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      pad.right_trigger = static_cast<uint8_t>(event.gaxis.value >> 7);
      break;
    default:
      assert_always();
      break;
  }
  controllers_.at(*idx).state_changed = true;
}

void SDLInputDriver::OnControllerDeviceButtonChangedLocked(const SDL_Event& event) {
  // Define a lookup table to map between SDL and XInput button codes.
  // These need to be in the order of the SDL_GamepadButton enum.
  static constexpr std::array<std::underlying_type<X_INPUT_GAMEPAD_BUTTON>::type, 21>
      xbutton_lookup = {
          // Standard buttons:
          X_INPUT_GAMEPAD_A,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_BACK,
          X_INPUT_GAMEPAD_GUIDE,
          X_INPUT_GAMEPAD_START,
          X_INPUT_GAMEPAD_LEFT_THUMB,
          X_INPUT_GAMEPAD_RIGHT_THUMB,
          X_INPUT_GAMEPAD_LEFT_SHOULDER,
          X_INPUT_GAMEPAD_RIGHT_SHOULDER,
          X_INPUT_GAMEPAD_DPAD_UP,
          X_INPUT_GAMEPAD_DPAD_DOWN,
          X_INPUT_GAMEPAD_DPAD_LEFT,
          X_INPUT_GAMEPAD_DPAD_RIGHT,
          // There are additional buttons only available on some controllers.
          // For now just assign sensible defaults
          // Misc:
          X_INPUT_GAMEPAD_GUIDE,
          // Xbox Elite paddles:
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_A,
          // PS touchpad button
          X_INPUT_GAMEPAD_GUIDE,
      };
  static_assert(SDL_GAMEPAD_BUTTON_SOUTH == 0);
  static_assert(SDL_GAMEPAD_BUTTON_DPAD_RIGHT == 14);

  auto idx = GetControllerIndexFromInstanceID(event.gdevice.which);
  if (!idx) {
    // The pad can be removed between the event being posted and drained.
    return;
  }
  auto& controller = controllers_.at(*idx);

  // Back paddles: kept apart and given to the game as hid_paddle_* says (AdjustGuestState).
  if (event.gbutton.button >= SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1 &&
      event.gbutton.button <= SDL_GAMEPAD_BUTTON_LEFT_PADDLE2) {
    const uint8_t bit = uint8_t(1u << (event.gbutton.button - SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1));
    controller.paddles = event.gbutton.down ? uint8_t(controller.paddles | bit)
                                            : uint8_t(controller.paddles & ~bit);
    controller.state_changed = true;
    return;
  }
  uint16_t xbuttons = controller.state.gamepad.buttons;
  // Lookup the XInput button code.
  if (event.gbutton.button >= xbutton_lookup.size()) {
    // A newer SDL Version may have added new buttons.
    REXLOG_INFO("SDL HID: Unknown button was pressed: {}.", event.gbutton.button);
    return;
  }
  auto xbutton = xbutton_lookup.at(event.gbutton.button);
  // Pressed or released?
  if (event.gbutton.down) {
    if (xbutton == X_INPUT_GAMEPAD_GUIDE && !REXCVAR_GET(guide_button)) {
      return;
    }
    xbuttons |= xbutton;
  } else {
    xbuttons &= ~xbutton;
  }
  controller.state.gamepad.buttons = xbuttons;
  controller.state_changed = true;
}

void SDLInputDriver::ApplyPadSettingsLocked(ControllerState& state) {
  const std::string light = REXCVAR_GET(hid_light_bar);
  if (light != state.applied_light_bar) {
    const bool first = state.applied_light_bar.empty();
    state.applied_light_bar = light;
    uint8_t r = 0, g = 0, b = 0;
    if (light == "off") {
      SDL_SetGamepadLED(state.sdl, 0, 0, 0);
    } else if (ParseColour(light, r, g, b)) {
      SDL_SetGamepadLED(state.sdl, r, g, b);
    } else if (!first) {
      // Back to default: PlayStation blue.
      SDL_SetGamepadLED(state.sdl, 0x00, 0x00, 0x40);
    }
  }
  const std::string trigger = REXCVAR_GET(hid_trigger_effect);
  if (trigger != state.applied_trigger_effect) {
    const bool first = state.applied_trigger_effect.empty();
    state.applied_trigger_effect = trigger;
    if (IsDualSense(state.sdl) && (!first || trigger == "resistance")) {
      SendDs5RestingTriggers(state.sdl, trigger);
      state.trigger_rumbling = false;
    }
  }
}

void SDLInputDriver::AdjustGuestState(const ControllerState& controller,
                                      X_INPUT_GAMEPAD& pad) const {
  if (REXCVAR_GET(hid_nintendo_button_labels) &&
      SDL_GetGamepadButtonLabel(controller.sdl, SDL_GAMEPAD_BUTTON_SOUTH) ==
          SDL_GAMEPAD_BUTTON_LABEL_B) {
    // The bottom button is labelled B on Nintendo pads: give the game the label instead.
    uint16_t b = static_cast<uint16_t>(pad.buttons);
    const auto swap = [&b](uint16_t x, uint16_t y) {
      const bool hx = (b & x) != 0, hy = (b & y) != 0;
      b = uint16_t((b & ~(x | y)) | (hx ? y : 0) | (hy ? x : 0));
    };
    swap(X_INPUT_GAMEPAD_A, X_INPUT_GAMEPAD_B);
    swap(X_INPUT_GAMEPAD_X, X_INPUT_GAMEPAD_Y);
    pad.buttons = b;
  }
  if (controller.paddles) {
    const std::string targets[4] = {REXCVAR_GET(hid_paddle_right1), REXCVAR_GET(hid_paddle_left1),
                                    REXCVAR_GET(hid_paddle_right2), REXCVAR_GET(hid_paddle_left2)};
    for (int i = 0; i < 4; ++i) {
      if (controller.paddles & (1u << i)) {
        ApplyPaddleTarget(targets[i], pad);
      }
    }
  }
  const int32_t dz_percent = std::clamp(REXCVAR_GET(hid_stick_deadzone), 0, 40);
  if (dz_percent > 0) {
    const int32_t dz = 32767 * dz_percent / 100;
    pad.thumb_lx = Deadzone(static_cast<int16_t>(pad.thumb_lx), dz);
    pad.thumb_ly = Deadzone(static_cast<int16_t>(pad.thumb_ly), dz);
    pad.thumb_rx = Deadzone(static_cast<int16_t>(pad.thumb_rx), dz);
    pad.thumb_ry = Deadzone(static_cast<int16_t>(pad.thumb_ry), dz);
  }
}

std::optional<size_t> SDLInputDriver::GetControllerIndexFromInstanceID(SDL_JoystickID instance_id) {
  // Loop through our controllers and try to match the given ID.
  for (size_t i = 0; i < controllers_.size(); i++) {
    auto controller = controllers_.at(i).sdl;
    auto joystick = SDL_GetGamepadJoystick(controller);
    assert(joystick);
    auto joy_instance_id = SDL_GetJoystickID(joystick);
    assert(joy_instance_id >= 0);
    if (joy_instance_id == instance_id) {
      return i;
    }
  }
  return std::nullopt;
}

SDLInputDriver::ControllerState* SDLInputDriver::FindController(DeviceId id) {
  if (id == DeviceId::kInvalid) {
    return nullptr;
  }
  for (auto& controller : controllers_) {
    if (controller.id == id) {
      return &controller;
    }
  }
  return nullptr;
}

DeviceId SDLInputDriver::AllocateDeviceId() {
  return static_cast<DeviceId>(next_device_id_++);
}

bool SDLInputDriver::TestSDLVersion() const {
  REXLOG_DEBUG("SDL: Using version {}.{}.{}", SDL_MAJOR_VERSION, SDL_MINOR_VERSION,
               SDL_MICRO_VERSION);
  return true;
}

void SDLInputDriver::UpdateXCapabilities(ControllerState& state) {
  assert(state.sdl);
  uint16_t cap_flags = 0x0;

  // The RAWINPUT driver combines and enhances input from different APIs. For
  // details, see `SDL_rawinputjoystick.c`. This correlation however has latency
  // which might confuse games calling `GetCapabilities()` (The power level is
  // only available after the controller has been "touched"). Generally that
  // should not be a problem, when in doubt disable the RAWINPUT driver via hint
  // (env var).

  if (SDL_GetJoystickConnectionState(SDL_GetGamepadJoystick(state.sdl)) ==
      SDL_JOYSTICK_CONNECTION_WIRELESS) {
    cap_flags |= X_INPUT_CAPS_WIRELESS;
  }

  // Check if all navigational buttons are present
  static constexpr std::array<SDL_GamepadButton, 6> nav_buttons = {
      SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,      SDL_GAMEPAD_BUTTON_DPAD_UP,
      SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  };
  for (auto it = nav_buttons.begin(); it < nav_buttons.end(); it++) {
    if (!SDL_GamepadHasButton(state.sdl, *it)) {
      cap_flags |= X_INPUT_CAPS_NO_NAVIGATION;
      break;
    }
  }

  auto& c = state.caps;
  c.type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
  c.sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
  c.flags = cap_flags;
  c.gamepad.buttons = 0xF3FF | (REXCVAR_GET(guide_button) ? X_INPUT_GAMEPAD_GUIDE : 0x0);
  c.gamepad.left_trigger = 0xFF;
  c.gamepad.right_trigger = 0xFF;
  c.gamepad.thumb_lx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ly = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_rx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ry = static_cast<int16_t>(0xFFFFu);
  c.vibration.left_motor_speed = 0xFFFFu;
  c.vibration.right_motor_speed = 0xFFFFu;
}

void SDLInputDriver::QueueControllerUpdate() {
  // Pump SDL events to ensure controller state is up to date.
  bool is_queued = false;
  sdl_pumpevents_queued_.compare_exchange_strong(is_queued, true);
  if (!is_queued) {
    attached_window_->app_context().CallInUIThread([this]() {
      SDL_PumpEvents();
      sdl_pumpevents_queued_ = false;
    });
  }
}

// Check if the analog inputs exceed their thresholds to become a button press
// and build the bitfield.
inline uint64_t SDLInputDriver::AnalogToKeyfield(const X_INPUT_GAMEPAD& gamepad) const {
  uint64_t f = 0;

  f |= static_cast<uint64_t>(gamepad.left_trigger > HID_SDL_TRIGG_THRES) << 16;
  f |= static_cast<uint64_t>(gamepad.right_trigger > HID_SDL_TRIGG_THRES) << 17;

  auto thumb_x = static_cast<int16_t>(gamepad.thumb_lx);
  auto thumb_y = static_cast<int16_t>(gamepad.thumb_ly);
  for (size_t i = 0; i <= 8; i = i + 8) {
    uint64_t u = thumb_y > HID_SDL_THUMB_THRES;
    uint64_t d = thumb_y < ~HID_SDL_THUMB_THRES;
    uint64_t r = thumb_x > HID_SDL_THUMB_THRES;
    uint64_t l = thumb_x < ~HID_SDL_THUMB_THRES;
    if (u && l) {
      u = l = 0;
      f |= uint64_t(1) << (22 + i);
    }
    if (u && r) {
      u = r = 0;
      f |= uint64_t(1) << (23 + i);
    }
    if (d && r) {
      d = r = 0;
      f |= uint64_t(1) << (24 + i);
    }
    if (d && l) {
      d = l = 0;
      f |= uint64_t(1) << (25 + i);
    }
    f |= u << (18 + i);
    f |= d << (19 + i);
    f |= r << (20 + i);
    f |= l << (21 + i);

    thumb_x = static_cast<int16_t>(gamepad.thumb_rx);
    thumb_y = static_cast<int16_t>(gamepad.thumb_ry);
  }
  return f;
}

std::string FirstPadFamily() {
  if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
    return {};
  }
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  std::string family;
  if (ids && count > 0) {
    switch (SDL_GetGamepadTypeForID(ids[0])) {
      case SDL_GAMEPAD_TYPE_PS3:
      case SDL_GAMEPAD_TYPE_PS4:
      case SDL_GAMEPAD_TYPE_PS5:
        family = "playstation";
        break;
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
      case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        family = "nintendo";
        break;
      default:
        family = "xbox";
        break;
    }
  }
  SDL_free(ids);
  return family;
}

}  // namespace rex::input::sdl
