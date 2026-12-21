/**
 * @file        rex/input/mnk/mnk_input_driver.h
 * @brief       Keyboard/mouse input driver - maps MnK to Xbox 360 controller.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/input/input_driver.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>

namespace rex::input::mnk {

void SetMouseLookActive(bool active);
bool IsMouseLookActive();

/// Native mouse aim: the mouse movement since the last call, in pixels of raw relative motion (no
/// acceleration), while the pointer is captured for mouse look; a game hook adds it to the camera's
/// yaw / pitch. Returns false (and 0, 0) while the mouse isn't captured. Any thread. A game that does
/// this sets mnk_mouse_to_stick = false so the mouse doesn't also move the right stick.
bool TakeMouseLook(float* dx, float* dy);

/// Direct mouse aim, for a camera hook that runs every frame: as TakeMouseLook, and while it keeps being
/// called the mouse doesn't move the right stick (mnk_mouse_to_stick can stay on for everything else). The
/// first call after a pause drops what was gathered meanwhile. With mnk_click_aim, the frame a left click is
/// played in gets only the movement up to the click; the rest comes with the next call.
bool TakeMouseLookDirect(float* dx, float* dy);
/// True while a camera hook takes the mouse (called within the last 250 ms).
bool IsMouseLookDirect();

/// Tests (input scripts' `look` command): raw mouse motion for TakeMouseLook, as if captured.
void InjectMouseLook(float dx, float dy);

/// True while the pointer is locked for mouse look (cursor hidden).
bool IsMouseCaptured();

// Tests (input scripts' `key` command): a key held as if typed, with or without window focus. False if
// the name isn't a key.
bool InjectKey(std::string_view name, bool down);

// For a game's own mouse / keyboard menu handling (needs mnk_mode):
// - pad buttons (X_INPUT_GAMEPAD_*) held as if bound keys were down, until set again;
// - a key the game takes over: while taken it feeds no binding (KeyDown still reads it);
// - whether a key is down (typed, window focused);
// - the pointer in the window, 0..1 each way; false when the window isn't focused or the mouse hasn't
//   moved over it yet. Window-relative only: where the game picture sits is the game's business.
void HoldButtons(uint16_t buttons);
bool TakeKey(std::string_view name, bool taken);
bool KeyDown(std::string_view name);
bool PointerInWindow(float* x, float* y, float* aspect = nullptr);  // aspect: window width / height
// Tests (input scripts' `pointer` command): the pointer as if the mouse moved there (0..1 of the window).
void InjectPointer(float x, float y);

class MnkInputDriver final : public InputDriver,
                             public rex::ui::WindowInputListener,
                             public rex::ui::WindowListener {
 public:
  explicit MnkInputDriver(rex::ui::Window* window, size_t window_z_order);
  ~MnkInputDriver() override;

  X_STATUS Setup() override;

  void EnumerateDevices(std::vector<DeviceInfo>& out) override;
  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override;
  // Keyboard/mouse reach the host UI directly; exposing the emulated pad here
  // would double-apply every keypress in overlay navigation.
  X_RESULT GetDeviceStateUi(DeviceId, X_INPUT_STATE*) override {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                 X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t flags,
                              X_INPUT_KEYSTROKE* out_keystroke) override;

  void OnWindowAvailable(rex::ui::Window* window) override;

  // WindowInputListener
  void OnKeyDown(rex::ui::KeyEvent& e) override;
  void OnKeyUp(rex::ui::KeyEvent& e) override;
  void OnMouseDown(rex::ui::MouseEvent& e) override;
  void OnMouseUp(rex::ui::MouseEvent& e) override;
  void OnMouseMove(rex::ui::MouseEvent& e) override;
  void OnMouseWheel(rex::ui::MouseEvent& e) override;

  // WindowListener
  void OnClosing(rex::ui::UIEvent& e) override;
  void OnLostFocus(rex::ui::UISetupEvent& e) override;
  void OnGotFocus(rex::ui::UISetupEvent& e) override;

 private:
  bool IsEnabled() const;
  void SetKeyState(uint16_t vk, bool down);
  void EnqueueKeystroke(uint16_t vk_pad, bool down);

  // Called from the guest thread. The rest of the capture path stays on the UI
  // thread, since every Window call in it reaches SDL.
  void QueueMouseCaptureUpdate(bool should_capture);
  void ApplyMouseCaptureFromUIThread();
  void ReleaseMouseCaptureFromUIThread(rex::ui::Window* window);
  void RecenterCursorFromUIThread(int32_t x, int32_t y);
  // Safe to call from any thread.
  void DetachFromWindow();

  // Only the UI thread writes it, so only guest thread access needs the lock.
  rex::ui::Window* attached_window_ = nullptr;

  std::mutex state_mutex_;
  bool key_down_[256] = {};

  // Mouse delta tracking. Fractional because relative motion arrives in
  // fractions of a pixel, and truncating each event drops slow movement.
  // Filled on the UI thread, drained on the guest thread, hence the lock.
  float mouse_dx_ = 0.0f;
  float mouse_dy_ = 0.0f;

  // UI thread only.
  int32_t prev_mouse_x_ = 0;
  int32_t prev_mouse_y_ = 0;
  bool mouse_captured_ = false;
  // Whether the window has the pointer locked and is reporting relative motion.
  bool relative_mouse_mode_ = false;
  // Cursor visibility to restore on capture release - the window owner may run
  // an auto-hide policy that capture must not permanently override.
  rex::ui::Window::CursorVisibility precapture_cursor_visibility_ =
      rex::ui::Window::CursorVisibility::kVisible;

  // Guest thread to UI thread. The queued flag coalesces the posts.
  std::atomic<bool> mouse_capture_requested_{false};
  std::atomic<bool> mouse_capture_update_queued_{false};

  std::atomic<bool> has_focus_{true};

  // Mouse wheel binds ("WheelUp" / "WheelDown"): each notch is a press of kWheelPressMs, then a
  // release of the same length, so the game sees every notch as one press.
  int wheel_pending_[2] = {};
  uint64_t wheel_phase_until_ms_[2] = {};
  bool wheel_down_[2] = {};
  void UpdateWheelLocked();

  // Automatic device switching: cursor position of the last "mouse used" note (UI thread).
  int32_t noted_mouse_x_ = 0;
  int32_t noted_mouse_y_ = 0;
  // A controller press hides the cursor (input_hide_cursor_with_pad); mouse or key use brings it back.
  // UI thread only.
  bool pad_hid_cursor_ = false;
  rex::ui::Window::CursorVisibility pad_saved_visibility_ = rex::ui::Window::CursorVisibility::kVisible;
  int family_listener_id_ = 0;
  void HideCursorForPadFromUIThread();
  void RestoreCursorAfterPadFromUIThread();
  // Mouse moved / clicked / key pressed: prompts to keyboard (when enabled) and the cursor back.
  void NoteMouseOrKeyFromUIThread(bool enabled);
  // A bindings page's key capture (rex::input::CaptureNextKey) gets this press; false if none waits.
  bool DeliverCapture(const std::string& bind);

  // Keystroke queue
  std::queue<X_INPUT_KEYSTROKE> keystroke_queue_;

  // Packet number incremented on state change
  uint32_t packet_number_ = 0;
};

}  // namespace rex::input::mnk
