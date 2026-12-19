/**
 * @file        rex/ui/overlay/fps_overlay.h
 *
 * @brief       The performance overlay (frame rate; Advanced: frame time graph, CPU, GPU,
 *              memory, temperatures, power).
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/presenter.h>

#include <memory>

namespace rex::ui {

// The performance overlay (see perf_overlay.h for a game's theme, font and HUD areas): Basic shows
// the guest frame rate, Advanced also the frame time and its graph, CPU and GPU use, temperature
// and power, RAM and VRAM (show_fps_counter_detail). Drawn after the game's picture, in the
// game's style, in a corner the game's HUD doesn't use. perf_overlay_legacy = the old ImGui
// counter. Unlike the interactive overlays, this one does not request continuous repaints, so
// host presents stay paced by guest output refreshes and external FPS measurement tools (e.g.
// RTSS) remain accurate while it's open.
class FpsOverlayDialog : public ImGuiDialog {
 public:
  FpsOverlayDialog(ImGuiDrawer* imgui_drawer, const Presenter* presenter);
  ~FpsOverlayDialog() override;

  bool WantsContinuousRepaint() const override { return false; }

  struct State;

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  void DrawLegacy(ImGuiIO& io);

  const Presenter* presenter_;
  std::unique_ptr<State> state_;
};

}  // namespace rex::ui
