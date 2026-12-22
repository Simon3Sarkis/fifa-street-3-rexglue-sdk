/**
 * @file        input/sdl/virtual_pad.cpp
 * @brief       A pretend controller for tests (see virtual_pad.h).
 */
#include <rex/input/sdl/virtual_pad.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include <SDL3/SDL.h>
#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(hid_virtual_pad, "", "Input",
                      "Test only: add a pretend controller the input script drives and that logs "
                      "what it is sent: xbox360, xboxone, dualsense, dualshock4, switchpro. Set to "
                      "unplugged during a run it goes away, set back it comes again");

namespace rex::input::sdl {

namespace {

struct PadKind {
  const char* key;
  const char* name;
  uint16_t vendor;
  uint16_t product;
};

constexpr PadKind kKinds[] = {
    {"xbox360", "Xbox 360 Controller", 0x045E, 0x028E},
    {"xboxone", "Xbox One Controller", 0x045E, 0x02EA},
    {"dualsense", "DualSense Wireless Controller", 0x054C, 0x0CE6},
    {"dualshock4", "PS4 Controller", 0x054C, 0x09CC},
    {"switchpro", "Nintendo Switch Pro Controller", 0x057E, 0x2009},
};

std::atomic<SDL_JoystickID> g_id{0};
std::atomic<bool> g_unplugged{false};  // by the cvar, during a run
// g_mutex guards g_joystick (held while calling into SDL); the callbacks, which SDL calls with its
// own joystick lock held, only take g_log_mutex, so the two never wait on each other.
std::mutex g_mutex;
std::mutex g_log_mutex;
SDL_Joystick* g_joystick = nullptr;

// Repeated identical calls are counted, not logged, so a rumble kept alive every frame stays
// readable.
struct Repeat {
  std::string last;
  uint64_t repeats = 0;
};
Repeat g_rumble, g_triggers, g_led, g_effect;

void LogOnChange(Repeat& r, const std::string& line) {
  std::lock_guard lock(g_log_mutex);
  if (line == r.last) {
    ++r.repeats;
    return;
  }
  if (r.repeats) {
    REXLOG_INFO("[vpad] (previous line repeated {} more times)", r.repeats);
  }
  r.last = line;
  r.repeats = 0;
  REXLOG_INFO("[vpad] {}", line);
}

bool SDLCALL Rumble(void*, Uint16 low, Uint16 high) {
  LogOnChange(g_rumble, fmt::format("rumble low {:#06x} high {:#06x}", low, high));
  return true;
}

bool SDLCALL RumbleTriggers(void*, Uint16 left, Uint16 right) {
  LogOnChange(g_triggers, fmt::format("trigger rumble left {:#06x} right {:#06x}", left, right));
  return true;
}

bool SDLCALL SetLED(void*, Uint8 r, Uint8 g, Uint8 b) {
  LogOnChange(g_led, fmt::format("light bar {:02x}{:02x}{:02x}", r, g, b));
  return true;
}

bool SDLCALL SendEffect(void*, const void* data, int size) {
  std::string hex;
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (int i = 0; i < size; ++i) {
    hex += fmt::format("{:02x}", bytes[i]);
    if (i + 1 < size && (i + 1) % 4 == 0) {
      hex += ' ';
    }
  }
  LogOnChange(g_effect, fmt::format("effect {} bytes: {}", size, hex));
  return true;
}

void SDLCALL SetPlayerIndex(void*, int) {}

Sint16 Axis(int16_t v) { return Sint16(v); }

Sint16 Trigger(uint8_t v) {
  // 0..255 over the joystick axis' whole range: a virtual gamepad's trigger maps -32768..32767
  // to 0..32767 (at rest it is -32768; 0 would be half pressed).
  return Sint16(int(v) * 65535 / 255 - 32768);
}

}  // namespace

bool AttachVirtualPadFromCvar() {
  const std::string want = REXCVAR_GET(hid_virtual_pad);
  if (want.empty()) {
    return false;
  }
  const PadKind* kind = nullptr;
  for (const auto& k : kKinds) {
    if (want == k.key) {
      kind = &k;
    }
  }
  if (!kind) {
    REXLOG_WARN("[vpad] unknown hid_virtual_pad '{}'", want);
    return false;
  }
  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.vendor_id = kind->vendor;
  desc.product_id = kind->product;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
  desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_LEFT_PADDLE1) - 1;  // the standard buttons
  desc.name = kind->name;
  desc.Rumble = Rumble;
  desc.RumbleTriggers = RumbleTriggers;
  desc.SetLED = SetLED;
  desc.SendEffect = SendEffect;
  desc.SetPlayerIndex = SetPlayerIndex;
  const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
  if (!id) {
    REXLOG_WARN("[vpad] attach failed: {}", SDL_GetError());
    return false;
  }
  {
    std::lock_guard lock(g_mutex);
    g_joystick = SDL_OpenJoystick(id);
  }
  g_id = id;
  REXLOG_INFO("[vpad] attached '{}' ({:04x}:{:04x}), joystick {}", kind->name, kind->vendor,
              kind->product, id);
  return true;
}

bool VirtualPadActive() { return g_id.load() != 0 || g_unplugged.load(); }

void SetVirtualPadState(const X_INPUT_GAMEPAD& pad) {
  const bool unplug = REXCVAR_GET(hid_virtual_pad) == "unplugged";
  if (unplug != g_unplugged.load()) {
    if (unplug) {
      g_unplugged = true;
      DetachVirtualPad();
      REXLOG_INFO("[vpad] unplugged");
    } else if (AttachVirtualPadFromCvar()) {
      g_unplugged = false;
    }
  }
  std::lock_guard lock(g_mutex);
  if (!g_joystick) {
    return;
  }
  const uint16_t b = static_cast<uint16_t>(pad.buttons);
  struct Map {
    uint16_t mask;
    SDL_GamepadButton button;
  };
  // Positional, as SDL's gamepad API is: the bottom face button is Xbox A.
  static const Map kMap[] = {
      {X_INPUT_GAMEPAD_A, SDL_GAMEPAD_BUTTON_SOUTH},
      {X_INPUT_GAMEPAD_B, SDL_GAMEPAD_BUTTON_EAST},
      {X_INPUT_GAMEPAD_X, SDL_GAMEPAD_BUTTON_WEST},
      {X_INPUT_GAMEPAD_Y, SDL_GAMEPAD_BUTTON_NORTH},
      {X_INPUT_GAMEPAD_BACK, SDL_GAMEPAD_BUTTON_BACK},
      {X_INPUT_GAMEPAD_GUIDE, SDL_GAMEPAD_BUTTON_GUIDE},
      {X_INPUT_GAMEPAD_START, SDL_GAMEPAD_BUTTON_START},
      {X_INPUT_GAMEPAD_LEFT_THUMB, SDL_GAMEPAD_BUTTON_LEFT_STICK},
      {X_INPUT_GAMEPAD_RIGHT_THUMB, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
      {X_INPUT_GAMEPAD_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
      {X_INPUT_GAMEPAD_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
      {X_INPUT_GAMEPAD_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_UP},
      {X_INPUT_GAMEPAD_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
      {X_INPUT_GAMEPAD_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
      {X_INPUT_GAMEPAD_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
  };
  for (const auto& m : kMap) {
    SDL_SetJoystickVirtualButton(g_joystick, m.button, (b & m.mask) != 0);
  }
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_LEFTX, Axis(static_cast<int16_t>(pad.thumb_lx)));
  // XInput's Y is up-positive, SDL's down-positive.
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_LEFTY,
                             Axis(int16_t(std::max(-32767, -int(static_cast<int16_t>(pad.thumb_ly))))));
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_RIGHTX, Axis(static_cast<int16_t>(pad.thumb_rx)));
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_RIGHTY,
                             Axis(int16_t(std::max(-32767, -int(static_cast<int16_t>(pad.thumb_ry))))));
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, Trigger(pad.left_trigger));
  SDL_SetJoystickVirtualAxis(g_joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
                             Trigger(pad.right_trigger));
}

void DetachVirtualPad() {
  const SDL_JoystickID id = g_id.exchange(0);
  if (!id) {
    return;
  }
  std::lock_guard lock(g_mutex);
  if (g_joystick) {
    SDL_CloseJoystick(g_joystick);
    g_joystick = nullptr;
  }
  SDL_DetachVirtualJoystick(id);
}

}  // namespace rex::input::sdl
