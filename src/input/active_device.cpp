/**
 * @file        input/active_device.cpp
 * @brief       The device the player used last; prompt family; key labels (rex/input/active_device.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/active_device.h>

#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(input_prompts, "auto", "Input",
                      "On-screen prompts: auto (the device used last: keys after a key press or mouse "
                      "use, that controller's buttons after a controller press), or always keyboard, "
                      "xbox, playstation, nintendo, steam")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(input_log_device_switch, true, "Input",
                    "Log each switch between controller and keyboard/mouse");

namespace rex::input {

namespace {

std::atomic<uint8_t> g_last{static_cast<uint8_t>(InputFamily::kKeyboardMouse)};
std::atomic<uint32_t> g_generation{1};
std::mutex g_listeners_mutex;
std::vector<std::pair<int, std::function<void(InputFamily)>>> g_listeners;
int g_next_listener = 1;

}  // namespace

InputFamily LastUsedInput() { return static_cast<InputFamily>(g_last.load(std::memory_order_relaxed)); }

InputFamily PromptFamily() {
  const std::string pinned = REXCVAR_GET(input_prompts);
  if (pinned == "keyboard") return InputFamily::kKeyboardMouse;
  if (pinned == "xbox") return InputFamily::kXbox;
  if (pinned == "playstation") return InputFamily::kPlayStation;
  if (pinned == "nintendo") return InputFamily::kNintendo;
  if (pinned == "steam") return InputFamily::kSteam;
  return LastUsedInput();
}

uint32_t PromptGeneration() { return g_generation.load(std::memory_order_relaxed); }

const char* InputFamilyName(InputFamily family) {
  switch (family) {
    case InputFamily::kKeyboardMouse:
      return "keyboard";
    case InputFamily::kXbox:
      return "xbox";
    case InputFamily::kPlayStation:
      return "playstation";
    case InputFamily::kNintendo:
      return "nintendo";
    case InputFamily::kSteam:
      return "steam";
  }
  return "xbox";
}

void NoteInputUsed(InputFamily family) {
  const uint8_t value = static_cast<uint8_t>(family);
  const uint8_t old = g_last.exchange(value, std::memory_order_relaxed);
  if (old == value) {
    return;
  }
  g_generation.fetch_add(1, std::memory_order_relaxed);
  if (REXCVAR_GET(input_log_device_switch)) {
    REXLOG_INFO("Input: now {} (was {})", InputFamilyName(family),
                InputFamilyName(static_cast<InputFamily>(old)));
  }
  std::vector<std::function<void(InputFamily)>> listeners;
  {
    std::lock_guard lock(g_listeners_mutex);
    for (const auto& [id, fn] : g_listeners) {
      listeners.push_back(fn);
    }
  }
  for (const auto& fn : listeners) {
    fn(family);
  }
}

int AddInputFamilyListener(std::function<void(InputFamily)> listener) {
  std::lock_guard lock(g_listeners_mutex);
  const int id = g_next_listener++;
  g_listeners.emplace_back(id, std::move(listener));
  return id;
}

void RemoveInputFamilyListener(int id) {
  std::lock_guard lock(g_listeners_mutex);
  for (auto it = g_listeners.begin(); it != g_listeners.end(); ++it) {
    if (it->first == id) {
      g_listeners.erase(it);
      return;
    }
  }
}

std::string KeyLabel(std::string_view bind) {
  const size_t comma = bind.find(',');
  std::string_view first = bind.substr(0, comma);
  while (!first.empty() && first.front() == ' ') first.remove_prefix(1);
  while (!first.empty() && first.back() == ' ') first.remove_suffix(1);
  struct Pretty {
    std::string_view name, label;
  };
  static constexpr Pretty kPretty[] = {
      {"LMB", "Left click"},    {"RMB", "Right click"},   {"MMB", "Middle click"},
      {"WheelUp", "Wheel up"},  {"WheelDown", "Wheel down"}, {"Return", "Enter"},
      {"Escape", "Esc"},        {"Control", "Ctrl"},      {"LBracket", "["},
      {"RBracket", "]"},        {"Semicolon", ";"},       {"Quote", "'"},
      {"Comma", ","},           {"Period", "."},          {"Slash", "/"},
      {"Backslash", "\\"},      {"Minus", "-"},           {"Plus", "="},
      {"Backtick", "`"},        {"PageUp", "Page Up"},    {"PageDown", "Page Down"},
  };
  std::string out;
  // Modifier prefixes stay ("Shift+W"); the last part gets its pretty name.
  const size_t plus = first.rfind('+');
  const std::string_view head = plus == std::string_view::npos ? std::string_view() : first.substr(0, plus + 1);
  const std::string_view key = plus == std::string_view::npos ? first : first.substr(plus + 1);
  out.assign(head);
  for (const auto& p : kPretty) {
    if (p.name == key) {
      out.append(p.label);
      return out;
    }
  }
  out.append(key);
  return out;
}

namespace {
std::mutex g_capture_mutex;
std::function<void(std::string)> g_capture;
std::atomic<bool> g_capturing{false};
}  // namespace

void CaptureNextKey(std::function<void(std::string)> done) {
  std::lock_guard lock(g_capture_mutex);
  g_capture = std::move(done);
  g_capturing.store(static_cast<bool>(g_capture), std::memory_order_relaxed);
}

bool IsCapturingKey() { return g_capturing.load(std::memory_order_relaxed); }

void CancelKeyCapture() { CaptureNextKey(nullptr); }

std::function<void(std::string)> TakeKeyCapture() {
  if (!g_capturing.load(std::memory_order_relaxed)) {
    return nullptr;
  }
  std::lock_guard lock(g_capture_mutex);
  g_capturing.store(false, std::memory_order_relaxed);
  return std::exchange(g_capture, nullptr);
}

}  // namespace rex::input
