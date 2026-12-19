#pragma once
/**
 * @file        rex/input/active_device.h
 * @brief       The device the player used last (controller or keyboard/mouse), for automatic prompt
 *              switching and the mouse cursor, and the labels of keyboard bindings for prompts.
 *
 * Touching a controller makes it the active device: prompts switch to its buttons (Xbox, PlayStation,
 * Nintendo, Steam) and the mouse cursor hides. A key press, a mouse click or moving the mouse makes the
 * keyboard and mouse active: prompts show keys and the cursor comes back. No setting needed;
 * `input_prompts` can pin the prompts to one family.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <rex/input/device.h>

namespace rex::input {

/// The device family used last. Any thread.
InputFamily LastUsedInput();

/// The family on-screen prompts should show: LastUsedInput(), unless `input_prompts` pins one
/// ("keyboard", "xbox", "playstation", "nintendo", "steam"). Any thread.
InputFamily PromptFamily();

/// Bumped whenever PromptFamily() may have changed; games poll it to redraw prompts. Any thread.
uint32_t PromptGeneration();

/// Drivers call this when the player uses a device of `family`. Any thread.
void NoteInputUsed(InputFamily family);

/// "keyboard", "xbox", "playstation", "nintendo", "steam".
const char* InputFamilyName(InputFamily family);

/// True for every family but the keyboard and mouse.
inline bool IsController(InputFamily family) { return family != InputFamily::kKeyboardMouse; }

/// Called (on the thread that noticed it) when the last-used family changes. Returns an id for
/// RemoveInputFamilyListener.
int AddInputFamilyListener(std::function<void(InputFamily)> listener);
void RemoveInputFamilyListener(int id);

/// The label of a keyboard/mouse binding for prompts: the first alternative of a bind value
/// ("R", "Q,I" -> "Q", "LMB" -> "Left click", "Shift+W" -> "Shift+W", "WheelUp" -> "Wheel up").
/// Empty for an empty bind.
std::string KeyLabel(std::string_view bind);

/// For a bindings page the game draws itself: the next key, mouse button or wheel notch on the game
/// window is not given to the game but to `done`, as a bind name ("W", "LMB", "WheelUp", "Return");
/// Escape cancels (`done("")`). A new call replaces a capture still waiting. `done` runs on the UI
/// thread; it may be called while the game thread reads input. Any thread.
void CaptureNextKey(std::function<void(std::string)> done);
/// A capture is waiting for its key. Any thread.
bool IsCapturingKey();
/// Ends a waiting capture without calling it. Any thread.
void CancelKeyCapture();
/// The keyboard/mouse driver: the waiting capture, taken (empty if none). UI thread.
std::function<void(std::string)> TakeKeyCapture();

}  // namespace rex::input
