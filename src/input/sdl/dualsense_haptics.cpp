/**
 * @file        input/sdl/dualsense_haptics.cpp
 * @brief       DualSense HD haptics through the RenHDrum bridge (see dualsense_haptics.h).
 */
#include <rex/input/sdl/dualsense_haptics.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>

REXCVAR_DEFINE_BOOL(hid_dualsense_hd_haptics, true, "Input",
                    "DualSense / DualSense Edge: play the game's rumble on the voice-coil haptics "
                    "(HD haptics) when renhdrum.dll is beside the game (Windows)");

REXCVAR_DEFINE_BOOL(hid_haptics_test_virtual, false, "Input",
                    "Test only: let the pretend DualSense (hid_virtual_pad) through the HD haptics "
                    "setup, to check the renhdrum.dll loading and the menu status");

#if REX_PLATFORM_WIN32

extern "C" {
#include "renhdrum_recomp_bridge.h"

// The bridge's host hooks.
void hos_log(const char* fmt, ...) {
  char message[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(message, sizeof(message), fmt, args);
  va_end(args);
  REXLOG_INFO("[haptics] {}", message);
}

int64_t hos_now_ns(void) { return static_cast<int64_t>(SDL_GetTicksNS()); }

int hos_sdl_init(uint32_t subsystems) { return SDL_WasInit(subsystems) == subsystems; }
}

namespace rex::input::sdl {

namespace {

enum class State {
  kNoPad,
  kOff,
  kSteamInput,
  kDllMissing,
  kAudioFail,
  kActive,
};

std::atomic<SDL_Gamepad*> g_pad{nullptr};
std::atomic<State> g_state{State::kNoPad};
// The DualSense connected last (haptics on or off), for switching them while the game runs.
std::atomic<SDL_Gamepad*> g_dualsense{nullptr};

bool IsDualSense(SDL_Gamepad* pad) {
  const uint16_t vendor = SDL_GetGamepadVendor(pad);
  const uint16_t product = SDL_GetGamepadProduct(pad);
  return vendor == 0x054C && (product == 0x0CE6 || product == 0x0DF2);
}

}  // namespace

void HapticsPadAdded(SDL_Gamepad* pad) {
  if (!pad || g_pad.load() || !IsDualSense(pad) ||
      (SDL_IsJoystickVirtual(SDL_GetGamepadID(pad)) && !REXCVAR_GET(hid_haptics_test_virtual))) {
    return;
  }
  g_dualsense = pad;
  // hid_dualsense_hd_haptics applies while the game runs: off detaches the haptics (standard
  // rumble), on sets them up again for the connected DualSense.
  static std::once_flag registered;
  std::call_once(registered, []() {
    rex::cvar::RegisterChangeCallback(
        "hid_dualsense_hd_haptics", [](std::string_view, std::string_view) {
          if (!REXCVAR_GET(hid_dualsense_hd_haptics)) {
            if (SDL_Gamepad* active = g_pad.exchange(nullptr)) {
              rh_detach(active);
            }
            rh_set_enabled(0);
            if (g_dualsense.load()) {
              g_state = State::kOff;
            }
            REXLOG_INFO("[haptics] HD haptics off (setting changed)");
          } else if (SDL_Gamepad* pad = g_dualsense.load(); pad && !g_pad.load()) {
            HapticsPadAdded(pad);
            REXLOG_INFO("[haptics] HD haptics on (setting changed): {}", HapticsStatus());
          }
        });
  });
  if (!REXCVAR_GET(hid_dualsense_hd_haptics)) {
    rh_set_enabled(0);
    g_state = State::kOff;
    return;
  }
  // Steam Input's virtual pad: the haptics belong to Steam.
  if (SDL_GetGamepadSteamHandle(pad)) {
    g_state = State::kSteamInput;
    return;
  }
  rh_set_switch_gen(1);
  rh_set_enabled(1);
  if (!rh_load()) {
    g_state = State::kDllMissing;
    return;
  }
  // Wired, the haptics are a 4-channel audio device: SDL audio must be up (the runtime's audio
  // usually already started it).
  if (SDL_GetGamepadConnectionState(pad) != SDL_JOYSTICK_CONNECTION_WIRELESS &&
      !SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXLOG_WARN("[haptics] SDL audio failed to start: {}", SDL_GetError());
    g_state = State::kAudioFail;
    return;
  }
  rh_attach(pad);
  g_pad = pad;
  g_state = State::kActive;
  REXLOG_INFO("[haptics] DualSense HD haptics on ({})", rh_status_line() ? rh_status_line() : "");
}

void HapticsPadRemoved(SDL_Gamepad* pad) {
  SDL_Gamepad* seen = pad;
  g_dualsense.compare_exchange_strong(seen, nullptr);
  SDL_Gamepad* expected = pad;
  if (pad && g_pad.compare_exchange_strong(expected, nullptr)) {
    rh_detach(pad);
    g_state = State::kNoPad;
  }
}

bool HapticsVibrate(SDL_Gamepad* pad, uint16_t left, uint16_t right) {
  if (!pad || g_pad.load() != pad) {
    return false;
  }
  // An Xbox 360 pad's motors: the heavy, low one in the left grip, the light, fast one in the
  // right. As voice-coil bands: low (160 Hz) on the left side, high (320 Hz) on the right.
  const float l = left / 65535.0f;
  const float r = right / 65535.0f;
  const bool a = rh_vibration(0, l, 160.0f, 0.0f, 320.0f) != 0;
  const bool b = rh_vibration(1, 0.0f, 160.0f, r, 320.0f) != 0;
  return a || b;
}

std::string HapticsStatus() {
  switch (g_state.load()) {
    case State::kActive: {
      const char* line = rh_status_line();
      return line && *line ? std::string(line) : "DualSense HD haptics active.";
    }
    case State::kOff:
      return "Off: standard rumble.";
    case State::kSteamInput:
      return "The DualSense is under Steam Input: turn Steam Input off for this game for HD "
             "haptics.";
    case State::kDllMissing:
      return "renhdrum.dll is not beside the game: standard rumble (see the readme).";
    case State::kAudioFail:
      return "The DualSense's audio device did not open: standard rumble.";
    case State::kNoPad:
    default:
      return "No DualSense connected (needs renhdrum.dll beside the game).";
  }
}

void HapticsShutdown() {
  g_pad = nullptr;
  g_state = State::kNoPad;
  rh_shutdown();
}

}  // namespace rex::input::sdl

#else  // !REX_PLATFORM_WIN32

namespace rex::input::sdl {
void HapticsPadAdded(SDL_Gamepad*) {}
void HapticsPadRemoved(SDL_Gamepad*) {}
bool HapticsVibrate(SDL_Gamepad*, uint16_t, uint16_t) { return false; }
std::string HapticsStatus() { return "Windows only: standard rumble."; }
void HapticsShutdown() {}
}  // namespace rex::input::sdl

#endif
