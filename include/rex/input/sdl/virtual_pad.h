/**
 * @file        input/sdl/virtual_pad.h
 * @brief       A pretend controller for tests: an SDL virtual gamepad of a chosen kind (Xbox,
 *              DualSense, DualShock 4, Switch Pro) that the input script drives and that logs
 *              everything sent to it (rumble, trigger rumble, light bar, DualSense effects).
 *
 * Set `hid_virtual_pad` (sdl input backend only). The pad goes through the same SDL code as a real
 * one, so the game, the options menu, controller detection and the rumble / haptics paths all see
 * it. While it exists, the input script's user 0 presses its buttons instead of being merged into
 * the guest's state. Lines it logs start with "[vpad]".
 */
#pragma once

#include <rex/input/input.h>

namespace rex::input::sdl {

/// Attaches the virtual pad named by the hid_virtual_pad cvar, if any. Call on the thread that
/// initialised SDL's gamepad subsystem. Returns true if one was attached.
bool AttachVirtualPadFromCvar();

/// True while a virtual pad exists.
bool VirtualPadActive();

/// Sets the virtual pad's buttons, sticks and triggers from an XInput-style state.
void SetVirtualPadState(const X_INPUT_GAMEPAD& pad);

/// Detaches it (at shutdown).
void DetachVirtualPad();

}  // namespace rex::input::sdl
