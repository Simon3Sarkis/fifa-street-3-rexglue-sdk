/**
 * @file        input/sdl/dualsense_haptics.h
 * @brief       DualSense HD haptics: the game's rumble played on the DualSense's voice coils
 *              through the RenHDrum bridge (thirdparty/renhdrum), as Super Odyssey PC Recomp does.
 *
 * Windows only, and only with the optional renhdrum.dll beside the game (the player downloads
 * it); otherwise, and for every other pad, the plain SDL rumble stays. hid_dualsense_hd_haptics
 * turns it off. One DualSense at a time (player 1's, the first connected).
 */
#pragma once

#include <cstdint>
#include <string>

#include <SDL3/SDL.h>

namespace rex::input::sdl {

/// A pad was opened / closed by the SDL driver.
void HapticsPadAdded(SDL_Gamepad* pad);
void HapticsPadRemoved(SDL_Gamepad* pad);

/// Plays an XInput-style rumble on the pad's haptics. False if the pad has none (then rumble it
/// the usual way).
bool HapticsVibrate(SDL_Gamepad* pad, uint16_t left, uint16_t right);

/// One line for the options menu.
std::string HapticsStatus();

void HapticsShutdown();

}  // namespace rex::input::sdl
