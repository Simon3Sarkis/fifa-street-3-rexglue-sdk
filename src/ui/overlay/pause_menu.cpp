/**
 * @file        ui/overlay/pause_menu.cpp
 *
 * @brief       The pause menu in a running game (pause_menu.h): puts its state
 *              (pause_menu_state.h) and its drawing (pause_menu_draw.h) together with the window,
 *              the controllers, the game's font and the game's thread.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/ui/overlay/pause_menu.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#include <imgui.h>

#include <rex/cvar.h>
#include <rex/input/active_device.h>
#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/presenter.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>
#include <rex/ui/windowed_app_context.h>

#include "pause_menu_draw.h"
#include "pause_menu_state.h"

namespace rex::ui {

using namespace pause_menu;

namespace {

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

PromptDevice DeviceFor(rex::input::InputFamily family) {
  switch (family) {
    case rex::input::InputFamily::kXbox:
      return PromptDevice::kXbox;
    case rex::input::InputFamily::kPlayStation:
      return PromptDevice::kPlayStation;
    case rex::input::InputFamily::kNintendo:
      return PromptDevice::kNintendo;
    case rex::input::InputFamily::kSteam:
      return PromptDevice::kSteam;
    default:
      return PromptDevice::kKeyboard;
  }
}

// The game's font at the menu's sizes, made on a thread of its own. Kept apart from the menu so
// that the thread never touches it.
struct FontJob {
  std::mutex mutex;
  bool running = false;
  bool settled = false;  // the game gave its answer: `sizes`, empty for the plain font
  uint64_t generation = 0;
  FontSizes sizes;
  bool fresh = false;  // `sizes` not taken yet
};

void RunFontJob(const std::shared_ptr<FontJob>& job, const PauseMenuStyle& style, float scale) {
  // Another overlay may be asking the game at this moment: then its answer is ours, soon.
  bool settled = false;
  for (int i = 0; i < 4 && !(settled = perf_overlay::LoadGameFont()); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  std::shared_ptr<const perf_overlay::Font> font;
  uint64_t generation = 0;
  if (settled) {
    auto& hooks = perf_overlay::GetHooks();
    std::lock_guard lock(hooks.mutex);
    font = hooks.font;
    generation = hooks.font_loaded_generation;
  }
  FontSizes sizes;
  if (font) {
    sizes = MakeFontSizes(*font, style, scale);
  }
  std::lock_guard lock(job->mutex);
  job->running = false;
  job->settled = settled;
  job->generation = generation;
  sizes.scale = scale;
  job->sizes = std::move(sizes);
  job->fresh = settled;
}

}  // namespace

class PauseMenu::Impl : public std::enable_shared_from_this<PauseMenu::Impl>,
                        public WindowInputListener {
 public:
  Impl(ImGuiDrawer* drawer, Window* window, PauseMenuConfig config)
      : drawer_(drawer),
        window_(window),
        context_(window->app_context()),
        config_(std::move(config)),
        state_(config_.style, config_.texts, config_.settings.get(), &VirtualKeyToString),
        font_job_(std::make_shared<FontJob>()) {}

  ~Impl() override { Shutdown(); }

  // UI thread; the last call.
  void Shutdown() {
    if (!window_) {
      return;
    }
    StopPump();
    if (font_thread_.joinable()) {
      font_thread_.join();
    }
    if (state_.open()) {
      state_.Close(Now());
    }
    dialog_.reset();
    painter_.Release();
    Detach();
    Block(false);
    window_ = nullptr;
    drawer_ = nullptr;
    std::lock_guard lock(mutex_);
    open_ = visible_ = false;
  }

  // Any thread.
  void Open(std::vector<PauseMenuRow> rows, std::string focus) {
    {
      std::lock_guard lock(mutex_);
      ++requests_;
      open_ = visible_ = true;
    }
    const bool queued =
        context_.CallInUIThread([weak = weak_from_this(), rows = std::move(rows),
                                 focus = std::move(focus)]() mutable {
          if (auto self = weak.lock()) {
            self->OpenFromUIThread(std::move(rows), std::move(focus));
          }
        });
    if (!queued) {  // the app is closing
      std::lock_guard lock(mutex_);
      open_ = visible_ = false;
    }
  }
  void Close() {
    if (!visible_) {
      return;
    }
    context_.CallInUIThread([weak = weak_from_this()] {
      if (auto self = weak.lock()) {
        self->CloseFromUIThread();
      }
    });
  }
  bool IsOpen() const { return open_; }
  bool HidesGameMenu() const { return visible_; }

  void RunActions() {
    if (!has_actions_) {
      return;
    }
    std::vector<std::function<void()>> actions;
    {
      std::lock_guard lock(mutex_);
      actions.swap(actions_);
      has_actions_ = false;
    }
    for (const auto& action : actions) {
      action();
    }
    // The game has done what was chosen: from now on it may have its input back.
    if (!open_) {
      context_.CallInUIThread([weak = weak_from_this()] {
        if (auto self = weak.lock(); self && !self->state_.open() && !self->opening_) {
          self->Block(false);
        }
      });
    }
  }

  void Prepare() {
    context_.CallInUIThread([weak = weak_from_this()] {
      if (auto self = weak.lock(); self && self->window_) {
        self->UpdateFont();
      }
    });
  }

 private:
  // On screen only while the menu is. Not a window of ImGui's: everything goes into the background
  // list, so the SDK's own windows (console, settings, performance overlay) stay above it.
  class Dialog : public ImGuiDialog {
   public:
    Dialog(ImGuiDrawer* drawer, Impl* menu) : ImGuiDialog(drawer), menu_(menu) {}
    // New frames of the menu are asked for when something changed (Impl::Tick); only the fade needs
    // every one.
    bool WantsContinuousRepaint() const override { return menu_->state_.animating(Now()); }

   protected:
    void OnDraw(ImGuiIO& io) override { menu_->Paint(io); }

   private:
    Impl* menu_;
  };

  void OpenFromUIThread(std::vector<PauseMenuRow> rows, std::string focus) {
    {
      std::lock_guard lock(mutex_);
      --requests_;
    }
    if (!window_) {
      return;
    }
    Block(true);
    if (state_.open()) {
      state_.SetRows(std::move(rows));
      Repaint();
      return;
    }
    opening_ = true;
    if (state_.visible() && config_.closed) {
      // Still fading out from the last time: that ends here.
      std::lock_guard lock(mutex_);
      actions_.push_back(config_.closed);
      has_actions_ = true;
    }
    opening_rows_ = std::move(rows);
    opening_focus_ = std::move(focus);
    opening_until_ = Now() + 0.25;
    Attach();
    UpdateFont();
    StartPump();
    if (!FontPending()) {
      Begin();
    }
  }

  // The menu appears: once the game's font is there, or without it after a quarter of a second.
  void Begin() {
    opening_ = false;
    TakeFont();
    UpdateDevice();
    state_.Open(std::move(opening_rows_), !(config_.no_motion && config_.no_motion()), Now(),
                opening_focus_);
    if (!dialog_) {
      dialog_ = std::make_unique<Dialog>(drawer_, this);
    }
    Repaint();
  }

  void CloseFromUIThread() {
    if (!window_) {
      return;
    }
    if (opening_) {
      opening_ = false;
      opening_rows_.clear();
      End();
      return;
    }
    state_.Close(Now());
    AfterInput(true);
  }

  // Every 8 to 50 ms while the menu is up, on the UI thread.
  void Tick() {
    tick_queued_ = false;
    if (!window_) {
      return;
    }
    const double now = Now();
    if (opening_) {
      if (!FontPending() || now >= opening_until_) {
        Begin();
      }
      return;
    }
    if (!state_.visible()) {
      return;
    }
    bool changed = TakeFont();
    changed |= UpdateDevice();
    if (state_.open()) {
      if (config_.covered && config_.covered()) {
        state_.ReleaseInput();
      } else {
        PauseMenuPad pad;
        const bool connected = config_.poll_gamepad && config_.poll_gamepad(pad);
        pad_connected_ = connected;
        changed |= state_.Pad(pad, now);
      }
      Block(true);  // the quit question lifts it when it closes
    }
    changed |= state_.Tick(now);
    AfterInput(changed);
  }

  // Passes on what the input did and shows it.
  void AfterInput(bool changed) {
    FinishOutputs();
    if (!state_.visible()) {
      End();
      return;
    }
    animating_ = state_.animating(Now());
    if (changed) {
      Repaint();
    }
  }

  void FinishOutputs() {
    std::vector<Output> outputs = state_.TakeOutputs();
    std::lock_guard lock(mutex_);
    for (const Output& output : outputs) {
      if (output.kind == Output::Kind::kClosed) {
        if (config_.closed) {
          actions_.push_back(config_.closed);
        }
        continue;
      }
      const PauseMenuRow& row = state_.rows()[output.row];
      if (output.kind == Output::Kind::kChanged) {
        if (row.changed) {
          actions_.push_back([changed = row.changed, index = output.index] { changed(index); });
        }
      } else if (row.action) {
        actions_.push_back(row.action);
      }
    }
    has_actions_ = !actions_.empty();
    // An Open on its way here still counts.
    if (requests_ == 0) {
      open_ = state_.open() || opening_;
      visible_ = state_.visible() || opening_;
    }
  }

  // Off the screen: nothing of the menu runs any more.
  void End() {
    FinishOutputs();
    dialog_.reset();
    painter_.Release();
    StopPump();
    Block(false);
    if (!state_.HoldsKeys()) {
      Detach();
    }
    Repaint();
  }

  void Block(bool block) {
    if (config_.block_game_input && (block || blocked_)) {
      config_.block_game_input(block);
    }
    blocked_ = block;
  }

  void Repaint() {
    if (Presenter* presenter = drawer_ ? drawer_->presenter() : nullptr) {
      presenter->RequestUIPaintFromUIThread();
    }
  }

  bool UpdateDevice() {
    const bool by_label = rex::cvar::Query<bool>("hid_nintendo_button_labels");
    return state_.SetDevice(DeviceFor(rex::input::PromptFamily()), by_label);
  }

  void Paint(ImGuiIO& io) {
    if (!state_.visible() || io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) {
      return;
    }
    // Input comes in the window's pixels; ImGui may count in others (high-density displays).
    const float pixels = float(window_->GetActualPhysicalWidth());
    pointer_scale_ = pixels > 0.0f ? io.DisplaySize.x / pixels : 1.0f;
    ImFont* fallback = ImGui::GetFont();
    painter_.SetPlainFonts(drawer_->ui_font() ? drawer_->ui_font() : fallback,
                           drawer_->ui_font_semibold() ? drawer_->ui_font_semibold() : fallback);
    painter_.Prepare(drawer_->immediate_drawer());
    state_.UpdateLayout(io.DisplaySize.x, io.DisplaySize.y, painter_);
    painter_.Draw(ImGui::GetBackgroundDrawList(), state_, state_.Presence(Now()));
    if (state_.layout().scale != font_scale_) {
      UpdateFont();  // the window's size changed: until the new sizes are there, the old ones
                     // scaled
    }
  }

  // --- The game's font ---

  float WindowScale() const {
    return ScaleFor(float(std::max(1u, window_->GetActualPhysicalWidth())),
                    float(std::max(1u, window_->GetActualPhysicalHeight())));
  }
  bool FontPending() {
    std::lock_guard lock(font_job_->mutex);
    return font_job_->running && !have_font_;
  }
  // Has the font made for the window's size, unless that is already done or going on.
  void UpdateFont() {
    const float scale = WindowScale();
    uint64_t generation, loaded;
    {
      auto& hooks = perf_overlay::GetHooks();
      std::lock_guard lock(hooks.mutex);
      generation = hooks.font_generation;
      loaded = hooks.font_loaded_generation;
      if (!hooks.font_callback) {
        have_font_ = true;  // the plain font it is
        font_scale_ = scale;
        return;
      }
    }
    {
      std::lock_guard lock(font_job_->mutex);
      const bool current = font_job_->settled && font_job_->generation == generation &&
                           loaded == generation && font_job_->sizes.scale == scale;
      if (font_job_->running || current) {
        if (current) {
          font_scale_ = scale;
        }
        return;
      }
      font_job_->running = true;
      font_job_->fresh = false;
    }
    if (font_thread_.joinable()) {
      font_thread_.join();  // ended: running was false
    }
    font_thread_ = std::thread(
        [job = font_job_, style = config_.style, scale] { RunFontJob(job, style, scale); });
  }
  // The finished job's result. The 8-bit pictures stay here while the menu is closed; the textures
  // are made for each opening.
  bool TakeFont() {
    std::lock_guard lock(font_job_->mutex);
    if (font_job_->running || font_job_->sizes.scale == 0.0f) {
      return false;
    }
    if (!font_job_->settled) {
      // The game's files aren't there yet: the plain font, and the next opening asks again.
      have_font_ = true;
      font_scale_ = font_job_->sizes.scale;
      return false;
    }
    if (!font_job_->fresh && painter_.has_game_font()) {
      return false;
    }
    const bool news = font_job_->fresh;
    font_job_->fresh = false;
    have_font_ = true;
    font_scale_ = font_job_->sizes.scale;
    painter_.SetGameFont(font_job_->sizes);
    return news;
  }

  // --- The clock ---

  // Only while the menu is up: controllers have to be asked, held directions repeat, the fade ends.
  void StartPump() {
    StopPump();
    pump_run_ = true;
    animating_ = true;
    pump_ = std::thread([this, weak = weak_from_this()] {
      std::unique_lock lock(pump_mutex_);
      while (pump_run_) {
        const int wait = animating_ ? 8 : pad_connected_ ? 12 : 40;
        pump_wake_.wait_for(lock, std::chrono::milliseconds(wait));
        if (!pump_run_) {
          break;
        }
        if (!tick_queued_.exchange(true)) {
          context_.CallInUIThreadDeferred([weak] {
            if (auto self = weak.lock()) {
              self->Tick();
            }
          });
        }
      }
    });
  }
  void StopPump() {
    {
      std::lock_guard lock(pump_mutex_);
      pump_run_ = false;
    }
    pump_wake_.notify_all();
    if (pump_.joinable()) {
      pump_.join();
    }
    tick_queued_ = false;
  }

  // --- The window's input ---

  void Attach() {
    if (!attached_) {
      attached_ = true;
      window_->AddInputListener(this, config_.input_z_order);
    }
  }
  void Detach() {
    if (attached_) {
      attached_ = false;
      window_->RemoveInputListener(this);
    }
  }
  bool Covered() const { return config_.covered && config_.covered(); }

  void OnKeyDown(KeyEvent& e) override {
    if (Covered()) {
      return;
    }
    if (!state_.open() && !e.prev_state()) {
      // A new press after the menu: the release went elsewhere.
      state_.KeyUp(e.virtual_key());
    }
    if (!state_.TakesKey(e.virtual_key(), e.prev_state(), e.is_alt_pressed())) {
      if (!state_.visible() && !opening_ && !state_.HoldsKeys()) {
        Detach();
      }
      return;
    }
    e.set_handled(true);
    // The driver below doesn't see the press, so the prompts' switch to keys is done here.
    if (!e.prev_state()) {
      rex::input::NoteInputUsed(rex::input::InputFamily::kKeyboardMouse);
      UpdateDevice();
    }
    if (state_.KeyDown(e.virtual_key(), e.prev_state(), e.is_alt_pressed(), Now())) {
      AfterInput(true);
    }
  }
  void OnKeyUp(KeyEvent& e) override {
    // Never kept from the game: it may have seen the press before the menu came.
    state_.KeyUp(e.virtual_key());
    if (!state_.visible() && !opening_ && !state_.HoldsKeys()) {
      Detach();
    }
  }
  static int ButtonOf(const MouseEvent& e) {
    switch (e.button()) {
      case MouseEvent::Button::kLeft:
        return 0;
      case MouseEvent::Button::kRight:
        return 1;
      case MouseEvent::Button::kMiddle:
        return 2;
      default:
        return 3;
    }
  }
  bool MovePointer(const MouseEvent& e, bool real) {
    return state_.PointerMove(float(e.x()) * pointer_scale_, float(e.y()) * pointer_scale_, real);
  }
  void OnMouseMove(MouseEvent& e) override {
    // Passed on: the driver below brings back a cursor that a controller hid.
    if (state_.open() && !Covered() && MovePointer(e, e.dx() != 0.0f || e.dy() != 0.0f)) {
      AfterInput(true);
    }
  }
  void OnMouseDown(MouseEvent& e) override {
    if (!(state_.open() || opening_) || Covered()) {
      return;
    }
    e.set_handled(true);
    rex::input::NoteInputUsed(rex::input::InputFamily::kKeyboardMouse);
    UpdateDevice();
    MovePointer(e, false);
    state_.PointerDown(ButtonOf(e), Now());
    AfterInput(true);
  }
  void OnMouseUp(MouseEvent& e) override {
    if (state_.open() && !Covered() && state_.PointerUp(ButtonOf(e), Now())) {
      AfterInput(true);
    }
  }
  void OnMouseWheel(MouseEvent& e) override {
    if (!(state_.open() || opening_) || Covered()) {
      return;
    }
    e.set_handled(true);
    MovePointer(e, false);
    if (state_.Wheel(float(e.scroll_y()) / float(MouseEvent::kScrollPerDetent))) {
      AfterInput(true);
    }
  }

  ImGuiDrawer* drawer_;
  Window* window_;
  WindowedAppContext& context_;
  PauseMenuConfig config_;
  // UI thread.
  State state_;
  Painter painter_;
  std::unique_ptr<Dialog> dialog_;
  std::vector<PauseMenuRow> opening_rows_;
  std::string opening_focus_;
  bool opening_ = false;  // waits for the font
  double opening_until_ = 0.0;
  bool attached_ = false;
  bool blocked_ = false;
  float pointer_scale_ = 1.0f;
  std::shared_ptr<FontJob> font_job_;
  std::thread font_thread_;
  bool have_font_ = false;  // the game's font or the knowledge that there is none
  float font_scale_ = 0.0f;
  // The clock's thread.
  std::thread pump_;
  std::mutex pump_mutex_;
  std::condition_variable pump_wake_;
  bool pump_run_ = false;
  std::atomic<bool> tick_queued_{false};
  std::atomic<bool> animating_{false};
  std::atomic<bool> pad_connected_{false};
  // Shared with the game's thread.
  std::mutex mutex_;
  int requests_ = 0;  // Opens on their way to the UI thread
  std::vector<std::function<void()>> actions_;
  std::atomic<bool> has_actions_{false};
  std::atomic<bool> open_{false};
  std::atomic<bool> visible_{false};
};

PauseMenu::PauseMenu(ImGuiDrawer* drawer, Window* window, PauseMenuConfig config)
    : impl_(std::make_shared<Impl>(drawer, window, std::move(config))) {}
PauseMenu::~PauseMenu() {
  impl_->Shutdown();
}
void PauseMenu::Open(std::vector<PauseMenuRow> rows, std::string focus) {
  impl_->Open(std::move(rows), std::move(focus));
}
void PauseMenu::Close() {
  impl_->Close();
}
bool PauseMenu::IsOpen() const {
  return impl_->IsOpen();
}
bool PauseMenu::HidesGameMenu() const {
  return impl_->HidesGameMenu();
}
void PauseMenu::RunActions() {
  impl_->RunActions();
}
void PauseMenu::Prepare() {
  impl_->Prepare();
}

}  // namespace rex::ui
